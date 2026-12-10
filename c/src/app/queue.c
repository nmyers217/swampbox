#include "app/queue.h"

#include <stdlib.h>
#include <string.h>

void sb_queue_init(sb_queue_t *q) {
    if (!q) return;
    memset(q, 0, sizeof(*q));
    sb_track_list_init(&q->items);
}

void sb_queue_free(sb_queue_t *q) {
    if (!q) return;
    sb_track_list_free(&q->items);
    free(q->continuation);
    memset(q, 0, sizeof(*q));
}

void sb_queue_clear(sb_queue_t *q) {
    if (!q) return;
    sb_track_list_free(&q->items);
    sb_track_list_init(&q->items);
    q->has_index = false;
    q->index = 0;
    free(q->continuation);
    q->continuation = NULL;
    q->version++;
}

int64_t sb_queue_json_index(const sb_queue_t *q) {
    if (!q || !q->has_index) return -1;
    return (int64_t)q->index;
}

const sb_track_t *sb_queue_current_track(const sb_queue_t *q) {
    if (!q || !q->has_index || q->index >= q->items.len) return NULL;
    return &q->items.items[q->index];
}

const char *sb_queue_current_video_id(const sb_queue_t *q) {
    const sb_track_t *cur = sb_queue_current_track(q);
    if (!cur || !cur->video_id || cur->video_id[0] == '\0') return NULL;
    return cur->video_id;
}

size_t sb_queue_add(sb_queue_t *q, sb_track_list_t *entries, sb_queue_add_mode_t mode) {
    if (!q || !entries || entries->len == 0) return 0;
    size_t n = entries->len;
    size_t new_len = q->items.len + n;
    if (new_len > q->items.cap) {
        size_t new_cap = q->items.cap ? q->items.cap * 2 : 16;
        while (new_cap < new_len) new_cap *= 2;
        sb_track_t *nv = realloc(q->items.items, new_cap * sizeof(sb_track_t));
        if (!nv) {
            sb_track_list_free(entries);
            return 0;
        }
        q->items.items = nv;
        q->items.cap = new_cap;
    }

    size_t pos = q->items.len;
    if (mode == SB_QADD_NEXT) {
        if (q->has_index) {
            pos = q->index + 1;
            if (pos > q->items.len) pos = q->items.len;
        } else {
            pos = 0;
        }
    }

    if (pos < q->items.len) {
        memmove(&q->items.items[pos + n], &q->items.items[pos],
                (q->items.len - pos) * sizeof(sb_track_t));
    }
    memcpy(&q->items.items[pos], entries->items, n * sizeof(sb_track_t));
    q->items.len = new_len;

    free(entries->items);
    entries->items = NULL;
    entries->len = 0;
    entries->cap = 0;

    q->version++;
    return n;
}

bool sb_queue_move(sb_queue_t *q, size_t from, size_t to, bool *moved_out, sb_err_t *err) {
    if (moved_out) *moved_out = false;
    if (!q || from >= q->items.len || to >= q->items.len) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "queue index out of range");
        return false;
    }
    if (from == to) return true;

    sb_track_t tmp = q->items.items[from];
    if (from < to) {
        memmove(&q->items.items[from], &q->items.items[from + 1],
                (to - from) * sizeof(sb_track_t));
    } else {
        memmove(&q->items.items[to + 1], &q->items.items[to],
                (from - to) * sizeof(sb_track_t));
    }
    q->items.items[to] = tmp;

    if (q->has_index) {
        if (q->index == from) {
            q->index = to;
        } else if (from < q->index && q->index <= to) {
            q->index--;
        } else if (to <= q->index && q->index < from) {
            q->index++;
        }
    }

    q->version++;
    if (moved_out) *moved_out = true;
    return true;
}

bool sb_queue_remove(sb_queue_t *q, size_t idx, sb_err_t *err) {
    if (!q || idx >= q->items.len) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "queue index out of range");
        return false;
    }
    sb_track_free(&q->items.items[idx]);
    if (idx + 1 < q->items.len) {
        memmove(&q->items.items[idx], &q->items.items[idx + 1],
                (q->items.len - idx - 1) * sizeof(sb_track_t));
    }
    q->items.len--;

    if (q->has_index) {
        if (q->items.len == 0) {
            q->has_index = false;
            q->index = 0;
        } else if (idx < q->index) {
            q->index--;
        } else if (idx == q->index && q->index >= q->items.len) {
            q->index = q->items.len - 1;
        }
    }

    q->version++;
    return true;
}

void sb_queue_shuffle_slice(sb_track_t *items, size_t len, uint64_t seed) {
    if (!items || len <= 1) return;
    uint64_t s = seed ^ 0x9E3779B97F4A7C15ULL;
    for (size_t i = len - 1; i > 0; i--) {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        size_t j = (size_t)((s >> 33) % (uint64_t)(i + 1));
        sb_track_t tmp = items[i];
        items[i] = items[j];
        items[j] = tmp;
    }
}

void sb_queue_shuffle_tail(sb_queue_t *q, uint64_t seed) {
    if (!q || q->items.len <= 2) return;
    size_t start = q->has_index ? (q->index + 1) : 0;
    if (start < q->items.len) {
        sb_queue_shuffle_slice(&q->items.items[start], q->items.len - start, seed);
    }
    q->version++;
}

bool sb_queue_next_track_target(const sb_queue_t *q, sb_repeat_mode_t repeat,
                                size_t *out_idx, const char **out_vid) {
    if (!q || q->items.len == 0) return false;
    size_t target = 0;
    bool found = false;

    if (repeat == SB_REPEAT_ONE) {
        if (q->has_index && q->index < q->items.len) {
            target = q->index;
            found = true;
        }
    } else if (q->has_index && q->index + 1 < q->items.len) {
        target = q->index + 1;
        found = true;
    } else if (repeat == SB_REPEAT_ALL) {
        target = 0;
        found = true;
    }

    if (!found) return false;
    const char *vid = q->items.items[target].video_id;
    if (!vid || vid[0] == '\0') return false;
    if (out_idx) *out_idx = target;
    if (out_vid) *out_vid = vid;
    return true;
}

void sb_queue_set_continuation(sb_queue_t *q, const char *cont) {
    if (!q) return;
    free(q->continuation);
    q->continuation = NULL;
    if (cont && cont[0] != '\0') {
        size_t n = strlen(cont);
        q->continuation = malloc(n + 1);
        if (q->continuation) memcpy(q->continuation, cont, n + 1);
    }
}
