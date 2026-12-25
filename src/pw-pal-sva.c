/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <pthread.h>
#include <spa/utils/defs.h>
#include <spa/utils/string.h>
#include <spa/utils/result.h>
#include <spa/pod/builder.h>
#include <pipewire/impl.h>
#include <PalApi.h>
#include <PalDefs.h>
#include "SoundTriggerUtils.h"
#include "pw-pal-plugin.h"
#include "pw-pal-sva.h"

#define LOG_TAG "pw-pal-sva"

PW_LOG_TOPIC_STATIC(log_topic, "log:" LOG_TAG);
#define PW_LOG_TOPIC_DEFAULT log_topic

static uint64_t sva_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void sva_udata_teardown_and_free(struct pw_userdata *udata)
{
    if (udata->lab_mutex_inited) {
        pthread_mutex_destroy(&udata->lab_mutex);
        pthread_cond_destroy(&udata->lab_done_cond);
        udata->lab_mutex_inited = false;
    }
    free(udata);
}

void sva_udata_ref(struct pw_userdata *udata)
{
    __atomic_add_fetch(&udata->udata_refcount, 1, __ATOMIC_ACQ_REL);
}

void sva_udata_unref(struct pw_userdata *udata)
{
    if (__atomic_sub_fetch(&udata->udata_refcount, 1, __ATOMIC_ACQ_REL) == 0)
        sva_udata_teardown_and_free(udata);
}

static inline bool sva_is_lab_cancelled(struct pw_userdata *udata)
{
    bool cancelled;
    pthread_mutex_lock(&udata->lab_mutex);
    cancelled = udata->lab_cancel;
    pthread_mutex_unlock(&udata->lab_mutex);
    return cancelled;
}

static struct pw_impl_node *sva_resolve_node(struct pw_userdata *udata)
{
    uint32_t node_id;
    struct pw_global *global;

    if (!udata->stream)
        return NULL;
    node_id = pw_stream_get_node_id(udata->stream);
    if (node_id == SPA_ID_INVALID)
        return NULL;
    global = pw_context_find_global(udata->context, node_id);
    return global ? pw_global_get_object(global) : NULL;
}

struct sva_consumer_scan {
    struct pw_impl_node *own_node;
    bool has_active_recorder;
    bool has_active_listener;
};

static int sva_scan_consumers_cb(void *data, struct pw_global *global)
{
    struct sva_consumer_scan *scan = data;
    struct pw_impl_link *link;
    struct pw_impl_port *out, *in;
    struct pw_impl_node *peer_node;
    const struct pw_properties *props;
    const char *role;

    if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Link))
        return 0;
    link = pw_global_get_object(global);
    if (!link)
        return 0;
    out = pw_impl_link_get_output(link);
    if (!out || pw_impl_port_get_node(out) != scan->own_node)
        return 0;
    in = pw_impl_link_get_input(link);
    peer_node = in ? pw_impl_port_get_node(in) : NULL;
    props = peer_node ? pw_impl_node_get_properties(peer_node) : NULL;
    role = props ? pw_properties_get(props, PW_KEY_MEDIA_ROLE) : NULL;
    pw_log_debug("[SVA] peer scan: node.name=%s media.role=%s -> %s",
                props ? pw_properties_get(props, PW_KEY_NODE_NAME) : "(null)",
                role ? role : "(null)",
                (role && spa_streq(role, "VoiceUI")) ? "listener" : "recorder");
    if (!(role && spa_streq(role, "VoiceUI")))
        scan->has_active_recorder = true;
    else
        scan->has_active_listener = true;
    return 0;
}

static bool sva_has_active_recorder(struct pw_userdata *udata)
{
    struct pw_impl_node *own_node = sva_resolve_node(udata);
    struct sva_consumer_scan scan;

    if (!own_node) {
        pw_log_warn("[SVA] peer scan: node not resolved\n");
        return false;
    }

    scan.own_node = own_node;
    scan.has_active_recorder = false;
    scan.has_active_listener = false;
    pw_context_for_each_global(udata->context, sva_scan_consumers_cb, &scan);
    pw_log_debug("[SVA] peer scan: node=%p -> has_active_recorder=%s",
                own_node, scan.has_active_recorder ? "true" : "false");
    return scan.has_active_recorder;
}

static bool sva_has_active_listener(struct pw_userdata *udata)
{
    struct pw_impl_node *own_node = sva_resolve_node(udata);
    struct sva_consumer_scan scan;

    if (!own_node)
        return false;

    scan.own_node = own_node;
    scan.has_active_recorder = false;
    scan.has_active_listener = false;
    pw_context_for_each_global(udata->context, sva_scan_consumers_cb, &scan);
    pw_log_debug("[SVA] peer scan: node=%p -> has_active_listener=%s",
                own_node, scan.has_active_listener ? "true" : "false");
    return scan.has_active_listener;
}

static bool is_voiceui_listener(struct pw_impl_node *peer)
{
    const struct pw_properties *props = peer ? pw_impl_node_get_properties(peer) : NULL;
    if (!props)
        return false;

    const char *role = pw_properties_get(props, PW_KEY_MEDIA_ROLE);
    const char *app  = pw_properties_get(props, PW_KEY_APP_NAME);
    const char *name = pw_properties_get(props, PW_KEY_NODE_NAME);

    if (role && (spa_streq(role, "VoiceUI") || strstr(role, "voiceui") || strstr(role, "VoiceUI")))
        return true;
    if (app && (strstr(app, "voiceui") || strstr(app, "VoiceUI")))
        return true;
    if (name && (strstr(name, "voiceui") || strstr(name, "VoiceUI")))
        return true;

    return false;
}

static bool sva_peer_is_linked_consumer(struct pw_userdata *udata,
                                        struct pw_impl_node *peer_node)
{
    struct pw_impl_node *own_node = sva_resolve_node(udata);
    const struct pw_properties *props;
    const char *media_class;

    if (!peer_node || peer_node == own_node)
        return false;

    props = pw_impl_node_get_properties(peer_node);
    media_class = props ? pw_properties_get(props, PW_KEY_MEDIA_CLASS) : NULL;

    pw_log_debug("[SVA] peer added: %p media.class=%s node.name=%s",
                 (void *)peer_node, media_class ? media_class : "(null)",
                 props ? pw_properties_get(props, PW_KEY_NODE_NAME) : "(null)");

    return media_class && spa_strstartswith(media_class, "Stream/Input");
}

static int sva_disconnect_recorder_links_cb(void *data, struct pw_global *global)
{
    struct pw_impl_node *own_node = data;
    struct pw_impl_link *link;
    struct pw_impl_port *out, *in;
    struct pw_impl_node *peer_node;
    const struct pw_properties *props;
    const char *role;

    if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Link))
        return 0;

    link = pw_global_get_object(global);
    if (!link)
        return 0;

    out = pw_impl_link_get_output(link);
    if (!out || pw_impl_port_get_node(out) != own_node)
        return 0;

    in = pw_impl_link_get_input(link);
    peer_node = in ? pw_impl_port_get_node(in) : NULL;
    props = peer_node ? pw_impl_node_get_properties(peer_node) : NULL;
    role = props ? pw_properties_get(props, PW_KEY_MEDIA_ROLE) : NULL;

    if (!(role && spa_streq(role, "VoiceUI")) && peer_node) {
        pw_log_info("[SVA] Disconnecting and stopping active recorder node %p", (void *)peer_node);
        pw_impl_node_destroy(peer_node);
    }
    return 0;
}

static void sva_disconnect_active_recorders(struct pw_userdata *udata)
{
    struct pw_impl_node *own_node = sva_resolve_node(udata);
    if (!own_node)
        return;
    pw_context_for_each_global(udata->context, sva_disconnect_recorder_links_cb, own_node);
}

struct sva_recorder_active_scan {
    struct pw_impl_node *own_node;
    bool active;
};

static int sva_set_recorder_active_cb(void *data, struct pw_global *global)
{
    struct sva_recorder_active_scan *scan = data;
    struct pw_impl_link *link;
    struct pw_impl_port *out, *in;
    struct pw_impl_node *peer_node;
    const struct pw_properties *props;
    const char *role;

    if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Link))
        return 0;

    link = pw_global_get_object(global);
    if (!link)
        return 0;

    out = pw_impl_link_get_output(link);
    if (!out || pw_impl_port_get_node(out) != scan->own_node)
        return 0;

    in = pw_impl_link_get_input(link);
    peer_node = in ? pw_impl_port_get_node(in) : NULL;
    props = peer_node ? pw_impl_node_get_properties(peer_node) : NULL;
    role = props ? pw_properties_get(props, PW_KEY_MEDIA_ROLE) : NULL;

    /* VoiceUI listeners are gated by pw_stream_set_active() on our own
     * stream, not by holding their node inactive. */
    if (!(role && spa_streq(role, "VoiceUI")) && peer_node) {
        pw_log_info("[SVA] %s recorder node %p",
                     scan->active ? "Activating" : "Holding inactive", (void *)peer_node);
        pw_impl_node_set_active(peer_node, scan->active);
    }
    return 0;
}

static void sva_set_active_recorders(struct pw_userdata *udata, bool active)
{
    struct sva_recorder_active_scan scan;
    scan.own_node = sva_resolve_node(udata);
    if (!scan.own_node)
        return;
    scan.active = active;
    pw_context_for_each_global(udata->context, sva_set_recorder_active_cb, &scan);
}

static const char *sva_lab_status_name(struct pw_userdata *udata)
{
    if (udata->sva_rt.lab_draining)        return "draining";
    if (udata->sva_rt.lab_delivery_active) return "delivering";
    if (udata->sva_rt.lab_cache_valid)     return "buffered";
    return "idle";
}

static int sva_publish_snapshot_on_loop(struct spa_loop *loop, bool async,
                                        uint32_t seq, const void *data,
                                        size_t size, void *user_data)
{
    struct pw_userdata *udata = user_data;
    static const char *state_names[] = { "idle", "loaded", "active", "detected" };
    uint8_t pod_buf[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    struct spa_pod_frame f[2];
    const struct spa_pod *pod;
    int rc;

    (void)loop; (void)async; (void)seq; (void)data; (void)size;
    if (!udata)
        return 0;
    if (!udata->stream || udata->destroying) {
        sva_udata_unref(udata);
        return 0;
    }

    /* Local snapshot copies of all fields guarded by lab_mutex */
    char lab_event_copy[sizeof(udata->sva_rt.lab_event)];
    uint32_t lab_bytes_read, lab_bytes_total, lab_cached_bytes;
    uint32_t lab_delivery_offset, lab_cache_generation;
    uint32_t det_conf;
    int32_t cap_delay, cap_preamble;
    uint64_t kw_start, kw_end;
    bool cap_avail;

    pthread_mutex_lock(&udata->lab_mutex);
    det_conf             = udata->sva_rt.detection_confidence;
    cap_delay            = udata->sva_rt.capture_delay_ms;
    cap_preamble         = udata->sva_rt.capture_preamble_ms;
    cap_avail            = udata->sva_rt.capture_available;
    kw_start             = udata->sva_rt.kw_start_ms;
    kw_end               = udata->sva_rt.kw_end_ms;
    lab_bytes_read       = udata->sva_rt.lab_bytes_read;
    lab_bytes_total      = udata->sva_rt.lab_bytes_total;
    lab_cached_bytes     = udata->sva_rt.lab_cache_valid ? udata->sva_rt.lab_cache_size : 0;
    lab_delivery_offset  = udata->sva_rt.lab_delivery_offset;
    lab_cache_generation = udata->sva_rt.lab_cache_generation;
    snprintf(lab_event_copy, sizeof(lab_event_copy), "%s",
             udata->sva_rt.lab_event[0] ? udata->sva_rt.lab_event : sva_lab_status_name(udata));
    udata->sva_rt.lab_event[0] = '\0';
    pthread_mutex_unlock(&udata->lab_mutex);

    spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    spa_pod_builder_prop(&b, SPA_PROP_params, 0);
    spa_pod_builder_push_struct(&b, &f[1]);

    spa_pod_builder_string(&b, "sva.state");
    spa_pod_builder_string(&b, state_names[udata->sva_state]);

    spa_pod_builder_string(&b, "sva.detection.confidence");
    spa_pod_builder_int(&b, (int32_t)det_conf);
    spa_pod_builder_string(&b, "sva.detection.capture_delay_ms");
    spa_pod_builder_int(&b, cap_delay);
    spa_pod_builder_string(&b, "sva.detection.capture_preamble_ms");
    spa_pod_builder_int(&b, cap_preamble);
    spa_pod_builder_string(&b, "sva.detection.kw_start_ms");
    spa_pod_builder_long(&b, (int64_t)kw_start);
    spa_pod_builder_string(&b, "sva.detection.kw_end_ms");
    spa_pod_builder_long(&b, (int64_t)kw_end);
    spa_pod_builder_string(&b, "sva.lab.duration");
    spa_pod_builder_int(&b, (int32_t)udata->sva_cfg.lab_duration);
    spa_pod_builder_string(&b, "sva.detection.capture_available");
    spa_pod_builder_bool(&b, cap_avail);
    spa_pod_builder_string(&b, "sva.detection.status");
    spa_pod_builder_string(&b, udata->sva_state == SVA_STATE_DETECTED ? "detected" : "idle");

    spa_pod_builder_string(&b, "sva.lab.bytes");
    spa_pod_builder_long(&b, (int64_t)lab_bytes_read);
    spa_pod_builder_string(&b, "sva.lab.requested_bytes");
    spa_pod_builder_long(&b, (int64_t)lab_bytes_total);
    spa_pod_builder_string(&b, "sva.lab.cached_bytes");
    spa_pod_builder_long(&b, (int64_t)lab_cached_bytes);
    spa_pod_builder_string(&b, "sva.lab.delivered_bytes");
    spa_pod_builder_long(&b, (int64_t)lab_delivery_offset);
    spa_pod_builder_string(&b, "sva.lab.cache_generation");
    spa_pod_builder_long(&b, (int64_t)lab_cache_generation);
    spa_pod_builder_string(&b, "sva.lab.status");
    spa_pod_builder_string(&b, lab_event_copy);

    spa_pod_builder_pop(&b, &f[1]);
    pod = spa_pod_builder_pop(&b, &f[0]);
    if (!pod) {
        pw_log_error("[SVA] snapshot POD build failed (buffer overflow, size=%zu)", sizeof(pod_buf));
        sva_udata_unref(udata);
        return -EINVAL;
    }
    rc = pw_stream_update_params(udata->stream, &pod, 1);
    if (rc < 0)
        pw_log_error("[SVA] snapshot publication failed: %s", spa_strerror(rc));

     if (spa_streq(lab_event_copy, "complete")) {
         pw_stream_flush(udata->stream, true);
     }
    sva_udata_unref(udata);
    return rc;
}

static void sva_schedule_snapshot(struct pw_userdata *udata)
{
    int rc;
    if (!udata || !udata->context || udata->destroying)
        return;
    sva_udata_ref(udata);
    rc = pw_loop_invoke(pw_context_get_main_loop(udata->context), sva_publish_snapshot_on_loop,
                        0, NULL, 0, false, udata);
    if (rc < 0) {
        pw_log_error("[SVA] failed to schedule snapshot publication: %s", spa_strerror(rc));
        sva_udata_unref(udata);
    }
}

static void sva_node_consumer_linked(void *data, struct pw_impl_node *peer)
{
    pw_pal_sva_consumer_linked((struct pw_userdata *)data, peer);
}

static void sva_node_destroy(void *data)
{
    struct pw_userdata *udata = data;

    if (udata->sva_node_listener_added) {
        spa_hook_remove(&udata->sva_node_listener);
        udata->sva_node_listener_added = false;
    }
}

static const struct pw_impl_node_events sva_node_events = {
    PW_VERSION_IMPL_NODE_EVENTS,
    .destroy = sva_node_destroy,
    .peer_added = sva_node_consumer_linked,
};

static void sva_ensure_peer_listener(struct pw_userdata *udata)
{
    struct pw_impl_node *own_node;

    if (udata->sva_node_listener_added)
        return;
    own_node = sva_resolve_node(udata);
    if (!own_node)
        return;
    pw_impl_node_add_listener(own_node, &udata->sva_node_listener,
                              &sva_node_events, udata);
    udata->sva_node_listener_added = true;
}

static void sva_emit_props_changed(struct pw_userdata *udata)
{
    const char *state_names[] = { "idle", "loaded", "active", "detected" };
    pw_log_warn("SVA: state=%s model=%s conf=%u mode=%s",
                state_names[udata->sva_state],
                udata->sva_cfg.model_path[0] ? udata->sva_cfg.model_path : "(none)",
                udata->sva_cfg.confidence_level,
                udata->sva_cfg.mode);
}

static void sva_set_state(struct pw_userdata *udata, enum sva_state next_state)
{
    const char *state_names[] = { "IDLE", "LOADED", "ACTIVE", "DETECTED" };
    if (udata->sva_state == next_state && next_state != SVA_STATE_DETECTED)
        return;
    pw_log_warn("SVA: [TRANSITION] %s -> %s",
                state_names[udata->sva_state], state_names[next_state]);
    udata->sva_state = next_state;
    sva_emit_props_changed(udata);
    sva_schedule_snapshot(udata);
}

static void sva_reset_runtime_fields(struct pw_userdata *udata)
{
    if (!udata->lab_mutex_inited)
        return;

    pthread_mutex_lock(&udata->lab_mutex);
    udata->sva_rt.lab_draining          = false;
    udata->sva_rt.lab_bytes_read        = 0;
    udata->sva_rt.lab_bytes_total       = 0;
    udata->sva_rt.lab_delivery_active   = false;
    udata->sva_rt.lab_delivery_offset   = 0;
    udata->sva_rt.lab_acquire_pending   = false;
    udata->sva_rt.lab_first_recorder_seen_mono_ms = 0;
    udata->sva_rt.lab_cache_valid       = false;
    udata->sva_rt.lab_cache_size        = 0;
    if (udata->sva_rt.lab_cache_data && udata->sva_rt.lab_cache_capacity > 0) {
        memset(udata->sva_rt.lab_cache_data, 0, udata->sva_rt.lab_cache_capacity);
    }
    udata->sva_rt.detection_confidence  = 0;
    udata->sva_rt.capture_delay_ms      = 0;
    udata->sva_rt.capture_preamble_ms   = 0;
    udata->sva_rt.capture_available     = false;
    udata->sva_rt.kw_start_ms           = 0;
    udata->sva_rt.kw_end_ms             = 0;
    udata->sva_rt.lab_event[0]          = '\0';
    pthread_mutex_unlock(&udata->lab_mutex);
}

/* Modeled on doa_timer_set: a short periodic poll while a LAB delivery gate
 * is waiting for a recorder to link and settle. */
static void lab_gate_timer_set(struct pw_userdata *udata, bool enable)
{
    struct timespec ts = {
        .tv_sec  = SVA_LAB_GATE_POLL_MS / 1000,
        .tv_nsec = (long)(SVA_LAB_GATE_POLL_MS % 1000) * 1000000L,
    };
    pw_loop_update_timer(
        pw_context_get_main_loop(udata->context),
        udata->lab_gate_timer,
        enable ? &ts : NULL,
        enable ? &ts : NULL,
        false);
}

static void lab_gate_timer_cb(void *data, uint64_t expirations)
{
    struct pw_userdata *udata = data;
    bool disarm = false;
    bool activate = false;
    bool warmup = false;
    bool timeout = false;

    (void)expirations;

    pthread_mutex_lock(&udata->lab_mutex);
    if (!udata->sva_rt.lab_acquire_pending && !udata->sva_rt.lab_delivery_active) {
        disarm = true;
    } else if (udata->sva_rt.lab_delivery_active) {
        disarm = true;
        activate = true;
    } else if (udata->sva_rt.lab_first_recorder_seen_mono_ms == 0) {
        if (sva_has_active_recorder(udata)) {
            udata->sva_rt.lab_first_recorder_seen_mono_ms = sva_now_ms();
        } else if (sva_now_ms() - udata->sva_rt.lab_delivery_started_mono_ms >=
                   SVA_LAB_RECORDER_GRACE_MS) {
            udata->sva_rt.lab_acquire_pending = false;
            snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "error");
            disarm = true;
            timeout = true;
        }
    } else if (sva_now_ms() - udata->sva_rt.lab_first_recorder_seen_mono_ms >=
               SVA_LAB_RECORDER_SETTLE_MS) {
        if (udata->sva_rt.lab_cache_valid && !udata->sva_rt.lab_draining) {
            udata->sva_rt.lab_delivery_active = true;
            udata->sva_rt.lab_delivery_offset = 0;
            udata->sva_rt.lab_delivery_started_mono_ms = sva_now_ms();
            udata->sva_rt.lab_acquire_pending = false;
            snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "delivering");
            warmup = true;
        } else if (sva_now_ms() - udata->sva_rt.lab_delivery_started_mono_ms >=
                   (uint64_t)udata->sva_cfg.lab_duration * 5 + SVA_LAB_DRAIN_MARGIN_MS) {
            udata->sva_rt.lab_acquire_pending = false;
            snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "error");
            disarm = true;
            timeout = true;
        }
        /* else: keep polling -- recorder stays held inactive until the
         * drain has fully finished or the deadline above is hit. */
    }
    pthread_mutex_unlock(&udata->lab_mutex);

    if (disarm)
        lab_gate_timer_set(udata, false);
    if (warmup) {
        pw_stream_set_active(udata->stream, true);
        sva_schedule_snapshot(udata);
    }
    if (activate) {
        pw_stream_set_active(udata->stream, true);
        sva_set_active_recorders(udata, true);
    }
    if (timeout) {
        pw_log_warn("[SVA] LAB delivery gate timed out waiting for a recorder to link or cache");
        /* Don't strand a recorder we held inactive for this abandoned
         * cycle. */
        sva_set_active_recorders(udata, true);
    }
    if (activate || timeout)
        sva_schedule_snapshot(udata);
}

static void sva_lab_acquire_start(struct pw_userdata *udata)
{
    pthread_mutex_lock(&udata->lab_mutex);
    if (udata->sva_rt.lab_acquire_pending || udata->sva_rt.lab_delivery_active) {
        pthread_mutex_unlock(&udata->lab_mutex);
        pw_log_warn("[SVA] lab.acquire ignored -- gate already pending/delivering (gen=%u)",
                    udata->sva_rt.lab_cache_generation);
        return;
    }
    udata->sva_rt.lab_acquire_pending = true;
    udata->sva_rt.lab_delivery_offset = 0;
    udata->sva_rt.lab_first_recorder_seen_mono_ms = 0;
    udata->sva_rt.lab_delivery_started_mono_ms = sva_now_ms();
    snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "pending");
    pthread_mutex_unlock(&udata->lab_mutex);

    lab_gate_timer_set(udata, true);
    sva_schedule_snapshot(udata);
}

struct sva_detection_payload {
    pal_stream_handle_t *stream_handle;
    uint32_t             confidence;
    int32_t              capture_delay_ms;
    int32_t              capture_preamble_ms;
    bool                 capture_available;
    uint64_t             kw_start_ms;
    uint64_t             kw_end_ms;
};

struct sva_lab_drain_result {
    uint32_t bytes_read;
    bool     ok;
    uint32_t epoch;
};

static bool sva_join_lab_thread(struct pw_userdata *udata, bool isolate_pal_handle)
{
    struct timespec deadline;
    uint32_t want_gen;
    bool done;
    int rc = 0;

    pthread_mutex_lock(&udata->lab_mutex);
    want_gen = udata->lab_thread_generation;
    done = (udata->lab_done_generation == want_gen);
    if (!done) {
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_nsec += SVA_LAB_JOIN_TIMEOUT_MS * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += deadline.tv_nsec / 1000000000L;
            deadline.tv_nsec %= 1000000000L;
        }
        while (udata->lab_done_generation != want_gen && rc == 0)
            rc = pthread_cond_timedwait(&udata->lab_done_cond, &udata->lab_mutex, &deadline);
        done = (udata->lab_done_generation == want_gen);
    }
    if (!done) {
        udata->lab_drain_epoch++;
        udata->sva_rt.lab_cache_data     = NULL;
        udata->sva_rt.lab_cache_capacity = 0;
        udata->sva_rt.lab_cache_valid    = false;
        if (isolate_pal_handle && udata->sva_pal_handle) {
            pw_log_error("[SVA] LAB drain thread join timed out; leaking PAL stream handle %p",
                         (void *)udata->sva_pal_handle);
            udata->sva_pal_handle = NULL;
        }
    }
    pthread_mutex_unlock(&udata->lab_mutex);

    if (done) {
        pthread_join(udata->lab_thread, NULL);
    } else {
        pw_log_error("[SVA] LAB drain thread join timed out after %u ms -- detaching and "
                 "abandoning its LAB buffer, pal_stream_read() may be stuck",
                 SVA_LAB_JOIN_TIMEOUT_MS);
        pthread_detach(udata->lab_thread);
    }
    udata->lab_thread_valid = false;
    return done;
}

static int sva_lab_drain_done_on_loop(struct spa_loop *loop, bool async, uint32_t seq,
                                       const void *data, size_t size, void *user_data)
{
    struct pw_userdata *udata = user_data;
    const struct sva_lab_drain_result *res = data;

    (void)loop; (void)async; (void)seq; (void)size;

    if (udata->destroying) {
        sva_udata_unref(udata);
        return 0;
    }

    if (res->epoch != udata->lab_drain_epoch) {
        pw_log_info("[SVA] dropping stale LAB drain result (epoch %u != current %u)",
                    res->epoch, udata->lab_drain_epoch);
        sva_udata_unref(udata);
        return 0;
    }

    bool joined = true;
    if (udata->lab_thread_valid)
        joined = sva_join_lab_thread(udata, false);

    pthread_mutex_lock(&udata->lab_mutex);
    udata->sva_rt.lab_bytes_read = res->bytes_read;

    if (!joined) {
        pw_log_error("[SVA] LAB drain thread orphaned; discarding this cycle's result");
        snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "error");
    } else if (!res->ok) {
        pw_log_error("[SVA] LAB drain thread hit a read error");
        snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "error");
    } else if (res->bytes_read == 0) {
        pw_log_warn("[SVA] LAB read returned zero bytes; stopping drain");
        snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "error");
    } else {
        if (res->bytes_read < udata->sva_rt.lab_bytes_total) {
            uint64_t elapsed = sva_now_ms() - udata->sva_rt.last_detect_mono_ms;
            uint32_t got_ms = udata->sva_cfg.sample_rate && udata->sva_cfg.channels && udata->sva_cfg.bit_width ?
                (res->bytes_read * 1000u) /
                (udata->sva_cfg.sample_rate * udata->sva_cfg.channels * (udata->sva_cfg.bit_width / 8)) : 0;
            pw_log_warn("[SVA] LAB SHORTFALL: requested %u ms but PAL only delivered "
                        "%u/%u bytes (~%u ms) before running dry (%llu ms elapsed "
                        "since detection)  caching the short capture",
                        udata->sva_cfg.lab_duration, res->bytes_read,
                        udata->sva_rt.lab_bytes_total, got_ms,
                        (unsigned long long)elapsed);
            snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "short");
        } else {
            pw_log_info("[SVA] LAB complete=%u", res->bytes_read);
        }
        udata->sva_rt.lab_cache_size = res->bytes_read;
        udata->sva_rt.lab_cache_valid = true;
        pw_log_info("[SVA] LAB cache populated: %u bytes (generation=%u)",
                    udata->sva_rt.lab_cache_size, udata->sva_rt.lab_cache_generation);
    }
    pthread_mutex_unlock(&udata->lab_mutex);

    if (udata->sva_pal_handle) {
        udata->sva_pal_stopped = true;
    }
    sva_schedule_snapshot(udata);

    sva_udata_unref(udata);
    return 0;
}

static void *sva_lab_drain_thread(void *arg)
{
    struct pw_userdata *udata = arg;
    uint32_t bytes_read = 0;
    uint32_t bytes_total = 0;
    uint32_t epoch = 0;
    uint32_t lab_gen = 0;
    uint64_t detect_mono_ms = 0;
    uint32_t lab_duration_ms = 0;
    bool ok = true;
    uint8_t *cache;
    uint32_t cache_capacity;
    pal_stream_handle_t *pal_handle;

    pthread_mutex_lock(&udata->lab_mutex);
    cache           = udata->sva_rt.lab_cache_data;
    cache_capacity  = udata->sva_rt.lab_cache_capacity;
    pal_handle      = udata->sva_pal_handle;
    bytes_total     = udata->sva_rt.lab_bytes_total;
    epoch           = udata->lab_drain_epoch;
    lab_gen         = udata->lab_thread_generation;
    detect_mono_ms  = udata->sva_rt.last_detect_mono_ms;
    lab_duration_ms = udata->sva_cfg.lab_duration;
    pthread_mutex_unlock(&udata->lab_mutex);

    while (bytes_read < bytes_total && !sva_is_lab_cancelled(udata)) {
        uint32_t remaining = bytes_total - bytes_read;
        struct pal_buffer pal_buf = { 0 };

        if (!cache || !pal_handle || bytes_read + remaining > cache_capacity)
            break;

        pal_buf.buffer = cache + bytes_read;
        pal_buf.size   = remaining;

        int rc = pal_stream_read(pal_handle, &pal_buf);
        if (rc < 0) {
            pw_log_error("[SVA] LAB read failed: %d", rc);
            ok = false;
            break;
        } else if (rc == 0) {
            uint64_t now = sva_now_ms();
            uint64_t deadline = detect_mono_ms +
                        lab_duration_ms + SVA_LAB_DRAIN_MARGIN_MS;
            if (now < deadline && !sva_is_lab_cancelled(udata)) {
                pw_log_trace("[SVA] LAB ring empty for now, %llu ms left before deadline retrying",
                             (unsigned long long)(deadline - now));
                usleep(5000);
                continue;
            }
            break;
        } else {
            bytes_read += (uint32_t)rc;
            pthread_mutex_lock(&udata->lab_mutex);
            udata->sva_rt.lab_cache_size = bytes_read;
            udata->sva_rt.lab_cache_valid = true;
            pthread_mutex_unlock(&udata->lab_mutex);
            pw_log_trace("[SVA] LAB progress=%u/%u", bytes_read, bytes_total);
        }
    }

    if (sva_is_lab_cancelled(udata))
        pw_log_warn("[SVA] LAB drain cancelled (%u/%u bytes captured)", bytes_read, bytes_total);

    if (pal_handle) {
        pal_stream_stop(pal_handle);
        pal_stream_set_param(pal_handle, PAL_PARAM_ID_STOP_BUFFERING, NULL);
    }
    pthread_mutex_lock(&udata->lab_mutex);
    bool cache_abandoned = (epoch != udata->lab_drain_epoch) &&
                           (udata->sva_rt.lab_cache_data != cache);
    if (!cache_abandoned) {
        udata->sva_rt.lab_cache_size = bytes_read;
        udata->sva_rt.lab_cache_valid = true;
        udata->sva_rt.lab_draining = false;
    }
    if ((int32_t)(lab_gen - udata->lab_done_generation) > 0)
        udata->lab_done_generation = lab_gen;
    pthread_cond_broadcast(&udata->lab_done_cond);
    pthread_mutex_unlock(&udata->lab_mutex);

    if (cache_abandoned && cache) {
        pw_log_info("[SVA] freeing abandoned LAB cache buffer (%p)", (void *)cache);
        free(cache);
    }

    struct sva_lab_drain_result result = { .bytes_read = bytes_read, .ok = ok, .epoch = epoch };
    sva_udata_ref(udata);
    int rc = pw_loop_invoke(pw_context_get_main_loop(udata->context),
                            sva_lab_drain_done_on_loop, 0,
                            &result, sizeof(result), false, udata);
    if (rc < 0) {
        pw_log_error("[SVA] failed to schedule LAB drain completion: %s", spa_strerror(rc));
        pthread_mutex_lock(&udata->lab_mutex);
        udata->sva_rt.lab_draining = false;
        snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "error");
        pthread_mutex_unlock(&udata->lab_mutex);
        sva_udata_unref(udata);
    }

    sva_udata_unref(udata);
    return NULL;
}

static int sva_handle_detection_on_loop(struct spa_loop *loop, bool async, uint32_t seq,
                                         const void *data, size_t size, void *user_data)
{
    struct pw_userdata *udata = user_data;
    const struct sva_detection_payload *ev = data;

    (void)loop; (void)async; (void)seq; (void)size;

    if (udata->destroying) {
        sva_udata_unref(udata);
        return 0;
    }

    /* Drop callbacks for a PAL stream already reset/closed by sva_close_stream(). */
    if (!udata->sva_pal_handle || ev->stream_handle != udata->sva_pal_handle) {
        pw_log_warn("[SVA] pal_stream_callback: stale callback for handle %p "
                    "(current=%p) dropping, stream was reset/closed",
                    (void *)ev->stream_handle, (void *)udata->sva_pal_handle);
        sva_udata_unref(udata);
        return 0;
    }

    /* Store in runtime state */
    pthread_mutex_lock(&udata->lab_mutex);
    udata->sva_rt.detection_confidence  = ev->confidence;
    udata->sva_rt.capture_delay_ms      = ev->capture_delay_ms;
    udata->sva_rt.capture_preamble_ms   = ev->capture_preamble_ms;
    udata->sva_rt.capture_available     = ev->capture_available;
    udata->sva_rt.kw_start_ms           = ev->kw_start_ms;
    udata->sva_rt.kw_end_ms             = ev->kw_end_ms;
    udata->sva_rt.last_detect_mono_ms = sva_now_ms();
    pw_log_debug("[SVA] detection callback entry: mono_ts=%llu ms",
    (unsigned long long)udata->sva_rt.last_detect_mono_ms);

    bool lab_busy = udata->sva_rt.lab_delivery_active || udata->sva_rt.lab_draining;
    bool lab_was_draining = udata->sva_rt.lab_draining;
    pthread_mutex_unlock(&udata->lab_mutex);

    if (lab_busy) {
        pw_log_warn("[SVA] detection fired while a previous LAB cycle (%s) is still "
                    "in progress  skipping capture for this cycle",
                    lab_was_draining ? "draining" : "delivering");
    } else if (udata->sva_cfg.lab_enabled && ev->capture_available) {
          if (udata->lab_thread_valid)
              sva_join_lab_thread(udata, false);

          uint32_t bytes_per_ms = (udata->sva_cfg.sample_rate * udata->sva_cfg.channels *
                                    (udata->sva_cfg.bit_width / 8)) / 1000;
          uint64_t new_bytes_total_64 = (uint64_t)bytes_per_ms * udata->sva_cfg.lab_duration;
          bool have_capacity;
          uint32_t new_bytes_total = 0;
          if (new_bytes_total_64 > UINT32_MAX) {
              pw_log_error("[SVA] LAB duration %u ms would need %llu bytes  "
                           "overflows uint32_t, dropping this capture's cache",
                           udata->sva_cfg.lab_duration, (unsigned long long)new_bytes_total_64);
              have_capacity = false;
          } else {
                new_bytes_total = (uint32_t)new_bytes_total_64;

                have_capacity = udata->sva_rt.lab_cache_capacity >= new_bytes_total;
                if (!have_capacity) {
                    uint8_t *grown = realloc(udata->sva_rt.lab_cache_data, new_bytes_total);
                    if (grown) {
                        pthread_mutex_lock(&udata->lab_mutex);
                        udata->sva_rt.lab_cache_data     = grown;
                        udata->sva_rt.lab_cache_capacity = new_bytes_total;
                        pthread_mutex_unlock(&udata->lab_mutex);
                        have_capacity = true;
                    } else {
                        pw_log_error("[SVA] LAB cache realloc failed (%u bytes) "
                                    "keeping previous cache (valid=%s), this "
                                    "detection's LAB will not be captured",
                                    new_bytes_total,
                                    udata->sva_rt.lab_cache_valid ? "true" : "false");
                    }
                }
          }

          if (have_capacity) {
              pthread_mutex_lock(&udata->lab_mutex);
              udata->sva_rt.lab_bytes_total = new_bytes_total;
              udata->sva_rt.lab_bytes_read  = 0;
              udata->sva_rt.lab_draining    = true;
              udata->sva_rt.lab_cache_valid = false;
              udata->sva_rt.lab_cache_size  = 0;
              udata->sva_rt.lab_cache_generation++;
              udata->lab_thread_generation++;
              pthread_mutex_unlock(&udata->lab_mutex);
              sva_udata_ref(udata); /* OS-lifetime ref for the thread about to be spawned */
              if (pthread_create(&udata->lab_thread, NULL, sva_lab_drain_thread, udata) == 0) {
                  udata->lab_thread_valid = true;
                  pw_log_info("[SVA] LAB drain armed: target=%u bytes (%u ms)",
                              new_bytes_total, udata->sva_cfg.lab_duration);
                  if (sva_has_active_recorder(udata))
                      sva_lab_acquire_start(udata);
              } else {
                  pw_log_error("[SVA] failed to spawn LAB drain thread");
                  sva_udata_unref(udata); /* thread never started, release the ref taken for it */
                  pthread_mutex_lock(&udata->lab_mutex);
                  udata->sva_rt.lab_draining = false;
                  snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "error");
                  pthread_mutex_unlock(&udata->lab_mutex);
              }
          } else {
              pthread_mutex_lock(&udata->lab_mutex);
              udata->sva_rt.lab_draining = false;
              if (!udata->sva_rt.lab_cache_valid)
                  snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "error");
              pthread_mutex_unlock(&udata->lab_mutex);
          }

    } else {
          pthread_mutex_lock(&udata->lab_mutex);
          udata->sva_rt.lab_draining = false;
          pthread_mutex_unlock(&udata->lab_mutex);
    }

    sva_set_state(udata, SVA_STATE_DETECTED);

    sva_udata_unref(udata);
    return 0;
}

static void sva_parse_detection_timing(struct pal_st_recognition_event *event,
                                        uint32_t event_data_size,
                                        uint64_t *kw_start_ms, uint64_t *kw_end_ms)
{
    uint8_t *opaque = NULL;
    uint32_t remaining = 0;
    uint32_t channels = event->media_config.ch_info.channels ? event->media_config.ch_info.channels : 1;

    /* Validate data_offset and data_size BEFORE calculating opaque */
    if (event->data_offset > event_data_size ||
        event->data_size > event_data_size - event->data_offset) {
        pw_log_warn("[SVA] kw_timing: data_offset=%u data_size=%u exceed event_data_size=%u, "
                    "falling back to heuristic",
                    event->data_offset, event->data_size, event_data_size);
    } else {
        opaque = (uint8_t *)event + event->data_offset;
        remaining = event->data_size;
    }

    uint32_t bytes_per_frame = (event->media_config.bit_width / 8) * channels;
    uint32_t sample_rate = event->media_config.sample_rate ? event->media_config.sample_rate : 16000;
    bool got_indices = false;

    *kw_start_ms = 0;
    *kw_end_ms = 0;

    pw_log_warn("[SVA] kw_timing: data_offset=%u data_size=%u bit_width=%u channels=%u "
                "bytes_per_frame=%u sample_rate=%u",
                event->data_offset, event->data_size, event->media_config.bit_width,
                channels, bytes_per_frame, sample_rate);

    while (opaque != NULL && remaining >= sizeof(struct st_param_header)) {
        struct st_param_header hdr_copy;
        memcpy(&hdr_copy, opaque, sizeof(hdr_copy));
        struct st_param_header *hdr = &hdr_copy;

        opaque += sizeof(struct st_param_header);
        remaining -= sizeof(struct st_param_header);

        pw_log_warn("[SVA] kw_timing: TLV key_id=%u payload_size=%u remaining=%u",
                    (unsigned)hdr->key_id, hdr->payload_size, remaining);

        if (hdr->payload_size > remaining) {
            pw_log_warn("[SVA] kw_timing: TLV payload_size %u exceeds remaining %u, stopping parse",
                        hdr->payload_size, remaining);
            break;
        }

        if (hdr->key_id == ST_PARAM_KEY_KEYWORD_INDICES &&
            hdr->payload_size >= sizeof(struct st_keyword_indices_info) &&
            bytes_per_frame > 0 && sample_rate > 0) {
            struct st_keyword_indices_info idx_copy;
            memcpy(&idx_copy, opaque, sizeof(idx_copy));
            struct st_keyword_indices_info *idx = &idx_copy;

            pw_log_warn("[SVA] kw_timing: found ST_PARAM_KEY_KEYWORD_INDICES start_index=%u end_index=%u (bytes)",
                        idx->start_index, idx->end_index);

            /* Widen product to uint64_t to prevent 32-bit integer overflow */
            uint64_t denom = (uint64_t)sample_rate * bytes_per_frame;
            *kw_start_ms = ((uint64_t)idx->start_index * 1000) / denom;
            *kw_end_ms   = ((uint64_t)idx->end_index   * 1000) / denom;
            got_indices = true;
        }

        opaque += hdr->payload_size;
        remaining -= hdr->payload_size;
    }

    if (!got_indices) {
        pw_log_warn("[SVA] kw_timing: no ST_PARAM_KEY_KEYWORD_INDICES TLV found, "
                    "falling back to capture_delay_ms=%d heuristic", event->capture_delay_ms);
        *kw_end_ms = (uint64_t)(event->capture_delay_ms > 0 ? event->capture_delay_ms : 0);
        *kw_start_ms = *kw_end_ms > 750 ? *kw_end_ms - 750 : 0;
    }

    pw_log_warn("[SVA] kw_timing: result kw_start_ms=%llu kw_end_ms=%llu (source=%s)",
                (unsigned long long)*kw_start_ms, (unsigned long long)*kw_end_ms,
                got_indices ? "TLV" : "heuristic");
}

/* PAL's detection-callback thread entry point. */
static int32_t sva_pal_stream_callback(pal_stream_handle_t *stream_handle,
                                    uint32_t event_id,
                                    uint32_t *event_data,
                                    uint32_t event_data_size,
                                    uint64_t cookie)
{
    struct pw_userdata *udata = (struct pw_userdata *)cookie;

    pw_log_info("[SVA] pal_stream_callback event_id=%u event_data=%p event_data_size=%u",
                event_id, (void *)event_data, event_data_size);

    if (!udata || !event_data) {
        pw_log_warn("[SVA] pal_stream_callback: NULL udata or event_data");
        return 0;
    }

    if (event_data_size < sizeof(struct pal_st_recognition_event)) {
        pw_log_error("[SVA] pal_stream_callback: event_data_size=%u too small for "
                     "pal_st_recognition_event (need %zu) dropping event",
                     event_data_size, sizeof(struct pal_st_recognition_event));
        return 0;
    }

    struct pal_st_phrase_recognition_event *phrase_event =
        (struct pal_st_phrase_recognition_event *)((void *)event_data);
    struct pal_st_recognition_event *event = &phrase_event->common;

    if (event->status == PAL_RECOGNITION_STATUS_ABORT) {
        pw_log_warn("[SVA] pal_stream_callback: recognition aborted by PAL "
                    "(status=PAL_RECOGNITION_STATUS_ABORT)  not a detection");
        return 0;
    }

    /* Extract confidence from phrase_extras[] */
    uint32_t conf = 0;

    if (event->type == PAL_SOUND_MODEL_TYPE_KEYPHRASE &&
        event_data_size >= sizeof(struct pal_st_phrase_recognition_event) &&
        phrase_event->num_phrases > 0 &&
        phrase_event->num_phrases <= PAL_SOUND_TRIGGER_MAX_PHRASES) {
        conf = phrase_event->phrase_extras[0].confidence_level;
    }

    pw_log_info("[SVA] keyword detected: confidence=%u%% capture_available=%s "
                "capture_delay_ms=%d capture_preamble_ms=%d data_size=%u sr=%u ch=%u",
                conf, event->capture_available ? "true" : "false",
                event->capture_delay_ms, event->capture_preamble_ms,
                event->data_size, event->media_config.sample_rate,
                event->media_config.ch_info.channels);

    uint64_t kw_start_ms = 0, kw_end_ms = 0;
    sva_parse_detection_timing(event, event_data_size, &kw_start_ms, &kw_end_ms);

    struct sva_detection_payload payload = {
        .stream_handle       = stream_handle,
        .confidence           = conf,
        .capture_delay_ms     = event->capture_delay_ms,
        .capture_preamble_ms  = event->capture_preamble_ms,
        .capture_available    = event->capture_available,
        .kw_start_ms          = kw_start_ms,
        .kw_end_ms            = kw_end_ms,
    };

    int expected = __atomic_load_n(&udata->udata_refcount, __ATOMIC_ACQUIRE);
    do {
        if (expected <= 0 || udata->destroying)
            return 0;
    } while (!__atomic_compare_exchange_n(&udata->udata_refcount, &expected, expected + 1,
                                          false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));

    int rc = pw_loop_invoke(pw_context_get_main_loop(udata->context),
                            sva_handle_detection_on_loop, 0,
                            &payload, sizeof(payload), false, udata);
    if (rc < 0) {
        pw_log_error("[SVA] failed to schedule detection handling: %s", spa_strerror(rc));
        sva_udata_unref(udata); /* callback will never run, release now */
    }

    return 0;
}

static int sva_set_recognition_config(struct pw_userdata *udata)
{
    uint32_t num_phrases = 1;
    uint32_t opaque_size = sizeof(struct st_param_header) +
                        sizeof(struct st_confidence_levels_info_v2) +
                        sizeof(struct st_param_header) +
                        sizeof(struct st_hist_buffer_info);
    uint32_t rc_config_size = sizeof(struct pal_st_recognition_config) + opaque_size;

    pal_param_payload *rec_payload = calloc(1, sizeof(pal_param_payload) + rc_config_size);
    if (!rec_payload) return -ENOMEM;

    rec_payload->payload_size = sizeof(pal_param_payload) + rc_config_size;
    struct pal_st_recognition_config *rec_cfg =
        (struct pal_st_recognition_config *)rec_payload->payload;

    rec_cfg->capture_handle    = 0;
    rec_cfg->capture_device    = PAL_DEVICE_IN_HANDSET_VA_MIC;
    rec_cfg->capture_requested = udata->sva_cfg.lab_enabled ? 1 : 0;
    rec_cfg->num_phrases       = num_phrases;
    rec_cfg->data_size         = opaque_size;
    rec_cfg->data_offset       = sizeof(struct pal_st_recognition_config);
    rec_cfg->callback          = NULL;
    rec_cfg->cookie            = (uint8_t *)udata;
    rec_cfg->phrases[0].id               = SVA_PHRASE_ID;
    rec_cfg->phrases[0].recognition_modes = PAL_RECOGNITION_MODE_VOICE_TRIGGER;
    rec_cfg->phrases[0].confidence_level  = udata->sva_cfg.confidence_level;
    rec_cfg->phrases[0].num_levels        = 0;

    uint8_t *payload_ptr = (uint8_t *)rec_cfg + rec_cfg->data_offset;
    struct st_param_header *hdr = (struct st_param_header *)payload_ptr;
    hdr->key_id       = ST_PARAM_KEY_CONFIDENCE_LEVELS;
    hdr->payload_size = sizeof(struct st_confidence_levels_info_v2);
    payload_ptr += sizeof(struct st_param_header);

    struct st_confidence_levels_info_v2 *conf_info =
        (struct st_confidence_levels_info_v2 *)payload_ptr;
    conf_info->version          = ST_CONFIG_VERSION_V2;
    conf_info->num_sound_models = SVA_NUM_SOUND_MODELS;
    conf_info->conf_levels[0].sm_id = ST_SM_ID_SVA_F_STAGE_GMM;
    conf_info->conf_levels[0].num_kw_levels = num_phrases;
    conf_info->conf_levels[0].kw_levels[0].kw_level = (int32_t)udata->sva_cfg.confidence_level;
    conf_info->conf_levels[0].kw_levels[0].num_user_levels = 0;
    conf_info->conf_levels[1].sm_id = ST_SM_ID_SVA_S_STAGE_PDK;
    conf_info->conf_levels[1].num_kw_levels = num_phrases;
    conf_info->conf_levels[1].kw_levels[0].kw_level = SVA_PDK_CONFIDENCE_LEVEL;
    conf_info->conf_levels[1].kw_levels[0].num_user_levels = 0;
    conf_info->conf_levels[2].sm_id = ST_SM_ID_SVA_S_STAGE_USER;
    conf_info->conf_levels[2].num_kw_levels = num_phrases;
    conf_info->conf_levels[2].kw_levels[0].kw_level = 0;
    conf_info->conf_levels[2].kw_levels[0].num_user_levels = 0;
    payload_ptr += sizeof(struct st_confidence_levels_info_v2);

    hdr = (struct st_param_header *)payload_ptr;
    hdr->key_id       = ST_PARAM_KEY_HISTORY_BUFFER_CONFIG;
    hdr->payload_size = sizeof(struct st_hist_buffer_info);
    payload_ptr += sizeof(struct st_param_header);
    struct st_hist_buffer_info *hist = (struct st_hist_buffer_info *)payload_ptr;
    hist->version                   = ST_CONFIG_VERSION_V2;

    hist->hist_buffer_duration_msec = SVA_HIST_BUFFER_DURATION_MSEC;
    hist->pre_roll_duration_msec    = SVA_PREROLL_DURATION_MSEC;

    int rc = pal_stream_set_param(udata->sva_pal_handle,
                                PAL_PARAM_ID_RECOGNITION_CONFIG, rec_payload);
    free(rec_payload);
    return rc;
}

/* sva_load_sound_model() Open PAL + Load Keyphrase Model*/
static int sva_load_sound_model(struct pw_userdata *udata)
{
    int rc = 0;
    struct stat st;
    FILE *fp = NULL;

    /* 1. Read model binary from filesystem */
    if (stat(udata->sva_cfg.model_path, &st) != 0) {
        pw_log_error("SVA: Cannot stat model: %s (%m)", udata->sva_cfg.model_path);
        return -errno;
    }

    if (st.st_size <= 0 || (uint64_t)st.st_size > SVA_MODEL_MAX_SIZE) {
        pw_log_error("SVA: model %s has invalid size %lld (max %u bytes)",
                    udata->sva_cfg.model_path, (long long)st.st_size, SVA_MODEL_MAX_SIZE);
        return -EINVAL;
    }

    udata->sva_cfg.model_size = (uint32_t)st.st_size;

    if (udata->sva_cfg.model_data) {
        free(udata->sva_cfg.model_data);
        udata->sva_cfg.model_data = NULL;
    }

    udata->sva_cfg.model_data = calloc(1, udata->sva_cfg.model_size);
    if (!udata->sva_cfg.model_data) return -ENOMEM;

    fp = fopen(udata->sva_cfg.model_path, "rb");
    if (!fp) {
        free(udata->sva_cfg.model_data);
        udata->sva_cfg.model_data = NULL;
        return -errno;
    }

    if (fread(udata->sva_cfg.model_data, 1, udata->sva_cfg.model_size, fp)
        != udata->sva_cfg.model_size) {
        pw_log_error("SVA: Short read on model file");
        fclose(fp);
        free(udata->sva_cfg.model_data);
        udata->sva_cfg.model_data = NULL;
        return -EIO;
    }
    fclose(fp);

    /* 2. Open PAL Stream WITH callback for detection events */

    if (udata->stream_attributes) {
        free(udata->stream_attributes);
        udata->stream_attributes = NULL;
    }
    udata->stream_attributes = calloc(1, sizeof(struct pal_stream_attributes));
    if (udata->stream_attributes == NULL) {
        pw_log_error("SVA: failed to allocate stream attributes: %m");
        return -ENOMEM;
    }
    struct pal_stream_attributes *stream_attr = udata->stream_attributes;
    memset(stream_attr, 0, sizeof(*stream_attr));
    stream_attr->type                                = PAL_STREAM_VOICE_UI;
    stream_attr->info.voice_rec_info.version         = 1;
    stream_attr->flags                               = 0;
    stream_attr->direction                           = PAL_AUDIO_INPUT;
    stream_attr->in_media_config.sample_rate         = udata->sva_cfg.sample_rate ? udata->sva_cfg.sample_rate : SVA_SAMPLE_RATE;
    stream_attr->in_media_config.bit_width           = SVA_BIT_WIDTH;
    stream_attr->in_media_config.aud_fmt_id          = PAL_AUDIO_FMT_PCM_S16_LE;
    stream_attr->in_media_config.ch_info.channels    = udata->sva_cfg.channels ? udata->sva_cfg.channels : SVA_CHANNELS;
    stream_attr->in_media_config.ch_info.ch_map[0]   = PAL_CHMAP_CHANNEL_FL;

    /* Build pal_device fresh */
    if (udata->pal_device) {
        free(udata->pal_device);
        udata->pal_device = NULL;
    }
    udata->no_of_devices = 1;
    udata->pal_device = calloc(1, sizeof(struct pal_device));
    if (udata->pal_device == NULL) {
        pw_log_error("SVA: failed to allocate PAL device: %m");
        free(udata->stream_attributes);
        udata->stream_attributes = NULL;
        return -ENOMEM;
    }
    memset(udata->pal_device, 0, sizeof(struct pal_device));
    udata->pal_device->id                      = PAL_DEVICE_IN_HANDSET_VA_MIC;
    udata->pal_device->config.sample_rate      = SVA_SAMPLE_RATE;
    udata->pal_device->config.bit_width        = SVA_BIT_WIDTH;
    udata->pal_device->config.ch_info.channels = SVA_CHANNELS;
    udata->pal_device->config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
    udata->pal_device->config.aud_fmt_id       = PAL_AUDIO_FMT_PCM_S16_LE;

    rc = pal_stream_open(stream_attr, udata->no_of_devices, udata->pal_device,
                        0, NULL,
                        sva_pal_stream_callback, (uint64_t)udata,
                        &udata->sva_pal_handle);
    if (rc != 0 || !udata->sva_pal_handle) {
        pw_log_error("SVA: pal_stream_open FAILED rc=%d", rc);
        return rc ? rc : -EIO;
    }

    /* 3. Build pal_st_phrase_sound_model (KEYPHRASE type) */
    size_t sm_hdr_size = sizeof(struct pal_st_phrase_sound_model);
    pal_param_payload *sound_model_payload = calloc(1,
        sizeof(pal_param_payload) + sm_hdr_size + udata->sva_cfg.model_size);
    if (!sound_model_payload) {
        pal_stream_close(udata->sva_pal_handle);
        udata->sva_pal_handle = NULL;
        return -ENOMEM;
    }
    /* payload_size = content only (not including pal_param_payload header) */
    sound_model_payload->payload_size = (uint32_t)(sm_hdr_size + udata->sva_cfg.model_size);
    struct pal_st_phrase_sound_model *phrase_sm =
        (struct pal_st_phrase_sound_model *)sound_model_payload->payload;
    struct pal_st_sound_model *common_sm = &phrase_sm->common;
    common_sm->type        = PAL_SOUND_MODEL_TYPE_KEYPHRASE;
    common_sm->data_size   = udata->sva_cfg.model_size;
    common_sm->data_offset = (uint32_t)sm_hdr_size;
    /* HeySnapdragon vendor UUID */
    common_sm->vendor_uuid.timeLow          = 0x68ab2d40;
    common_sm->vendor_uuid.timeMid          = 0xe860;
    common_sm->vendor_uuid.timeHiAndVersion = 0x11e3;
    common_sm->vendor_uuid.clockSeq         = 0x95ef;
    common_sm->vendor_uuid.node[0] = 0x00;
    common_sm->vendor_uuid.node[1] = 0x02;
    common_sm->vendor_uuid.node[2] = 0xa5;
    common_sm->vendor_uuid.node[3] = 0xd5;
    common_sm->vendor_uuid.node[4] = 0xc5;
    common_sm->vendor_uuid.node[5] = 0x1b;
    /* Configure the keyphrase entry expected by the sound model. */
    phrase_sm->num_phrases = 1;
    phrase_sm->phrases[0].id               = SVA_PHRASE_ID;
    phrase_sm->phrases[0].recognition_mode = PAL_RECOGNITION_MODE_VOICE_TRIGGER;
    phrase_sm->phrases[0].num_users        = 0;
    /* Copy .uim binary after header */
    memcpy((uint8_t *)phrase_sm + sm_hdr_size,
        udata->sva_cfg.model_data, udata->sva_cfg.model_size);
    pw_log_info("SVA: LOAD_SOUND_MODEL payload_size=%u sm_hdr=%zu "
                "model=%u phrase_id=%u",
                sound_model_payload->payload_size,
                sm_hdr_size,
                udata->sva_cfg.model_size,
                SVA_PHRASE_ID);
    rc = pal_stream_set_param(udata->sva_pal_handle,
                            PAL_PARAM_ID_LOAD_SOUND_MODEL,
                            (void *)sound_model_payload);
    free(sound_model_payload);

    if (rc != 0) {
        pw_log_error("SVA: LOAD_SOUND_MODEL FAILED rc=%d", rc);
        pal_stream_close(udata->sva_pal_handle);
        udata->sva_pal_handle = NULL;
        return rc;
    }
    pw_log_info("SVA: Sound model LOADED (KEYPHRASE type, %u bytes)", udata->sva_cfg.model_size);
    return 0;
}

int sva_close_stream(struct pw_userdata *udata)
{
    if (udata->lab_thread_valid) {
        pthread_mutex_lock(&udata->lab_mutex);
        udata->lab_drain_epoch++;
        udata->lab_cancel = true;
        pthread_mutex_unlock(&udata->lab_mutex);
        __sync_synchronize();
        if (udata->sva_pal_handle && !udata->sva_pal_stopped) {
            pal_stream_stop(udata->sva_pal_handle);
            udata->sva_pal_stopped = true;
        }
        sva_join_lab_thread(udata, true);
        pthread_mutex_lock(&udata->lab_mutex);
        udata->lab_cancel = false;
        pthread_mutex_unlock(&udata->lab_mutex);
    }
    if (udata->sva_pal_handle) {
        if (!udata->sva_pal_stopped)
            pal_stream_stop(udata->sva_pal_handle);
        pal_stream_close(udata->sva_pal_handle);
        pthread_mutex_lock(&udata->lab_mutex);
        udata->sva_pal_handle = NULL;
        pthread_mutex_unlock(&udata->lab_mutex);
    }
    udata->sva_pal_stopped = false;
    lab_gate_timer_set(udata, false);
    sva_reset_runtime_fields(udata);
    sva_disconnect_active_recorders(udata);
    sva_schedule_snapshot(udata);
    return 0;
}

static int sva_start_recognition(struct pw_userdata *udata)
{
    int rc = sva_load_sound_model(udata);
    if (rc != 0) return rc;
    sva_set_state(udata, SVA_STATE_LOADED);
    rc = sva_set_recognition_config(udata);
    if (rc != 0) { sva_close_stream(udata); sva_set_state(udata, SVA_STATE_IDLE); return rc; }
    rc = pal_stream_start(udata->sva_pal_handle);
    if (rc != 0) { sva_close_stream(udata); sva_set_state(udata, SVA_STATE_IDLE); return rc; }
    udata->sva_pal_stopped = false;
    udata->sva_rt.last_rearm_mono_ms = sva_now_ms();
    sva_set_state(udata, SVA_STATE_ACTIVE);
    pw_log_info("[SVA] Recognition STARTED");
    return 0;
}

int pw_pal_sva_init(struct pw_userdata *udata)
{
    const char *str;

    PW_LOG_TOPIC_INIT(log_topic);

    pw_log_warn("SVA: VoiceUI node initialized");
    udata->sva_state = SVA_STATE_IDLE;
    pthread_mutex_init(&udata->lab_mutex, NULL);
    {
        pthread_condattr_t lab_cond_attr;
        pthread_condattr_init(&lab_cond_attr);
        pthread_condattr_setclock(&lab_cond_attr, CLOCK_MONOTONIC);
        pthread_cond_init(&udata->lab_done_cond, &lab_cond_attr);
        pthread_condattr_destroy(&lab_cond_attr);
    }
    udata->lab_mutex_inited = true;
    udata->lab_gate_timer = pw_loop_add_timer(
        pw_context_get_main_loop(udata->context),
        lab_gate_timer_cb, udata);

    /* Parse SVA config from module args */
    if ((str = pw_properties_get(udata->props, "sva.sound.model.path")) != NULL) {
        int n = snprintf(udata->sva_cfg.model_path, sizeof(udata->sva_cfg.model_path), "%s", str);
        if (n < 0 || (size_t)n >= sizeof(udata->sva_cfg.model_path)) {
            pw_log_error("SVA: sva.sound.model.path too long (max %zu bytes)",
                        sizeof(udata->sva_cfg.model_path) - 1);
            return -ENAMETOOLONG;
        }
    }
    if ((str = pw_properties_get(udata->props, "sva.confidence.level")) != NULL) {
        char *end;
        long v = strtol(str, &end, 10);
        if (*str && *end == '\0' && v >= 0 && v <= 100) {
            udata->sva_cfg.confidence_level = (uint32_t)v;
        } else {
            pw_log_error("SVA: invalid sva.confidence.level module arg '%s', using default", str);
            udata->sva_cfg.confidence_level = SVA_PDK_CONFIDENCE_LEVEL_DEFAULT;
        }
    } else {
        udata->sva_cfg.confidence_level = SVA_PDK_CONFIDENCE_LEVEL_DEFAULT;
    }

    if ((str = pw_properties_get(udata->props, "sva.lab.duration")) != NULL) {
        char *end;
        long v = strtol(str, &end, 10);
        if (*str && *end == '\0' && v > 0 && v <= SVA_LAB_DURATION_MAX_MS) {
            udata->sva_cfg.lab_duration = (uint32_t)v;
        } else {
            pw_log_error("SVA: invalid sva.lab.duration module arg '%s', using default", str);
            udata->sva_cfg.lab_duration = SVA_LAB_DURATION;
        }
    } else {
        udata->sva_cfg.lab_duration = SVA_LAB_DURATION;
    }
    if ((str = pw_properties_get(udata->props, "sva.lab.enabled")) != NULL)
        udata->sva_cfg.lab_enabled = spa_streq(str, "true");
    else
        udata->sva_cfg.lab_enabled = true;
    if ((str = pw_properties_get(udata->props, "sva.mode")) != NULL)
        snprintf(udata->sva_cfg.mode, sizeof(udata->sva_cfg.mode), "%s", str);
    else
        snprintf(udata->sva_cfg.mode, sizeof(udata->sva_cfg.mode), "NLPI");
    udata->sva_cfg.sample_rate = SVA_SAMPLE_RATE;
    udata->sva_cfg.channels    = SVA_CHANNELS;
    udata->sva_cfg.bit_width   = SVA_BIT_WIDTH;
    pw_log_info("SVA config: model=%s confidence=%u mode=%s sr=%u ch=%u",
                udata->sva_cfg.model_path,
                udata->sva_cfg.confidence_level,
                udata->sva_cfg.mode,
                udata->sva_cfg.sample_rate,
                udata->sva_cfg.channels);

    sva_ensure_peer_listener(udata);
    /* Auto-load model if path provided in module args */
    if (udata->sva_state == SVA_STATE_IDLE && udata->sva_cfg.model_path[0] != '\0') {
        int rc = sva_start_recognition(udata);
        if (rc != 0)
            pw_log_error("SVA: auto recognition start failed rc=%d", rc);
    } else {
        pw_log_warn("SVA: No model path waiting for runtime trigger via pw-voiceui");
    }
    return 0;
}

void pw_pal_sva_destroy(struct pw_userdata *udata)
{
    if (udata->sva_node_listener_added) {
        spa_hook_remove(&udata->sva_node_listener);
        udata->sva_node_listener_added = false;
    }
    if (udata->lab_gate_timer) {
        lab_gate_timer_set(udata, false);
        pw_loop_destroy_source(pw_context_get_main_loop(udata->context),
                               udata->lab_gate_timer);
        udata->lab_gate_timer = NULL;
    }
}

bool pw_pal_sva_delivery_pending(struct pw_userdata *udata)
{
    bool pending;

    if (!udata || !udata->lab_mutex_inited)
        return false;

    pthread_mutex_lock(&udata->lab_mutex);
    pending = udata->sva_rt.lab_delivery_active;
    pthread_mutex_unlock(&udata->lab_mutex);

    return pending;
}

int pw_pal_sva_process(struct pw_userdata *udata, void *dest_buffer,
                        uint32_t max_size, uint32_t *out_size)
{
    uint32_t size = 0;
    bool completed = false;

    pthread_mutex_lock(&udata->lab_mutex);
    if (udata->sva_rt.lab_delivery_active) {
        uint32_t avail = udata->sva_rt.lab_cache_size - udata->sva_rt.lab_delivery_offset;
        uint32_t copy_size = SPA_MIN(max_size, avail);

        if (copy_size > 0) {
            bool is_first_chunk = (udata->sva_rt.lab_delivery_offset == 0);
            memcpy(dest_buffer,
                   udata->sva_rt.lab_cache_data + udata->sva_rt.lab_delivery_offset,
                   copy_size);
            udata->sva_rt.lab_delivery_offset += copy_size;
            size = copy_size;
            if (is_first_chunk)
                pw_log_warn("[SVA] LAB delivery started, first_chunk=%u cache_size=%u",
                            copy_size, udata->sva_rt.lab_cache_size);
        }

        if (udata->sva_rt.lab_cache_valid && !udata->sva_rt.lab_draining &&
            udata->sva_rt.lab_cache_size > 0 &&
            udata->sva_rt.lab_delivery_offset >= udata->sva_rt.lab_cache_size) {
            udata->sva_rt.lab_delivery_active = false;
            snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "complete");
            pw_log_warn("[SVA] LAB delivery complete=%u", udata->sva_rt.lab_delivery_offset);
            completed = true;
        }
    }
    pthread_mutex_unlock(&udata->lab_mutex);

    *out_size = size;

    if (completed) {
        sva_schedule_snapshot(udata);
        return 1;
    }
    return 0;
}

void pw_pal_sva_stream_drained(struct pw_userdata *udata)
{
    sva_disconnect_active_recorders(udata);
    if (!sva_has_active_listener(udata))
        pw_stream_set_active(udata->stream, false);
}

void pw_pal_sva_stream_state_changed(struct pw_userdata *udata,
                                      enum pw_stream_state old, enum pw_stream_state state)
{
    (void)old;

    sva_ensure_peer_listener(udata);

    switch (state) {
    case PW_STREAM_STATE_ERROR:
        pw_log_error("[SVA] stream error, releasing PAL resources");
        sva_close_stream(udata);
        sva_set_state(udata, SVA_STATE_IDLE);
        break;
    case PW_STREAM_STATE_UNCONNECTED:
        pw_log_info("[SVA] stream unconnected (client detached); keeping PAL armed");
        break;
    case PW_STREAM_STATE_PAUSED: {
        bool was_delivering = false;
        pthread_mutex_lock(&udata->lab_mutex);
        if (udata->sva_rt.lab_delivery_active) {
            udata->sva_rt.lab_delivery_active = false;
            udata->sva_rt.lab_delivery_offset = 0;
            was_delivering = true;
        }
        udata->sva_rt.lab_acquire_pending = false;
        pthread_mutex_unlock(&udata->lab_mutex);
        lab_gate_timer_set(udata, false);
        if (was_delivering) {
            pw_log_warn("[SVA] consumer disconnected mid-delivery; delivery cancelled, cache preserved");
            sva_schedule_snapshot(udata);
        }
        break;
    }
    case PW_STREAM_STATE_STREAMING:
        sva_ensure_peer_listener(udata);
        sva_schedule_snapshot(udata);
        break;
    default:
        break;
    }
}

void pw_pal_sva_consumer_linked(struct pw_userdata *udata, struct pw_impl_node *peer_node)
{
    bool is_listener;
    bool already_delivered_or_delivering;

    if (!sva_peer_is_linked_consumer(udata, peer_node)) {
        pw_log_debug("[SVA] peer added: %p is not a linked consumer, ignoring",
                     (void *)peer_node);
        return;
    }

    is_listener = is_voiceui_listener(peer_node);

    pw_log_warn("[SVA] peer added: is_listener=%s", is_listener ? "true" : "false");

    if (is_listener) {
        pw_stream_set_active(udata->stream, true);
        return;
    }

    pthread_mutex_lock(&udata->lab_mutex);
    already_delivered_or_delivering = udata->sva_rt.lab_delivery_active ||
        (udata->sva_rt.lab_cache_valid && udata->sva_rt.lab_cache_size > 0 &&
         udata->sva_rt.lab_delivery_offset >= udata->sva_rt.lab_cache_size);
    pthread_mutex_unlock(&udata->lab_mutex);

    if (!already_delivered_or_delivering && peer_node) {
        pw_log_info("[SVA] Holding inactive recorder node %p pending LAB gate", (void *)peer_node);
        pw_impl_node_set_active(peer_node, false);
    }
}

void pw_pal_sva_consumer_unlinked(struct pw_userdata *udata, struct pw_impl_node *peer_node)
{
    (void)udata;
    (void)peer_node;
}

int pw_pal_sva_set_param(struct pw_userdata *udata, const char *key, const char *val)
{
    if (!udata || !key || !val)
        return -EINVAL;

    if (spa_streq(key, "sva.sound.model.path") || spa_streq(key, "sva.model.path")) {
        char new_path[sizeof(udata->sva_cfg.model_path)];
        int n = snprintf(new_path, sizeof(new_path), "%s", val);
        if (n < 0 || (size_t)n >= sizeof(new_path)) {
            pw_log_error("SVA: model path too long (max=%zu), ignoring: %s",
                         sizeof(new_path) - 1, val);
            return -ENAMETOOLONG;
        }
        memcpy(udata->sva_cfg.model_path, new_path, (size_t)n + 1);

        if (udata->sva_cfg.model_path[0] != '\0') {
            if (udata->sva_state != SVA_STATE_IDLE) {
                pw_log_warn("SVA: new model path received while active (state=%d); releasing session",
                            udata->sva_state);
                sva_close_stream(udata);
                sva_set_state(udata, SVA_STATE_IDLE);
            }
            if (udata->sva_state == SVA_STATE_IDLE) {
                int rc = sva_start_recognition(udata);
                if (rc != 0)
                    pw_log_error("SVA: recognition start failed rc=%d", rc);
            }
        }
        return 0;
    }

    if (spa_streq(key, "sva.confidence.level")) {
        char *end;
        long v = strtol(val, &end, 10);
        if (*val && *end == '\0' && v >= 0 && v <= 100)
            udata->sva_cfg.confidence_level = (uint32_t)v;
        else
            pw_log_error("SVA: invalid confidence level: %s", val);
        return 0;
    }

    if (spa_streq(key, "sva.lab.duration")) {
        char *end;
        long v = strtol(val, &end, 10);
        if (*val && *end == '\0' && v > 0 && v <= SVA_LAB_DURATION_MAX_MS) {
            bool changed;
            pthread_mutex_lock(&udata->lab_mutex);
            changed = udata->sva_cfg.lab_duration != (uint32_t)v;
            udata->sva_cfg.lab_duration = (uint32_t)v;
            pthread_mutex_unlock(&udata->lab_mutex);
            if (changed && udata->sva_pal_handle &&
                (udata->sva_state == SVA_STATE_ACTIVE || udata->sva_state == SVA_STATE_DETECTED)) {
                pw_log_info("SVA: updating PAL recognition config with new LAB duration %u ms",
                            udata->sva_cfg.lab_duration);
                sva_set_recognition_config(udata);
            }
        } else {
            pw_log_error("SVA: invalid LAB duration");
        }
        return 0;
    }

    if (spa_streq(key, "sva.lab.enabled")) {
        udata->sva_cfg.lab_enabled = spa_streq(val, "true");
        return 0;
    }

    if (spa_streq(key, "sva.mode")) {
        snprintf(udata->sva_cfg.mode, sizeof(udata->sva_cfg.mode), "%s", val);
        return 0;
    }

    if (spa_streq(key, "sva.reset")) {
        if (!spa_streq(val, "true"))
            return 0;
        lab_gate_timer_set(udata, false);
        sva_reset_runtime_fields(udata);
        pthread_mutex_lock(&udata->lab_mutex);
        udata->sva_cfg.lab_duration = SVA_LAB_DURATION; /* default 2000 ms */
        pthread_mutex_unlock(&udata->lab_mutex);

        if (udata->sva_state == SVA_STATE_IDLE || udata->sva_pal_handle == NULL) {
            pw_log_info("SVA: sva.reset requested but already IDLE; ignoring");
            return 0;
        }
        pw_log_warn("SVA: sva.reset requested -- releasing PAL resources");
        sva_close_stream(udata);
        udata->sva_cfg.model_path[0] = '\0';
        sva_set_state(udata, SVA_STATE_IDLE);
        return 0;
    }

    if (spa_streq(key, "sva.restart")) {
        if (!spa_streq(val, "true"))
            return 0;
        if (udata->sva_pal_handle &&
            (udata->sva_state == SVA_STATE_DETECTED || udata->sva_state == SVA_STATE_ACTIVE)) {
            pw_log_warn("SVA: sva.restart requested -- restarting recognition");

            if (udata->lab_thread_valid) {
                pthread_mutex_lock(&udata->lab_mutex);
                udata->lab_drain_epoch++;
                udata->lab_cancel = true;
                pthread_mutex_unlock(&udata->lab_mutex);
                __sync_synchronize();
            }

            if (udata->sva_pal_handle && !udata->sva_pal_stopped) {
                pal_stream_stop(udata->sva_pal_handle);
                udata->sva_pal_stopped = true;
            }
            if (udata->lab_thread_valid) {
                sva_join_lab_thread(udata, true);
                pthread_mutex_lock(&udata->lab_mutex);
                udata->lab_cancel = false;
                pthread_mutex_unlock(&udata->lab_mutex);
            }
            lab_gate_timer_set(udata, false);
            sva_reset_runtime_fields(udata);
            sva_set_active_recorders(udata, true);
            if (!udata->sva_pal_handle) {
                pw_log_error("SVA: sva.restart aborted -- PAL stream handle was abandoned");
                udata->sva_cfg.model_path[0] = '\0';
                sva_set_state(udata, SVA_STATE_IDLE);
            } else {
                int rc = sva_set_recognition_config(udata);
                if (rc == 0)
                    rc = pal_stream_start(udata->sva_pal_handle);
                if (rc == 0) {
                    udata->sva_pal_stopped = false;
                    udata->sva_rt.last_rearm_mono_ms = sva_now_ms();
                    sva_set_state(udata, SVA_STATE_ACTIVE);
                } else {
                    pw_log_error("SVA: sva.restart FAILED rc=%d", rc);
                    sva_close_stream(udata);
                    sva_set_state(udata, SVA_STATE_IDLE);
                }
            }
        } else {
            pw_log_warn("SVA: sva.restart requested but no model loaded (state=%d); ignoring",
                        udata->sva_state);
        }
        return 0;
    }

    if (spa_streq(key, "sva.lab.acquire")) {
        if (!spa_streq(val, "true"))
            return 0;
        sva_lab_acquire_start(udata);
        return 0;
    }

    return 0;
}
