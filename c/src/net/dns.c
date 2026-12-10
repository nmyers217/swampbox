#include "net/dns.h"

#include "core/buf.h"
#include "core/log.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define DNS_CACHE_CAP 64
#define DNS_CACHE_TTL_MS 120000ULL
#define DNS_MAX_NS 3

typedef struct {
    char host[256];
    sb_addr_list_t list; /* ports stored as 0, filled on lookup */
    uint64_t expires_ms;
    bool used;
} dns_cache_entry_t;

struct sb_dns {
    pthread_mutex_t mu;
    dns_cache_entry_t cache[DNS_CACHE_CAP];
    uint16_t txid_seq;
};

static void set_err(char *buf, size_t cap, const char *msg) {
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "dns error");
    }
}

static void addr_set_port(struct sockaddr_storage *ss, uint16_t port) {
    if (ss->ss_family == AF_INET) {
        ((struct sockaddr_in *)ss)->sin_port = htons(port);
    } else if (ss->ss_family == AF_INET6) {
        ((struct sockaddr_in6 *)ss)->sin6_port = htons(port);
    }
}

static bool addr_list_push_v4(sb_addr_list_t *out, const void *in4_bytes, uint16_t port) {
    if (out->count >= SB_DNS_MAX_ADDRS) return false;
    struct sockaddr_in *sin = (struct sockaddr_in *)&out->addrs[out->count];
    memset(sin, 0, sizeof(*sin));
    sin->sin_family = AF_INET;
    sin->sin_port = htons(port);
    memcpy(&sin->sin_addr, in4_bytes, 4);
    out->lens[out->count] = sizeof(*sin);
    out->count++;
    return true;
}

static bool addr_list_push_v6(sb_addr_list_t *out, const void *in6_bytes, uint16_t port) {
    if (out->count >= SB_DNS_MAX_ADDRS) return false;
    struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&out->addrs[out->count];
    memset(sin6, 0, sizeof(*sin6));
    sin6->sin6_family = AF_INET6;
    sin6->sin6_port = htons(port);
    memcpy(&sin6->sin6_addr, in6_bytes, 16);
    out->lens[out->count] = sizeof(*sin6);
    out->count++;
    return true;
}

static void addr_list_sort_v4_first(sb_addr_list_t *list) {
    /* Stable partition: IPv4 before IPv6. */
    sb_addr_list_t sorted;
    memset(&sorted, 0, sizeof(sorted));
    for (size_t i = 0; i < list->count; i++) {
        if (list->addrs[i].ss_family == AF_INET) {
            sorted.addrs[sorted.count] = list->addrs[i];
            sorted.lens[sorted.count] = list->lens[i];
            sorted.count++;
        }
    }
    for (size_t i = 0; i < list->count; i++) {
        if (list->addrs[i].ss_family != AF_INET) {
            sorted.addrs[sorted.count] = list->addrs[i];
            sorted.lens[sorted.count] = list->lens[i];
            sorted.count++;
        }
    }
    *list = sorted;
}

static bool try_parse_ip(const char *host, uint16_t port, sb_addr_list_t *out) {
    struct in_addr a4;
    if (inet_pton(AF_INET, host, &a4) == 1) {
        out->count = 0;
        addr_list_push_v4(out, &a4, port);
        return true;
    }
    struct in6_addr a6;
    if (inet_pton(AF_INET6, host, &a6) == 1) {
        out->count = 0;
        addr_list_push_v6(out, &a6, port);
        return true;
    }
    return false;
}

static bool check_etc_hosts(const char *host, uint16_t port, sb_addr_list_t *out) {
    if (strcasecmp(host, "localhost") == 0) {
        out->count = 0;
        uint8_t lo4[4] = { 127, 0, 0, 1 };
        addr_list_push_v4(out, lo4, port);
        return true;
    }

    FILE *f = fopen("/etc/hosts", "r");
    if (!f) return false;

    out->count = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';

        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) continue;

        char *ip_tok = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (!*p) continue;
        *p++ = '\0';

        bool matched = false;
        while (*p) {
            while (*p && isspace((unsigned char)*p)) p++;
            if (!*p) break;
            char *name = p;
            while (*p && !isspace((unsigned char)*p)) p++;
            if (*p) *p++ = '\0';
            if (strcasecmp(name, host) == 0) {
                matched = true;
                break;
            }
        }
        if (matched) {
            struct in_addr a4;
            struct in6_addr a6;
            if (inet_pton(AF_INET, ip_tok, &a4) == 1) {
                addr_list_push_v4(out, &a4, port);
            } else if (inet_pton(AF_INET6, ip_tok, &a6) == 1) {
                addr_list_push_v6(out, &a6, port);
            }
        }
    }
    fclose(f);
    if (out->count > 0) {
        addr_list_sort_v4_first(out);
        return true;
    }
    return false;
}

typedef struct {
    struct sockaddr_storage addr;
    socklen_t len;
} ns_entry_t;

static size_t read_nameservers(ns_entry_t *out, size_t max_ns) {
    FILE *f = fopen("/etc/resolv.conf", "r");
    if (!f) return 0;

    size_t n = 0;
    char line[256];
    while (n < max_ns && fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (strncmp(p, "nameserver", 10) != 0) continue;
        p += 10;
        if (!isspace((unsigned char)*p)) continue;
        while (*p && isspace((unsigned char)*p)) p++;
        char *ip = p;
        while (*p && !isspace((unsigned char)*p) && *p != '#' && *p != ';') p++;
        *p = '\0';
        if (!*ip) continue;

        struct in_addr a4;
        struct in6_addr a6;
        if (inet_pton(AF_INET, ip, &a4) == 1) {
            struct sockaddr_in *sin = (struct sockaddr_in *)&out[n].addr;
            memset(sin, 0, sizeof(*sin));
            sin->sin_family = AF_INET;
            sin->sin_port = htons(53);
            sin->sin_addr = a4;
            out[n].len = sizeof(*sin);
            n++;
        } else if (inet_pton(AF_INET6, ip, &a6) == 1) {
            struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&out[n].addr;
            memset(sin6, 0, sizeof(*sin6));
            sin6->sin6_family = AF_INET6;
            sin6->sin6_port = htons(53);
            sin6->sin6_addr = a6;
            out[n].len = sizeof(*sin6);
            n++;
        }
    }
    fclose(f);
    return n;
}

static size_t build_dns_query(uint8_t *buf, size_t cap, uint16_t txid,
                              const char *host, uint16_t qtype) {
    if (cap < 32) return 0;
    memset(buf, 0, 12);
    buf[0] = (uint8_t)(txid >> 8);
    buf[1] = (uint8_t)(txid & 0xFF);
    buf[2] = 0x01; /* RD = 1 */
    buf[3] = 0x00;
    buf[5] = 0x01; /* QDCOUNT = 1 */

    size_t pos = 12;
    const char *p = host;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t llen = dot ? (size_t)(dot - p) : strlen(p);
        if (llen == 0) {
            if (dot) {
                p = dot + 1;
                continue;
            }
            break;
        }
        if (llen > 63 || pos + 1 + llen + 5 > cap) return 0;
        buf[pos++] = (uint8_t)llen;
        memcpy(buf + pos, p, llen);
        pos += llen;
        if (!dot) break;
        p = dot + 1;
    }
    buf[pos++] = 0; /* root label */
    buf[pos++] = (uint8_t)(qtype >> 8);
    buf[pos++] = (uint8_t)(qtype & 0xFF);
    buf[pos++] = 0x00;
    buf[pos++] = 0x01; /* IN */
    return pos;
}

/* Skip a DNS name in packet using bounds-checked slice. */
static bool dns_skip_name(sb_slice_t *s) {
    size_t steps = 0;
    while (steps++ < 128) {
        uint8_t len = 0;
        if (!sb_slice_get_u8(s, &len)) return false;
        if (len == 0) return true;
        if ((len & 0xC0U) == 0xC0U) {
            /* Compression pointer: consumes 1 more byte and terminates. */
            uint8_t lo = 0;
            return sb_slice_get_u8(s, &lo);
        }
        if ((len & 0xC0U) != 0) return false;
        if (!sb_slice_skip(s, len)) return false;
    }
    return false;
}

static bool dns_get_u16(sb_slice_t *s, uint16_t *out) {
    const uint8_t *p = NULL;
    if (!sb_slice_take(s, 2, &p)) return false;
    *out = (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
    return true;
}

static bool dns_parse_response(const uint8_t *pkt, size_t len, uint16_t expected_txid,
                               uint16_t port, sb_addr_list_t *out) {
    sb_slice_t s = sb_slice_from(pkt, len);
    uint16_t txid = 0, flags = 0, qdcount = 0, ancount = 0, nscount = 0, arcount = 0;
    if (!dns_get_u16(&s, &txid) || !dns_get_u16(&s, &flags) ||
        !dns_get_u16(&s, &qdcount) || !dns_get_u16(&s, &ancount) ||
        !dns_get_u16(&s, &nscount) || !dns_get_u16(&s, &arcount)) {
        return false;
    }
    if (txid != expected_txid) return false;
    if ((flags & 0x8000U) == 0) return false; /* must be QR=1 response */
    if ((flags & 0x000FU) != 0) return false; /* RCODE != NOERROR */

    for (uint16_t i = 0; i < qdcount; i++) {
        if (!dns_skip_name(&s)) return false;
        if (!sb_slice_skip(&s, 4)) return false; /* QTYPE + QCLASS */
    }

    bool any = false;
    for (uint16_t i = 0; i < ancount; i++) {
        if (!dns_skip_name(&s)) return false;
        uint16_t rtype = 0, rclass = 0, rdlen = 0;
        if (!dns_get_u16(&s, &rtype) || !dns_get_u16(&s, &rclass)) return false;
        if (!sb_slice_skip(&s, 4)) return false; /* TTL */
        if (!dns_get_u16(&s, &rdlen)) return false;
        const uint8_t *rdata = NULL;
        if (!sb_slice_take(&s, rdlen, &rdata)) return false;

        if (rclass == 1 && rtype == 1 && rdlen == 4) {
            addr_list_push_v4(out, rdata, port);
            any = true;
        } else if (rclass == 1 && rtype == 28 && rdlen == 16) {
            addr_list_push_v6(out, rdata, port);
            any = true;
        }
    }
    return any;
}

static bool query_udp_one(const ns_entry_t *ns, uint16_t txid, const char *host,
                          uint16_t qtype, uint16_t port, uint32_t timeout_ms,
                          sb_addr_list_t *out) {
    uint8_t req[512];
    size_t req_len = build_dns_query(req, sizeof(req), txid, host, qtype);
    if (req_len == 0) return false;

    int fd = socket(ns->addr.ss_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    ssize_t sent = sendto(fd, req, req_len, 0, (const struct sockaddr *)&ns->addr, ns->len);
    if (sent != (ssize_t)req_len) {
        close(fd);
        return false;
    }

    uint64_t deadline = sb_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 2000U);
    uint8_t resp[1536];
    bool ok = false;
    for (;;) {
        uint64_t now = sb_monotonic_ms();
        if (now >= deadline) break;
        int wait_ms = (int)(deadline - now);
        if (wait_ms > 2000) wait_ms = 2000;

        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, wait_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) break;

        ssize_t n = recvfrom(fd, resp, sizeof(resp), 0, NULL, NULL);
        if (n < 12) continue;
        if (dns_parse_response(resp, (size_t)n, txid, port, out)) {
            ok = true;
            break;
        }
        /* If packet had matching txid with RCODE/NO-DATA, stop waiting. */
        uint16_t r_txid = (uint16_t)(((uint16_t)resp[0] << 8) | resp[1]);
        if (r_txid == txid) break;
    }

    close(fd);
    return ok;
}

static bool resolve_via_udp(sb_dns_t *dns, const char *host, uint16_t port,
                            uint32_t timeout_ms, sb_addr_list_t *out) {
    ns_entry_t nss[DNS_MAX_NS];
    size_t ns_count = read_nameservers(nss, DNS_MAX_NS);
    if (ns_count == 0) return false;

    uint32_t per_try = timeout_ms / (uint32_t)(ns_count > 0 ? ns_count : 1);
    if (per_try < 800) per_try = 800;
    if (per_try > 3000) per_try = 3000;

    out->count = 0;
    for (size_t i = 0; i < ns_count; i++) {
        pthread_mutex_lock(&dns->mu);
        uint16_t tx4 = ++dns->txid_seq;
        uint16_t tx6 = ++dns->txid_seq;
        pthread_mutex_unlock(&dns->mu);

        /* Try IPv4 A record first; only query AAAA if A returned nothing. */
        if (query_udp_one(&nss[i], tx4, host, 1, port, per_try, out) && out->count > 0) {
            return true;
        }
        if (query_udp_one(&nss[i], tx6, host, 28, port, per_try, out) && out->count > 0) {
            return true;
        }
    }
    return false;
}

static bool resolve_fallback_getaddrinfo(const char *host, uint16_t port, sb_addr_list_t *out) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo *res = NULL;
    int rc = getaddrinfo(host, port_str, &hints, &res);
    if (rc != 0 || !res) return false;

    out->count = 0;
    for (struct addrinfo *it = res; it && out->count < SB_DNS_MAX_ADDRS; it = it->ai_next) {
        if (it->ai_family == AF_INET && it->ai_addrlen == sizeof(struct sockaddr_in)) {
            const struct sockaddr_in *sin = (const struct sockaddr_in *)it->ai_addr;
            addr_list_push_v4(out, &sin->sin_addr, port);
        } else if (it->ai_family == AF_INET6 && it->ai_addrlen == sizeof(struct sockaddr_in6)) {
            const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)it->ai_addr;
            addr_list_push_v6(out, &sin6->sin6_addr, port);
        }
    }
    freeaddrinfo(res);
    if (out->count > 0) {
        addr_list_sort_v4_first(out);
        return true;
    }
    return false;
}

sb_dns_t *sb_dns_new(void) {
    sb_dns_t *dns = calloc(1, sizeof(*dns));
    if (!dns) return NULL;
    pthread_mutex_init(&dns->mu, NULL);
    dns->txid_seq = (uint16_t)(getpid() ^ (uint16_t)sb_monotonic_ms());
    return dns;
}

void sb_dns_free(sb_dns_t *dns) {
    if (!dns) return;
    pthread_mutex_destroy(&dns->mu);
    free(dns);
}

void sb_dns_clear_cache(sb_dns_t *dns) {
    if (!dns) return;
    pthread_mutex_lock(&dns->mu);
    memset(dns->cache, 0, sizeof(dns->cache));
    pthread_mutex_unlock(&dns->mu);
}

bool sb_dns_resolve(sb_dns_t *dns, const char *host, uint16_t port,
                    uint32_t timeout_ms, sb_addr_list_t *out,
                    char *err_buf, size_t err_cap) {
    if (!host || !*host || !out) {
        set_err(err_buf, err_cap, "invalid dns arguments");
        return false;
    }

    if (try_parse_ip(host, port, out)) {
        return true;
    }

    uint64_t now = sb_monotonic_ms();
    if (dns) {
        pthread_mutex_lock(&dns->mu);
        for (size_t i = 0; i < DNS_CACHE_CAP; i++) {
            if (dns->cache[i].used && dns->cache[i].expires_ms > now &&
                strcasecmp(dns->cache[i].host, host) == 0) {
                *out = dns->cache[i].list;
                pthread_mutex_unlock(&dns->mu);
                for (size_t k = 0; k < out->count; k++) {
                    addr_set_port(&out->addrs[k], port);
                }
                return true;
            }
        }
        pthread_mutex_unlock(&dns->mu);
    }

    bool ok = check_etc_hosts(host, port, out);
    if (!ok && dns) {
        ok = resolve_via_udp(dns, host, port, timeout_ms > 0 ? timeout_ms : 5000U, out);
    }
    if (!ok) {
        SB_DEBUG("dns", "UDP failed for %s, falling back to getaddrinfo", host);
        ok = resolve_fallback_getaddrinfo(host, port, out);
    }
    if (!ok || out->count == 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "DNS resolve failed for %s", host);
        }
        return false;
    }

    if (dns && strlen(host) < sizeof(dns->cache[0].host)) {
        pthread_mutex_lock(&dns->mu);
        size_t slot = DNS_CACHE_CAP;
        uint64_t oldest = UINT64_MAX;
        size_t oldest_idx = 0;
        for (size_t i = 0; i < DNS_CACHE_CAP; i++) {
            if (!dns->cache[i].used || dns->cache[i].expires_ms <= now ||
                strcasecmp(dns->cache[i].host, host) == 0) {
                slot = i;
                break;
            }
            if (dns->cache[i].expires_ms < oldest) {
                oldest = dns->cache[i].expires_ms;
                oldest_idx = i;
            }
        }
        if (slot == DNS_CACHE_CAP) slot = oldest_idx;
        dns->cache[slot].used = true;
        snprintf(dns->cache[slot].host, sizeof(dns->cache[slot].host), "%s", host);
        dns->cache[slot].list = *out;
        for (size_t k = 0; k < dns->cache[slot].list.count; k++) {
            addr_set_port(&dns->cache[slot].list.addrs[k], 0);
        }
        dns->cache[slot].expires_ms = sb_monotonic_ms() + DNS_CACHE_TTL_MS;
        pthread_mutex_unlock(&dns->mu);
    }

    return true;
}
