#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>

enum {
    CMD_PLAY = 1, CMD_PAUSE = 2, CMD_PLAY_PAUSE = 3, CMD_STOP = 4,
    CMD_NEXT = 5, CMD_PREVIOUS = 6, CMD_SEEK_REL = 7, CMD_SET_POS = 8, CMD_SET_VOL = 9
};

typedef void (*swampbox_mpris_cmd_cb)(void *ud, int32_t cmd, double arg);

typedef struct {
    bool playing, has_track;
    const char *track_id_path, *title;
    const char *const *artists;
    size_t artist_count;
    const char *album, *art_url;
    double position_secs, duration_secs;
    uint8_t volume;
    bool can_next, can_prev;
    const char *loop_status;
    bool shuffle;
} swampbox_mpris_state_c;

typedef struct {
    sd_bus *bus;
    sd_bus_slot *root_slot, *player_slot;
    swampbox_mpris_cmd_cb on_cmd;
    void *ud;

    bool playing, has_track, can_next, can_prev, shuffle;
    uint8_t volume;
    double position_secs, duration_secs;
    char *track_id_path, *title, *album, *art_url, *loop_status;
    char **artists;
    size_t artist_count;
} swampbox_mpris_t;

static char *dup_str(const char *s) {
    if (!s || !*s) return NULL;
    size_t n = strlen(s) + 1;
    char *out = (char *)malloc(n);
    if (out) memcpy(out, s, n);
    return out;
}

static void replace_str(char **dst, const char *src) {
    free(*dst);
    *dst = dup_str(src);
}

static void free_artists(swampbox_mpris_t *m) {
    for (size_t i = 0; i < m->artist_count; i++) free(m->artists[i]);
    free(m->artists);
    m->artists = NULL;
    m->artist_count = 0;
}

static int str_eq(const char *a, const char *b) {
    return strcmp(a ? a : "", b ? b : "") == 0;
}

/* ---- Method handlers ---- */

static int method_noop(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)ud; (void)err;
    return sd_bus_reply_method_return(msg, "");
}

#define MPRIS_VOID_METHOD(name, code) \
    static int name(sd_bus_message *msg, void *ud, sd_bus_error *err) { \
        (void)err; \
        swampbox_mpris_t *m = (swampbox_mpris_t *)ud; \
        if (m->on_cmd) m->on_cmd(m->ud, (code), 0.0); \
        return sd_bus_reply_method_return(msg, ""); \
    }

MPRIS_VOID_METHOD(method_next, CMD_NEXT)
MPRIS_VOID_METHOD(method_previous, CMD_PREVIOUS)
MPRIS_VOID_METHOD(method_pause, CMD_PAUSE)
MPRIS_VOID_METHOD(method_play_pause, CMD_PLAY_PAUSE)
MPRIS_VOID_METHOD(method_stop, CMD_STOP)
MPRIS_VOID_METHOD(method_play, CMD_PLAY)

static int method_seek(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    int64_t offset_us = 0;
    int r = sd_bus_message_read(msg, "x", &offset_us);
    if (r < 0) return r;
    if (m->on_cmd) m->on_cmd(m->ud, CMD_SEEK_REL, (double)offset_us / 1000000.0);
    return sd_bus_reply_method_return(msg, "");
}

static int method_set_position(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    const char *track_id = NULL;
    int64_t pos_us = 0;
    int r = sd_bus_message_read(msg, "ox", &track_id, &pos_us);
    if (r < 0) return r;
    (void)track_id;
    if (m->on_cmd) m->on_cmd(m->ud, CMD_SET_POS, pos_us > 0 ? (double)pos_us / 1000000.0 : 0.0);
    return sd_bus_reply_method_return(msg, "");
}

/* ---- Property getters / setters ---- */

#define PROP_ARGS sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *ud, sd_bus_error *err
#define UNUSED_PROP (void)bus; (void)path; (void)iface; (void)prop; (void)err

static int prop_const_bool(PROP_ARGS) {
    UNUSED_PROP; (void)ud;
    int v = (strcmp(prop, "CanPlay") == 0 || strcmp(prop, "CanPause") == 0 ||
             strcmp(prop, "CanSeek") == 0 || strcmp(prop, "CanControl") == 0) ? 1 : 0;
    return sd_bus_message_append(reply, "b", v);
}

static int prop_const_str(PROP_ARGS) {
    UNUSED_PROP; (void)ud;
    return sd_bus_message_append(reply, "s", strcmp(prop, "Identity") == 0 ? "Swampbox" : "swampbox");
}

static int prop_empty_strv(PROP_ARGS) {
    UNUSED_PROP; (void)ud;
    return sd_bus_message_append_strv(reply, NULL);
}

static int prop_rate_one(PROP_ARGS) {
    UNUSED_PROP; (void)ud;
    return sd_bus_message_append(reply, "d", 1.0);
}

static int prop_player_state(PROP_ARGS) {
    UNUSED_PROP;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    if (strcmp(prop, "PlaybackStatus") == 0)
        return sd_bus_message_append(reply, "s", !m->has_track ? "Stopped" : (m->playing ? "Playing" : "Paused"));
    if (strcmp(prop, "LoopStatus") == 0)
        return sd_bus_message_append(reply, "s", (m->loop_status && *m->loop_status) ? m->loop_status : "None");
    if (strcmp(prop, "Shuffle") == 0)
        return sd_bus_message_append(reply, "b", m->shuffle ? 1 : 0);
    if (strcmp(prop, "CanGoNext") == 0)
        return sd_bus_message_append(reply, "b", m->can_next ? 1 : 0);
    if (strcmp(prop, "CanGoPrevious") == 0)
        return sd_bus_message_append(reply, "b", m->can_prev ? 1 : 0);
    if (strcmp(prop, "Volume") == 0)
        return sd_bus_message_append(reply, "d", (double)m->volume / 100.0);
    int64_t pos_us = m->position_secs > 0.0 ? (int64_t)(m->position_secs * 1000000.0) : 0;
    return sd_bus_message_append(reply, "x", pos_us);
}

static int prop_volume_set(sd_bus *bus, const char *path, const char *iface,
                           const char *prop, sd_bus_message *value, void *ud, sd_bus_error *err) {
    UNUSED_PROP;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    double v = 0.0;
    int r = sd_bus_message_read(value, "d", &v);
    if (r < 0) return r;
    if (m->on_cmd) m->on_cmd(m->ud, CMD_SET_VOL, v);
    return 0;
}

static int append_meta_kv(sd_bus_message *reply, const char *key, const char *sig, const void *val) {
    int r = sd_bus_message_open_container(reply, 'e', "sv");
    if (r < 0) return r;
    if ((r = sd_bus_message_append(reply, "s", key)) < 0) return r;
    if ((r = sd_bus_message_open_container(reply, 'v', sig)) < 0) return r;
    if (sig[0] == 'x')
        r = sd_bus_message_append(reply, "x", *(const int64_t *)val);
    else
        r = sd_bus_message_append(reply, sig, (const char *)val);
    if (r < 0) return r;
    if ((r = sd_bus_message_close_container(reply)) < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int prop_metadata(PROP_ARGS) {
    UNUSED_PROP;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    int r = sd_bus_message_open_container(reply, 'a', "{sv}");
    if (r < 0) return r;

    if (m->has_track && m->track_id_path && *m->track_id_path) {
        int64_t len_us = m->duration_secs > 0.0 ? (int64_t)(m->duration_secs * 1000000.0) : 0;
        if ((r = append_meta_kv(reply, "mpris:trackid", "o", m->track_id_path)) < 0) return r;
        if ((r = append_meta_kv(reply, "mpris:length", "x", &len_us)) < 0) return r;
        if ((r = append_meta_kv(reply, "xesam:title", "s", m->title ? m->title : "")) < 0) return r;

        if ((r = sd_bus_message_open_container(reply, 'e', "sv")) < 0) return r;
        if ((r = sd_bus_message_append(reply, "s", "xesam:artist")) < 0) return r;
        if ((r = sd_bus_message_open_container(reply, 'v', "as")) < 0) return r;
        if ((r = sd_bus_message_open_container(reply, 'a', "s")) < 0) return r;
        if (m->artist_count > 0 && m->artists) {
            for (size_t i = 0; i < m->artist_count; i++)
                if ((r = sd_bus_message_append(reply, "s", m->artists[i] ? m->artists[i] : "")) < 0) return r;
        } else if ((r = sd_bus_message_append(reply, "s", "YouTube Music")) < 0) {
            return r;
        }
        if ((r = sd_bus_message_close_container(reply)) < 0) return r;
        if ((r = sd_bus_message_close_container(reply)) < 0) return r;
        if ((r = sd_bus_message_close_container(reply)) < 0) return r;

        if (m->album && *m->album && (r = append_meta_kv(reply, "xesam:album", "s", m->album)) < 0) return r;
        if (m->art_url && *m->art_url && (r = append_meta_kv(reply, "mpris:artUrl", "s", m->art_url)) < 0) return r;
    }

    return sd_bus_message_close_container(reply);
}

static const sd_bus_vtable root_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Raise", "", "", method_noop, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Quit", "", "", method_noop, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_PROPERTY("CanQuit", "b", prop_const_bool, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CanRaise", "b", prop_const_bool, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("HasTrackList", "b", prop_const_bool, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Identity", "s", prop_const_str, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("DesktopEntry", "s", prop_const_str, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("SupportedUriSchemes", "as", prop_empty_strv, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("SupportedMimeTypes", "as", prop_empty_strv, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_VTABLE_END
};

static const sd_bus_vtable player_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Next", "", "", method_next, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Previous", "", "", method_previous, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Pause", "", "", method_pause, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("PlayPause", "", "", method_play_pause, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Stop", "", "", method_stop, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Play", "", "", method_play, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Seek", "x", "", method_seek, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SetPosition", "ox", "", method_set_position, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_PROPERTY("PlaybackStatus", "s", prop_player_state, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("LoopStatus", "s", prop_player_state, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Rate", "d", prop_rate_one, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Shuffle", "b", prop_player_state, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Metadata", "a{sv}", prop_metadata, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("Volume", "d", prop_player_state, prop_volume_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Position", "x", prop_player_state, 0, 0),
    SD_BUS_PROPERTY("MinimumRate", "d", prop_rate_one, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("MaximumRate", "d", prop_rate_one, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CanGoNext", "b", prop_player_state, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("CanGoPrevious", "b", prop_player_state, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("CanPlay", "b", prop_const_bool, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CanPause", "b", prop_const_bool, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CanSeek", "b", prop_const_bool, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CanControl", "b", prop_const_bool, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_VTABLE_END
};

swampbox_mpris_t *swampbox_mpris_new(swampbox_mpris_cmd_cb on_cmd, void *ud) {
    swampbox_mpris_t *m = (swampbox_mpris_t *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->on_cmd = on_cmd;
    m->ud = ud;

    if (sd_bus_open_user(&m->bus) < 0 ||
        sd_bus_add_object_vtable(m->bus, &m->root_slot, "/org/mpris/MediaPlayer2", "org.mpris.MediaPlayer2", root_vtable, m) < 0 ||
        sd_bus_add_object_vtable(m->bus, &m->player_slot, "/org/mpris/MediaPlayer2", "org.mpris.MediaPlayer2.Player", player_vtable, m) < 0 ||
        sd_bus_request_name(m->bus, "org.mpris.MediaPlayer2.swampbox", 0) < 0) {
        if (m->player_slot) sd_bus_slot_unref(m->player_slot);
        if (m->root_slot) sd_bus_slot_unref(m->root_slot);
        if (m->bus) sd_bus_unref(m->bus);
        free(m);
        return NULL;
    }
    sd_bus_flush(m->bus);
    return m;
}

int swampbox_mpris_fd(swampbox_mpris_t *m) {
    return m && m->bus ? sd_bus_get_fd(m->bus) : -1;
}

int swampbox_mpris_process(swampbox_mpris_t *m) {
    if (!m || !m->bus) return -1;
    int r = sd_bus_process(m->bus, NULL);
    sd_bus_flush(m->bus);
    return r;
}

void swampbox_mpris_update(swampbox_mpris_t *m, const swampbox_mpris_state_c *next) {
    if (!m || !next) return;

    bool status_changed = (m->playing != next->playing) || (m->has_track != next->has_track);
    double dur_diff = m->duration_secs - next->duration_secs;
    bool meta_changed = !str_eq(m->track_id_path, next->track_id_path) ||
                        !str_eq(m->title, next->title) ||
                        !str_eq(m->art_url, next->art_url) ||
                        (dur_diff > 0.5 || dur_diff < -0.5);
    bool nav_changed = (m->can_next != next->can_next) || (m->can_prev != next->can_prev);
    bool vol_changed = (m->volume != next->volume);

    m->playing = next->playing;
    m->has_track = next->has_track;
    m->position_secs = next->position_secs;
    m->duration_secs = next->duration_secs;
    m->volume = next->volume;
    m->can_next = next->can_next;
    m->can_prev = next->can_prev;
    m->shuffle = next->shuffle;
    replace_str(&m->track_id_path, next->track_id_path);
    replace_str(&m->title, next->title);
    replace_str(&m->album, next->album);
    replace_str(&m->art_url, next->art_url);
    replace_str(&m->loop_status, next->loop_status);
    free_artists(m);
    if (next->artist_count > 0 && next->artists) {
        m->artists = (char **)calloc(next->artist_count, sizeof(char *));
        if (m->artists) {
            m->artist_count = next->artist_count;
            for (size_t i = 0; i < next->artist_count; i++) m->artists[i] = dup_str(next->artists[i]);
        }
    }

    const char *changed[8];
    size_t n = 0;
    if (status_changed) changed[n++] = "PlaybackStatus";
    if (meta_changed) changed[n++] = "Metadata";
    if (nav_changed) { changed[n++] = "CanGoNext"; changed[n++] = "CanGoPrevious"; }
    if (vol_changed) changed[n++] = "Volume";
    if (n > 0) {
        changed[n] = NULL;
        sd_bus_emit_properties_changed_strv(m->bus, "/org/mpris/MediaPlayer2",
                                            "org.mpris.MediaPlayer2.Player", (char **)changed);
        sd_bus_flush(m->bus);
    }
}

void swampbox_mpris_free(swampbox_mpris_t *m) {
    if (!m) return;
    if (m->player_slot) sd_bus_slot_unref(m->player_slot);
    if (m->root_slot) sd_bus_slot_unref(m->root_slot);
    if (m->bus) { sd_bus_flush(m->bus); sd_bus_unref(m->bus); }
    free(m->track_id_path);
    free(m->title);
    free_artists(m);
    free(m->album);
    free(m->art_url);
    free(m->loop_status);
    free(m);
}
