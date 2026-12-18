/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <inttypes.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <signal.h>
#include <limits.h>
#include <math.h>
#include <time.h>
#include <ctype.h>
#include <dirent.h>
#include <linux/input.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>
#include <spa/utils/json.h>
#include <spa/utils/ringbuffer.h>
#include <spa/debug/types.h>
#include <spa/pod/builder.h>
#include <spa/pod/parser.h>
#include <spa/node/node.h>
#include <spa/node/utils.h>
#include <spa/node/keys.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/raw.h>
#include <spa/param/buffers.h>
#include <spa/param/audio/compressed.h>
#include <pipewire/impl.h>
#include <pipewire/i18n.h>
#include <PalApi.h>
#include <PalDefs.h>
#include "fnn_plus_calibration_api_fvxv.h"
#include <agm/agm_api.h>
#include <pthread.h>
#include "SoundTriggerUtils.h"


#define LOG_TAG "pw-pal-plugin"

#define BITS_PER_BYTE 8
#define NUM_BYTES ((SW_MAX + BITS_PER_BYTE) / BITS_PER_BYTE)
#define BIT_VALUE(bit, array) \
    ((array[(bit) / BITS_PER_BYTE] >> ((bit) % BITS_PER_BYTE)) & 1)

PW_LOG_TOPIC_STATIC(log_topic, "log:" LOG_TAG);
#define PW_LOG_TOPIC_DEFAULT log_topic

#define PW_DEFAULT_SAMPLE_FORMAT "S16"
#define PW_DEFAULT_SAMPLE_RATE 48000
#define PW_DEFAULT_SAMPLE_CHANNELS 2
#define PW_DEFAULT_SAMPLE_POSITION "[ FL FR ]"
#define PW_DEFAULT_BUFFER_DURATION_MS 25
#define DOA_POLL_INTERVAL_MS 100
#define WORD_LENGTH 7
#define PW_LOW_LATENCY_BUFFER_DURATION_MS 5
#define PW_DEEP_BUFFER_BUFFER_DURATION_MS 20
#define MAX_NAME_LENGTH 20
#define DEV_INPUT_DIR "/dev/input"
#define FILE_PREFIX "event"
#define MAX_DEVICES 4
#define PW_DEFAULT_CAPTURE_QUANTUM_FRAMES 1024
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
#define SVA_LAB_RECORDER_GRACE_MS 300   // max time to hold delivery at offset 0
                                        // waiting for a late-linking recorder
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
      uint32_t lab_cache_size;        // valid bytes for the latest cached LAB
      uint32_t lab_cache_generation;  // incremented each time a new LAB finishes caching
      bool lab_cache_valid;           // true once a complete LAB has been cached
      bool lab_delivery_active;       // true while feeding a client from the cache
      uint32_t lab_delivery_offset;   // bytes of the cache already delivered
      uint64_t lab_delivery_started_mono_ms; // CLOCK_MONOTONIC stamp lab_delivery_active
                                              // was last set true
};

static uint64_t sva_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}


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


static void sva_set_state(struct pw_userdata *udata, enum sva_state next_state);
static void sva_emit_props_changed(struct pw_userdata *udata);
static void sva_udata_ref(struct pw_userdata *udata);
static void sva_udata_unref(struct pw_userdata *udata);
static bool sva_is_lab_cancelled(struct pw_userdata *udata);
static struct pw_impl_node *sva_resolve_node(struct pw_userdata *udata);

static void pw_pal_normalize_aac_config(struct pw_userdata *udata)
{
    if (udata->codec_aud_fmt_id == PAL_AUDIO_FMT_AAC_ADTS &&
        udata->codec_aac_audio_object_type == 0)
        udata->codec_aac_audio_object_type = 2;
}

static uint32_t pw_pal_aac_object_type_from_codec_data(const char *codec_data)
{
    uint8_t bytes[4] = { 0 };
    uint32_t byte_count = 0;
    uint32_t value;
    const char *cursor = codec_data;

    while (cursor != NULL && *cursor != '\0' && byte_count < SPA_N_ELEMENTS(bytes)) {
        char hex[3];

        while (*cursor != '\0' && !isxdigit((unsigned char)*cursor))
            cursor++;
        if (!isxdigit((unsigned char)cursor[0]) ||
            !isxdigit((unsigned char)cursor[1]))
            break;
        hex[0] = cursor[0];
        hex[1] = cursor[1];
        hex[2] = '\0';
        bytes[byte_count++] = (uint8_t)strtoul(hex, NULL, 16);
        cursor += 2;
    }
    if (byte_count == 0)
        return 0;

    value = bytes[0] >> 3;
    if (value == 31 && byte_count >= 2)
        value = 32 + (((bytes[0] & 0x07) << 3) | (bytes[1] >> 5));
    return value;
}

static bool pw_pal_is_aac_offload(const struct pw_userdata *udata)
{
    return udata->is_offload &&
        (udata->codec_aud_fmt_id == PAL_AUDIO_FMT_AAC ||
         udata->codec_aud_fmt_id == PAL_AUDIO_FMT_AAC_ADTS);
}

static void pw_pal_apply_offload_codec(struct pw_userdata *udata,
        const char *codec, pal_audio_fmt_t pal_format, uint32_t spa_subtype,
        uint32_t rate, uint32_t channels, uint32_t bitrate)
{
    udata->codec_aud_fmt_id = pal_format;
    udata->codec_spa_subtype = spa_subtype;
    if (rate > 0)
        udata->codec_sample_rate = rate;
    if (channels > 0)
        udata->codec_channels = channels;
    if (bitrate > 0)
        udata->codec_bit_rate = bitrate;
    pw_pal_normalize_aac_config(udata);

    if (udata->stream_attributes != NULL) {
        udata->stream_attributes->out_media_config.sample_rate = udata->codec_sample_rate;
        udata->stream_attributes->out_media_config.bit_width = 16;
        udata->stream_attributes->out_media_config.aud_fmt_id = udata->codec_aud_fmt_id;
        udata->stream_attributes->out_media_config.ch_info.channels = udata->codec_channels;
    }
    pw_properties_set(udata->stream_props, "codec.type", codec);
    pw_properties_setf(udata->stream_props, "codec.sample_rate", "%u",
            udata->codec_sample_rate);
    pw_properties_setf(udata->stream_props, "codec.channels", "%u",
            udata->codec_channels);
    pw_properties_setf(udata->stream_props, "codec.bit_rate", "%u",
            udata->codec_bit_rate);
    if (pal_format == PAL_AUDIO_FMT_AAC || pal_format == PAL_AUDIO_FMT_AAC_ADTS) {
        pw_properties_setf(udata->stream_props, "codec.aac.audio_object_type", "%u",
                udata->codec_aac_audio_object_type);
        pw_properties_set(udata->stream_props, "codec.aac.stream_format",
                pal_format == PAL_AUDIO_FMT_AAC ? "raw" : "adts");
    }
    pw_properties_set(udata->stream_props, "audio.coding.format", codec);
}

static void pw_pal_update_offload_codec_from_format(struct pw_userdata *udata,
        const struct spa_audio_info *format)
{
    if (!udata->is_offload || format->media_type != SPA_MEDIA_TYPE_audio)
        return;

    if (format->media_subtype == SPA_MEDIA_SUBTYPE_aac) {
        if (format->info.aac.stream_format == SPA_AUDIO_AAC_STREAM_FORMAT_RAW) {
#ifdef HAVE_SPA_AUDIO_INFO_AAC_AUDIO_OBJECT_TYPE
            udata->codec_aac_audio_object_type = format->info.aac.audio_object_type;
#endif
            pw_pal_apply_offload_codec(udata, "aac", PAL_AUDIO_FMT_AAC,
                    SPA_MEDIA_SUBTYPE_aac, format->info.aac.rate,
                    format->info.aac.channels, format->info.aac.bitrate);
        } else if (format->info.aac.stream_format == SPA_AUDIO_AAC_STREAM_FORMAT_MP4ADTS) {
#ifdef HAVE_SPA_AUDIO_INFO_AAC_AUDIO_OBJECT_TYPE
            if (format->info.aac.audio_object_type != 0)
                udata->codec_aac_audio_object_type = format->info.aac.audio_object_type;
#endif
            pw_pal_apply_offload_codec(udata, "aac_adts", PAL_AUDIO_FMT_AAC_ADTS,
                    SPA_MEDIA_SUBTYPE_aac, format->info.aac.rate,
                    format->info.aac.channels, format->info.aac.bitrate);
        }
    } else if (format->media_subtype == SPA_MEDIA_SUBTYPE_mp3) {
        pw_pal_apply_offload_codec(udata, "mp3", PAL_AUDIO_FMT_MP3,
                SPA_MEDIA_SUBTYPE_mp3, format->info.mp3.rate,
                format->info.mp3.channels, udata->codec_bit_rate);
    }
}

static int pw_pal_set_aac_decoder_config(struct pw_userdata *udata)
{
    pal_param_payload *payload;
    pal_snd_dec_t *decoder;
    size_t payload_size;
    int rc;

    if (!pw_pal_is_aac_offload(udata) || udata->stream_handle == NULL)
        return 0;

    pw_pal_normalize_aac_config(udata);
    if (udata->codec_aac_audio_object_type == 0) {
        pw_log_error("AAC decoder configuration is missing the audio object type");
        return -EINVAL;
    }

    payload_size = sizeof(*payload) + sizeof(*decoder);
    payload = calloc(1, payload_size);
    if (payload == NULL)
        return -errno;

    payload->payload_size = sizeof(*decoder);
    decoder = (pal_snd_dec_t *)payload->payload;
    decoder->aac_dec.audio_obj_type = udata->codec_aac_audio_object_type;
    rc = pal_stream_set_param(udata->stream_handle,
            PAL_PARAM_ID_CODEC_CONFIGURATION, payload);
    if (rc < 0)
        pw_log_error("failed to configure AAC decoder object type %u: %d",
                udata->codec_aac_audio_object_type, rc);
    else
        pw_log_debug("configured AAC decoder object type %u",
                udata->codec_aac_audio_object_type);
    free(payload);
    return rc;
}

static void sva_set_state(struct pw_userdata *udata, enum sva_state next_state);
static void sva_emit_props_changed(struct pw_userdata *udata);
static void pw_pal_set_volume(struct pw_userdata *udata, float gain);
static void *pw_pal_reader_thread(void *arg)
{
    struct pw_userdata *udata = arg;
    struct pal_buffer pal_buf;
    uint8_t *tmp;
    uint32_t buf_size = udata->source_buf_size;

    tmp = calloc(1, buf_size);
    if (!tmp) {
        pw_log_error("reader thread: malloc failed");
        return NULL;
    }

    pw_log_info("reader thread started, buf_size=%u ring_size=%u",
                buf_size, udata->ring_size);

    while (udata->reader_running) {
        memset(&pal_buf, 0, sizeof(pal_buf));
        pal_buf.buffer = tmp;
        pal_buf.size   = buf_size;

        int rc = pal_stream_read(udata->stream_handle, &pal_buf);
        if (rc < 0) {
            pw_log_error("reader thread: pal_stream_read error %d", rc);
            /* brief sleep to avoid busy-loop on persistent error */
            usleep(5000);
            continue;
        }

        uint32_t got = (pal_buf.size > 0) ? pal_buf.size : buf_size;
        if (pal_buf.size == 0)
            memset(tmp, 0, got); /* fill silence if PAL returned nothing */ 

        pthread_mutex_lock(&udata->ring_mutex);
        /* write into ring buffer; drop oldest data if full */
        uint32_t used = (udata->ring_write - udata->ring_read) &
                        (udata->ring_size - 1);
        uint32_t free_space = udata->ring_size - used - 1;
        if (got > free_space) {
            /* advance read pointer to make room (drop oldest) */
            udata->ring_read += (got - free_space);
        }
        uint32_t w = udata->ring_write & (udata->ring_size - 1);
        uint32_t tail = udata->ring_size - w;
        if (got <= tail) {
            memcpy(udata->ring_buf + w, tmp, got);
        } else {
            memcpy(udata->ring_buf + w, tmp, tail);
            memcpy(udata->ring_buf, tmp + tail, got - tail);
        }
        udata->ring_write += got;
        pthread_cond_signal(&udata->ring_cond);
        pthread_mutex_unlock(&udata->ring_mutex);
    }

    free(tmp);
    pw_log_info("reader thread exited");
    return NULL;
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

    /* Don't destroy VoiceUI listeners (pw-voiceui listen).
     * Destroying peer_node forces pw-record into PW_STREAM_STATE_UNCONNECTED,
     * causing it to flush its WAV header and exit cleanly! */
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

static int close_pal_stream(struct pw_userdata *udata);

static void *pw_pal_starter_thread(void *arg)
{
    struct pw_userdata *udata = arg;
    int rc;

    pw_log_info("starter thread: calling pal_stream_start");
    rc = pal_stream_start(udata->stream_handle);
    if (rc == 0)
        rc = pw_pal_set_aac_decoder_config(udata);
    if (rc != 0) {
        pw_log_error("starter thread: PAL stream startup failed %d", rc);
        close_pal_stream(udata);
        return NULL;
    }
    if (udata->stop_requested)
        return NULL;

    pw_pal_set_volume(udata, 1.0);
    pw_log_debug("starter thread: PAL stream started and configured");

    /* volume set must happen after stream is started */
    __sync_synchronize();
    udata->stream_ready = true;
    return NULL;
}

static void sva_schedule_snapshot(struct pw_userdata *udata);

static void pw_pal_destroy_stream(void *d)
{
    struct pw_userdata *udata = d;

    spa_hook_remove(&udata->stream_listener);
    udata->stream = NULL;
}

static int32_t pa_pal_out_cb(pal_stream_handle_t *stream_handle,
                            uint32_t event_id, uint32_t *event_data,
                            uint32_t event_size, uint64_t cookie) {
    struct pw_userdata *udata = (struct pw_userdata *)cookie;

    if (udata == NULL)
        return 0;

    udata->pal_ready = true;
    udata->pal_wait_logged = false;

    return 0;
}
static void pw_pal_set_volume (struct pw_userdata *udata, float gain)
{
    int rc = 0, i;
    uint32_t channel_mask = 1;
    uint32_t no_vol_pair = udata->stream_attributes->out_media_config.ch_info.channels;
    struct pal_volume_data *volume = (struct pal_volume_data *)malloc(sizeof(uint32_t) +
        (sizeof(struct pal_channel_vol_kv) * (no_vol_pair)));
    for (i = 0; i < no_vol_pair; i++)
        channel_mask = (channel_mask | udata->stream_attributes->out_media_config.ch_info.ch_map[i]);
    channel_mask = (channel_mask << 1);
    if (volume) {
        volume->no_of_volpair = no_vol_pair;
        for (i = 0; i < no_vol_pair; i++) {
            volume->volume_pair[i].channel_mask = channel_mask;
            volume->volume_pair[i].vol = gain;
        }
        rc = pal_stream_set_volume(udata->stream_handle, volume);
        free(volume);
    }
}

static const char *sva_lab_status_name(struct pw_userdata *udata)
{
    if (udata->sva_rt.lab_draining)        return "draining";
    if (udata->sva_rt.lab_delivery_active) return "delivering";
    if (udata->sva_rt.lab_cache_valid)     return "buffered";
    return "idle";
}

static bool sva_lab_try_auto_start(struct pw_userdata *udata)
{
    bool started = false;

    pthread_mutex_lock(&udata->lab_mutex);
    if (!udata->sva_rt.lab_draining && !udata->sva_rt.lab_delivery_active &&
        udata->sva_rt.lab_cache_valid) {
        udata->sva_rt.lab_delivery_active = true;
        udata->sva_rt.lab_delivery_offset = 0;
        udata->sva_rt.lab_delivery_started_mono_ms = sva_now_ms();
        pw_stream_set_active(udata->stream, true);
        started = true;
    }
    pthread_mutex_unlock(&udata->lab_mutex);
    return started;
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

static void sva_node_consumer_linked(void *data, struct pw_impl_node *peer)
{
    struct pw_userdata *udata = data;
    bool is_listener = is_voiceui_listener(peer);

    pw_log_warn("[SVA] peer added: is_listener=%s", is_listener ? "true" : "false");

   
    if (is_listener) {
        pw_stream_set_active(udata->stream, true);
        return;
    }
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
         /* Don't tear down recorder peers synchronously here: the final LAB
          * buffer was only just queued and may not have drained through the
          * graph to the consumer yet. Flush-and-drain first; the actual
          * disconnect happens in pw_pal_stream_drained() once PipeWire
          * confirms nothing is left in flight. */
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

static void sva_udata_teardown_and_free(struct pw_userdata *udata)
{
    if (udata->lab_mutex_inited) {
        pthread_mutex_destroy(&udata->lab_mutex);
        pthread_cond_destroy(&udata->lab_done_cond);
        udata->lab_mutex_inited = false;
    }
    free(udata);
}

static void sva_udata_ref(struct pw_userdata *udata)
{
    __atomic_add_fetch(&udata->udata_refcount, 1, __ATOMIC_ACQ_REL);
}

static void sva_udata_unref(struct pw_userdata *udata)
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
    udata->sva_rt.lab_draining   = false;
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
        udata->sva_rt.lab_cache_generation++;
        pw_log_info("[SVA] LAB cache populated: %u bytes (generation=%u)",
                    udata->sva_rt.lab_cache_size, udata->sva_rt.lab_cache_generation);
    }
    pthread_mutex_unlock(&udata->lab_mutex);

    if (udata->sva_pal_handle) {
        udata->sva_pal_stopped = true;
    }
    // if (sva_has_active_recorder(udata))
    //     sva_lab_try_auto_start(udata);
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

    /* Drop callbacks for a PAL stream already reset/closed by close_pal_stream(). */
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
              udata->lab_thread_generation++;
              pthread_mutex_unlock(&udata->lab_mutex);
              sva_udata_ref(udata); /* OS-lifetime ref for the thread about to be spawned */
              if (pthread_create(&udata->lab_thread, NULL, sva_lab_drain_thread, udata) == 0) {
                  udata->lab_thread_valid = true;
                  pw_log_info("[SVA] LAB drain armed: target=%u bytes (%u ms)",
                              new_bytes_total, udata->sva_cfg.lab_duration);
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

static int close_pal_stream(struct pw_userdata *udata)
{
    int rc = -1;
    if (udata->is_sva) {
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
        sva_reset_runtime_fields(udata);
        sva_disconnect_active_recorders(udata);
        sva_schedule_snapshot(udata);
        return 0;
    }

    if (udata->stream_handle) {
        pw_log_debug("closing PAL stream handle=%p offload=%d",
                     udata->stream_handle, udata->is_offload);
        udata->pal_ready = false;
        udata->pal_wait_logged = false;

        if (udata->isplayback && !udata->stream_ready) {
            udata->stop_requested = true;
            __sync_synchronize();
            pw_log_info("playback: stop requested while starter thread running");
        }
        if (!udata->isplayback && udata->reader_running) {
            udata->reader_running = false;
            pthread_join(udata->reader_thread, NULL);
            free(udata->ring_buf);
            udata->ring_buf = NULL;
            pthread_mutex_destroy(&udata->ring_mutex);
            pthread_cond_destroy(&udata->ring_cond);
            pw_log_info("capture reader thread stopped");
        }
        rc = pal_stream_stop(udata->stream_handle);
        if (rc)
            pw_log_error("pal_stream_stop failed for %p error %d", udata->stream_handle, rc);
        rc = pal_stream_close(udata->stream_handle);
        if (rc)
            pw_log_error("could not close sink handle %p, error %d", udata->stream_handle, rc);
        udata->stream_handle = NULL;
    } else {
        return 0;
    }

    return rc;
}
static void pw_pal_stream_start(struct pw_userdata *udata)
{
    int rc = 0;
    pal_buffer_config_t out_buf_cfg, in_buf_cfg;
    udata->pal_ready = false;
    udata->pal_wait_logged = false;

    rc = pal_stream_open(udata->stream_attributes, udata->no_of_devices, udata->pal_device,
         0, NULL, pa_pal_out_cb, (uint64_t)udata, &udata->stream_handle);

    if (rc) {
        udata->stream_handle = NULL;
        pw_log_error("Could not open output stream %d", rc);
        goto exit;
    }

    rc = pw_pal_set_aac_decoder_config(udata);
    if (rc < 0)
        goto cleanup;

    if (udata->isplayback) {
        in_buf_cfg.buf_size = 0;
        in_buf_cfg.buf_count = 0;
        out_buf_cfg.buf_size = udata->sink_buf_size;
        out_buf_cfg.buf_count = udata->sink_buf_count;
    } else {
        out_buf_cfg.buf_size = 0;
        out_buf_cfg.buf_count = 0;
        in_buf_cfg.buf_size = udata->source_buf_size;
        in_buf_cfg.buf_count = udata->source_buf_count;
    }

    rc = pal_stream_set_buffer_size(udata->stream_handle, &in_buf_cfg, &out_buf_cfg);
    if(rc) {
        pw_log_error("pal_stream_set_buffer_size failed\n");
        goto cleanup;
    }
    if (!udata->isplayback) {
        /* capture: start synchronously then launch reader thread */
        rc = pal_stream_start(udata->stream_handle);
        if (rc) {
            pw_log_error("pal_stream_start failed, error %d\n", rc);
            goto cleanup;
        }
    } else {
        /* playback: start asynchronously so RT thread is never blocked.
         * process() will send silence until stream_ready becomes true. */
        udata->stream_ready   = false;
        udata->stop_requested = false;
        __sync_synchronize();
        pthread_create(&udata->starter_thread, NULL,
                       pw_pal_starter_thread, udata);
        /* detach: thread cleans itself up, we never join on main thread */
        pthread_detach(udata->starter_thread);
        pw_log_info("playback starter thread launched (detached)");
    }

    if (!udata->isplayback) {
        /* allocate ring buffer: 8x PAL buffer size, rounded to power-of-two */
        uint32_t ring_sz = udata->source_buf_size * 8;
        ring_sz--;
        ring_sz |= ring_sz >> 1;
        ring_sz |= ring_sz >> 2;
        ring_sz |= ring_sz >> 4;
        ring_sz |= ring_sz >> 8;
        ring_sz |= ring_sz >> 16;
        ring_sz++;
        udata->ring_buf   = calloc(1, ring_sz);
        udata->ring_size  = ring_sz;
        udata->ring_write = 0;
        udata->ring_read  = 0;
        pthread_mutex_init(&udata->ring_mutex, NULL);
        pthread_cond_init(&udata->ring_cond, NULL);
        udata->reader_running = true;
        pthread_create(&udata->reader_thread, NULL, pw_pal_reader_thread, udata);
        pw_log_info("capture reader thread launched, ring_size=%u", ring_sz);
    }
    if (!udata->is_offload)
        udata->pal_ready = true;
    else
        pw_log_info("PAL compressed stream started; waiting for write-ready callback");

    return;
cleanup:
    if (close_pal_stream(udata))
        pw_log_error("could not close sink handle %p", udata->stream_handle);
exit:
    return;

}
static void pw_pal_change_stream_state(void *d, enum pw_stream_state old,
        enum pw_stream_state state, const char *error)
{
    struct pw_userdata *udata = d;

    switch (state) {
    case PW_STREAM_STATE_ERROR:
    case PW_STREAM_STATE_UNCONNECTED:
    if (!udata->is_sva) {
        pw_impl_module_schedule_destroy(udata->module);
    } else {
        if (state == PW_STREAM_STATE_ERROR) {
            pw_log_error("[SVA] stream error, releasing PAL resources");
            close_pal_stream(udata);
            sva_set_state(udata, SVA_STATE_IDLE);
        } else {
            pw_log_info("[SVA] stream unconnected (client detached); keeping PAL armed");
        }
    }
    break;
    case PW_STREAM_STATE_PAUSED:
        if (!udata->is_sva) {
            close_pal_stream(udata);
        } else {
            bool was_delivering = false;
            pthread_mutex_lock(&udata->lab_mutex);
            if (udata->sva_rt.lab_delivery_active) {
                udata->sva_rt.lab_delivery_active = false;
                udata->sva_rt.lab_delivery_offset = 0;
                was_delivering = true;
            }
            pthread_mutex_unlock(&udata->lab_mutex);
            if (was_delivering) {
                pw_log_info("[SVA] consumer disconnected mid-delivery; delivery cancelled, cache preserved");
                sva_schedule_snapshot(udata);
            }
        }
        break;
    case PW_STREAM_STATE_STREAMING:
        if (!udata->is_sva) {
            pw_pal_stream_start(udata);
        } else {
            sva_ensure_peer_listener(udata);
            // if (sva_has_active_recorder(udata))
            //     sva_lab_try_auto_start(udata);
            sva_schedule_snapshot(udata);
        }
        break;
    default:
        break;
    }
}

static void pw_pal_process_stream(void *d)
{
    struct pw_userdata *udata = d;
    struct pw_buffer *buf = pw_stream_dequeue_buffer(udata->stream);
    struct spa_data *bd;
    struct pal_buffer pal_buf = { 0 };
    uint32_t size = 0;
    bool need_publish = false;
    int rc;

    if (!buf) { pw_log_error("out of buffers: %m"); return; }
    if (!buf->buffer || buf->buffer->n_datas == 0) goto queue;
    bd = &buf->buffer->datas[0];
    if (!bd->chunk || !bd->data) goto queue;

    if (udata->isplayback) {
        uint32_t offs = SPA_MIN(bd->chunk->offset, bd->maxsize);
        size = SPA_MIN(bd->chunk->size, bd->maxsize - offs);
        void *data = SPA_PTROFF(bd->data, offs, void);

        /* wait until pal_stream_start has returned in the starter thread */
        if (!udata->stream_ready) {
            /* stream not ready yet - drop this buffer silently */
            pw_stream_queue_buffer(udata->stream, buf);
            return;
        }

        pal_buf.buffer = data;
        pal_buf.size = size;

        if (udata->stream_handle == NULL && size > 0 &&
            udata->format.media_type == SPA_MEDIA_TYPE_audio)
            pw_pal_stream_start(udata);

        if (udata->stream_handle && size > 0) {
            if (udata->is_offload && !udata->pal_ready) {
                if (!udata->pal_wait_logged) {
                    pw_log_info("PAL compressed stream has no write-ready callback yet; attempting initial write");
                    udata->pal_wait_logged = true;
                }
            }

            rc = pal_stream_write(udata->stream_handle, &pal_buf);
            if (udata->is_offload)
                pw_log_debug("compressed write rc=%d requested=%u ready=%d",
                        rc, size, udata->pal_ready);

            if (rc < 0) {
                pw_log_error("pal_stream_write failed: %d", rc);
                if (udata->is_offload) {
                    udata->pal_ready = false;
                    udata->pal_wait_logged = false;
                }
                close_pal_stream(udata);
            } else {
                size_t written = udata->is_offload && rc == 0 ? size : (size_t)rc;
                buf->size = written / udata->frame_size;
            }
        }
    } else if (udata->is_sva) {
        size = buf->requested ? SPA_MIN(buf->requested * udata->frame_size, bd->maxsize) : bd->maxsize;

        pthread_mutex_lock(&udata->lab_mutex);
        if (udata->sva_rt.lab_delivery_active && udata->sva_rt.lab_cache_valid &&
            (sva_now_ms() - udata->sva_rt.lab_delivery_started_mono_ms) <
                SVA_LAB_RECORDER_GRACE_MS &&
            !sva_has_active_recorder(udata)) {
            /* Acquire fired but the recorder (pw-record / gst-launch) hasn't
             * linked yet — hold at offset 0 instead of advancing, otherwise
             * these early process() calls burn through the cache with
             * nobody attached to receive it and the recorder misses the
             * head of the buffer once it links. */
            size = 0;
            if (bd->data && bd->maxsize > 0)
                memset(bd->data, 0, SPA_MIN(bd->maxsize, 1024));
        } else if (udata->sva_rt.lab_delivery_active && udata->sva_rt.lab_cache_valid) {
            uint32_t remaining = udata->sva_rt.lab_cache_size -
                                 udata->sva_rt.lab_delivery_offset;
            uint32_t copy_size = SPA_MIN(size, remaining);
            memcpy(bd->data,
                   udata->sva_rt.lab_cache_data + udata->sva_rt.lab_delivery_offset,
                   copy_size);
            udata->sva_rt.lab_delivery_offset += copy_size;
            size = copy_size;
            pw_log_warn("[SVA] LAB delivery progress=%u/%u",
                        udata->sva_rt.lab_delivery_offset, udata->sva_rt.lab_cache_size);
            if (udata->sva_rt.lab_delivery_offset >= udata->sva_rt.lab_cache_size) {
                udata->sva_rt.lab_delivery_active = false;
                /* A delivered cache is spent: a stray peer-added event (e.g. link
                 * renegotiation on an already-connected client) must not be able to
                 * replay it again via sva_lab_try_auto_start() without a fresh detection.
                 * Deactivating the stream happens in pw_pal_stream_drained(), once
                 * pw_stream_flush() confirms this last buffer actually drained -
                 * doing it here would risk pausing the stream before the graph has
                 * delivered it to the recorder. */
                //udata->sva_rt.lab_cache_valid = false;
                snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "complete");
                pw_log_warn("[SVA] LAB delivery complete=%u", udata->sva_rt.lab_delivery_offset);
                need_publish = true;
            }
         } else {
            size = 0;
            if (bd->data && bd->maxsize > 0)
                memset(bd->data, 0, SPA_MIN(bd->maxsize, 1024));
        }
        pthread_mutex_unlock(&udata->lab_mutex);

        bd->chunk->offset = 0;
        bd->chunk->size = size;
        bd->chunk->stride = udata->frame_size;
        buf->size = udata->frame_size ? size / udata->frame_size : 0;
    } else {
        uint32_t quantum_size = buf->requested ? buf->requested * udata->frame_size : bd->maxsize;
        uint32_t avail, to_copy;
        void *data = bd->data;

        pthread_mutex_lock(&udata->ring_mutex);
        avail = (udata->ring_write - udata->ring_read) & (udata->ring_size - 1);
        to_copy = SPA_MIN(avail, quantum_size);
        if (to_copy > 0) {
            uint32_t r = udata->ring_read & (udata->ring_size - 1);
            uint32_t tail = udata->ring_size - r;
            if (to_copy <= tail) {
                memcpy(data, udata->ring_buf + r, to_copy);
            } else {
                memcpy(data, udata->ring_buf + r, tail);
                memcpy((uint8_t *)data + tail, udata->ring_buf, to_copy - tail);
            }
            udata->ring_read += to_copy;
        }
        pthread_mutex_unlock(&udata->ring_mutex);

        if (to_copy < quantum_size)
            memset((uint8_t *)data + to_copy, 0, quantum_size - to_copy);

        bd->chunk->size   = quantum_size;
        bd->chunk->stride = udata->frame_size;
        bd->chunk->offset = 0;
        buf->size = quantum_size / udata->frame_size;
    }
queue:
    rc = pw_stream_queue_buffer(udata->stream, buf);
    if (rc < 0) {
        pw_log_error("pw_stream_queue_buffer failed: %s", spa_strerror(rc));
    } else if (need_publish) {
        sva_schedule_snapshot(udata);
    }
}

static int sva_start_recognition(struct pw_userdata *udata)
{
    int rc = sva_load_sound_model(udata);
    if (rc != 0) return rc;
    sva_set_state(udata, SVA_STATE_LOADED);
    rc = sva_set_recognition_config(udata);
    if (rc != 0) { close_pal_stream(udata); sva_set_state(udata, SVA_STATE_IDLE); return rc; }
    rc = pal_stream_start(udata->sva_pal_handle);
    if (rc != 0) { close_pal_stream(udata); sva_set_state(udata, SVA_STATE_IDLE); return rc; }
    udata->sva_pal_stopped = false;
    udata->sva_rt.last_rearm_mono_ms = sva_now_ms();
    sva_set_state(udata, SVA_STATE_ACTIVE);
    pw_log_info("[SVA] Recognition STARTED");
    return 0;
}

static void pw_pal_change_stream_param(void *data, uint32_t id, const struct spa_pod *param) {
    struct pw_userdata *udata = data;
    const char *error = NULL;

    if (param == NULL) {
        if (id == SPA_PARAM_Format && !udata->is_sva) 
            close_pal_stream(udata);
        return;
    }

    if (udata->is_sva && id == SPA_PARAM_Props) {
        struct spa_pod_object *obj = (struct spa_pod_object *)param;
        struct spa_pod_prop *prop;
        bool model_path_updated = false;
        bool do_reset = false;
        bool do_restart = false;
        bool do_acquire = false;
        bool lab_duration_changed = false;

        SPA_POD_OBJECT_FOREACH(obj, prop) {
            if (prop->key == SPA_PROP_params) {
                const struct spa_pod *iter;
                const struct spa_pod *params_struct = &prop->value;
                if (!spa_pod_is_struct(params_struct))
                    continue;
                SPA_POD_STRUCT_FOREACH(params_struct, iter) {
                    const char *key;
                    if (spa_pod_get_string(iter, &key) < 0)
                        break;
                    const struct spa_pod *value = spa_pod_next(iter);
                    if (!value)
                        break;
                    const char *str_val;
                    int32_t int_val;

                    if (spa_streq(key, "sva.sound.model.path") || spa_streq(key, "sva.model.path")) {
                        if (spa_pod_get_string(value, &str_val) == 0) {
                            char new_path[sizeof(udata->sva_cfg.model_path)];
                            int n = snprintf(new_path, sizeof(new_path), "%s", str_val);
                            if (n < 0 || (size_t)n >= sizeof(new_path)) {
                                pw_log_error("SVA: model path too long (max=%zu), ignoring: %s",
                                             sizeof(new_path) - 1, str_val);
                            } else {
                                memcpy(udata->sva_cfg.model_path, new_path, (size_t)n + 1);
                                model_path_updated = true;
                            }
                        }
                    } else if (spa_streq(key, "sva.confidence.level")) {
                        if (spa_pod_get_int(value, &int_val) == 0 && int_val >= 0 && int_val <= 100) {
                            udata->sva_cfg.confidence_level = (uint32_t)int_val;
                        } else if (spa_pod_get_string(value, &str_val) == 0) {
                            char *end; long v = strtol(str_val, &end, 10);
                            if (*str_val && *end == '\0' && v >= 0 && v <= 100)
                                udata->sva_cfg.confidence_level = (uint32_t)v;
                            else
                                pw_log_error("SVA: invalid confidence level: %s", str_val);
                        }
                    } else if (spa_streq(key, "sva.lab.duration")) {
                        if (spa_pod_get_int(value, &int_val) == 0 && int_val > 0 &&
                            int_val <= SVA_LAB_DURATION_MAX_MS) {
                            pthread_mutex_lock(&udata->lab_mutex);
                            if (udata->sva_cfg.lab_duration != (uint32_t)int_val) {
                                udata->sva_cfg.lab_duration = (uint32_t)int_val;
                                lab_duration_changed = true;
                            }
                            pthread_mutex_unlock(&udata->lab_mutex);
                        } else {
                            pw_log_error("SVA: invalid LAB duration");
                        }
                    } else if (spa_streq(key, "sva.lab.enabled")) {
                        bool bool_val;
                        if (spa_pod_get_bool(value, &bool_val) == 0)
                            udata->sva_cfg.lab_enabled = bool_val;
                        else if (spa_pod_get_string(value, &str_val) == 0)
                            udata->sva_cfg.lab_enabled = spa_streq(str_val, "true");
                    } else if (spa_streq(key, "sva.mode")) {
                        if (spa_pod_get_string(value, &str_val) == 0)
                            snprintf(udata->sva_cfg.mode, sizeof(udata->sva_cfg.mode), "%s", str_val);
                    } else if (spa_streq(key, "sva.reset")) {
                        bool val = false;
                        if (spa_pod_get_bool(value, &val) == 0 && val)
                            do_reset = true;
                    } else if (spa_streq(key, "sva.restart")) {
                        bool val = false;
                        if (spa_pod_get_bool(value, &val) == 0 && val)
                            do_restart = true;
                    } else if (spa_streq(key, "sva.lab.acquire")) {
                        bool val = false;
                        if (spa_pod_get_bool(value, &val) == 0 && val)
                            do_acquire = true;
                    }
                    iter = value;
                }
            }
        }

        /* Execute actions after parsing all properties */
        if (do_reset) {
            sva_reset_runtime_fields(udata);
            pthread_mutex_lock(&udata->lab_mutex);
            udata->sva_cfg.lab_duration = SVA_LAB_DURATION; /* default 2000 ms */
            pthread_mutex_unlock(&udata->lab_mutex);

            if (udata->sva_state == SVA_STATE_IDLE || udata->sva_pal_handle == NULL) {
                pw_log_info("SVA: sva.reset requested but already IDLE; ignoring");
                return;
            }
            pw_log_warn("SVA: sva.reset requested — releasing PAL resources");
            close_pal_stream(udata);
            udata->sva_cfg.model_path[0] = '\0';
            sva_set_state(udata, SVA_STATE_IDLE);
            return;
        }

        if (do_restart) {
            if (udata->sva_pal_handle &&
                (udata->sva_state == SVA_STATE_DETECTED || udata->sva_state == SVA_STATE_ACTIVE)) {
                pw_log_warn("SVA: sva.restart requested — restarting recognition");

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
                sva_reset_runtime_fields(udata);
                if (!udata->sva_pal_handle) {
                    pw_log_error("SVA: sva.restart aborted — PAL stream handle was abandoned");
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
                        close_pal_stream(udata);
                        sva_set_state(udata, SVA_STATE_IDLE);
                    }
                }
            } else {
                pw_log_warn("SVA: sva.restart requested but no model loaded (state=%d); ignoring",
                            udata->sva_state);
            }
        } else if (lab_duration_changed && udata->sva_pal_handle &&
                   (udata->sva_state == SVA_STATE_ACTIVE || udata->sva_state == SVA_STATE_DETECTED)) {
            pw_log_info("SVA: updating PAL recognition config with new LAB duration %u ms",
                        udata->sva_cfg.lab_duration);
            sva_set_recognition_config(udata);
        }

        if (do_acquire) {
            pthread_mutex_lock(&udata->lab_mutex);
            bool has_cache = udata->sva_rt.lab_cache_valid;
            bool is_busy = udata->sva_rt.lab_delivery_active || udata->sva_rt.lab_draining;
            uint32_t c_size = udata->sva_rt.lab_cache_size;
            uint32_t c_gen = udata->sva_rt.lab_cache_generation;

            if (has_cache && !is_busy) {
                udata->sva_rt.lab_delivery_active = true;
                udata->sva_rt.lab_delivery_offset = 0;
                udata->sva_rt.lab_delivery_started_mono_ms = sva_now_ms();
                pw_stream_set_active(udata->stream, true);
                snprintf(udata->sva_rt.lab_event, sizeof(udata->sva_rt.lab_event), "delivering");
                pw_log_warn("SVA: sva.lab.acquire replaying cached LAB (%u bytes, gen=%u)", c_size, c_gen);
            } else if (!has_cache) {
                pw_log_warn("SVA: sva.lab.acquire requested but no cached LAB available; ignoring");
            } else {
                pw_log_warn("SVA: sva.lab.acquire requested while delivery/drain in progress; ignoring");
            }
            pthread_mutex_unlock(&udata->lab_mutex);

            sva_schedule_snapshot(udata);
        }

        if (model_path_updated && udata->sva_cfg.model_path[0] != '\0' &&
            udata->sva_state != SVA_STATE_IDLE) {
            pw_log_warn("SVA: new model path received while active (state=%d); releasing session",
                        udata->sva_state);
            close_pal_stream(udata);
            sva_set_state(udata, SVA_STATE_IDLE);
        }
        if (model_path_updated && udata->sva_state == SVA_STATE_IDLE &&
            udata->sva_cfg.model_path[0] != '\0') {
            int rc = sva_start_recognition(udata);
            if (rc != 0)
                pw_log_error("SVA: recognition start failed rc=%d", rc);
        }
        return;
    }
    if (id == SPA_PARAM_Format)
    {
        if (udata->stream_handle != NULL)
            close_pal_stream(udata);
        if (spa_format_parse(param, &udata->format.media_type, &udata->format.media_subtype) < 0)
            return;
        if (udata->format.media_type == SPA_MEDIA_TYPE_audio &&
            udata->format.media_subtype == SPA_MEDIA_SUBTYPE_raw) {
            spa_format_audio_raw_parse(param, &udata->format.info.raw);
        } else {
            if (spa_format_audio_parse(param, &udata->format) < 0)
                return;
            pw_pal_update_offload_codec_from_format(udata, &udata->format);
            pw_log_info("negotiated compressed format subtype=%u codec=%s rate=%u channels=%u",
                    udata->format.media_subtype,
                    pw_properties_get(udata->stream_props, "codec.type"),
                    udata->codec_sample_rate, udata->codec_channels);
        }
        if (!udata->is_sva &&
            pw_stream_get_state(udata->stream, &error) == PW_STREAM_STATE_STREAMING &&
            udata->stream_handle == NULL)
            pw_pal_stream_start(udata);
    }
}

static void pw_pal_stream_drained(void *d)
{
    struct pw_userdata *udata = d;

    /* Fires once pw_stream_flush(stream, true) confirms every buffer queued
     * before the LAB "complete" snapshot has actually drained through the
     * graph, so disconnecting recorders here can't cut off the tail chunk.
     * Deactivating the stream is also deferred to here (instead of doing it
     * synchronously in pw_pal_process_stream() the moment delivery hits
     * lab_cache_size) so the stream stays active long enough for the flush
     * to actually push the final buffer through. */
    if (udata->is_sva) {
        sva_disconnect_active_recorders(udata);
        if (!sva_has_active_listener(udata))
            pw_stream_set_active(udata->stream, false);
    }
}

static const struct pw_stream_events pw_pal_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .destroy = pw_pal_destroy_stream,
    .state_changed = pw_pal_change_stream_state,
    .process = pw_pal_process_stream,
    .param_changed = pw_pal_change_stream_param,
    .drained = pw_pal_stream_drained
};

static const struct spa_pod *pw_pal_build_aac_format(
        struct spa_pod_builder *builder, uint32_t id,
        enum spa_audio_aac_stream_format stream_format,
        uint32_t preferred_rate, uint32_t preferred_channels,
        uint32_t bitrate)
{
    static const uint32_t sample_rates[] = {
        96000, 88200, 64000, 48000, 44100, 32000,
        24000, 22050, 16000, 12000, 11025, 8000, 7350,
    };
    static const uint32_t channel_counts[] = { 1, 2 };
    struct spa_pod_frame frames[2];
    struct spa_pod_choice *choice;
    uint32_t default_rate = 48000;
    uint32_t default_channels = 2;
    uint32_t index;

    for (index = 0; index < SPA_N_ELEMENTS(sample_rates); index++) {
        if (sample_rates[index] == preferred_rate) {
            default_rate = preferred_rate;
            break;
        }
    }
    if (preferred_channels == 1 || preferred_channels == 2)
        default_channels = preferred_channels;

    spa_pod_builder_push_object(builder, &frames[0],
            SPA_TYPE_OBJECT_Format, id);
    spa_pod_builder_add(builder,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_audio),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_aac),
            SPA_FORMAT_AUDIO_format, SPA_POD_Id(SPA_AUDIO_FORMAT_ENCODED),
            0);

    spa_pod_builder_prop(builder, SPA_FORMAT_AUDIO_rate, 0);
    spa_pod_builder_push_choice(builder, &frames[1], SPA_CHOICE_None, 0);
    choice = (struct spa_pod_choice *)spa_pod_builder_frame(builder, &frames[1]);
    spa_pod_builder_int(builder, default_rate);
    for (index = 0; index < SPA_N_ELEMENTS(sample_rates); index++)
        spa_pod_builder_int(builder, sample_rates[index]);
    choice->body.type = SPA_CHOICE_Enum;
    spa_pod_builder_pop(builder, &frames[1]);

    spa_pod_builder_prop(builder, SPA_FORMAT_AUDIO_channels, 0);
    spa_pod_builder_push_choice(builder, &frames[1], SPA_CHOICE_None, 0);
    choice = (struct spa_pod_choice *)spa_pod_builder_frame(builder, &frames[1]);
    spa_pod_builder_int(builder, default_channels);
    for (index = 0; index < SPA_N_ELEMENTS(channel_counts); index++)
        spa_pod_builder_int(builder, channel_counts[index]);
    choice->body.type = SPA_CHOICE_Enum;
    spa_pod_builder_pop(builder, &frames[1]);

    spa_pod_builder_add(builder,
            SPA_FORMAT_AUDIO_bitrate, SPA_POD_Int(bitrate),
            SPA_FORMAT_AUDIO_AAC_streamFormat, SPA_POD_Id(stream_format),
            0);
    return spa_pod_builder_pop(builder, &frames[0]);
}

static int pw_pal_create_stream(struct pw_userdata *udata)
{
    int res;
    uint32_t n_params = 0;
    const struct spa_pod *params[4];
    uint8_t buffer[4096];
    struct spa_pod_builder b;
    spa_pod_builder_init(&b, buffer, sizeof(buffer));
    if (udata->isplayback) {
        udata->stream = pw_stream_new(udata->core, "example sink", udata->stream_props);
        if (udata->is_offload) {
            params[n_params++] = spa_pod_builder_add_object(&b,
                            SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                            SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(udata->sink_buf_count),
                            SPA_PARAM_BUFFERS_blocks,  SPA_POD_Int(1),
                            SPA_PARAM_BUFFERS_size,    SPA_POD_Int(udata->sink_buf_size),
                            SPA_PARAM_BUFFERS_stride,  SPA_POD_Int(udata->frame_size));
        } else {
            params[n_params++] = spa_pod_builder_add_object(&b,
                            SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                            SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(udata->sink_buf_count),
                            SPA_PARAM_BUFFERS_blocks,  0,
                            SPA_PARAM_BUFFERS_size,    SPA_POD_Int(udata->sink_buf_size),
                            SPA_PARAM_BUFFERS_stride,  SPA_POD_Int(udata->frame_size));
        }
    } else {
        udata->stream = pw_stream_new(udata->core, "example source", udata->stream_props);
        params[n_params++] = spa_pod_builder_add_object(&b,
                        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                        SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(udata->source_buf_count),
                        SPA_PARAM_BUFFERS_blocks,  0,
                        SPA_PARAM_BUFFERS_size,    SPA_POD_Int(udata->source_buf_size),
                        SPA_PARAM_BUFFERS_stride,  SPA_POD_Int(udata->frame_size));
    }

    if (udata->stream == NULL)
        return -errno;

    pw_stream_add_listener(udata->stream,
            &udata->stream_listener,
            &pw_pal_stream_events, udata);

    if (udata->is_offload) {
        struct spa_audio_info codec_info;

        spa_zero(codec_info);
        codec_info.media_type = SPA_MEDIA_TYPE_audio;
        codec_info.media_subtype = SPA_MEDIA_SUBTYPE_mp3;
        codec_info.info.mp3.rate = udata->codec_sample_rate;
        codec_info.info.mp3.channels = udata->codec_channels;
        codec_info.info.mp3.channel_mode =
            udata->codec_channels == 1 ?
            SPA_AUDIO_MP3_CHANNEL_MODE_MONO :
            SPA_AUDIO_MP3_CHANNEL_MODE_STEREO;

        params[n_params++] = spa_format_audio_build(&b,
                        SPA_PARAM_EnumFormat, &codec_info);
        params[n_params++] = pw_pal_build_aac_format(&b,
                        SPA_PARAM_EnumFormat,
                        SPA_AUDIO_AAC_STREAM_FORMAT_MP4ADTS,
                        udata->codec_sample_rate, udata->codec_channels,
                        udata->codec_bit_rate);
        params[n_params++] = pw_pal_build_aac_format(&b,
                        SPA_PARAM_EnumFormat,
                        SPA_AUDIO_AAC_STREAM_FORMAT_RAW,
                        udata->codec_sample_rate, udata->codec_channels,
                        udata->codec_bit_rate);
    } else {
        params[n_params++] = spa_format_audio_raw_build(&b,
                        SPA_PARAM_EnumFormat, &udata->info);
    }

    res = pw_stream_connect(udata->stream,
              udata->isplayback ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT,
              PW_ID_ANY,
              PW_STREAM_FLAG_AUTOCONNECT |
              PW_STREAM_FLAG_NO_CONVERT |
              PW_STREAM_FLAG_MAP_BUFFERS |
              (udata->is_sva ? 0 : PW_STREAM_FLAG_RT_PROCESS),
              params, n_params);
    if (res < 0) {
        pw_log_error("pw_stream_connect failed: %s", spa_strerror(res));
        return res;
    }
    if (udata->is_sva) {
        pw_stream_set_active(udata->stream, true);
    } else if (udata->is_offload) {
        pw_stream_set_active(udata->stream, true);
    }

    return 0;
}

static void pw_pal_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    struct pw_userdata *udata = data;

    pw_log_error("error id:%u seq:%d res:%d (%s): %s",
            id, seq, res, spa_strerror(res), message);

    if (id == PW_ID_CORE && res == -EPIPE)
        pw_impl_module_schedule_destroy(udata->module);
}

static const struct pw_core_events pw_pal_events_core = {
    PW_VERSION_CORE_EVENTS,
    .error = pw_pal_core_error,
};

static void pw_pal_core_destroy(void *d)
{
    struct pw_userdata *udata = d; 
    spa_hook_remove(&udata->core_listener);
    udata->core = NULL;
    pw_impl_module_schedule_destroy(udata->module);
}

static const struct pw_proxy_events pw_pal_proxy_events_core = {
    .destroy = pw_pal_core_destroy,
};

static void doa_timer_set(struct pw_userdata *udata, bool enable);

static void pw_pal_userdata_destroy(struct pw_userdata *udata)
{
    udata->destroying = true;

    if (udata->sva_node_listener_added) {
        spa_hook_remove(&udata->sva_node_listener);
        udata->sva_node_listener_added = false;
    }
    close_pal_stream(udata);
    if (udata->sva_cfg.model_data) {
        free(udata->sva_cfg.model_data);
        udata->sva_cfg.model_data = NULL;
    }
    if (udata->sva_rt.lab_cache_data) {
        free(udata->sva_rt.lab_cache_data);
        udata->sva_rt.lab_cache_data = NULL;
    }
    if (udata->stream)
        pw_stream_destroy(udata->stream);
    if (udata->pal_device) {
        free(udata->pal_device);
        udata->pal_device = NULL;
    }
    if (udata->stream_attributes) {
        free(udata->stream_attributes);
        udata->stream_attributes = NULL;
    }
    if (fcntl(udata->jack_fd, F_GETFD) != -1 || errno != EBADF)
        close(udata->jack_fd);
    if (udata->doa_timer) {
        doa_timer_set(udata, false);
        pw_loop_destroy_source(pw_context_get_main_loop(udata->context),
                               udata->doa_timer);
        udata->doa_timer = NULL;
    }
    if (udata->doa_metadata) {
        spa_hook_remove(&udata->doa_ctrl_listener);
        pw_impl_metadata_destroy(udata->doa_metadata);
        udata->doa_metadata = NULL;
    }
    if (udata->core && udata->do_disconnect)
        pw_core_disconnect(udata->core);
    pw_properties_free(udata->stream_props);
    pw_properties_free(udata->props);

    sva_udata_unref(udata);
}

static void pw_pal_module_destroy(void *data)
{
    struct pw_userdata *udata = data;
    spa_hook_remove(&udata->module_listener);
    pw_pal_userdata_destroy(udata);
}

static const struct pw_impl_module_events pw_pal_events_module = {
    PW_VERSION_IMPL_MODULE_EVENTS,
    .destroy = pw_pal_module_destroy,
};

static inline uint32_t format_from_name(const char *name, size_t len)
{
    int i;
    for (i = 0; spa_type_audio_format[i].name; i++) {
        if (strncmp(name, spa_debug_type_short_name(spa_type_audio_format[i].name), len) == 0)
            return spa_type_audio_format[i].type;
    }
    return SPA_AUDIO_FORMAT_UNKNOWN;
}

static uint32_t pw_pal_get_channel(const char *name)
{
    int i;
    for (i = 0; spa_type_audio_channel[i].name; i++) {
        if (spa_streq(name, spa_debug_type_short_name(spa_type_audio_channel[i].name)))
            return spa_type_audio_channel[i].type;
    }
    return SPA_AUDIO_CHANNEL_UNKNOWN;
}

static void pw_pal_get_parse_position(struct spa_audio_info_raw *info, const char *val, size_t len)
{
    struct spa_json it[2];
    char v[256];

    spa_json_init(&it[0], val, len);
        if (spa_json_enter_array(&it[0], &it[1]) <= 0)
                spa_json_init(&it[1], val, len);

    info->channels = 0;
    while (spa_json_get_string(&it[1], v, sizeof(v)) > 0 &&
        info->channels < SPA_AUDIO_MAX_CHANNELS) {
        info->position[info->channels++] = pw_pal_get_channel(v);
    }
}

static void pw_pal_fetch_audio_info(const struct pw_properties *props, struct spa_audio_info_raw *info)
{
    const char *str;

    spa_zero(*info);

    if ((str = pw_properties_get(props, PW_KEY_AUDIO_FORMAT)) == NULL)
        str = PW_DEFAULT_SAMPLE_FORMAT;
    info->format = format_from_name(str, strlen(str));

    info->rate = pw_properties_get_uint32(props, PW_KEY_AUDIO_RATE, info->rate);
    if (info->rate == 0)
        info->rate = PW_DEFAULT_SAMPLE_RATE;

    info->channels = pw_properties_get_uint32(props, PW_KEY_AUDIO_CHANNELS, info->channels);
    info->channels = SPA_MIN(info->channels, SPA_AUDIO_MAX_CHANNELS);
    if ((str = pw_properties_get(props, SPA_KEY_AUDIO_POSITION)) != NULL)
        pw_pal_get_parse_position(info, str, strlen(str));
    if (info->channels == 0)
        pw_pal_get_parse_position(info, PW_DEFAULT_SAMPLE_POSITION, strlen(PW_DEFAULT_SAMPLE_POSITION));
}

static int pw_pal_get_frame_size(const struct spa_audio_info_raw *audio_info)
{
    int res = audio_info->channels;
    switch (audio_info->format) {
    case SPA_AUDIO_FORMAT_U8:
    case SPA_AUDIO_FORMAT_S8:
    case SPA_AUDIO_FORMAT_ALAW:
    case SPA_AUDIO_FORMAT_ULAW:
        return res;
    case SPA_AUDIO_FORMAT_S16:
    case SPA_AUDIO_FORMAT_S16_OE:
    case SPA_AUDIO_FORMAT_U16:
        return res * 2;
    case SPA_AUDIO_FORMAT_S24:
    case SPA_AUDIO_FORMAT_S24_OE:
    case SPA_AUDIO_FORMAT_U24:
        return res * 3;
    case SPA_AUDIO_FORMAT_S24_32:
    case SPA_AUDIO_FORMAT_S24_32_OE:
    case SPA_AUDIO_FORMAT_S32:
    case SPA_AUDIO_FORMAT_S32_OE:
    case SPA_AUDIO_FORMAT_U32:
    case SPA_AUDIO_FORMAT_U32_OE:
    case SPA_AUDIO_FORMAT_F32:
    case SPA_AUDIO_FORMAT_F32_OE:
        return res * 4;
    case SPA_AUDIO_FORMAT_F64:
    case SPA_AUDIO_FORMAT_F64_OE:
        return res * 8;
    default:
        return 0;
    }
}

static void pw_pal_set_props(struct pw_userdata *udata, struct pw_properties *props, const char *key)
{
    const char *str;
    if ((str = pw_properties_get(props, key)) != NULL) {
        if (pw_properties_get(udata->stream_props, key) == NULL)
            pw_properties_set(udata->stream_props, key, str);
    }
}

static size_t pw_stream_get_buffer_size(struct pw_userdata *udata, struct pal_media_config spec, pal_stream_type_t type)
{
        uint32_t buffer_duration = PW_DEFAULT_BUFFER_DURATION_MS;
        size_t length = 0, frames = 0;
        switch (type) {
        case PAL_STREAM_DEEP_BUFFER:
            buffer_duration = PW_DEEP_BUFFER_BUFFER_DURATION_MS;
            break;
        case PAL_STREAM_LOW_LATENCY:
            buffer_duration = PW_LOW_LATENCY_BUFFER_DURATION_MS;
        default:
            break;
        }

        frames = spec.sample_rate * buffer_duration;
        length = ((frames * udata->frame_size) / 1000);

        return (length/udata->frame_size) * udata->frame_size;
}
static int pw_pal_fill_stream_info(struct pw_userdata *udata)
{
    udata->stream_attributes = calloc(1, sizeof(struct pal_stream_attributes));
    if (!udata->stream_attributes) { pw_log_error("failed to allocate PAL stream attributes"); return -ENOMEM; }
    udata->stream_attributes->type  = udata->stream_type;
    udata->stream_attributes->flags = 0;
    if (!udata->is_sva) {
        udata->stream_attributes->info.opt_stream_info.version      = 1;
        udata->stream_attributes->info.opt_stream_info.duration_us  = -1;
        udata->stream_attributes->info.opt_stream_info.has_video    = false;
        udata->stream_attributes->info.opt_stream_info.is_streaming = false;
    } else {
        udata->stream_attributes->info.voice_rec_info.version = 1;
    }

    if (udata->isplayback) {
        udata->stream_attributes->direction = PAL_AUDIO_OUTPUT;
        udata->stream_attributes->out_media_config.bit_width = 16;
        udata->stream_attributes->out_media_config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
        udata->stream_attributes->out_media_config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;
        udata->sink_buf_count = 4;
        if(!(udata->is_offload)) {
            udata->stream_attributes->out_media_config.sample_rate = udata->info.rate;
            switch (udata->stream_attributes->out_media_config.bit_width) {
                case 32: udata->stream_attributes->out_media_config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S32_LE; break;
                case 24: udata->stream_attributes->out_media_config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S24_3LE; break;
                default: udata->stream_attributes->out_media_config.aud_fmt_id = PAL_AUDIO_FMT_DEFAULT_PCM; break;
            }
            udata->stream_attributes->out_media_config.ch_info.channels = udata->info.channels;
            udata->sink_buf_size = pw_stream_get_buffer_size(udata, udata->stream_attributes->out_media_config, udata->stream_type);
        } else {
            udata->stream_attributes->flags  = PAL_STREAM_FLAG_NON_BLOCKING_MASK;
            udata->stream_attributes->out_media_config.sample_rate      = udata->codec_sample_rate;
            udata->stream_attributes->out_media_config.ch_info.channels = udata->codec_channels;
            udata->stream_attributes->out_media_config.aud_fmt_id       = udata->codec_aud_fmt_id;
            udata->sink_buf_size = 16484;
        }
    } else {
        udata->stream_attributes->direction = PAL_AUDIO_INPUT;
        if (udata->stream_type == PAL_STREAM_RAW) {
            udata->stream_attributes->info.opt_stream_info.version      = 1;
            udata->stream_attributes->info.opt_stream_info.isBitPerfect = true;
        }
        if (!udata->is_sva) {
            udata->stream_attributes->in_media_config.sample_rate = udata->info.rate;
            udata->stream_attributes->in_media_config.bit_width = 16;
            switch (udata->stream_attributes->in_media_config.bit_width) {
                case 32: udata->stream_attributes->in_media_config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S32_LE; break;
                case 24: udata->stream_attributes->in_media_config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S24_3LE; break;
                default: udata->stream_attributes->in_media_config.aud_fmt_id = PAL_AUDIO_FMT_DEFAULT_PCM; break;
            }
            udata->stream_attributes->in_media_config.ch_info.channels = udata->info.channels;
            udata->stream_attributes->in_media_config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
            udata->stream_attributes->in_media_config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;
            if (udata->info.channels >= 3)
                udata->stream_attributes->in_media_config.ch_info.ch_map[2] = PAL_CHMAP_CHANNEL_C;
            if (udata->info.channels >= 4) {
                udata->stream_attributes->in_media_config.ch_info.ch_map[2] = PAL_CHMAP_CHANNEL_LB;
                udata->stream_attributes->in_media_config.ch_info.ch_map[3] = PAL_CHMAP_CHANNEL_RB;
            }

            udata->source_buf_size = PW_DEFAULT_CAPTURE_QUANTUM_FRAMES * udata->frame_size;
            udata->source_buf_count = 4;
        } else {
            udata->stream_attributes->in_media_config.sample_rate  = udata->sva_cfg.sample_rate;
            udata->stream_attributes->in_media_config.bit_width    = SVA_BIT_WIDTH;
            udata->stream_attributes->in_media_config.aud_fmt_id   = PAL_AUDIO_FMT_PCM_S16_LE;
            udata->stream_attributes->in_media_config.ch_info.channels   = udata->sva_cfg.channels;
            udata->stream_attributes->in_media_config.ch_info.ch_map[0]  = PAL_CHMAP_CHANNEL_FL;
            udata->source_buf_size  = SVA_SOURCE_BUF_SIZE;
            udata->source_buf_count = SVA_SOURCE_BUF_COUNT;
        }
    }

    if (udata->pal_device) free(udata->pal_device);
    udata->pal_device = calloc(udata->no_of_devices, sizeof(struct pal_device));
    if (!udata->pal_device) {
    pw_log_error("failed to allocate PAL devices");
    free(udata->stream_attributes);
    udata->stream_attributes = NULL;
    return -ENOMEM;
}

    for (int i = 0; i < udata->no_of_devices; i++) {
        udata->pal_device[i].id = udata->pal_device_id[i];
        
        if (!udata->is_sva) {
            udata->pal_device[i].config.sample_rate = 48000;
            udata->pal_device[i].config.bit_width = 16;
            udata->pal_device[i].config.ch_info.channels = 2;
            udata->pal_device[i].config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
            udata->pal_device[i].config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;
            udata->pal_device[i].config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S16_LE;
        } else {
            udata->pal_device[i].config.sample_rate = SVA_SAMPLE_RATE;
            udata->pal_device[i].config.bit_width = SVA_BIT_WIDTH;
            udata->pal_device[i].config.ch_info.channels = SVA_CHANNELS;
            udata->pal_device[i].config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
            udata->pal_device[i].config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S16_LE;
        }
    } return 0;
}

static inline bool pw_stream_is_running(struct pw_userdata *udata)
{
    if (udata == NULL || udata->stream == NULL)
        return false;

    const char *err = NULL;
    enum pw_stream_state st = pw_stream_get_state(udata->stream, &err);

    if (st == PW_STREAM_STATE_ERROR) {
        pw_log_error("%s: stream is in ERROR state%s%s", __func__, err ? ": " : "", err ? err : "");
        return false;
    }

    return st == PW_STREAM_STATE_STREAMING;
}

/* ═══════════════════════════════════════════════════════════════
 * FNN+ DOA polling via PipeWire metadata
 * ═══════════════════════════════════════════════════════════════ */

static void doa_timer_set(struct pw_userdata *udata, bool enable)
{
    struct timespec ts = {
        .tv_sec  = udata->doa_poll_interval_ms / 1000,
        .tv_nsec = (long)(udata->doa_poll_interval_ms % 1000) * 1000000L,
    };
    pw_loop_update_timer(
        pw_context_get_main_loop(udata->context),
        udata->doa_timer,
        enable ? &ts : NULL,
        enable ? &ts : NULL,
        false);
    pw_log_info("DOA polling %s", enable ? "started" : "stopped");
}

static void doa_timer_cb(void *data, uint64_t expirations)
{
    struct pw_userdata *udata = data;
    char buf[32];
    char *abuf = NULL;
    int abuf_len, pos, i;
    pal_param_payload *get_payload = NULL;
    struct fnn_plus_doa_estimate_monitor_param_with_ts_t *config;
    int16_t *polar_axis0, *angle_map_axis0, *polar_axis1, *angle_map_axis1;
    uint16_t ax0_len, ax1_len;
    uint64_t ts_us;
    int ret;

    (void)expirations;

    if (!udata->stream_handle) {
        pw_log_debug("doa_timer_cb: stream not running, skipping");
        return;
    }

    ret = pal_stream_get_param(udata->stream_handle,
                               PAL_PARAM_ID_FNN_PLUS_DOA_ESTIMATE_MONITOR_WITH_TIMESTAMP,
                               &get_payload);
    if (ret || !get_payload) {
        pw_log_error("doa_timer_cb: pal_stream_get_param failed ret=%d", ret);
        free(get_payload);
        return;
    }

    config = (struct fnn_plus_doa_estimate_monitor_param_with_ts_t *)
             get_payload->payload;

    /* Variable-length arrays start at offset 20 (sizeof(*config)).
     * DSP sends ax0_len-4 real polar values before angle_map; we read 176 then
     * pad 4 zeros to keep output at ax0_len. angle_map starts at +ax0_len-4. */
    polar_axis0    = (int16_t *)((uint8_t *)config + sizeof(*config));
    angle_map_axis0 = polar_axis0    + (config->polar_activity_axis0_length - 4);
    polar_axis1    = angle_map_axis0 + config->polar_activity_axis0_length;
    angle_map_axis1 = polar_axis1    + config->polar_activity_axis1_length;

    snprintf(buf, sizeof(buf), "%d", (int)config->speech_probability_q15);
    pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                  "fnn.doa.speech_prob", "Spa:Int", buf);

    snprintf(buf, sizeof(buf), "%d", (int)config->current_talker_doa[0]);
    pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                  "fnn.doa.degrees", "Spa:Int", buf);

    snprintf(buf, sizeof(buf), "%u", (unsigned)config->polar_activity_axis0_length*2);
    pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                  "fnn.doa.axis0_len", "Spa:Int", buf);

    snprintf(buf, sizeof(buf), "%u", (unsigned)config->polar_activity_axis1_length);
    pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                  "fnn.doa.axis1_len", "Spa:Int", buf);

    ax0_len = config->polar_activity_axis0_length;
    ax1_len = config->polar_activity_axis1_length;

    if (ax0_len > 0) {
        int real_len = (ax0_len >= 4) ? (int)ax0_len - 4 : (int)ax0_len;
        abuf_len = (int)ax0_len * (WORD_LENGTH * 2) + 1;
        abuf = malloc(abuf_len);
        if (abuf) {
            pos = 0;
            /* real_len values from DSP, then pad 4 zeros to reach ax0_len */
            for (i = 0; i < real_len; i++)
                pos += snprintf(abuf + pos, abuf_len - pos,
                                i ? " %d" : "%d", (int)polar_axis0[i]);
            for (i = real_len; i < (int)ax0_len; i++)
                pos += snprintf(abuf + pos, abuf_len - pos, " 0");
            /* reversed copy: ax0_len-1 down to 0 */
            for (i = (int)ax0_len - 1; i >= real_len; i--)
                pos += snprintf(abuf + pos, abuf_len - pos, " 0");
            for (i = real_len - 1; i >= 0; i--)
                pos += snprintf(abuf + pos, abuf_len - pos,
                                " %d", (int)polar_axis0[i]);
            pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                          "fnn.doa.polar_axis0", "Spa:String", abuf);
            free(abuf);
            abuf = NULL;
        }
    } else {
        pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                      "fnn.doa.polar_axis0", "Spa:String", "");
    }

    if (ax0_len > 0) {
        abuf_len = (int)ax0_len * (WORD_LENGTH * 2) + 1;
        abuf = malloc(abuf_len);
        if (abuf) {
            pos = 0;
            for (i = 0; i < (int)ax0_len; i++)
                pos += snprintf(abuf + pos, abuf_len - pos,
                                i ? " %d" : "%d", (int)angle_map_axis0[i]);
            /* reversed copy: ax0_len-1 down to 0 */
            for (i = (int)ax0_len - 1; i >= 0; i--)
                pos += snprintf(abuf + pos, abuf_len - pos,
                                " %d", (int)angle_map_axis0[i]);
            pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                          "fnn.doa.angle_map0", "Spa:String", abuf);
            free(abuf);
            abuf = NULL;
        }
    } else {
        pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                      "fnn.doa.angle_map0", "Spa:String", "");
    }

    if (ax1_len > 0) {
        abuf_len = (int)ax1_len * WORD_LENGTH + 1;
        abuf = malloc(abuf_len);
        if (abuf) {
            pos = 0;
            for (i = 0; i < (int)ax1_len; i++)
                pos += snprintf(abuf + pos, abuf_len - pos,
                                i ? " %d" : "%d", (int)polar_axis1[i]);
            pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                          "fnn.doa.polar_axis1", "Spa:String", abuf);
            free(abuf);
            abuf = NULL;
        }
    } else {
        pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                      "fnn.doa.polar_axis1", "Spa:String", "");
    }

    if (ax1_len > 0) {
        abuf_len = (int)ax1_len * WORD_LENGTH + 1;
        abuf = malloc(abuf_len);
        if (abuf) {
            pos = 0;
            for (i = 0; i < (int)ax1_len; i++)
                pos += snprintf(abuf + pos, abuf_len - pos,
                                i ? " %d" : "%d", (int)angle_map_axis1[i]);
            pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                          "fnn.doa.angle_map1", "Spa:String", abuf);
            free(abuf);
            abuf = NULL;
        }
    } else {
        pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                      "fnn.doa.angle_map1", "Spa:String", "");
    }

    ts_us = ((uint64_t)config->session_time_msw << 32) | config->session_time_lsw;
    snprintf(buf, sizeof(buf), "%" PRIu64, ts_us);
    pw_impl_metadata_set_property(udata->doa_metadata, 0,
                                  "fnn.doa.timestamp_us", "Spa:Long", buf);

    free(get_payload);
}

static int on_doa_metadata_property(void *data, uint32_t subject,
                                    const char *key, const char *type,
                                    const char *value)
{
    struct pw_userdata *udata = data;
    (void)subject; (void)type;

    if (!key)
        return 0;

    if (spa_streq(key, "fnn.doa.enable")) {
        bool enable = value && spa_streq(value, "1");
        doa_timer_set(udata, enable);
    } else if (spa_streq(key, "fnn.doa.interval_ms")) {
        if (value) {
            uint32_t ms = (uint32_t)atoi(value);
            if (ms > 0) {
                udata->doa_poll_interval_ms = ms;
                /* restart timer with new interval if already running */
                if (udata->doa_timer)
                    doa_timer_set(udata, true);
            }
        }
    }
    return 0;
}

static const struct pw_metadata_events doa_ctrl_events = {
    PW_VERSION_METADATA_EVENTS,
    .property = on_doa_metadata_property,
};

static int handle_device_connection(struct pw_userdata *udata, bool state)
{
    int ret = 0;
    struct pal_device dev;
    if (!udata) return -EINVAL;

    if (udata->no_of_devices != 1) {
        pw_log_info("%s: combined playback selected, skip routing for jack '%s'",
            __func__, udata->jack_name);
        return 0;
    }

    pw_log_info("%s: processing device connection for jack '%s'", __func__, udata->jack_name);

    if (strstr(udata->jack_name, "DP")) {
        pal_param_device_connection_t *device_connection = (pal_param_device_connection_t *)
            calloc(1, sizeof(pal_param_device_connection_t));
        device_connection->connection_state = state;
        device_connection->id = udata->pal_device_id[0];
        ret = pal_set_param (PAL_PARAM_ID_DEVICE_CONNECTION, device_connection,
                sizeof(pal_param_device_connection_t));
        free(device_connection);
        return ret;
    }
    else if (strstr(udata->jack_name, "Headset")) {

        if (!pw_stream_is_running(udata) || !udata->stream_handle) {
            pw_log_error("%s: stream not streaming; skip headset routing", __func__);
            return 0;
        }

        const pal_device_id_t target = udata->isplayback
            ? (state ? PAL_DEVICE_OUT_WIRED_HEADSET : PAL_DEVICE_OUT_SPEAKER)
            : (state ? PAL_DEVICE_IN_WIRED_HEADSET  : PAL_DEVICE_IN_SPEAKER_MIC);

        memset(&dev, 0, sizeof(dev));
        dev.id = target;

        ret = pal_stream_set_device(udata->stream_handle, 1, &dev);
        if (ret) {
            pw_log_error("%s: pal_stream_set_device(%d) failed: %d", __func__, target, ret);
            return ret;
        }
        return 0;
    }
    return 0;
}


static void handle_jack_boot_event(struct pw_userdata *udata)
{
    int fd = udata->jack_fd;
    int connected = 0;
    uint8_t sw_bitmask[NUM_BYTES];

    memset(sw_bitmask, 0, sizeof(sw_bitmask));
    // Query current switch state
    if (ioctl(fd, EVIOCGSW(sizeof(sw_bitmask)), sw_bitmask) >= 0) {
        // Check for HDMI/DP jack state
        if (BIT_VALUE(SW_LINEOUT_INSERT, sw_bitmask))
            connected = 1;

        if (connected) {
            pw_log_info("%s: Connected (boot time)", udata->jack_name);
            if(handle_device_connection(udata, true))
                pw_log_error("Failed to handle device connection");
        }
    } else {
        pw_log_error("Failed to query initial jack state");
    }
}

static void on_jack_event(void *userdata, int fd, uint32_t mask)
{
    struct pw_userdata *udata = userdata;
    char name[256] = {0,};
    struct input_event ev;

    ioctl(fd, EVIOCGNAME(sizeof(name)), name);
    if (!strstr(name, udata->jack_name))
        return;

    if (mask & (SPA_IO_ERR | SPA_IO_HUP)) {
        pw_log_error("error or hang-up on the hdmi/dp fd");
        pw_loop_destroy_source(pw_context_get_main_loop(udata->context), udata->jack_src);
        udata->jack_src = NULL;

        if (udata->jack_fd >= 0) {
            close(udata->jack_fd);
            udata->jack_fd = -1;
        }
        return;
    }

    ssize_t ret = read(fd, &ev, sizeof(ev));

    if (ret == sizeof(ev)) {
        if (ev.type != EV_SW)
            return;

        if (ev.code == SW_LINEOUT_INSERT || ev.code == SW_HEADPHONE_INSERT) {
            const char *state = ev.value ? "Connected" : "Disconnected";
            pw_log_info("Jack (%s): %s", udata->jack_name, state);

            if (handle_device_connection(udata, ev.value ? true : false))
                pw_log_error("Failed to handle %s device connection",udata->jack_name);
        }
    } else if (ret < 0) {
        pw_log_error("Error reading event: %s", strerror(errno));
    } else {
        pw_log_error("Short read: got %zd bytes", ret);
    }
}

static int jack_open_fd(struct pw_userdata *udata)
{
    int ret = 0;
    DIR *d = opendir(DEV_INPUT_DIR);
    if (d == NULL) {
        pw_log_error("opendir() failed");
        ret = -ENOENT;
        goto exit;
    }

    struct dirent *dir;
    while ((dir = readdir(d)) != NULL) {
        /* Filter out non block devices and files that don't have
           the right prefix. */
        if (dir->d_type != DT_CHR ||
                strncmp(FILE_PREFIX, dir->d_name,
                    strlen(FILE_PREFIX)) != 0)
            continue;

        char filepath[512];
        snprintf(filepath, sizeof(filepath), "%s/%s",
            DEV_INPUT_DIR, dir->d_name);
        int fd = open(filepath, O_RDONLY);
        if (fd < 0) {
            pw_log_error("open() failed %s", filepath);
            continue;
        }

        char name[256] = {0,};
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);

        /* Search for the keyword in the input's name. */
        if (strstr(name, udata->jack_name) != NULL) {
            closedir(d);
            return fd;
        }

        close(fd);
    }

    closedir(d);
    ret = -EINVAL;
exit:
    pw_log_error("No jack input device found in %s", DEV_INPUT_DIR);
    return ret;
}

static int jack_register(struct pw_userdata *udata)
{
    int ret = 0;
    udata->jack_fd = jack_open_fd(udata);
    if (udata->jack_fd < 0) {
        ret = -EBADFD;
        goto exit;
    }

    ret = fcntl(udata->jack_fd, F_SETFL, O_NONBLOCK);
    if (ret < 0) {
        pw_log_error("fcntl() failed");
        goto exit;
    }

    udata->jack_src = pw_loop_add_io(pw_context_get_main_loop(udata->context), udata->jack_fd,
            SPA_IO_IN | SPA_IO_ERR | SPA_IO_HUP, true, on_jack_event, udata);

    if (udata->jack_src == NULL) {
        pw_log_error("pw_loop_add_io failed for jack_fd=%d", udata->jack_fd);
        ret = -EIO;
    }

exit:
    return ret;
}

static bool pw_pal_codec_type_to_pal(const char *s, pal_audio_fmt_t *f, uint32_t *t) {
    if (!s) return false;
    if (strcasecmp(s,"mp3")==0)      { *f=PAL_AUDIO_FMT_MP3;      *t=SPA_MEDIA_SUBTYPE_mp3;    return true; }
    if (strcasecmp(s,"aac")==0)      { *f=PAL_AUDIO_FMT_AAC;      *t=SPA_MEDIA_SUBTYPE_aac;    return true; }
    if (strcasecmp(s,"aac_adts")==0) { *f=PAL_AUDIO_FMT_AAC_ADTS; *t=SPA_MEDIA_SUBTYPE_aac;    return true; }
    if (strcasecmp(s,"aac_adif")==0) { *f=PAL_AUDIO_FMT_AAC_ADIF; *t=SPA_MEDIA_SUBTYPE_aac;    return true; }
    if (strcasecmp(s,"aac_latm")==0) { *f=PAL_AUDIO_FMT_AAC_LATM; *t=SPA_MEDIA_SUBTYPE_aac;    return true; }
    if (strcasecmp(s,"flac")==0)     { *f=PAL_AUDIO_FMT_FLAC;     *t=SPA_MEDIA_SUBTYPE_flac;   return true; }
    if (strcasecmp(s,"vorbis")==0)   { *f=PAL_AUDIO_FMT_VORBIS;   *t=SPA_MEDIA_SUBTYPE_vorbis; return true; }
    if (strcasecmp(s,"opus")==0)     { *f=PAL_AUDIO_FMT_OPUS;     *t=SPA_MEDIA_SUBTYPE_opus;   return true; }
    if (strcasecmp(s,"wma")==0||strcasecmp(s,"wma_std")==0) { *f=PAL_AUDIO_FMT_WMA_STD; *t=SPA_MEDIA_SUBTYPE_wma; return true; }
    if (strcasecmp(s,"wma_pro")==0)  { *f=PAL_AUDIO_FMT_WMA_PRO;  *t=SPA_MEDIA_SUBTYPE_wma;    return true; }
    return false;
}

static uint32_t pw_pal_get_u32(const struct pw_properties *p, const char *k, uint32_t d) {
    const char *s = pw_properties_get(p, k);
    if (!s) return d;
    char *e; unsigned long v = strtoul(s, &e, 10);
    return (e==s||*e) ? d : (uint32_t)v;
}

SPA_EXPORT
int pipewire__module_init(struct pw_impl_module *module, const char *args)
{
    struct pw_context *context = pw_impl_module_get_context(module);
    struct pw_properties *props = NULL;
    const char *offload = NULL;
    uint32_t id = pw_global_get_id(pw_impl_module_get_global(module));
    uint32_t pid = getpid();
    struct pw_userdata *udata;
    const char *str, *value, *role;
    int res = 0;

    PW_LOG_TOPIC_INIT(log_topic);

    udata = calloc(1, sizeof(struct pw_userdata));
    if (udata == NULL)
        return -errno;
    udata->jack_fd = -1;
    udata->udata_refcount = 1; 
    if (args == NULL)
        args = "";

    props = pw_properties_new_string(args);
    if (props == NULL) {
        res = -errno;
        pw_log_error( "can't create properties: %m");
        goto error;
    }
    udata->props = props;

    udata->stream_props = pw_properties_new(NULL, NULL);
    if (udata->stream_props == NULL) {
        res = -errno;
        pw_log_error( "can't create properties: %m");
        goto error;
    }

    udata->module = module;
    udata->context = context;
    res = agm_init();
    if (res) {
        pw_log_error("%s: agm init failed\n", __func__);
        goto error;
    }
    res = pal_init();
    if (res) {
        pw_log_error("%s: pal init failed\n", __func__);
        goto error;
    }
    if (pw_properties_get(props, PW_KEY_NODE_VIRTUAL) == NULL)
        pw_properties_set(props, PW_KEY_NODE_VIRTUAL, "true");

    if (pw_properties_get(props, PW_KEY_MEDIA_CLASS) == NULL)
        pw_properties_set(props, PW_KEY_MEDIA_CLASS, "Audio/Sink");

    value = pw_properties_get(props, PW_KEY_MEDIA_CLASS);
    if (value) {
        if (strstr(value, "Sink")) {
            udata->isplayback = true;
            udata->pal_device_id[0] = PAL_DEVICE_OUT_SPEAKER;
        }
        else {
            udata->isplayback = false;
            if (!udata->is_sva) {
                udata->pal_device_id[0] = PAL_DEVICE_IN_SPEAKER_MIC;
            }
        }
    }

    udata->no_of_devices = 1;
    value = pw_properties_get(props, PW_KEY_NODE_NAME);
    if (value) {
        if (strstr(value, "pal_sink_speaker"))
            udata->pal_device_id[0] = PAL_DEVICE_OUT_SPEAKER;
        else if (strstr(value, "pal_sink_headset"))
            udata->pal_device_id[0] = PAL_DEVICE_OUT_WIRED_HEADSET;
        else if (strstr(value, "pal_source_speaker_mic_raw"))
            udata->pal_device_id[0] = PAL_DEVICE_IN_SPEAKER_MIC;
        else if (strstr(value, "pal_source_speaker_mic"))
            udata->pal_device_id[0] = PAL_DEVICE_IN_SPEAKER_MIC;
        else if (strstr(value, "pal_source_headset_mic_raw"))
            udata->pal_device_id[0] = PAL_DEVICE_IN_WIRED_HEADSET;
        else if (strstr(value, "pal_source_headset_mic"))
            udata->pal_device_id[0] = PAL_DEVICE_IN_WIRED_HEADSET;
        else if (strstr(value, "pal_sink_dp_out"))
            udata->pal_device_id[0] = PAL_DEVICE_OUT_AUX_DIGITAL;
        else if (strstr(value, "pal_sink_dp1_out"))
            udata->pal_device_id[0] = PAL_DEVICE_OUT_AUX_DIGITAL_1;
        else if (strstr(value, "pal_sink_hdmi_out"))
            udata->pal_device_id[0] = PAL_DEVICE_OUT_HDMI;
        else if (strstr(value, "pal_sink_combined")) {
            udata->pal_device_id[0] = PAL_DEVICE_OUT_WIRED_HEADSET;
            udata->pal_device_id[1] = PAL_DEVICE_OUT_SPEAKER;
            udata->no_of_devices = 2;
        }
        else if (strstr(value, "pal_source_voice_ui")) {
            udata->pal_device_id[0] = PAL_DEVICE_IN_HANDSET_VA_MIC;
            udata->is_sva = true;  
        }
    }

    if (pw_properties_get(props, PW_KEY_MEDIA_ROLE) == NULL) {
        if (!udata->is_sva)
            pw_properties_set(props, PW_KEY_MEDIA_ROLE, "notification");
        else
            pw_properties_set(props, PW_KEY_MEDIA_ROLE, "VoiceUI");
    }

    role = pw_properties_get(props, PW_KEY_MEDIA_ROLE);

    if (udata->is_sva || (role && strstr(role, "VoiceUI"))) {
        udata->stream_type = PAL_STREAM_VOICE_UI;
        udata->is_sva = true;
    } else if (role && udata->isplayback) { 
            if (strstr(role,"music"))
                udata->stream_type = PAL_STREAM_DEEP_BUFFER;
            else
                udata->stream_type = PAL_STREAM_LOW_LATENCY;
    } else if (role && !udata->isplayback && strstr(role, "raw")) {
        udata->stream_type = PAL_STREAM_RAW;
    } else {
        udata->stream_type = PAL_STREAM_DEEP_BUFFER;
    }

    if (pw_properties_get(props, PW_KEY_NODE_NAME) == NULL)
        pw_properties_setf(props, PW_KEY_NODE_NAME, "example-sink-%u-%u", pid, id);

    if (pw_properties_get(props, PW_KEY_NODE_DESCRIPTION) == NULL)
        pw_properties_set(props, PW_KEY_NODE_DESCRIPTION,
        pw_properties_get(props, PW_KEY_NODE_NAME));

    if ((str = pw_properties_get(props, "stream.props")) != NULL)
        pw_properties_update_string(udata->stream_props, str, strlen(str));

    offload = pw_properties_get(udata->stream_props, "compress.offload");
    udata->is_offload = offload && strcmp(offload, "true") == 0;

    if ((str = pw_properties_get(props, "jack-name")) != NULL)
        snprintf(udata->jack_name, sizeof(udata->jack_name), "%s", str);

    pw_pal_set_props(udata, props, PW_KEY_AUDIO_RATE);
    pw_pal_set_props(udata, props, PW_KEY_AUDIO_CHANNELS);
    pw_pal_set_props(udata, props, SPA_KEY_AUDIO_POSITION);
    pw_pal_set_props(udata, props, PW_KEY_NODE_NAME);
    pw_pal_set_props(udata, props, PW_KEY_NODE_DESCRIPTION);
    pw_pal_set_props(udata, props, PW_KEY_NODE_GROUP);
    pw_pal_set_props(udata, props, PW_KEY_NODE_LATENCY);
    pw_pal_set_props(udata, props, PW_KEY_NODE_VIRTUAL);
    pw_pal_set_props(udata, props, PW_KEY_MEDIA_CLASS);

    pw_pal_fetch_audio_info(udata->stream_props, &udata->info);
    if (udata->is_sva) {
        
        udata->frame_size    = SVA_FRAME_SIZE_BYTES; 
    } else if (!udata->is_offload) {
        udata->frame_size = pw_pal_get_frame_size(&udata->info);
        if (udata->frame_size == 0) {
            res = -EINVAL;
            pw_log_error("can't parse audio format");
            goto error;
        }
    } else {
        udata->codec_aud_fmt_id=PAL_AUDIO_FMT_MP3; udata->codec_spa_subtype=SPA_MEDIA_SUBTYPE_mp3;
        udata->codec_sample_rate=48000; udata->codec_channels=2; udata->codec_bit_rate=128000;
        const char *cs = pw_properties_get(udata->stream_props, "codec.type");
        if (!pw_pal_codec_type_to_pal(cs, &udata->codec_aud_fmt_id, &udata->codec_spa_subtype))
            pw_log_info("codec.type unknown, defaulting to MP3");
        udata->codec_sample_rate = pw_pal_get_u32(udata->stream_props, "codec.sample_rate", udata->codec_sample_rate);
        udata->codec_channels    = pw_pal_get_u32(udata->stream_props, "codec.channels",    udata->codec_channels);
        udata->codec_bit_rate    = pw_pal_get_u32(udata->stream_props, "codec.bit_rate",    udata->codec_bit_rate);
        udata->codec_aac_audio_object_type = pw_pal_get_u32(udata->stream_props,
                "codec.aac.audio_object_type", 0);
        if (udata->codec_aac_audio_object_type == 0)
            udata->codec_aac_audio_object_type =
                    pw_pal_aac_object_type_from_codec_data(
                            pw_properties_get(udata->stream_props,
                                    "codec.aac.codec_data"));
        pw_pal_normalize_aac_config(udata);
        pw_log_info("compress offload codec=%s format=0x%x rate=%u channels=%u object_type=%u",
                cs ? cs : "mp3", udata->codec_aud_fmt_id,
                udata->codec_sample_rate, udata->codec_channels,
                udata->codec_aac_audio_object_type);
        udata->stream_type = PAL_STREAM_COMPRESSED;
        udata->frame_size = 16;
        pw_properties_set(udata->stream_props, PW_KEY_MEDIA_CLASS, "Audio/Sink");
        pw_properties_set(udata->stream_props, PW_KEY_AUDIO_FORMAT, "encoded");
        pw_properties_set(udata->stream_props, "audio.coding.format", cs?cs:"mp3");
    }
    udata->core = pw_context_get_object(udata->context, PW_TYPE_INTERFACE_Core);
    if (udata->core == NULL) {
        str = pw_properties_get(props, PW_KEY_REMOTE_NAME);
        udata->core = pw_context_connect(udata->context,
                pw_properties_new(
                    PW_KEY_REMOTE_NAME, str,
                    NULL),
                0);
        udata->do_disconnect = true;
    }

    if (udata->core == NULL) {
        res = -errno;
        pw_log_error("can't connect: %m");
        goto error;
    }

    pw_proxy_add_listener((struct pw_proxy*)udata->core,
            &udata->core_proxy_listener,
            &pw_pal_proxy_events_core, udata);
    pw_core_add_listener(udata->core,
            &udata->core_listener,
            &pw_pal_events_core, udata);

    if (udata->is_sva) {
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
        /* Parse SVA config from module args */
        if ((str = pw_properties_get(props, "sva.sound.model.path")) != NULL) {
            int n = snprintf(udata->sva_cfg.model_path, sizeof(udata->sva_cfg.model_path), "%s", str);
            if (n < 0 || (size_t)n >= sizeof(udata->sva_cfg.model_path)) {
                pw_log_error("SVA: sva.sound.model.path too long (max %zu bytes)",
                            sizeof(udata->sva_cfg.model_path) - 1);
                res = -ENAMETOOLONG;
                goto error;
            }
        }
        if ((str = pw_properties_get(props, "sva.confidence.level")) != NULL) {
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

        if ((str = pw_properties_get(props, "sva.lab.duration")) != NULL) {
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
        if ((str = pw_properties_get(props, "sva.lab.enabled")) != NULL)
            udata->sva_cfg.lab_enabled = spa_streq(str, "true");
        else
            udata->sva_cfg.lab_enabled = true;
        if ((str = pw_properties_get(props, "sva.mode")) != NULL)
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
        /* Create the SVA PipeWire stream with PAL's fixed capture format. */
        udata->info.format = SPA_AUDIO_FORMAT_S16_LE;
        udata->info.rate = SVA_SAMPLE_RATE;
        udata->info.channels = SVA_CHANNELS;
        udata->info.position[0] = SPA_AUDIO_CHANNEL_MONO;
        udata->frame_size = SVA_FRAME_SIZE_BYTES;
        if ((res = pw_pal_fill_stream_info(udata)) < 0)
            goto error;
        if ((res = pw_pal_create_stream(udata)) < 0)
            goto error;
        pw_impl_module_add_listener(module, &udata->module_listener,
                                    &pw_pal_events_module, udata);
        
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

    if ((res = pw_pal_fill_stream_info(udata)) < 0)
        goto error;
    if ((res = pw_pal_create_stream(udata)) < 0)
        goto error;
    pw_impl_module_add_listener(module, &udata->module_listener, &pw_pal_events_module, udata);

    /* Create FNN+ DOA metadata object only for capture (VA) instances.
     * Playback instances have no FNN stream handle so pal_stream_get_param
     * would always fail with -EINVAL. */
    if (!udata->isplayback) {
        udata->doa_metadata = pw_context_create_metadata(udata->context,
                                                         "fnn-doa", NULL, 0);
        if (udata->doa_metadata) {
            pw_impl_metadata_register(udata->doa_metadata, NULL);
            struct pw_metadata *m = pw_impl_metadata_get_implementation(
                                        udata->doa_metadata);
            pw_metadata_add_listener(m, &udata->doa_ctrl_listener,
                                     &doa_ctrl_events, udata);
            udata->doa_poll_interval_ms = DOA_POLL_INTERVAL_MS;
            udata->doa_timer = pw_loop_add_timer(
                pw_context_get_main_loop(udata->context),
                doa_timer_cb, udata);
            pw_log_info("FNN+ DOA metadata and timer created");
        } else {
            pw_log_error("failed to create fnn-doa metadata");
        }
    }

    if (udata->jack_name && udata->jack_name[0] != '\0') {
        if(jack_register(udata))
            pw_log_error("failed to register jack event for %s", udata->jack_name);
        else {
            handle_jack_boot_event(udata);
        }
    }
    return 0;

error:
    pw_pal_userdata_destroy(udata);
    return res;
}