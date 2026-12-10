#include "audio/player.h"

#include "audio/decode.h"
#include "audio/dsp.h"
#include "audio/pw.h"
#include "audio/source.h"
#include "core/buf.h"
#include "core/log.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PIPEWIRE_IDLE_RELEASE_MS 300000ULL

typedef enum {
    CMD_LOAD_URL = 1,
    CMD_PREFETCH_NEXT,
    CMD_CLEAR_PREFETCH,
    CMD_SET_PAUSED,
    CMD_SEEK,
    CMD_SET_VOLUME,
    CMD_SET_MUTED,
    CMD_SET_EQ,
    CMD_SET_NORM,
    CMD_SET_CROSSFADE,
    CMD_SET_TRIM,
    CMD_STOP,
    CMD_SHUTDOWN
} cmd_kind_t;

typedef struct player_cmd {
    cmd_kind_t kind;
    char video_id[64];
    char *url;
    char *user_agent;
    bool flag;
    double val;
    uint64_t seek_epoch;
    bool has_loudness;
    double loudness_db;
    uint8_t u8;
    sb_eq_config_t eq;
    struct player_cmd *next;
} player_cmd_t;

typedef struct ev_node {
    sb_player_event_t ev;
    struct ev_node *next;
} ev_node_t;

typedef struct prefetched_track {
    char video_id[64];
    sb_active_track_t *track;
    bool has_loudness;
    double loudness_db;
    sb_cancel_tok_t *cancel;
    struct prefetched_track *next;
} prefetched_track_t;

typedef struct {
    bool active;
    uint64_t boundary_frames;
    double old_duration;
    double old_seek_base;
    uint32_t old_sample_rate;
    char new_video_id[64];
    bool new_has_loudness;
    double new_loudness_db;
    double new_duration;
} pending_transition_t;

typedef struct {
    sb_active_track_t *outgoing;
    uint64_t total_frames;
    uint64_t mixed_frames;
    float out_rel_gain;
} active_crossfade_t;

typedef struct {
    uint8_t volume;
    bool muted;
    sb_eq_config_t eq;
    bool normalize_loudness;
    bool has_track_loudness;
    double track_loudness_db;
} dsp_settings_t;

struct sb_player {
    sb_http_t *http;
    sb_player_wake_fn wake_cb;
    void *wake_ud;
    sb_viz_tap_t viz_tap;

    pthread_mutex_t cmd_mu;
    pthread_cond_t cmd_cv;
    player_cmd_t *cmd_head;
    player_cmd_t *cmd_tail;

    pthread_mutex_t ev_mu;
    ev_node_t *ev_head;
    ev_node_t *ev_tail;

    pthread_mutex_t cancel_mu;
    sb_cancel_tok_t *active_cancel;
    _Atomic uint64_t load_gen;
    _Atomic uint64_t seek_epoch;

    pthread_mutex_t pref_mu;
    prefetched_track_t *pref_ready_head;
    prefetched_track_t *pref_ready_tail;
    size_t active_prefetch_threads;
    pthread_cond_t pref_cv;

    pthread_t thread;
    bool running;
};

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static void free_cmd(player_cmd_t *c) {
    if (!c) return;
    free(c->url);
    free(c->user_agent);
    free(c);
}

static void free_prefetched(prefetched_track_t *pt) {
    if (!pt) return;
    sb_track_close(pt->track);
    sb_cancel_unref(pt->cancel);
    free(pt);
}

static void push_event(sb_player_t *p, const sb_player_event_t *ev) {
    ev_node_t *n = calloc(1, sizeof(*n));
    if (!n) return;
    n->ev = *ev;
    pthread_mutex_lock(&p->ev_mu);
    if (p->ev_tail) p->ev_tail->next = n;
    else p->ev_head = n;
    p->ev_tail = n;
    pthread_mutex_unlock(&p->ev_mu);
    if (p->wake_cb) p->wake_cb(p->wake_ud);
}

static bool enqueue_cmd(sb_player_t *p, player_cmd_t *c) {
    if (!p || !c) { free_cmd(c); return false; }

    if (c->kind == CMD_LOAD_URL || c->kind == CMD_STOP || c->kind == CMD_SHUTDOWN) {
        atomic_fetch_add_explicit(&p->load_gen, 1, memory_order_release);
        pthread_mutex_lock(&p->cancel_mu);
        if (p->active_cancel) sb_cancel_trigger(p->active_cancel);
        pthread_mutex_unlock(&p->cancel_mu);
    }
    if (c->kind == CMD_SEEK || c->kind == CMD_LOAD_URL) {
        c->seek_epoch = atomic_fetch_add_explicit(&p->seek_epoch, 1, memory_order_acq_rel) + 1;
    }

    pthread_mutex_lock(&p->cmd_mu);
    if (c->kind == CMD_SEEK) {
        /* Coalesce trailing seeks so rapid scrubbing jumps straight to the latest target */
        player_cmd_t *last_seek = NULL;
        for (player_cmd_t *it = p->cmd_head; it; it = it->next) {
            if (it->kind == CMD_SEEK) last_seek = it;
            else if (it->kind == CMD_LOAD_URL || it->kind == CMD_STOP || it->kind == CMD_SHUTDOWN) {
                last_seek = NULL;
            }
        }
        if (last_seek) {
            last_seek->val = c->val;
            last_seek->seek_epoch = c->seek_epoch;
            pthread_cond_signal(&p->cmd_cv);
            pthread_mutex_unlock(&p->cmd_mu);
            free_cmd(c);
            return true;
        }
    }
    if (p->cmd_tail) p->cmd_tail->next = c;
    else p->cmd_head = c;
    p->cmd_tail = c;
    pthread_cond_signal(&p->cmd_cv);
    pthread_mutex_unlock(&p->cmd_mu);
    return true;
}

/* ---------- Prefetch worker thread ---------- */

typedef struct {
    sb_player_t *player;
    char video_id[64];
    char *url;
    char *user_agent;
    bool has_loudness;
    double loudness_db;
    sb_cancel_tok_t *cancel;
} prefetch_arg_t;

static void *prefetch_thread_fn(void *arg) {
    prefetch_arg_t *pa = (prefetch_arg_t *)arg;
    sb_player_t *p = pa->player;

    sb_track_err_t err;
    sb_track_err_clear(&err);
    sb_active_track_t *tr = sb_track_open(p->http, pa->url, pa->user_agent, pa->cancel, 0.0, &err);
    if (tr && !sb_cancel_is_set(pa->cancel)) {
        prefetched_track_t *pt = calloc(1, sizeof(*pt));
        if (pt) {
            snprintf(pt->video_id, sizeof(pt->video_id), "%s", pa->video_id);
            pt->track = tr;
            pt->has_loudness = pa->has_loudness;
            pt->loudness_db = pa->loudness_db;
            pt->cancel = sb_cancel_ref(pa->cancel);

            pthread_mutex_lock(&p->pref_mu);
            if (p->pref_ready_tail) p->pref_ready_tail->next = pt;
            else p->pref_ready_head = pt;
            p->pref_ready_tail = pt;
            pthread_mutex_unlock(&p->pref_mu);
        } else {
            sb_track_close(tr);
        }
    } else {
        if (tr) sb_track_close(tr);
        if (!sb_cancel_is_set(pa->cancel)) {
            SB_WARN("audio", "next-track prefetch failed for %s: %s", pa->video_id, err.message);
        }
    }

    free(pa->url);
    free(pa->user_agent);
    sb_cancel_unref(pa->cancel);
    free(pa);

    pthread_mutex_lock(&p->pref_mu);
    p->active_prefetch_threads--;
    pthread_cond_broadcast(&p->pref_cv);
    pthread_mutex_unlock(&p->pref_mu);
    return NULL;
}

/* ---------- Audio thread internal state ---------- */

typedef struct {
    sb_player_t *p;
    sb_pw_out_t *pw;
    sb_active_track_t *active;
    sb_cancel_tok_t *cur_cancel;

    bool paused;
    bool has_paused_since;
    uint64_t paused_since_ms;
    bool has_resume_pos;
    double resume_pos;

    dsp_settings_t dsp_cfg;
    uint8_t crossfade_secs;
    bool trim_silence;

    bool has_xfade;
    active_crossfade_t xfade;
    float *mix_buf;
    size_t mix_cap;

    uint64_t last_state_emit_ms;
    uint64_t applied_seek_epoch;

    sb_cancel_tok_t *pref_cancel;
    char pref_inflight_vid[64];
    prefetched_track_t *pref_ready;

    pending_transition_t pending_tr;
} audio_state_t;

static void dsp_build(const dsp_settings_t *cfg, uint32_t sr, sb_dsp_params_t *out) {
    sb_dsp_params_build(out, &cfg->eq, cfg->volume, cfg->muted,
                        cfg->has_track_loudness, cfg->track_loudness_db,
                        cfg->normalize_loudness, sr);
}

static void dsp_apply(const dsp_settings_t *cfg, sb_pw_out_t *pw) {
    if (!pw) return;
    sb_dsp_params_t dp;
    dsp_build(cfg, sb_pw_sample_rate(pw), &dp);
    sb_pw_update_dsp(pw, &dp);
}

static void pos_dur(sb_pw_out_t *pw, double seek_base, double dur, uint32_t sr,
                    double *out_pos, double *out_dur) {
    double pos = seek_base + (double)sb_pw_played_frames(pw) / (double)(sr > 0 ? sr : 48000U);
    if (dur > 0.0 && pos > dur) pos = dur;
    *out_pos = pos;
    *out_dur = dur;
}

static void current_pos_dur(const audio_state_t *st, double *out_pos, double *out_dur) {
    if (st->pending_tr.active && st->pw) {
        pos_dur(st->pw, st->pending_tr.old_seek_base, st->pending_tr.old_duration,
                st->pending_tr.old_sample_rate, out_pos, out_dur);
        return;
    }
    if (st->active && st->pw) {
        pos_dur(st->pw, sb_track_seek_base(st->active), sb_track_duration(st->active),
                sb_track_sample_rate(st->active), out_pos, out_dur);
        return;
    }
    if (st->active) {
        *out_pos = sb_track_seek_base(st->active);
        *out_dur = sb_track_duration(st->active);
        return;
    }
    *out_pos = 0.0;
    *out_dur = 0.0;
}

static void emit_state(audio_state_t *st, bool buffering) {
    sb_player_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = SB_PEV_STATE;
    ev.playing = (st->active != NULL && !st->paused && !buffering);
    ev.buffering = buffering;
    ev.seek_epoch = st->applied_seek_epoch;
    current_pos_dur(st, &ev.position, &ev.duration);
    push_event(st->p, &ev);
    if (!buffering) st->last_state_emit_ms = sb_monotonic_ms();
}

static void install_cancel(audio_state_t *st, sb_cancel_tok_t *tok) {
    sb_cancel_unref(st->cur_cancel);
    st->cur_cancel = sb_cancel_ref(tok);
    pthread_mutex_lock(&st->p->cancel_mu);
    sb_cancel_unref(st->p->active_cancel);
    st->p->active_cancel = sb_cancel_ref(tok);
    pthread_mutex_unlock(&st->p->cancel_mu);
}

static void emit_track_err(audio_state_t *st, const sb_track_err_t *err, double pos) {
    if (sb_cancel_is_set(st->cur_cancel) || err->kind == SB_TRACK_CANCELLED) return;
    sb_player_event_t ev;
    memset(&ev, 0, sizeof(ev));
    if (err->kind == SB_TRACK_EXPIRED) {
        ev.kind = SB_PEV_STREAM_EXPIRED;
        ev.position = pos;
    } else {
        ev.kind = SB_PEV_ERROR;
    }
    snprintf(ev.message, sizeof(ev.message), "%s", err->message);
    push_event(st->p, &ev);
}

static void reset_buffers(audio_state_t *st) {
    st->pending_tr.active = false;
    if (st->has_xfade) {
        sb_track_close(st->xfade.outgoing);
        st->xfade.outgoing = NULL;
        st->has_xfade = false;
    }
    if (st->pw) sb_pw_clear_ring(st->pw);
}

static void abort_track_on_err(audio_state_t *st, const sb_track_err_t *err, double pos) {
    emit_track_err(st, err, pos);
    reset_buffers(st);
    sb_track_close(st->active);
    st->active = NULL;
    st->paused = true;
    st->has_paused_since = true;
    st->paused_since_ms = sb_monotonic_ms();
    st->has_resume_pos = false;
}

static void clear_prefetch(audio_state_t *st, bool cancel_active) {
    if (st->pref_cancel) {
        if (cancel_active) sb_cancel_trigger(st->pref_cancel);
        sb_cancel_unref(st->pref_cancel);
        st->pref_cancel = NULL;
    }
    st->pref_inflight_vid[0] = '\0';
    free_prefetched(st->pref_ready);
    st->pref_ready = NULL;
}

static void drain_prefetch(audio_state_t *st) {
    pthread_mutex_lock(&st->p->pref_mu);
    prefetched_track_t *list = st->p->pref_ready_head;
    st->p->pref_ready_head = st->p->pref_ready_tail = NULL;
    pthread_mutex_unlock(&st->p->pref_mu);

    while (list) {
        prefetched_track_t *pt = list;
        list = pt->next;
        pt->next = NULL;
        if (!sb_cancel_is_set(pt->cancel)) {
            SB_DEBUG("audio", "prefetched next track ready: %s (%.1fs)",
                     pt->video_id, sb_track_duration(pt->track));
            st->pref_inflight_vid[0] = '\0';
            free_prefetched(st->pref_ready);
            st->pref_ready = pt;
        } else {
            free_prefetched(pt);
        }
    }
}

static size_t push_pending_pcm(sb_active_track_t *tr, sb_pw_out_t *pw) {
    size_t avail = 0;
    const float *pcm = sb_track_pending(tr, &avail);
    if (!pcm || avail == 0) return 0;
    size_t pushed = sb_ring_push(sb_pw_ring(pw), pcm, avail);
    sb_track_consume_pending(tr, pushed);
    return pushed;
}

static bool activate_track(audio_state_t *st, sb_active_track_t *track,
                           bool fail_on_prefill_err, double fail_pos) {
    uint32_t sr = sb_track_sample_rate(track);
    sb_dsp_params_t dp;
    dsp_build(&st->dsp_cfg, sr, &dp);

    if (!st->pw || !sb_pw_is_alive(st->pw) || sb_pw_sample_rate(st->pw) != sr) {
        sb_pw_close(st->pw);
        st->pw = NULL;
        sb_err_t perr;
        sb_err_clear(&perr);
        st->pw = sb_pw_open(sr, &dp, st->paused, &st->p->viz_tap, &perr);
        if (!st->pw) {
            sb_track_close(track);
            st->paused = true;
            sb_player_event_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = SB_PEV_ERROR;
            snprintf(ev.message, sizeof(ev.message), "%s", perr.message);
            push_event(st->p, &ev);
            return false;
        }
    } else {
        sb_pw_clear_ring(st->pw);
        sb_pw_update_dsp(st->pw, &dp);
        sb_pw_set_played_frames(st->pw, 0);
    }

    size_t target_samples = ((size_t)sr * 2U) / 12U;
    while (sb_ring_avail_read(sb_pw_ring(st->pw)) < target_samples &&
           !sb_cancel_is_set(st->cur_cancel)) {
        sb_track_err_t err;
        sb_track_err_clear(&err);
        int r = sb_track_ensure_pcm(track, st->trim_silence, st->crossfade_secs == 0, &err);
        if (r == 1) {
            if (push_pending_pcm(track, st->pw) == 0) break;
        } else if (r == 0) {
            break;
        } else {
            if (fail_on_prefill_err) {
                sb_track_close(track);
                abort_track_on_err(st, &err, fail_pos);
                return false;
            }
            break;
        }
    }
    sb_pw_set_played_frames(st->pw, 0);
    sb_pw_set_active(st->pw, !st->paused);

    st->active = track;
    st->has_paused_since = st->paused;
    st->paused_since_ms = sb_monotonic_ms();
    st->has_resume_pos = false;
    return true;
}

static void release_idle_pipewire(audio_state_t *st) {
    if (!st->pw || (!st->paused && st->active)) return;
    if (!st->has_paused_since) return;
    if ((sb_monotonic_ms() - st->paused_since_ms) < PIPEWIRE_IDLE_RELEASE_MS) return;

    double pos = 0.0, dur = 0.0;
    current_pos_dur(st, &pos, &dur);
    st->pending_tr.active = false;
    if (st->has_xfade) {
        sb_track_close(st->xfade.outgoing);
        st->xfade.outgoing = NULL;
        st->has_xfade = false;
    }
    if (st->active) {
        sb_track_set_seek_base(st->active, pos);
        st->has_resume_pos = true;
        st->resume_pos = pos;
    }
    sb_pw_close(st->pw);
    st->pw = NULL;
    st->has_paused_since = false;
    sb_trim_heap();
    SB_INFO("audio", "released idle PipeWire playback stream after 5m pause");
}

static void start_pending_transition(audio_state_t *st, const sb_active_track_t *old_tr,
                                     const prefetched_track_t *next) {
    uint64_t buf_frames = (uint64_t)(sb_ring_avail_read(sb_pw_ring(st->pw)) / 2);
    st->pending_tr.active = true;
    st->pending_tr.boundary_frames = sb_pw_played_frames(st->pw) + buf_frames;
    st->pending_tr.old_duration = sb_track_duration(old_tr);
    st->pending_tr.old_seek_base = sb_track_seek_base(old_tr);
    st->pending_tr.old_sample_rate = sb_track_sample_rate(old_tr);
    snprintf(st->pending_tr.new_video_id, sizeof(st->pending_tr.new_video_id), "%s", next->video_id);
    st->pending_tr.new_has_loudness = next->has_loudness;
    st->pending_tr.new_loudness_db = next->loudness_db;
    st->pending_tr.new_duration = sb_track_duration(next->track);
}

static bool handle_cmd(audio_state_t *st, player_cmd_t *c) {
    bool keep_running = true;
    switch (c->kind) {
    case CMD_PREFETCH_NEXT: {
        if ((st->pref_ready && strcmp(st->pref_ready->video_id, c->video_id) == 0) ||
            strcmp(st->pref_inflight_vid, c->video_id) == 0) {
            break;
        }
        clear_prefetch(st, true);
        sb_cancel_tok_t *tok = sb_cancel_new();
        if (!tok) break;
        st->pref_cancel = sb_cancel_ref(tok);
        snprintf(st->pref_inflight_vid, sizeof(st->pref_inflight_vid), "%s", c->video_id);

        prefetch_arg_t *pa = calloc(1, sizeof(*pa));
        if (!pa) { sb_cancel_unref(tok); break; }
        pa->player = st->p;
        snprintf(pa->video_id, sizeof(pa->video_id), "%s", c->video_id);
        pa->url = c->url; c->url = NULL;
        pa->user_agent = c->user_agent; c->user_agent = NULL;
        pa->has_loudness = c->has_loudness;
        pa->loudness_db = c->loudness_db;
        pa->cancel = tok;

        pthread_mutex_lock(&st->p->pref_mu);
        st->p->active_prefetch_threads++;
        pthread_mutex_unlock(&st->p->pref_mu);

        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 512 * 1024);
        if (pthread_create(&th, &attr, prefetch_thread_fn, pa) != 0) {
            pthread_mutex_lock(&st->p->pref_mu);
            st->p->active_prefetch_threads--;
            pthread_cond_broadcast(&st->p->pref_cv);
            pthread_mutex_unlock(&st->p->pref_mu);
            free(pa->url); free(pa->user_agent); sb_cancel_unref(pa->cancel); free(pa);
        }
        pthread_attr_destroy(&attr);
        break;
    }
    case CMD_CLEAR_PREFETCH:
        clear_prefetch(st, true);
        break;
    case CMD_LOAD_URL: {
        drain_prefetch(st);
        uint64_t my_gen = atomic_load_explicit(&st->p->load_gen, memory_order_acquire);
        st->applied_seek_epoch = c->seek_epoch;
        reset_buffers(st);
        sb_track_close(st->active);
        st->active = NULL;
        st->paused = c->flag;
        st->has_paused_since = c->flag;
        st->paused_since_ms = sb_monotonic_ms();
        st->has_resume_pos = false;
        st->dsp_cfg.has_track_loudness = c->has_loudness;
        st->dsp_cfg.track_loudness_db = c->loudness_db;

        prefetched_track_t *reused = NULL;
        if (c->val <= 0.25 && st->pref_ready && strcmp(st->pref_ready->video_id, c->video_id) == 0) {
            reused = st->pref_ready;
            st->pref_ready = NULL;
            sb_cancel_unref(st->pref_cancel);
            st->pref_cancel = NULL;
            st->pref_inflight_vid[0] = '\0';
        }
        clear_prefetch(st, reused == NULL);

        sb_active_track_t *opened = NULL;
        sb_track_err_t err;
        sb_track_err_clear(&err);

        if (reused) {
            SB_DEBUG("audio", "instant-skip using prefetched track for %s", c->video_id);
            install_cancel(st, reused->cancel);
            if (!st->dsp_cfg.has_track_loudness && reused->has_loudness) {
                st->dsp_cfg.has_track_loudness = true;
                st->dsp_cfg.track_loudness_db = reused->loudness_db;
            }
            opened = reused->track;
            reused->track = NULL;
            free_prefetched(reused);
        } else {
            emit_state(st, true);
            sb_cancel_tok_t *ntok = sb_cancel_new();
            install_cancel(st, ntok);
            sb_cancel_unref(ntok);
            opened = sb_track_open(st->p->http, c->url, c->user_agent, st->cur_cancel, c->val, &err);
        }

        if (my_gen != atomic_load_explicit(&st->p->load_gen, memory_order_acquire) ||
            sb_cancel_is_set(st->cur_cancel)) {
            sb_track_close(opened);
            break;
        }
        if (opened) {
            double seek_pos = c->val > 0.0 ? c->val : 0.0;
            if (activate_track(st, opened, true, seek_pos)) {
                sb_trim_heap();
                emit_state(st, false);
            }
        } else {
            emit_track_err(st, &err, c->val > 0.0 ? c->val : 0.0);
        }
        break;
    }
    case CMD_SET_PAUSED:
        st->paused = c->flag;
        st->has_paused_since = c->flag;
        st->paused_since_ms = sb_monotonic_ms();
        if (!c->flag && !st->pw && st->active) {
            sb_active_track_t *tr = st->active;
            st->active = NULL;
            double fail_pos = sb_track_seek_base(tr);
            if (st->has_resume_pos) {
                double rpos = st->resume_pos;
                st->has_resume_pos = false;
                fail_pos = rpos;
                sb_track_err_t err;
                sb_track_err_clear(&err);
                if (!sb_track_seek(tr, rpos, NULL, &err)) {
                    if (err.kind == SB_TRACK_EXPIRED) {
                        sb_track_close(tr);
                        abort_track_on_err(st, &err, rpos);
                        break;
                    }
                    SB_WARN("audio", "resume seek after idle release failed: %s", err.message);
                }
            }
            if (!activate_track(st, tr, true, fail_pos)) break;
        } else if (st->pw) {
            sb_pw_set_active(st->pw, !st->paused && st->active != NULL);
        }
        emit_state(st, false);
        break;
    case CMD_SEEK: {
        uint64_t latest = atomic_load_explicit(&st->p->seek_epoch, memory_order_acquire);
        if (c->seek_epoch < latest) {
            /* A newer seek is already queued; skip this obsolete seek completely */
            break;
        }
        reset_buffers(st);
        st->has_resume_pos = false;
        if (st->active) {
            sb_track_err_t err;
            sb_track_err_clear(&err);
            if (sb_track_seek(st->active, c->val, NULL, &err)) {
                st->applied_seek_epoch = c->seek_epoch;
                if (st->pw) {
                    sb_pw_set_played_frames(st->pw, 0);
                    sb_pw_set_active(st->pw, !st->paused);
                }
                if (c->seek_epoch == atomic_load_explicit(&st->p->seek_epoch, memory_order_acquire)) {
                    emit_state(st, false);
                }
            } else if (err.kind == SB_TRACK_EXPIRED) {
                st->applied_seek_epoch = c->seek_epoch;
                abort_track_on_err(st, &err, c->val > 0.0 ? c->val : 0.0);
            } else {
                st->applied_seek_epoch = c->seek_epoch;
                SB_WARN("audio", "audio seek failed: %s", err.message);
                if (st->pw) sb_pw_set_active(st->pw, !st->paused);
            }
        } else {
            st->applied_seek_epoch = c->seek_epoch;
        }
        break;
    }
    case CMD_SET_VOLUME:
        st->dsp_cfg.volume = c->u8 > 100 ? 100 : c->u8;
        dsp_apply(&st->dsp_cfg, st->pw);
        break;
    case CMD_SET_MUTED:
        st->dsp_cfg.muted = c->flag;
        dsp_apply(&st->dsp_cfg, st->pw);
        break;
    case CMD_SET_EQ:
        st->dsp_cfg.eq = c->eq;
        dsp_apply(&st->dsp_cfg, st->pw);
        break;
    case CMD_SET_NORM:
        st->dsp_cfg.normalize_loudness = c->flag;
        dsp_apply(&st->dsp_cfg, st->pw);
        break;
    case CMD_SET_CROSSFADE:
        st->crossfade_secs = c->u8 > 12 ? 12 : c->u8;
        break;
    case CMD_SET_TRIM:
        st->trim_silence = c->flag;
        break;
    case CMD_STOP:
        clear_prefetch(st, true);
        reset_buffers(st);
        sb_pw_close(st->pw);
        st->pw = NULL;
        sb_track_close(st->active);
        st->active = NULL;
        st->paused = true;
        st->has_paused_since = false;
        st->has_resume_pos = false;
        st->dsp_cfg.has_track_loudness = false;
        sb_trim_heap();
        emit_state(st, false);
        break;
    case CMD_SHUTDOWN:
        clear_prefetch(st, true);
        keep_running = false;
        break;
    }
    free_cmd(c);
    return keep_running;
}

static void maybe_start_crossfade(audio_state_t *st) {
    if (st->crossfade_secs == 0 || st->has_xfade || st->pending_tr.active) return;
    if (!st->active || !st->pw || !st->pref_ready) return;
    if (sb_track_eof(st->active) || sb_track_duration(st->active) <= 4.0) return;
    if (sb_track_sample_rate(st->pref_ready->track) != sb_pw_sample_rate(st->pw)) return;

    double dur = sb_track_duration(st->active);
    double eff = (double)st->crossfade_secs;
    if (eff > dur * 0.35) eff = dur * 0.35;
    double rem = dur - sb_track_decoded_pos(st->active);
    if (rem < 0.0) rem = 0.0;
    if (rem > eff) return;

    prefetched_track_t *next = st->pref_ready;
    st->pref_ready = NULL;
    sb_cancel_unref(st->pref_cancel);
    st->pref_cancel = NULL;

    sb_active_track_t *old_tr = st->active;
    double fade_secs = rem > 0.5 ? rem : 0.5;
    uint64_t total_frames = (uint64_t)(fade_secs * (double)sb_pw_sample_rate(st->pw) + 0.5);
    if (total_frames == 0) total_frames = 1;

    float out_norm = sb_loudness_norm_gain(st->dsp_cfg.has_track_loudness,
                                           st->dsp_cfg.track_loudness_db,
                                           st->dsp_cfg.normalize_loudness);
    float in_norm = sb_loudness_norm_gain(next->has_loudness, next->loudness_db,
                                          st->dsp_cfg.normalize_loudness);
    float rel = (in_norm > 1e-4f) ? (out_norm / in_norm) : 1.0f;
    if (rel < 0.1f) rel = 0.1f;
    if (rel > 4.0f) rel = 4.0f;

    SB_INFO("audio", "starting %.1fs equal-power crossfade -> %s", fade_secs, next->video_id);
    start_pending_transition(st, old_tr, next);
    install_cancel(st, next->cancel);
    st->active = next->track;
    next->track = NULL;
    free_prefetched(next);

    st->has_xfade = true;
    st->xfade.outgoing = old_tr;
    st->xfade.total_frames = total_frames;
    st->xfade.mixed_frames = 0;
    st->xfade.out_rel_gain = rel;
}

static bool decode_and_feed(audio_state_t *st) {
    bool decoded_any = false;
    bool has_err = false;
    sb_track_err_t dec_err;
    double dec_pos = 0.0;
    sb_track_err_clear(&dec_err);

    bool allow_trailing = (st->crossfade_secs == 0);
    if (st->active && st->pw) {
        while (sb_ring_avail_write(sb_pw_ring(st->pw)) >= 4096) {
            int r = sb_track_ensure_pcm(st->active, st->trim_silence, allow_trailing, &dec_err);
            if (r == 0) {
                if (st->has_xfade) {
                    sb_track_close(st->xfade.outgoing);
                    st->xfade.outgoing = NULL;
                    st->has_xfade = false;
                }
                break;
            }
            if (r < 0) {
                double dummy_dur = 0.0;
                pos_dur(st->pw, sb_track_seek_base(st->active), sb_track_duration(st->active),
                        sb_track_sample_rate(st->active), &dec_pos, &dummy_dur);
                has_err = true;
                break;
            }

            if (st->has_xfade) {
                sb_track_err_t oerr;
                sb_track_err_clear(&oerr);
                if (sb_track_ensure_pcm(st->xfade.outgoing, st->trim_silence, false, &oerr) < 0) {
                    sb_track_set_eof(st->xfade.outgoing, true);
                }
                size_t ring_frames = sb_ring_avail_write(sb_pw_ring(st->pw)) / 2;
                size_t in_samples = 0, out_samples = 0;
                const float *in_pcm = sb_track_pending(st->active, &in_samples);
                const float *out_pcm = sb_track_pending(st->xfade.outgoing, &out_samples);
                size_t in_frames = in_samples / 2;
                size_t out_frames = out_samples / 2;
                uint64_t rem_fade = (st->xfade.total_frames > st->xfade.mixed_frames)
                                        ? (st->xfade.total_frames - st->xfade.mixed_frames)
                                        : 0;
                size_t frames = ring_frames < in_frames ? ring_frames : in_frames;
                if (frames > rem_fade) frames = (size_t)rem_fade;
                if (out_frames > 0 && frames > out_frames) frames = out_frames;
                if (frames == 0) {
                    if (rem_fade == 0) {
                        sb_track_close(st->xfade.outgoing);
                        st->xfade.outgoing = NULL;
                        st->has_xfade = false;
                        sb_trim_heap();
                    }
                    break;
                }

                if (frames * 2 > st->mix_cap) {
                    float *nb = realloc(st->mix_buf, frames * 2 * sizeof(float));
                    if (!nb) break;
                    st->mix_buf = nb;
                    st->mix_cap = frames * 2;
                }
                size_t mixed = sb_mix_crossfade_frames(
                    out_frames >= frames ? out_pcm : NULL,
                    out_frames >= frames ? frames * 2 : 0,
                    in_pcm, frames * 2,
                    st->mix_buf, st->xfade.mixed_frames,
                    st->xfade.total_frames, st->xfade.out_rel_gain);
                size_t pushed = sb_ring_push(sb_pw_ring(st->pw), st->mix_buf, mixed * 2);
                sb_track_consume_pending(st->active, pushed);
                if (out_frames >= frames) sb_track_consume_pending(st->xfade.outgoing, pushed);
                st->xfade.mixed_frames += (uint64_t)(pushed / 2);
                decoded_any = true;
                if (st->xfade.mixed_frames >= st->xfade.total_frames) {
                    sb_track_close(st->xfade.outgoing);
                    st->xfade.outgoing = NULL;
                    st->has_xfade = false;
                    sb_trim_heap();
                }
                if (pushed == 0) break;
            } else {
                size_t pushed = push_pending_pcm(st->active, st->pw);
                decoded_any = true;
                if (pushed == 0) break;
            }
        }
    }

    if (has_err) abort_track_on_err(st, &dec_err, dec_pos);
    return decoded_any;
}

static player_cmd_t *pop_cmd(sb_player_t *p, int wait_ms) {
    pthread_mutex_lock(&p->cmd_mu);
    if (!p->cmd_head && wait_ms > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += (long)wait_ms * 1000000L;
        while (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        (void)pthread_cond_timedwait(&p->cmd_cv, &p->cmd_mu, &ts);
    }
    player_cmd_t *c = p->cmd_head;
    if (c) {
        p->cmd_head = c->next;
        if (!p->cmd_head) p->cmd_tail = NULL;
        c->next = NULL;
    }
    pthread_mutex_unlock(&p->cmd_mu);
    return c;
}

static void *audio_thread_main(void *arg) {
    sb_player_t *p = (sb_player_t *)arg;
    audio_state_t st;
    memset(&st, 0, sizeof(st));
    st.p = p;
    st.paused = true;
    st.cur_cancel = sb_cancel_new();
    st.dsp_cfg.volume = 80;
    st.dsp_cfg.normalize_loudness = true;
    sb_eq_config_init(&st.dsp_cfg.eq);
    st.last_state_emit_ms = sb_monotonic_ms();

    bool running = true;
    while (running) {
        drain_prefetch(&st);

        player_cmd_t *cmd = NULL;
        if (!st.active || st.paused) {
            release_idle_pipewire(&st);
            cmd = pop_cmd(p, st.pw ? 250 : 500);
        } else {
            cmd = pop_cmd(p, 0);
        }

        while (cmd) {
            if (!handle_cmd(&st, cmd)) {
                running = false;
                break;
            }
            cmd = pop_cmd(p, 0);
        }
        if (!running) break;

        if (!st.active || !st.pw || st.paused) continue;

        /* Transparently reconnect if pipewire-pulse restarted or dropped the socket */
        if (!sb_pw_is_alive(st.pw)) {
            double rpos = 0.0, rdur = 0.0;
            current_pos_dur(&st, &rpos, &rdur);
            uint32_t sr = sb_track_sample_rate(st.active);
            sb_dsp_params_t dp;
            dsp_build(&st.dsp_cfg, sr, &dp);
            sb_pw_close(st.pw);
            st.pw = NULL;
            sb_err_t rerr;
            sb_err_clear(&rerr);
            for (int tries = 0; tries < 5 && !st.pw; tries++) {
                if (tries > 0) usleep(200000);
                st.pw = sb_pw_open(sr, &dp, st.paused, &st.p->viz_tap, &rerr);
            }
            if (!st.pw) {
                SB_WARN("audio", "pipewire-pulse reconnect failed: %s", rerr.message);
                st.paused = true;
                st.has_paused_since = true;
                st.paused_since_ms = sb_monotonic_ms();
                sb_track_set_seek_base(st.active, rpos);
                st.has_resume_pos = true;
                st.resume_pos = rpos;
                emit_state(&st, false);
                continue;
            }
            sb_track_set_seek_base(st.active, rpos);
            sb_pw_set_played_frames(st.pw, 0);
            sb_pw_set_active(st.pw, !st.paused);
            SB_INFO("audio", "reconnected pipewire-pulse stream at %.1fs", rpos);
        }

        maybe_start_crossfade(&st);
        bool decoded_any = decode_and_feed(&st);

        /* Gapless boundary crossing check */
        if (st.pending_tr.active && st.pw) {
            uint64_t played = sb_pw_played_frames(st.pw);
            if (played >= st.pending_tr.boundary_frames) {
                uint64_t overshoot = played - st.pending_tr.boundary_frames;
                sb_pw_set_played_frames(st.pw, overshoot);
                st.dsp_cfg.has_track_loudness = st.pending_tr.new_has_loudness;
                st.dsp_cfg.track_loudness_db = st.pending_tr.new_loudness_db;
                dsp_apply(&st.dsp_cfg, st.pw);

                sb_player_event_t ev;
                memset(&ev, 0, sizeof(ev));
                ev.kind = SB_PEV_GAPLESS;
                snprintf(ev.video_id, sizeof(ev.video_id), "%s", st.pending_tr.new_video_id);
                ev.duration = st.pending_tr.new_duration;
                st.pending_tr.active = false;
                SB_INFO("audio", "gapless transition -> %s (%.1fs)", ev.video_id, ev.duration);
                push_event(p, &ev);
                emit_state(&st, false);
            }
        }

        size_t pend_rem = 0;
        if (st.active) (void)sb_track_pending(st.active, &pend_rem);
        bool at_eof = (st.active && sb_track_eof(st.active) && pend_rem == 0);
        if (at_eof && !st.pending_tr.active) {
            if (st.pw && st.pref_ready) {
                if (sb_track_sample_rate(st.pref_ready->track) == sb_pw_sample_rate(st.pw)) {
                    prefetched_track_t *next = st.pref_ready;
                    st.pref_ready = NULL;
                    sb_cancel_unref(st.pref_cancel);
                    st.pref_cancel = NULL;
                    start_pending_transition(&st, st.active, next);
                    install_cancel(&st, next->cancel);
                    sb_track_close(st.active);
                    st.active = next->track;
                    next->track = NULL;
                    free_prefetched(next);
                    continue;
                } else if (sb_ring_avail_read(sb_pw_ring(st.pw)) == 0) {
                    prefetched_track_t *next = st.pref_ready;
                    st.pref_ready = NULL;
                    sb_cancel_unref(st.pref_cancel);
                    st.pref_cancel = NULL;
                    st.dsp_cfg.has_track_loudness = next->has_loudness;
                    st.dsp_cfg.track_loudness_db = next->loudness_db;
                    install_cancel(&st, next->cancel);
                    sb_track_close(st.active);
                    st.active = NULL;
                    sb_active_track_t *ntr = next->track;
                    next->track = NULL;
                    char vid[64];
                    snprintf(vid, sizeof(vid), "%s", next->video_id);
                    double ndur = sb_track_duration(ntr);
                    free_prefetched(next);
                    if (activate_track(&st, ntr, false, 0.0)) {
                        sb_player_event_t ev;
                        memset(&ev, 0, sizeof(ev));
                        ev.kind = SB_PEV_GAPLESS;
                        snprintf(ev.video_id, sizeof(ev.video_id), "%s", vid);
                        ev.duration = ndur;
                        push_event(p, &ev);
                        emit_state(&st, false);
                        continue;
                    }
                }
            } else if (st.active && st.pw && !sb_track_ended_emitted(st.active) &&
                       sb_ring_avail_read(sb_pw_ring(st.pw)) == 0) {
                sb_track_set_ended_emitted(st.active, true);
                sb_pw_set_active(st.pw, false);
                sb_player_event_t ev;
                memset(&ev, 0, sizeof(ev));
                ev.kind = SB_PEV_ENDED;
                push_event(p, &ev);
                st.paused = true;
                st.has_paused_since = true;
                st.paused_since_ms = sb_monotonic_ms();
            }
        }

        if ((sb_monotonic_ms() - st.last_state_emit_ms) >= 250ULL &&
            st.applied_seek_epoch == atomic_load_explicit(&p->seek_epoch, memory_order_acquire)) {
            emit_state(&st, false);
        }

        if (st.pw && (!decoded_any || sb_ring_avail_write(sb_pw_ring(st.pw)) < 4096)) {
            usleep(12000);
        }
    }

    clear_prefetch(&st, true);
    reset_buffers(&st);
    sb_pw_close(st.pw);
    sb_track_close(st.active);
    sb_cancel_unref(st.cur_cancel);
    free(st.mix_buf);
    drain_prefetch(&st);
    SB_INFO("audio", "native C11 audio player shut down");
    return NULL;
}

/* ---------- Public API ---------- */

sb_player_t *sb_player_spawn(sb_http_t *http, sb_player_wake_fn wake_cb, void *wake_ud,
                             sb_err_t *err) {
    sb_player_t *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->http = http;
    p->wake_cb = wake_cb;
    p->wake_ud = wake_ud;
    if (!sb_viz_tap_init(&p->viz_tap)) {
        free(p);
        return NULL;
    }
    pthread_mutex_init(&p->cmd_mu, NULL);
    pthread_cond_init(&p->cmd_cv, NULL);
    pthread_mutex_init(&p->ev_mu, NULL);
    pthread_mutex_init(&p->cancel_mu, NULL);
    pthread_mutex_init(&p->pref_mu, NULL);
    pthread_cond_init(&p->pref_cv, NULL);
    atomic_init(&p->load_gen, 0);
    atomic_init(&p->seek_epoch, 0);

    pthread_attr_t pattr;
    pthread_attr_init(&pattr);
    pthread_attr_setstacksize(&pattr, 512 * 1024);
    int prc = pthread_create(&p->thread, &pattr, audio_thread_main, p);
    pthread_attr_destroy(&pattr);
    if (prc != 0) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "failed to spawn audio thread");
        sb_player_shutdown(p);
        return NULL;
    }
    p->running = true;
    SB_INFO("audio", "native C11 audio player spawned (direct pipewire-pulse + static Opus/glint_aac)");
    return p;
}

void sb_player_shutdown(sb_player_t *p) {
    if (!p) return;
    if (p->running) {
        player_cmd_t *c = calloc(1, sizeof(*c));
        if (c) {
            c->kind = CMD_SHUTDOWN;
            enqueue_cmd(p, c);
        }
        pthread_join(p->thread, NULL);
        p->running = false;
    }

    pthread_mutex_lock(&p->pref_mu);
    while (p->active_prefetch_threads > 0) {
        pthread_cond_wait(&p->pref_cv, &p->pref_mu);
    }
    while (p->pref_ready_head) {
        prefetched_track_t *pt = p->pref_ready_head;
        p->pref_ready_head = pt->next;
        free_prefetched(pt);
    }
    pthread_mutex_unlock(&p->pref_mu);

    while (p->cmd_head) {
        player_cmd_t *c = p->cmd_head;
        p->cmd_head = c->next;
        free_cmd(c);
    }
    while (p->ev_head) {
        ev_node_t *e = p->ev_head;
        p->ev_head = e->next;
        free(e);
    }
    sb_cancel_unref(p->active_cancel);

    pthread_cond_destroy(&p->pref_cv);
    pthread_mutex_destroy(&p->pref_mu);
    pthread_mutex_destroy(&p->cancel_mu);
    pthread_mutex_destroy(&p->ev_mu);
    pthread_cond_destroy(&p->cmd_cv);
    pthread_mutex_destroy(&p->cmd_mu);
    sb_viz_tap_free(&p->viz_tap);
    free(p);
}

sb_viz_tap_t *sb_player_viz_tap(sb_player_t *p) {
    return p ? &p->viz_tap : NULL;
}

uint64_t sb_player_seek_epoch(const sb_player_t *p) {
    return p ? atomic_load_explicit(&p->seek_epoch, memory_order_acquire) : 0;
}

bool sb_player_pop_event(sb_player_t *p, sb_player_event_t *out) {
    if (!p || !out) return false;
    pthread_mutex_lock(&p->ev_mu);
    ev_node_t *n = p->ev_head;
    if (n) {
        p->ev_head = n->next;
        if (!p->ev_head) p->ev_tail = NULL;
    }
    pthread_mutex_unlock(&p->ev_mu);
    if (!n) return false;
    *out = n->ev;
    free(n);
    return true;
}

bool sb_player_load_url(sb_player_t *p, const char *video_id, const char *url,
                        const char *user_agent, bool start_paused, double seek_secs,
                        bool has_loudness_db, double loudness_db) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_LOAD_URL;
    snprintf(c->video_id, sizeof(c->video_id), "%s", video_id ? video_id : "");
    c->url = xstrdup(url ? url : "");
    c->user_agent = xstrdup(user_agent ? user_agent : "");
    c->flag = start_paused;
    c->val = seek_secs;
    c->has_loudness = has_loudness_db;
    c->loudness_db = loudness_db;
    return enqueue_cmd(p, c);
}

bool sb_player_prefetch_next(sb_player_t *p, const char *video_id, const char *url,
                             const char *user_agent, bool has_loudness_db, double loudness_db) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_PREFETCH_NEXT;
    snprintf(c->video_id, sizeof(c->video_id), "%s", video_id ? video_id : "");
    c->url = xstrdup(url ? url : "");
    c->user_agent = xstrdup(user_agent ? user_agent : "");
    c->has_loudness = has_loudness_db;
    c->loudness_db = loudness_db;
    return enqueue_cmd(p, c);
}

bool sb_player_clear_prefetch(sb_player_t *p) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_CLEAR_PREFETCH;
    return enqueue_cmd(p, c);
}

bool sb_player_set_paused(sb_player_t *p, bool paused) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_SET_PAUSED;
    c->flag = paused;
    return enqueue_cmd(p, c);
}

bool sb_player_seek(sb_player_t *p, double secs) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_SEEK;
    c->val = secs;
    return enqueue_cmd(p, c);
}

bool sb_player_set_volume(sb_player_t *p, uint8_t vol) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_SET_VOLUME;
    c->u8 = vol;
    return enqueue_cmd(p, c);
}

bool sb_player_set_muted(sb_player_t *p, bool muted) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_SET_MUTED;
    c->flag = muted;
    return enqueue_cmd(p, c);
}

bool sb_player_set_eq(sb_player_t *p, const sb_eq_config_t *eq) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_SET_EQ;
    if (eq) c->eq = *eq;
    return enqueue_cmd(p, c);
}

bool sb_player_set_normalize_loudness(sb_player_t *p, bool enabled) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_SET_NORM;
    c->flag = enabled;
    return enqueue_cmd(p, c);
}

bool sb_player_set_crossfade(sb_player_t *p, uint8_t secs) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_SET_CROSSFADE;
    c->u8 = secs;
    return enqueue_cmd(p, c);
}

bool sb_player_set_trim_silence(sb_player_t *p, bool enabled) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_SET_TRIM;
    c->flag = enabled;
    return enqueue_cmd(p, c);
}

bool sb_player_stop(sb_player_t *p) {
    player_cmd_t *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->kind = CMD_STOP;
    return enqueue_cmd(p, c);
}
