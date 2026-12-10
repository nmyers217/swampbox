#ifndef SB_NET_DNS_H
#define SB_NET_DNS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#define SB_DNS_MAX_ADDRS 8

typedef struct sb_dns sb_dns_t;

typedef struct {
    struct sockaddr_storage addrs[SB_DNS_MAX_ADDRS];
    socklen_t lens[SB_DNS_MAX_ADDRS];
    size_t count;
} sb_addr_list_t;

sb_dns_t *sb_dns_new(void);
void sb_dns_free(sb_dns_t *dns);

/* Resolve host:port -> IPv4-first address list.
 * Uses direct /etc/resolv.conf UDP queries + /etc/hosts + 120s cache to avoid loading libnss_*.
 * Falls back to getaddrinfo() only if direct UDP resolution fails. */
bool sb_dns_resolve(sb_dns_t *dns, const char *host, uint16_t port,
                    uint32_t timeout_ms, sb_addr_list_t *out,
                    char *err_buf, size_t err_cap);

/* Clear cached entries (primarily for tests). */
void sb_dns_clear_cache(sb_dns_t *dns);

#endif /* SB_NET_DNS_H */
