/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/* Shared layout between pw-pal-plugin.c and pw-pal-sva.c.
 *
 * This header is intentionally NOT the public SVA API (see pw-pal-sva.h for
 * that) -- it exists only because both translation units need the full
 * `struct pw_userdata` layout and a couple of small cross-TU helpers that
 * aren't part of the SVA subsystem's external contract.
 */

#ifndef PW_PAL_PLUGIN_H
#define PW_PAL_PLUGIN_H

#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#include <spa/utils/hook.h>
#include <spa/node/node.h>
#include <spa/param/props.h>
#include <spa/param/audio/raw.h>
#include <spa/param/audio/format.h>
#include <pipewire/impl.h>
#include <PalApi.h>
#include <PalDefs.h>

#define MAX_NAME_LENGTH 20
#define MAX_DEVICES 4

#define SVA_SOURCE_BUF_SIZE 512
#define SVA_SOURCE_BUF_COUNT 8
#define SVA_BIT_WIDTH 16
#define SVA_SAMPLE_RATE 16000
#define SVA_CHANNELS 1
#define SVA_LAB_DURATION 2000
#define SVA_FRAME_SIZE_BYTES 2
#define SVA_PHRASE_ID 1
#define SVA_NUM_SOUND_MODELS 3
#define SVA_PDK_CONFIDENCE_LEVEL 40
#define SVA_PDK_CONFIDENCE_LEVEL_DEFAULT 60
#define SVA_HIST_BUFFER_DURATION_MSEC 1750
#define SVA_PREROLL_DURATION_MSEC 250
#define SVA_LAB_DRAIN_MARGIN_MS 500
#define SVA_LAB_DURATION_MAX_MS 30000
#define SVA_LAB_JOIN_TIMEOUT_MS 100
#define SVA_LAB_RECORDER_GRACE_MS 300   // max time to hold the delivery gate
                                        // waiting for a late-linking recorder
#define SVA_LAB_RECORDER_SETTLE_MS 150  // once the first recorder links, hold a
                                        // little longer so other clients joining
                                        // at ~the same time don't miss the head
                                        // of the buffer
#define SVA_LAB_GATE_POLL_MS 20
#define ST_CONFIG_VERSION_V2 0x2
#define SVA_MODEL_MAX_SIZE (32u * 1024u * 1024u)

enum sva_state{
        SVA_STATE_IDLE = 0,
        SVA_STATE_LOADED,
        SVA_STATE_ACTIVE,
        SVA_STATE_DETECTED,
};

struct sva_config {
    char model_path[256];       // sva.sound.model.path
    uint8_t *model_data;        // loaded binary (malloc'd)
    uint32_t model_size;        // computed from stat()
    uint32_t confidence_level;  // sva.confidence.level (0-100)
    uint32_t lab_duration;      // sva.lab.duration (ms, default 2000)
    bool lab_enabled;           // sva.lab.enabled (default true)
    char mode[8];               // sva.mode ("LPI" / "NLPI")
    uint32_t sample_rate;       // fixed SVA capture sample rate
    uint32_t channels;          // fixed SVA capture channel count
    uint32_t bit_width;         // fixed SVA capture bit width
};

struct sva_runtime {
      uint32_t detection_confidence;  // from detection event
      int32_t capture_delay_ms;       // signed, from pal_st_recognition_event
      int32_t capture_preamble_ms;
      bool capture_available;
      uint64_t kw_start_ms;           // keyword start offset, from ST_PARAM_KEY_KEYWORD_INDICES
      uint64_t kw_end_ms;             // keyword end offset, from ST_PARAM_KEY_KEYWORD_INDICES
      bool lab_draining;              // true while draining LAB buffer post-detection
      uint32_t lab_bytes_read;        // bytes drained so far
      uint32_t lab_bytes_total;       // target bytes = lab_duration worth of PCM
      char lab_event[16];             // one-shot transient ("complete"/"error"/"busy"),
                                       // cleared by sva_publish_snapshot_on_loop()
      uint64_t last_detect_mono_ms;   // CLOCK_MONOTONIC stamp of most recent detection
      uint64_t last_rearm_mono_ms;    // CLOCK_MONOTONIC stamp PAL's history buffer was
                                      // last reset empty (start/restart/reload)

      /* Single-slot LAB cache, overwritten by each new completed detection. */
      uint8_t *lab_cache_data;        // malloc'd, sized to lab_bytes_total
      uint32_t lab_cache_capacity;    // current allocation size
      uint32_t lab_cache_size;        // valid bytes produced so far for the latest
                                       // generation; grows live while lab_draining
      uint32_t lab_cache_generation;  // incremented once per detection cycle, at
                                       // the start of that cycle's drain
      bool lab_cache_valid;           // true once at least one chunk of the current
                                       // generation has been cached
      bool lab_delivery_active;       // true while feeding a client from the cache
      uint32_t lab_delivery_offset;   // bytes of the cache already delivered
      bool lab_acquire_pending;       // true while the delivery gate timer is
                                       // waiting for a recorder to link/settle
      uint64_t lab_delivery_started_mono_ms; // CLOCK_MONOTONIC stamp lab_delivery_active
                                              // (or the current gate cycle) was last
                                              // started
      uint64_t lab_first_recorder_seen_mono_ms; // CLOCK_MONOTONIC stamp the first
                                                 // recorder was seen linked for the
                                                 // current delivery; 0 = not seen yet
};

struct pw_userdata {
    struct pw_context *context;

    struct pw_properties *props;

    struct pw_impl_module *module;

    struct spa_hook module_listener;

    struct pw_core *core;
    struct spa_hook core_proxy_listener;
    struct spa_hook core_listener;

    struct pw_properties *stream_props;
    struct pw_stream *stream;
    struct spa_hook stream_listener;
    struct spa_hook sva_node_listener;
    bool sva_node_listener_added;
    struct spa_audio_info_raw info;
    uint32_t frame_size;
    struct spa_audio_info format;

    unsigned int do_disconnect:1;

    pal_stream_handle_t *stream_handle;
    struct pal_device *pal_device;
    struct pal_stream_attributes *stream_attributes;
    bool isplayback;
    pal_stream_type_t stream_type;
    pal_device_id_t pal_device_id[MAX_DEVICES];
    uint32_t no_of_devices;
    bool is_offload;

    pal_audio_fmt_t  codec_aud_fmt_id;
    uint32_t         codec_spa_subtype;
    uint32_t         codec_sample_rate;
    uint32_t         codec_channels;
    uint32_t         codec_bit_rate;
    uint32_t         codec_aac_audio_object_type;

    size_t source_buf_size;
    size_t source_buf_count;
    size_t sink_buf_size;
    size_t sink_buf_count;
    bool pal_ready;
    bool pal_wait_logged;

    struct spa_source *jack_src;
    int jack_fd;
    char jack_name[MAX_NAME_LENGTH];

    /* playback starter thread */
    pthread_t       starter_thread;
    volatile bool   stream_ready;     /* set true once pal_stream_start returns */
    volatile bool   stop_requested;   /* set true when stream must stop */

    /* capture reader thread */
    pthread_t       reader_thread;
    bool            reader_running;
    uint8_t        *ring_buf;
    uint32_t        ring_size;      /* must be power-of-two */
    uint32_t        ring_write;     /* written by reader thread */
    uint32_t        ring_read;      /* read   by RT process()  */
    pthread_mutex_t ring_mutex;
    pthread_cond_t  ring_cond;

    bool is_sva;
    enum sva_state sva_state;
    pal_stream_handle_t *sva_pal_handle;
    bool sva_pal_stopped;
    struct sva_config sva_cfg;
    struct sva_runtime sva_rt;

    struct pw_impl_node *impl_node;
    struct spa_hook_list hooks;
    struct spa_interface node_iface;
    uint32_t props_serial;
    struct pw_impl_metadata *sva_metadata;
    uint32_t sva_node_id;

    /* FNN+ DOA polling via metadata */
    struct pw_impl_metadata *doa_metadata;
    struct spa_hook          doa_ctrl_listener;
    struct spa_source       *doa_timer;
    uint32_t                 doa_poll_interval_ms;

    /* LAB delivery gate timer: polls for a linked recorder + settle window
     * before flipping lab_delivery_active, modeled on doa_timer. */
    struct spa_source       *lab_gate_timer;

    /* LAB drain thread: one spawned per detection cycle, owns the blocking
     * pal_stream_read() loop so it never runs on the main/process loop. */
    pthread_t       lab_thread;
    bool            lab_thread_valid;
    pthread_mutex_t lab_mutex;   /* guards sva_rt.lab_* fields shared with it */
    bool            lab_mutex_inited;
    pthread_cond_t  lab_done_cond;
    uint32_t        lab_thread_generation;
    uint32_t        lab_done_generation;
    volatile bool   lab_cancel;
    uint32_t        lab_drain_epoch;
    volatile bool   destroying;
    int             udata_refcount;
};

/* Cross-TU helpers that are glue, not part of the SVA subsystem's public
 * contract (see pw-pal-sva.h for that). Both are dispatchers: each decides
 * whether to run the SVA or the generic PAL-stream-handling path. */
int close_pal_stream(struct pw_userdata *udata);   /* defined in pw-pal-plugin.c */
int sva_close_stream(struct pw_userdata *udata);   /* defined in pw-pal-sva.c */
void sva_udata_ref(struct pw_userdata *udata);     /* defined in pw-pal-sva.c */
void sva_udata_unref(struct pw_userdata *udata);   /* defined in pw-pal-sva.c */

#endif /* PW_PAL_PLUGIN_H */
