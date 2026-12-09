#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>

enum {
    MPRIS_CMD_PLAY = 1,
    MPRIS_CMD_PAUSE = 2,
    MPRIS_CMD_PLAY_PAUSE = 3,
    MPRIS_CMD_STOP = 4,
    MPRIS_CMD_NEXT = 5,
    MPRIS_CMD_PREVIOUS = 6,
    MPRIS_CMD_SEEK_REL = 7,
    MPRIS_CMD_SET_POS = 8,
    MPRIS_CMD_SET_VOL = 9
};

typedef void (*swampbox_mpris_cmd_cb)(void *ud, int32_t cmd, double arg);

typedef struct {
    bool playing;
    bool has_track;
    const char *track_id_path;
    const char *title;
    const char *const *artists;
    size_t artist_count;
    const char *album;
    const char *art_url;
    double position_secs;
    double duration_secs;
    uint8_t volume;
    bool can_next;
    bool can_prev;
    const char *loop_status;
    bool shuffle;
} swampbox_mpris_state_c;

typedef struct {
    sd_bus *bus;
    sd_bus_slot *root_slot;
    sd_bus_slot *player_slot;
    swampbox_mpris_cmd_cb on_cmd;
    void *ud;

    bool playing;
    bool has_track;
    char *track_id_path;
    char *title;
    char **artists;
    size_t artist_count;
    char *album;
    char *art_url;
    double position_secs;
    double duration_secs;
    uint8_t volume;
    bool can_next;
    bool can_prev;
    char *loop_status;
    bool shuffle;
} swampbox_mpris_t;

static char *dup_str(const char *s) {
    if (!s || !*s) return NULL;
    size_t n = strlen(s) + 1;
    char *out = (char *)malloc(n);
    if (out) memcpy(out, s, n);
    return out;
}

static void free_artists(swampbox_mpris_t *m) {
    if (m->artists) {
        for (size_t i = 0; i < m->artist_count; i++) {
            free(m->artists[i]);
        }
        free(m->artists);
        m->artists = NULL;
    }
    m->artist_count = 0;
}

static int str_eq(const char *a, const char *b) {
    if (!a) a = "";
    if (!b) b = "";
    return strcmp(a, b) == 0;
}

/* ---- org.mpris.MediaPlayer2 ---- */

static int method_noop(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)ud;
    (void)err;
    return sd_bus_reply_method_return(msg, "");
}

static int prop_false(sd_bus *bus, const char *path, const char *iface,
                      const char *prop, sd_bus_message *reply, void *ud,
                      sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)ud; (void)err;
    int v = 0;
    return sd_bus_message_append(reply, "b", v);
}

static int prop_true(sd_bus *bus, const char *path, const char *iface,
                     const char *prop, sd_bus_message *reply, void *ud,
                     sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)ud; (void)err;
    int v = 1;
    return sd_bus_message_append(reply, "b", v);
}

static int prop_identity(sd_bus *bus, const char *path, const char *iface,
                         const char *prop, sd_bus_message *reply, void *ud,
                         sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)ud; (void)err;
    return sd_bus_message_append(reply, "s", "Swampbox");
}

static int prop_desktop_entry(sd_bus *bus, const char *path, const char *iface,
                              const char *prop, sd_bus_message *reply, void *ud,
                              sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)ud; (void)err;
    return sd_bus_message_append(reply, "s", "swampbox");
}

static int prop_empty_strv(sd_bus *bus, const char *path, const char *iface,
                           const char *prop, sd_bus_message *reply, void *ud,
                           sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)ud; (void)err;
    return sd_bus_message_append_strv(reply, NULL);
}

/* ---- org.mpris.MediaPlayer2.Player methods ---- */

static int method_next(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    if (m->on_cmd) m->on_cmd(m->ud, MPRIS_CMD_NEXT, 0.0);
    return sd_bus_reply_method_return(msg, "");
}

static int method_previous(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    if (m->on_cmd) m->on_cmd(m->ud, MPRIS_CMD_PREVIOUS, 0.0);
    return sd_bus_reply_method_return(msg, "");
}

static int method_pause(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    if (m->on_cmd) m->on_cmd(m->ud, MPRIS_CMD_PAUSE, 0.0);
    return sd_bus_reply_method_return(msg, "");
}

static int method_play_pause(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    if (m->on_cmd) m->on_cmd(m->ud, MPRIS_CMD_PLAY_PAUSE, 0.0);
    return sd_bus_reply_method_return(msg, "");
}

static int method_stop(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    if (m->on_cmd) m->on_cmd(m->ud, MPRIS_CMD_STOP, 0.0);
    return sd_bus_reply_method_return(msg, "");
}

static int method_play(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    if (m->on_cmd) m->on_cmd(m->ud, MPRIS_CMD_PLAY, 0.0);
    return sd_bus_reply_method_return(msg, "");
}

static int method_seek(sd_bus_message *msg, void *ud, sd_bus_error *err) {
    (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    int64_t offset_us = 0;
    int r = sd_bus_message_read(msg, "x", &offset_us);
    if (r < 0) return r;
    if (m->on_cmd) m->on_cmd(m->ud, MPRIS_CMD_SEEK_REL, (double)offset_us / 1000000.0);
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
    double secs = pos_us > 0 ? ((double)pos_us / 1000000.0) : 0.0;
    if (m->on_cmd) m->on_cmd(m->ud, MPRIS_CMD_SET_POS, secs);
    return sd_bus_reply_method_return(msg, "");
}

/* ---- org.mpris.MediaPlayer2.Player properties ---- */

static int prop_playback_status(sd_bus *bus, const char *path, const char *iface,
                                const char *prop, sd_bus_message *reply, void *ud,
                                sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    const char *st = !m->has_track ? "Stopped" : (m->playing ? "Playing" : "Paused");
    return sd_bus_message_append(reply, "s", st);
}

static int prop_loop_status(sd_bus *bus, const char *path, const char *iface,
                            const char *prop, sd_bus_message *reply, void *ud,
                            sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    return sd_bus_message_append(reply, "s", (m->loop_status && *m->loop_status) ? m->loop_status : "None");
}

static int prop_rate_one(sd_bus *bus, const char *path, const char *iface,
                         const char *prop, sd_bus_message *reply, void *ud,
                         sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)ud; (void)err;
    double v = 1.0;
    return sd_bus_message_append(reply, "d", v);
}

static int prop_shuffle(sd_bus *bus, const char *path, const char *iface,
                        const char *prop, sd_bus_message *reply, void *ud,
                        sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    int v = m->shuffle ? 1 : 0;
    return sd_bus_message_append(reply, "b", v);
}

static int prop_volume_get(sd_bus *bus, const char *path, const char *iface,
                           const char *prop, sd_bus_message *reply, void *ud,
                           sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    double v = (double)m->volume / 100.0;
    return sd_bus_message_append(reply, "d", v);
}

static int prop_volume_set(sd_bus *bus, const char *path, const char *iface,
                           const char *prop, sd_bus_message *value, void *ud,
                           sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    double v = 0.0;
    int r = sd_bus_message_read(value, "d", &v);
    if (r < 0) return r;
    if (m->on_cmd) m->on_cmd(m->ud, MPRIS_CMD_SET_VOL, v);
    return 0;
}

static int prop_position(sd_bus *bus, const char *path, const char *iface,
                         const char *prop, sd_bus_message *reply, void *ud,
                         sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    int64_t pos_us = m->position_secs > 0.0 ? (int64_t)(m->position_secs * 1000000.0) : 0;
    return sd_bus_message_append(reply, "x", pos_us);
}

static int prop_can_go_next(sd_bus *bus, const char *path, const char *iface,
                            const char *prop, sd_bus_message *reply, void *ud,
                            sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    int v = m->can_next ? 1 : 0;
    return sd_bus_message_append(reply, "b", v);
}

static int prop_can_go_prev(sd_bus *bus, const char *path, const char *iface,
                            const char *prop, sd_bus_message *reply, void *ud,
                            sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    int v = m->can_prev ? 1 : 0;
    return sd_bus_message_append(reply, "b", v);
}

static int append_meta_str(sd_bus_message *reply, const char *key, const char *val) {
    int r = sd_bus_message_open_container(reply, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "s", key);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'v', "s");
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "s", val);
    if (r < 0) return r;
    r = sd_bus_message_close_container(reply);
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int prop_metadata(sd_bus *bus, const char *path, const char *iface,
                         const char *prop, sd_bus_message *reply, void *ud,
                         sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    swampbox_mpris_t *m = (swampbox_mpris_t *)ud;
    int r = sd_bus_message_open_container(reply, 'a', "{sv}");
    if (r < 0) return r;

    if (m->has_track && m->track_id_path && *m->track_id_path) {
        /* mpris:trackid (o) */
        r = sd_bus_message_open_container(reply, 'e', "sv");
        if (r < 0) return r;
        r = sd_bus_message_append(reply, "s", "mpris:trackid");
        if (r < 0) return r;
        r = sd_bus_message_open_container(reply, 'v', "o");
        if (r < 0) return r;
        r = sd_bus_message_append(reply, "o", m->track_id_path);
        if (r < 0) return r;
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;

        /* mpris:length (x) */
        int64_t len_us = m->duration_secs > 0.0 ? (int64_t)(m->duration_secs * 1000000.0) : 0;
        r = sd_bus_message_open_container(reply, 'e', "sv");
        if (r < 0) return r;
        r = sd_bus_message_append(reply, "s", "mpris:length");
        if (r < 0) return r;
        r = sd_bus_message_open_container(reply, 'v', "x");
        if (r < 0) return r;
        r = sd_bus_message_append(reply, "x", len_us);
        if (r < 0) return r;
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;

        /* xesam:title (s) */
        r = append_meta_str(reply, "xesam:title", m->title ? m->title : "");
        if (r < 0) return r;

        /* xesam:artist (as) */
        r = sd_bus_message_open_container(reply, 'e', "sv");
        if (r < 0) return r;
        r = sd_bus_message_append(reply, "s", "xesam:artist");
        if (r < 0) return r;
        r = sd_bus_message_open_container(reply, 'v', "as");
        if (r < 0) return r;
        r = sd_bus_message_open_container(reply, 'a', "s");
        if (r < 0) return r;
        if (m->artist_count > 0 && m->artists) {
            for (size_t i = 0; i < m->artist_count; i++) {
                r = sd_bus_message_append(reply, "s", m->artists[i] ? m->artists[i] : "");
                if (r < 0) return r;
            }
        } else {
            r = sd_bus_message_append(reply, "s", "YouTube Music");
            if (r < 0) return r;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;

        if (m->album && *m->album) {
            r = append_meta_str(reply, "xesam:album", m->album);
            if (r < 0) return r;
        }
        if (m->art_url && *m->art_url) {
            r = append_meta_str(reply, "mpris:artUrl", m->art_url);
            if (r < 0) return r;
        }
    }

    return sd_bus_message_close_container(reply);
}

static const sd_bus_vtable root_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Raise", "", "", method_noop, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Quit", "", "", method_noop, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_PROPERTY("CanQuit", "b", prop_false, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CanRaise", "b", prop_false, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("HasTrackList", "b", prop_false, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Identity", "s", prop_identity, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("DesktopEntry", "s", prop_desktop_entry, 0, SD_BUS_VTABLE_PROPERTY_CONST),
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
    SD_BUS_PROPERTY("PlaybackStatus", "s", prop_playback_status, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("LoopStatus", "s", prop_loop_status, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Rate", "d", prop_rate_one, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Shuffle", "b", prop_shuffle, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Metadata", "a{sv}", prop_metadata, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("Volume", "d", prop_volume_get, prop_volume_set, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Position", "x", prop_position, 0, 0),
    SD_BUS_PROPERTY("MinimumRate", "d", prop_rate_one, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("MaximumRate", "d", prop_rate_one, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CanGoNext", "b", prop_can_go_next, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("CanGoPrevious", "b", prop_can_go_prev, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("CanPlay", "b", prop_true, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CanPause", "b", prop_true, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CanSeek", "b", prop_true, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CanControl", "b", prop_true, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_VTABLE_END
};

swampbox_mpris_t *swampbox_mpris_new(swampbox_mpris_cmd_cb on_cmd, void *ud) {
    swampbox_mpris_t *m = (swampbox_mpris_t *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->on_cmd = on_cmd;
    m->ud = ud;

    if (sd_bus_open_user(&m->bus) < 0) goto fail;
    if (sd_bus_add_object_vtable(m->bus, &m->root_slot, "/org/mpris/MediaPlayer2",
                                 "org.mpris.MediaPlayer2", root_vtable, m) < 0) goto fail;
    if (sd_bus_add_object_vtable(m->bus, &m->player_slot, "/org/mpris/MediaPlayer2",
                                 "org.mpris.MediaPlayer2.Player", player_vtable, m) < 0) goto fail;
    if (sd_bus_request_name(m->bus, "org.mpris.MediaPlayer2.swampbox", 0) < 0) goto fail;
    sd_bus_flush(m->bus);
    return m;

fail:
    if (m->player_slot) sd_bus_slot_unref(m->player_slot);
    if (m->root_slot) sd_bus_slot_unref(m->root_slot);
    if (m->bus) sd_bus_unref(m->bus);
    free(m);
    return NULL;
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
    if (dur_diff < 0.0) dur_diff = -dur_diff;
    bool meta_changed = !str_eq(m->track_id_path, next->track_id_path) ||
                        !str_eq(m->title, next->title) ||
                        !str_eq(m->art_url, next->art_url) ||
                        (dur_diff > 0.5);
    bool nav_changed = (m->can_next != next->can_next) || (m->can_prev != next->can_prev);
    bool vol_changed = (m->volume != next->volume);

    m->playing = next->playing;
    m->has_track = next->has_track;
    free(m->track_id_path);
    m->track_id_path = dup_str(next->track_id_path);
    free(m->title);
    m->title = dup_str(next->title);
    free_artists(m);
    if (next->artist_count > 0 && next->artists) {
        m->artists = (char **)calloc(next->artist_count, sizeof(char *));
        if (m->artists) {
            m->artist_count = next->artist_count;
            for (size_t i = 0; i < next->artist_count; i++) {
                m->artists[i] = dup_str(next->artists[i]);
            }
        }
    }
    free(m->album);
    m->album = dup_str(next->album);
    free(m->art_url);
    m->art_url = dup_str(next->art_url);
    m->position_secs = next->position_secs;
    m->duration_secs = next->duration_secs;
    m->volume = next->volume;
    m->can_next = next->can_next;
    m->can_prev = next->can_prev;
    free(m->loop_status);
    m->loop_status = dup_str(next->loop_status);
    m->shuffle = next->shuffle;

    const char *changed[8];
    size_t n = 0;
    if (status_changed) changed[n++] = "PlaybackStatus";
    if (meta_changed) changed[n++] = "Metadata";
    if (nav_changed) {
        changed[n++] = "CanGoNext";
        changed[n++] = "CanGoPrevious";
    }
    if (vol_changed) changed[n++] = "Volume";
    if (n > 0) {
        changed[n] = NULL;
        sd_bus_emit_properties_changed_strv(m->bus, "/org/mpris/MediaPlayer2",
                                            "org.mpris.MediaPlayer2.Player",
                                            (char **)changed);
        sd_bus_flush(m->bus);
    }
}

void swampbox_mpris_free(swampbox_mpris_t *m) {
    if (!m) return;
    if (m->player_slot) sd_bus_slot_unref(m->player_slot);
    if (m->root_slot) sd_bus_slot_unref(m->root_slot);
    if (m->bus) {
        sd_bus_flush(m->bus);
        sd_bus_unref(m->bus);
    }
    free(m->track_id_path);
    free(m->title);
    free_artists(m);
    free(m->album);
    free(m->art_url);
    free(m->loop_status);
    free(m);
}
