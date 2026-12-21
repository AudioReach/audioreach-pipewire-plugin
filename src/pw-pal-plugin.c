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
#include <pipewire/thread.h>
#include <PalApi.h>
#include <PalDefs.h>
#include "fnn_plus_calibration_api_fvxv.h"
#include <agm/agm_api.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/prctl.h>
#include "SoundTriggerUtils.h"
#include "pw-pal-card.h"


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
#define MAX_DEVICES PW_PAL_CARD_MAX_PAL_DEVICES
#define PW_DEFAULT_CAPTURE_QUANTUM_FRAMES 1024
#define SVA_DEBUG_DUMP_LOCATION "/tmp"
#define PW_PAL_IO_RING_FRAMES 32768     /* frames of a sink's writer ring */
#define PW_PAL_IO_CAPTURE_READS 8       /* reads of a source's ring */
#define PW_PAL_MAX_PCM_CHANNELS 8
#define PW_PAL_CTL_CALL(w, call)   /* a PAL control call, seen by the I/O thread's gate */ \
    ({ int rc__; pw_pal_io_ctl(w, 1); rc__ = (call); pw_pal_io_ctl(w, -1); rc__; })
#define SVA_LAB_READ_CHUNK 4096
#define SVA_SOURCE_BUF_SIZE 512
#define SVA_SOURCE_BUF_COUNT 8
#define SVA_BIT_WIDTH 16
#define SVA_SAMPLE_RATE 16000
#define SVA_LAB_DURATION 2000
#define SVA_FRAME_SIZE_BYTES 2
#define SVA_PHRASE_ID 1
#define SVA_NUM_SOUND_MODELS 3
#define SVA_PDK_CONFIDENCE_LEVEL 40
#define SVA_PDK_CONFIDENCE_LEVEL_DEFAULT 60
#define SVA_HIST_BUFFER_DURATION_MSEC 1750
#define SVA_PREROLL_DURATION_MSEC 250
#define ST_CONFIG_VERSION_V2 0x2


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
    uint32_t sample_rate;       // sva.sample.rate (default 16000)
    uint32_t channels;          // sva.channels (default 1)
    uint32_t bit_width;         // sva.bit.width (default 16)
};

struct sva_runtime {
      bool detection_pending;         // set by PAL callback
      uint32_t detection_confidence;  // from detection event
      uint64_t kwd_start_ts;          // keyword start timestamp
      uint64_t kwd_end_ts;            // keyword end timestamp
      bool lab_draining;              // true while draining LAB buffer post-detection
      uint32_t lab_bytes_read;        // bytes drained so far
      uint32_t lab_bytes_total;       // target bytes = lab_duration worth of PCM
      FILE *lab_dump_fp;              // raw PCM dump of LAB drain, for debug/verification
};


struct pw_pal_io;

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
    struct spa_audio_info_raw info;
    uint32_t frame_size;
    struct spa_audio_info format;

    /* PAL opens with the negotiated format; audio.rate, audio.channels and audio.format
     * in the node properties pin a field.  Not for Voice UI and compressed offload. */
    bool follow_format;
    bool pin_rate, pin_channels, pin_format;

    unsigned int do_disconnect:1;

    pal_stream_handle_t *stream_handle;
    struct pal_device *pal_device;
    struct pal_stream_attributes *stream_attributes;
    bool isplayback;
    pal_stream_type_t stream_type;
    pal_device_id_t pal_device_id[MAX_DEVICES];
    uint32_t no_of_devices;
    bool is_offload;

    /* Card routing: a route changes only the PAL devices, never the stream type.
     * pal_device_*: devices the route wants; active_*: devices the stream runs on;
     * switch_pending: a switch that came in during pal_stream_start(), applied by the
     * starter.  stream_lock is never held across pal_stream_start(). */
    struct pw_pal_card_binding *card_binding;
    pthread_mutex_t stream_lock;
    bool switch_pending;
    bool switcher_running;
    pal_device_id_t active_device_id[MAX_DEVICES];
    uint32_t active_no_of_devices;

    /* Volume last set on the node, kept under stream_lock and sent to PAL when the stream
     * has started and on every change.  vol_set: received; vol_master, vol_ch[vol_n_ch],
     * vol_mute: Props volume, channelVolumes, mute. */
    bool            vol_set;
    bool            vol_mute;
    float           vol_master;
    uint32_t        vol_n_ch;
    float           vol_ch[SPA_AUDIO_MAX_CHANNELS];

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
    /* IO_Buffers area of a capture node's port (NULL without a link); see
     * pw_pal_capture_reset_io(). */
    struct spa_io_buffers *buf_io;
    bool pal_ready;
    bool pal_wait_logged;

    struct spa_source *jack_src;
    struct spa_source *vol_event;   /* publishes the volume Props on the main loop */
    /* Deferred open (pw_pal_start_deferred()): start_event runs the start on the main loop
     * when the closers are done; start_waiting and start_next place the node in
     * pw_pal_start_waiters.  Guarded by pw_pal_closers_lock. */
    struct spa_source *start_event;
    struct pw_userdata *start_next;
    bool start_waiting;
    int jack_fd;
    char jack_name[MAX_NAME_LENGTH];

    volatile bool   stream_ready;     /* set true once pal_stream_start returns */
    volatile bool   stop_requested;   /* set true when stream must stop */
    uint32_t        open_gen;         /* bumped on every pal_stream_open, under stream_lock */

    /* this node holds one reference taken by pal_init(), to be given back with pal_deinit() */
    bool            pal_inited;

    /* Writer (sink) or reader (source) thread of a PCM node: process() only copies between
     * its buffer and a ring.  Set under stream_lock, used by process() under io_lock.  The
     * offload sink writes from process(). */
    struct pw_pal_io *io;
    pthread_mutex_t io_lock;

    /* Pause, resume, flush and drain of the open playback stream, run by the control thread
     * (pw_pal_pctl_thread()), never on the main loop.  A node that leaves STREAMING keeps
     * its stream open and paused.  Under stream_lock; pal_stream_open() resets all but
     * pause_enabled (property pal.pause) and no_pal_pause (a pause or resume failed: close
     * on pause).  want_paused, pal_paused: wanted and actual state; flush_req, drain_req:
     * pending commands.  wr_lock: held by an offload process() across pal_stream_write(). */
    bool            pause_enabled;
    bool            no_pal_pause;
    bool            want_paused;
    bool            pal_paused;
    bool            flush_req;
    bool            drain_req;
    bool            pctl_running;
    pthread_mutex_t wr_lock;

    bool is_sva;
    enum sva_state sva_state;           
    pal_stream_handle_t *sva_pal_handle;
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
};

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
static int pw_pal_apply_volume_locked(struct pw_userdata *udata, bool at_start);

static const char *pw_pal_node_name(const struct pw_userdata *udata)
{
    return udata->stream_props ? pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME) : "";
}

/*
 * Per-node thread for the blocking PAL calls (writer of a sink, reader of a source).
 * process() only copies to or from a ring and never waits for PAL.  The struct outlives
 * the node, so a stream stuck in PAL cannot block the main loop.  lock and cv guard the
 * fields marked (L); failed is also read atomically.
 */
struct pw_pal_io {
    pthread_t       thread;
    pal_stream_handle_t *handle;
    bool            capture;
    uint32_t        frame_size;
    uint32_t        chunk;      /* sink: size of the last buffer queued; source: size of a read */
    uint32_t        period;     /* sink: size of every PAL write, 0: pieces of chunk */
    struct spa_ringbuffer rb;
    uint8_t        *buf;
    uint32_t        size;       /* power of two */
    sem_t           sem;        /* sink: posted per buffer and per request */
    uint32_t        dropped;    /* buffers or reads that found the ring full */
    pthread_mutex_t lock;
    pthread_cond_t  cv;
    bool            running;    /* (L) cleared to stop */
    bool            failed;     /* (L) a PAL call failed, process() closes the stream */
    int             ctl;        /* (L) control calls (start, pause, switch, ...) on this stream */
    uint32_t        ctl_done;   /* (L) control calls that have ended */
    bool            hold;       /* (L) sink pause: the writer starts no PAL write ... */
    bool            parked;     /* (L) ... and is in none */
    bool            drain_req;  /* (L) play out the queue now, drain_ack counts the times done */
    uint32_t        drain_ack;
    int             refs;       /* the stream until the closer has joined the thread, and control threads */
};

static inline bool pw_pal_io_failed(const struct pw_pal_io *w)
{
    return __atomic_load_n(&w->failed, __ATOMIC_SEQ_CST);
}

static inline uint32_t pw_pal_io_chunk(const struct pw_pal_io *w)
{
    return __atomic_load_n(&w->chunk, __ATOMIC_SEQ_CST);
}

/* what the writer hands PAL in one write: the buffer size of the stream type, else what process() queued */
static inline uint32_t pw_pal_io_wsize(const struct pw_pal_io *w)
{
    return w->period ? w->period : SPA_MAX(pw_pal_io_chunk(w), w->frame_size);
}

static void pw_pal_io_thread_init(const char *name)
{
    int res;

    prctl(PR_SET_NAME, name, 0, 0, 0);
    /* realtime priority like PipeWire's own threads; without rtkit or rlimits the thread runs normally */
    res = pw_thread_utils_acquire_rt((struct spa_thread *)pthread_self(), -1);
    if (res < 0)
        pw_log_info("%s: no realtime priority (%s)", name, spa_strerror(res));
}

static void pw_pal_io_fail(struct pw_pal_io *w)
{
    pthread_mutex_lock(&w->lock);
    __atomic_store_n(&w->failed, true, __ATOMIC_SEQ_CST);
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->lock);
}

/*
 * A PAL control call (start, stop, switch, pause, ...) is in or waiting for PAL.  The
 * I/O thread makes no PAL call meanwhile (pw_pal_io_gate()): PAL's mutex is unfair and
 * would go to the next read or write again.  w may be NULL.
 */
static void pw_pal_io_ctl(struct pw_pal_io *w, int delta)
{
    if (w == NULL)
        return;
    pthread_mutex_lock(&w->lock);
    w->ctl += delta;
    if (delta < 0) {
        w->ctl_done++;
        pthread_cond_broadcast(&w->cv);
    }
    pthread_mutex_unlock(&w->lock);
}

/*
 * Before each PAL call of the I/O thread: wait while held or a control call is active.
 * *drain: a drain is requested; *seq: ended control calls (pw_pal_io_wait_ctl()).
 * False when the thread is to stop.
 */
static bool pw_pal_io_gate(struct pw_pal_io *w, bool *drain, uint32_t *seq)
{
    bool run;

    pthread_mutex_lock(&w->lock);
    while (w->running && (w->hold || w->ctl > 0)) {
        if (w->hold && !w->parked) {
            w->parked = true;
            pthread_cond_broadcast(&w->cv);
        }
        pthread_cond_wait(&w->cv, &w->lock);
    }
    if (drain)
        *drain = w->drain_req;
    if (seq)
        *seq = w->ctl_done;
    run = w->running;
    pthread_mutex_unlock(&w->lock);
    return run;
}

/* a read failed: nothing to try again with until a control call has ended since seq, or the thread is to stop */
static void pw_pal_io_wait_ctl(struct pw_pal_io *w, uint32_t seq)
{
    pthread_mutex_lock(&w->lock);
    while (w->running && w->ctl_done == seq)
        pthread_cond_wait(&w->cv, &w->lock);
    pthread_mutex_unlock(&w->lock);
}

/* one blocking write to PAL, continued after a short one; a failed one ends the stream (process() closes it) */
static int pw_pal_writer_write(struct pw_pal_io *w, const uint8_t *data, uint32_t n)
{
    uint32_t off = 0;

    while (off < n) {
        struct pal_buffer pal_buf = { .buffer = (void *)(data + off), .size = n - off };
        int rc = pal_stream_write(w->handle, &pal_buf);

        if (rc <= 0) {
            pw_log_error("pal_stream_write failed: %d", rc);
            pw_pal_io_fail(w);
            return rc < 0 ? rc : -EIO;
        }
        off += SPA_MIN((uint32_t)rc, n - off);
    }
    return 0;
}

/* Play out the queue, padded with silence to a PAL write.  upto: ring write index, NULL: all. */
static void pw_pal_writer_flush(struct pw_pal_io *w, uint8_t *tmp, const uint32_t *upto)
{
    const uint32_t fs = w->frame_size;

    for (;;) {
        uint32_t ridx, n = pw_pal_io_wsize(w), take;
        int32_t queued = spa_ringbuffer_get_read_index(&w->rb, &ridx);

        if (upto != NULL && (int32_t)(*upto - ridx) < queued)
            queued = (int32_t)(*upto - ridx);
        if (queued < (int32_t)fs)
            break;
        take = SPA_MIN((uint32_t)queued - (uint32_t)queued % fs, n);
        spa_ringbuffer_read_data(&w->rb, w->buf, w->size, ridx & (w->size - 1), tmp, take);
        spa_ringbuffer_read_update(&w->rb, ridx + take);
        if (w->period && take < n) {
            memset(tmp + take, 0, n - take);
            take = n;
        }
        if (pw_pal_writer_write(w, tmp, take) < 0)
            break;
    }
}

static void *pw_pal_writer_thread(void *arg)
{
    struct pw_pal_io *w = arg;
    const uint32_t fs = w->frame_size;
    uint8_t *tmp = malloc(w->size);
    bool held;

    pw_pal_io_thread_init("pal-writer");
    if (!tmp) {
        pw_pal_io_fail(w);
        return NULL;
    }
    for (;;) {
        sem_wait(&w->sem);
        for (;;) {
            uint32_t ridx, n;
            int32_t filled;
            bool drain;

            if (!pw_pal_io_gate(w, &drain, NULL))
                goto stop;
            if (drain) {
                uint32_t upto;

                spa_ringbuffer_get_write_index(&w->rb, &upto);
                pw_pal_writer_flush(w, tmp, &upto);
                pthread_mutex_lock(&w->lock);
                w->drain_req = false;
                w->drain_ack++;
                pthread_cond_broadcast(&w->cv);
                pthread_mutex_unlock(&w->lock);
                continue;
            }
            filled = spa_ringbuffer_get_read_index(&w->rb, &ridx);
            if (filled < 0)
                filled = 0;
            n = pw_pal_io_wsize(w);
            if ((uint32_t)filled > SPA_MAX(w->size / 4, n)) {
                /* a lag, the DSP stopped taking data: playing it would keep the stream late, keep one write */
                uint32_t skip = (uint32_t)filled - n;

                skip -= skip % fs;
                pw_log_warn("playback is %u bytes behind, dropped", skip);
                ridx += skip;
                spa_ringbuffer_read_update(&w->rb, ridx);
                filled -= skip;
            }
            if (w->period) {
                if ((uint32_t)filled < n)       /* a short rest waits for the next buffer */
                    break;
            } else {
                n = SPA_MIN((uint32_t)filled, n);
                n -= n % fs;
                if (n == 0)
                    break;
            }
            spa_ringbuffer_read_data(&w->rb, w->buf, w->size, ridx & (w->size - 1), tmp, n);
            spa_ringbuffer_read_update(&w->rb, ridx + n);
            if (pw_pal_writer_write(w, tmp, n) < 0)
                goto out;
        }
    }
stop:
    /* asked to stop: nothing more is queued, play what is, but not into a paused stream (see pw_pal_io_park()) */
    pthread_mutex_lock(&w->lock);
    held = w->hold;
    pthread_mutex_unlock(&w->lock);
    if (!held)
        pw_pal_writer_flush(w, tmp, NULL);
out:
    free(tmp);
    return NULL;
}

/* a source: reads from PAL one period at a time (it can return fewer bytes) and queues them for process() */
static void *pw_pal_reader_thread(void *arg)
{
    struct pw_pal_io *w = arg;
    const uint32_t fs = w->frame_size;
    uint8_t *tmp = calloc(1, pw_pal_io_chunk(w));

    pw_pal_io_thread_init("pal-reader");
    if (!tmp) {
        pw_pal_io_fail(w);
        return NULL;
    }
    for (;;) {
        struct pal_buffer pal_buf = { .buffer = tmp, .size = pw_pal_io_chunk(w) };
        uint32_t widx, n, seq;
        int32_t filled;
        int rc;

        if (!pw_pal_io_gate(w, NULL, &seq))
            break;
        rc = pal_stream_read(w->handle, &pal_buf);
        n = rc > 0 ? SPA_MIN((uint32_t)rc, pw_pal_io_chunk(w)) : 0;
        n -= n % fs;
        if (n == 0) {
            /* process() gives silence meanwhile */
            pw_log_error("pal_stream_read returned %d", rc);
            pw_pal_io_wait_ctl(w, seq);
            continue;
        }
        filled = spa_ringbuffer_get_write_index(&w->rb, &widx);
        if (filled < 0 || (uint32_t)filled > w->size || n > w->size - (uint32_t)filled) {
            /* process() does not take the data: it is not running */
            if ((w->dropped++ & 0xff) == 0)
                pw_log_warn("capture ring is full, a read of %u bytes dropped (%u so far)", n, w->dropped);
            continue;
        }
        spa_ringbuffer_write_data(&w->rb, w->buf, w->size, widx & (w->size - 1), tmp, n);
        spa_ringbuffer_write_update(&w->rb, widx + n);
    }
    free(tmp);
    return NULL;
}

static void pw_pal_io_free(struct pw_pal_io *w)
{
    sem_destroy(&w->sem);
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->lock);
    free(w->buf);
    free(w);
}

/* caller holds stream_lock, the PAL stream is open, frame_size is set */
static int pw_pal_io_start(struct pw_userdata *udata)
{
    struct pw_pal_io *w;
    const bool capture = !udata->isplayback;
    uint64_t want;
    uint32_t sz = 1;

    if (udata->io != NULL)
        return 0;
    if (udata->stream_handle == NULL)
        return -ENODEV;     /* closed again since pal_stream_open() */
    if (udata->frame_size == 0 || udata->stream_attributes == NULL)
        return -EINVAL;
    if (capture && (udata->source_buf_size == 0 || udata->source_buf_size % udata->frame_size))
        return -EINVAL;
    want = capture ? (uint64_t)PW_PAL_IO_CAPTURE_READS * udata->source_buf_size :
                     (uint64_t)PW_PAL_IO_RING_FRAMES * udata->frame_size;
    while (sz < want && sz < (1u << 30))
        sz <<= 1;
    w = calloc(1, sizeof(*w));
    if (w != NULL)
        w->buf = calloc(1, sz);
    if (w == NULL || w->buf == NULL) {
        free(w);
        return -ENOMEM;
    }
    w->size = sz;
    w->handle = udata->stream_handle;
    w->capture = capture;
    w->frame_size = udata->frame_size;
    if (capture)
        w->chunk = udata->source_buf_size;
    else if (udata->sink_buf_size >= udata->frame_size && udata->sink_buf_size <= sz / 8)
        w->period = udata->sink_buf_size - udata->sink_buf_size % udata->frame_size;
    spa_ringbuffer_init(&w->rb);
    sem_init(&w->sem, 0, 0);
    pthread_mutex_init(&w->lock, NULL);
    pthread_cond_init(&w->cv, NULL);
    w->refs = 1;
    w->running = true;
    if (pthread_create(&w->thread, NULL, capture ? pw_pal_reader_thread : pw_pal_writer_thread, w) != 0) {
        pw_pal_io_free(w);
        pw_log_error("could not create the I/O thread");
        return -EAGAIN;
    }
    pthread_mutex_lock(&udata->io_lock);
    udata->io = w;
    pthread_mutex_unlock(&udata->io_lock);
    return 0;
}

/* a control thread takes a reference under stream_lock, so that the closer's reap cannot free the struct under its wait */
static void pw_pal_io_unref(struct pw_pal_io *w)
{
    if (w != NULL && __atomic_sub_fetch(&w->refs, 1, __ATOMIC_SEQ_CST) == 0)
        pw_pal_io_free(w);
}

/* caller holds stream_lock: the I/O struct of the open stream with a reference taken, or NULL */
static struct pw_pal_io *pw_pal_io_get_locked(struct pw_userdata *udata)
{
    struct pw_pal_io *w = udata->io;

    if (w != NULL)
        __atomic_add_fetch(&w->refs, 1, __ATOMIC_SEQ_CST);
    return w;
}

/* the thread has returned or is about to: join it, release the stream's reference */
static void pw_pal_io_reap(struct pw_pal_io *w)
{
    pthread_join(w->thread, NULL);
    pw_pal_io_unref(w);
}

/* Ask the thread to stop; it plays out its queue and the closer thread joins it.  Does
 * not wait: the thread may be inside a PAL call. */
static void pw_pal_io_request_stop(struct pw_pal_io *w)
{
    pthread_mutex_lock(&w->lock);
    w->running = false;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->lock);
    sem_post(&w->sem);
}

/*
 * Streams being stopped and closed by closer threads, and helper threads that may touch
 * a node.  A start while a stream of the same device is closing fails with -ENODEV (-19)
 * on the target, so it waits for the closers (pw_pal_wait_closers()) and an open of the
 * same PAL type is deferred (pw_pal_start_deferred()).  pw_pal_closers_lock guards all
 * of it; pw_pal_closers_cv says a closer or helper has ended.
 */
struct pw_pal_closer_arg {
    struct pw_pal_io *io;
    pal_stream_handle_t  *handle;
    struct pw_pal_closer_arg *next;
    pal_device_id_t       dev[MAX_DEVICES];     /* devices the stream ran on */
    uint32_t              n_dev;
    uint32_t              type;                 /* PAL stream type and direction */
    uint32_t              dir;
};

static pthread_mutex_t pw_pal_closers_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pw_pal_closers_cv = PTHREAD_COND_INITIALIZER;
static struct pw_pal_closer_arg *pw_pal_closers;
static struct pw_userdata *pw_pal_start_waiters;
static int pw_pal_pending;      /* closers and helper threads that have not ended */

static void pw_pal_pending_add(void)
{
    pthread_mutex_lock(&pw_pal_closers_lock);
    pw_pal_pending++;
    pthread_mutex_unlock(&pw_pal_closers_lock);
}

static void pw_pal_pending_done(void)
{
    pthread_mutex_lock(&pw_pal_closers_lock);
    pw_pal_pending--;
    pthread_cond_broadcast(&pw_pal_closers_cv);
    pthread_mutex_unlock(&pw_pal_closers_lock);
}

/* is a stream of this PAL stream type and direction being stopped or closed? */
static bool pw_pal_closing_type_locked(uint32_t type, uint32_t dir)
{
    const struct pw_pal_closer_arg *c;

    for (c = pw_pal_closers; c; c = c->next)
        if (c->type == type && c->dir == dir)
            return true;
    return false;
}

/* is a stream that ran on one of these devices being stopped or closed? */
static bool pw_pal_closing_on_locked(const pal_device_id_t *ids, uint32_t n)
{
    const struct pw_pal_closer_arg *c;
    uint32_t i, j;

    for (c = pw_pal_closers; c; c = c->next)
        for (i = 0; i < c->n_dev; i++)
            for (j = 0; j < n; j++)
                if (c->dev[i] == ids[j])
                    return true;
    return false;
}

/* run the deferred opens whose PAL type and direction has no closer left */
static void pw_pal_wake_deferred_starts_locked(void)
{
    struct pw_userdata **pp = &pw_pal_start_waiters, *u;

    while ((u = *pp) != NULL) {
        if (pw_pal_closing_type_locked(u->stream_attributes->type, u->stream_attributes->direction)) {
            pp = &u->start_next;
            continue;
        }
        *pp = u->start_next;
        u->start_next = NULL;
        u->start_waiting = false;
        pw_loop_signal_event(pw_context_get_main_loop(u->context), u->start_event);
    }
}

/* the closer has ended (or never started): off the list, wake the waiting starts */
static void pw_pal_closer_done(struct pw_pal_closer_arg *c)
{
    struct pw_pal_closer_arg **pp;

    pthread_mutex_lock(&pw_pal_closers_lock);
    for (pp = &pw_pal_closers; *pp; pp = &(*pp)->next) {
        if (*pp == c) {
            *pp = c->next;
            break;
        }
    }
    pw_pal_pending--;
    pw_pal_wake_deferred_starts_locked();
    pthread_cond_broadcast(&pw_pal_closers_cv);
    pthread_mutex_unlock(&pw_pal_closers_lock);
    free(c);
}

static void *pw_pal_closer_thread(void *arg)
{
    struct pw_pal_closer_arg *c = arg;
    int rc;

    /* the PAL call in flight (the I/O thread's, or a start or switch of a helper) returns when PAL or the DSP lets go */
    if (c->io)
        pw_pal_io_reap(c->io);
    rc = pal_stream_stop(c->handle);
    if (rc)
        pw_log_error("pal_stream_stop failed for %p error %d", c->handle, rc);
    rc = pal_stream_close(c->handle);
    if (rc)
        pw_log_error("could not close sink handle %p, error %d", c->handle, rc);
    pw_pal_closer_done(c);
    return NULL;
}

/*
 * Stop and close a PAL stream in a closer thread, so the main loop never waits for PAL.
 * w: the I/O thread (already asked to stop, may be NULL); ids, n, type, dir: devices,
 * PAL type and direction.
 */
static int pw_pal_close_in_background(struct pw_pal_io *w, pal_stream_handle_t *handle,
                                      const pal_device_id_t *ids, uint32_t n,
                                      uint32_t type, uint32_t dir)
{
    struct pw_pal_closer_arg *c = calloc(1, sizeof(*c));
    pthread_t t;

    if (c == NULL)
        return -ENOMEM;     /* the caller stops and closes in place */
    c->io = w;
    c->handle = handle;
    c->n_dev = n > MAX_DEVICES ? MAX_DEVICES : n;
    memcpy(c->dev, ids, c->n_dev * sizeof(c->dev[0]));
    c->type = type;
    c->dir = dir;
    pthread_mutex_lock(&pw_pal_closers_lock);
    c->next = pw_pal_closers;
    pw_pal_closers = c;
    pw_pal_pending++;
    pthread_mutex_unlock(&pw_pal_closers_lock);
    if (pthread_create(&t, NULL, pw_pal_closer_thread, c) != 0) {
        pw_pal_closer_done(c);
        return -EAGAIN;
    }
    pthread_detach(t);
    return 0;
}

/* before pal_deinit() and before the module is unloaded: no closer or helper thread may still run */
void pw_pal_wait_for_closers(void)
{
    pthread_mutex_lock(&pw_pal_closers_lock);
    while (pw_pal_pending > 0)
        pthread_cond_wait(&pw_pal_closers_cv, &pw_pal_closers_lock);
    pthread_mutex_unlock(&pw_pal_closers_lock);
}

/* process(): hand a buffer to the writer thread; false when the ring has no room */
static bool pw_pal_writer_push(struct pw_pal_io *w, const void *data, uint32_t size)
{
    uint32_t widx;
    int32_t filled = spa_ringbuffer_get_write_index(&w->rb, &widx);

    if (filled < 0 || (uint32_t)filled > w->size || size > w->size - (uint32_t)filled) {
        if ((w->dropped++ & 0xff) == 0)
            pw_log_warn("playback writer ring is full, buffer dropped (%u so far)", w->dropped);
        return false;
    }
    spa_ringbuffer_write_data(&w->rb, w->buf, w->size, widx & (w->size - 1), data, size);
    spa_ringbuffer_write_update(&w->rb, widx + size);
    __atomic_store_n(&w->chunk, size, __ATOMIC_SEQ_CST);
    sem_post(&w->sem);
    return true;
}

enum { PW_PAL_WQ_OK, PW_PAL_WQ_FULL, PW_PAL_WQ_NONE, PW_PAL_WQ_FAILED };

/* process(): queue a buffer.  The main loop takes the I/O struct away under io_lock. */
static int pw_pal_writer_queue(struct pw_userdata *udata, const void *data, uint32_t size)
{
    struct pw_pal_io *w;
    int res;

    pthread_mutex_lock(&udata->io_lock);
    w = udata->io;
    if (w == NULL)
        res = PW_PAL_WQ_NONE;
    else if (pw_pal_io_failed(w))
        res = PW_PAL_WQ_FAILED;
    else
        res = pw_pal_writer_push(w, data, size) ? PW_PAL_WQ_OK : PW_PAL_WQ_FULL;
    pthread_mutex_unlock(&udata->io_lock);
    return res;
}

/* process() of a source: take up to size bytes the reader queued; a backlog of several
 * periods is trimmed to the newest ones. */
static uint32_t pw_pal_reader_pop(struct pw_userdata *udata, void *data, uint32_t size)
{
    struct pw_pal_io *w;
    uint32_t n = 0;

    pthread_mutex_lock(&udata->io_lock);
    w = udata->io;
    if (w != NULL) {
        const uint32_t fs = w->frame_size;
        uint32_t ridx;
        int32_t filled = spa_ringbuffer_get_read_index(&w->rb, &ridx);

        if (filled > (int32_t)SPA_MIN(4 * pw_pal_io_chunk(w), w->size / 2)) {
            uint32_t skip = (uint32_t)filled - SPA_MIN(2 * pw_pal_io_chunk(w), w->size / 4);

            skip -= skip % fs;
            pw_log_debug("capture: dropped %u bytes of queued audio", skip);
            ridx += skip;
            spa_ringbuffer_read_update(&w->rb, ridx);
            filled -= skip;
        }
        if (filled > 0) {
            n = SPA_MIN((uint32_t)filled, size);
            n -= n % fs;
            spa_ringbuffer_read_data(&w->rb, w->buf, w->size, ridx & (w->size - 1), data, n);
            spa_ringbuffer_read_update(&w->rb, ridx + n);
        }
    }
    pthread_mutex_unlock(&udata->io_lock);
    return n;
}

static int close_pal_stream(struct pw_userdata *udata);
static int pw_pal_close_stream_locked(struct pw_userdata *udata);
static void pw_pal_fill_device(struct pw_userdata *udata, uint32_t i, pal_device_id_t id);

static bool pw_pal_devices_equal(const pal_device_id_t *a, uint32_t na,
        const pal_device_id_t *b, uint32_t nb)
{
    return na == nb && memcmp(a, b, na * sizeof(a[0])) == 0;
}

/* PAL refused the devices of the route: the node goes back to the ones the stream runs on */
static void pw_pal_devices_revert_locked(struct pw_userdata *udata, int rc)
{
    uint32_t i;

    pw_log_error("pal_stream_set_device failed: %d, staying on device %u", rc, udata->active_device_id[0]);
    udata->no_of_devices = udata->active_no_of_devices;
    for (i = 0; i < udata->no_of_devices; i++) {
        udata->pal_device_id[i] = udata->active_device_id[i];
        pw_pal_fill_device(udata, i, udata->pal_device_id[i]);
    }
}

/* Move the open PAL stream to the devices a route asked for; stream_lock held, stream started. */
static int pw_pal_apply_devices_locked(struct pw_userdata *udata)
{
    int rc;

    if (pw_pal_devices_equal(udata->pal_device_id, udata->no_of_devices,
                udata->active_device_id, udata->active_no_of_devices))
        return 0;

    pw_log_info("%s: pal_stream_set_device: %u device(s), first id %u -> %u", pw_pal_node_name(udata),
            udata->no_of_devices, udata->active_device_id[0], udata->pal_device_id[0]);

    rc = pal_stream_set_device(udata->stream_handle, udata->no_of_devices, udata->pal_device);
    if (rc) {
        pw_pal_devices_revert_locked(udata, rc);
        return rc;
    }
    udata->active_no_of_devices = udata->no_of_devices;
    memcpy(udata->active_device_id, udata->pal_device_id, sizeof(udata->active_device_id));
    return 0;
}

/* What a detached helper thread (starter, switcher, pause/flush/drain) was launched for;
 * it keeps the handle and open generation and checks both under stream_lock. */
struct pw_pal_helper_arg {
    struct pw_userdata  *udata;
    pal_stream_handle_t *handle;
    uint32_t            gen;
};

/* caller holds udata->stream_lock */
static bool pw_pal_helper_current(const struct pw_pal_helper_arg *a)
{
    return a->udata->stream_handle == a->handle &&
           a->udata->open_gen == a->gen &&
           !a->udata->stop_requested;
}

static struct pw_pal_helper_arg *pw_pal_helper_new(struct pw_userdata *udata)
{
    struct pw_pal_helper_arg *a = calloc(1, sizeof(*a));

    if (a != NULL) {
        a->udata = udata;
        a->handle = udata->stream_handle;
        a->gen = udata->open_gen;
    }
    return a;
}

/* run fn(a) in a detached thread that is counted until it ends (pw_pal_wait_for_closers()); frees a on failure */
static int pw_pal_helper_run(void *(*fn)(void *), struct pw_pal_helper_arg *a)
{
    pthread_t t;

    pw_pal_pending_add();
    if (pthread_create(&t, NULL, fn, a) != 0) {
        pw_pal_pending_done();
        free(a);
        return -EAGAIN;
    }
    pthread_detach(t);
    return 0;
}

/* the last use of the node by a helper thread: the destroy of the node may go on now */
static void pw_pal_helper_end(struct pw_pal_helper_arg *a)
{
    free(a);
    pw_pal_pending_done();
}

/*
 * Before pal_stream_start(): wait for the closers of this stream's devices (a start that
 * overlaps one returns -ENODEV).  No stream_lock.  A helper (a != NULL) gets false if its
 * stream was closed meanwhile; the capture start (a == NULL) runs on the main loop.
 */
static bool pw_pal_wait_closers(struct pw_userdata *udata, const struct pw_pal_helper_arg *a)
{
    pal_device_id_t ids[MAX_DEVICES];
    uint32_t n;
    bool current, busy;

    do {
        pthread_mutex_lock(&udata->stream_lock);
        current = a == NULL || pw_pal_helper_current(a);
        n = udata->active_no_of_devices;
        memcpy(ids, udata->active_device_id, sizeof(ids));
        pthread_mutex_unlock(&udata->stream_lock);
        if (!current)
            return false;
        pthread_mutex_lock(&pw_pal_closers_lock);
        busy = pw_pal_closing_on_locked(ids, n);
        if (busy)
            pthread_cond_wait(&pw_pal_closers_cv, &pw_pal_closers_lock);
        pthread_mutex_unlock(&pw_pal_closers_lock);
    } while (busy);
    return true;
}

/*
 * Before pal_stream_open(): is a stream of the same PAL type and direction still being
 * closed?  A new one would get instance 2, which has no graph on the target (-19).  True:
 * the node waits on pw_pal_start_waiters and pw_pal_start_event() starts it when the last
 * closer is done.  No stream_lock.
 */
static bool pw_pal_start_deferred(struct pw_userdata *udata)
{
    uint32_t type = udata->stream_attributes->type, dir = udata->stream_attributes->direction;
    bool deferred = false;

    pthread_mutex_lock(&pw_pal_closers_lock);
    if (udata->start_event != NULL && pw_pal_closing_type_locked(type, dir)) {
        deferred = true;
        if (!udata->start_waiting) {
            udata->start_waiting = true;
            udata->start_next = pw_pal_start_waiters;
            pw_pal_start_waiters = udata;
        }
    }
    pthread_mutex_unlock(&pw_pal_closers_lock);
    return deferred;
}

/* the node goes away: off pw_pal_start_waiters, and the event is destroyed where no closer can signal it any more */
static void pw_pal_start_event_destroy(struct pw_userdata *udata)
{
    struct pw_userdata **pp;
    struct spa_source *src;

    pthread_mutex_lock(&pw_pal_closers_lock);
    if (udata->start_waiting) {
        for (pp = &pw_pal_start_waiters; *pp; pp = &(*pp)->start_next) {
            if (*pp == udata) {
                *pp = udata->start_next;
                break;
            }
        }
        udata->start_next = NULL;
        udata->start_waiting = false;
    }
    src = udata->start_event;
    udata->start_event = NULL;
    pthread_mutex_unlock(&pw_pal_closers_lock);
    if (src)
        pw_loop_destroy_source(pw_context_get_main_loop(udata->context), src);
}

/*
 * Move the stream to the route's devices (pal_device_id) if it runs on others
 * (active_device_id).  Helper thread; stream_lock held on entry and exit, dropped around
 * the PAL call.  Loops until the stream runs on what is wanted.  *gone: stream closed or
 * reopened.  Returns 0, or the PAL error after the active devices were put back.
 */
static int pw_pal_switch_devices_locked(const struct pw_pal_helper_arg *a, bool *gone)
{
    struct pw_userdata *udata = a->udata;
    struct pal_device devs[MAX_DEVICES];
    pal_device_id_t ids[MAX_DEVICES];
    struct pw_pal_io *w;
    uint32_t n;
    int rc;

    *gone = false;
    for (;;) {
        if (pw_pal_devices_equal(udata->pal_device_id, udata->no_of_devices,
                    udata->active_device_id, udata->active_no_of_devices))
            return 0;
        if (udata->want_paused || udata->pal_paused) {
            /* a paused stream is not moved: the control thread switches when it has resumed it */
            udata->switch_pending = true;
            return 0;
        }
        n = SPA_MIN(udata->no_of_devices, (uint32_t)MAX_DEVICES);
        memcpy(devs, udata->pal_device, n * sizeof(devs[0]));
        memcpy(ids, udata->pal_device_id, n * sizeof(ids[0]));
        pw_log_info("%s: pal_stream_set_device: %u device(s), first id %u -> %u", pw_pal_node_name(udata),
                n, udata->active_device_id[0], ids[0]);
        w = pw_pal_io_get_locked(udata);
        pthread_mutex_unlock(&udata->stream_lock);

        rc = PW_PAL_CTL_CALL(w, pal_stream_set_device(a->handle, n, devs));
        pw_pal_io_unref(w);

        pthread_mutex_lock(&udata->stream_lock);
        if (!pw_pal_helper_current(a)) {
            *gone = true;
            return rc;
        }
        if (rc) {
            pw_pal_devices_revert_locked(udata, rc);
            return rc;
        }
        udata->active_no_of_devices = n;
        memcpy(udata->active_device_id, ids, n * sizeof(ids[0]));
    }
}

/*
 * Pause, resume, flush and drain of the open playback stream, by one control thread per
 * stream; the main loop only records what is wanted (want_paused, flush_req, drain_req).
 * A write into a paused PCM stream blocks with PAL's mutex held, so the writer is parked
 * between two PAL writes (hold) from before the pause to after the resume.  An offload
 * node waits for a write in flight by taking wr_lock.  A failure closes the stream; a
 * failed pause or resume also sets no_pal_pause.
 */
enum { PW_PAL_PCTL_PAUSE, PW_PAL_PCTL_RESUME, PW_PAL_PCTL_FLUSH, PW_PAL_PCTL_DRAIN, PW_PAL_PCTL_SWITCH };

/* the writer comes to rest between PAL writes; false if the thread is stopping or failed */
static bool pw_pal_io_park(struct pw_pal_io *w)
{
    bool ok;

    pthread_mutex_lock(&w->lock);
    w->hold = true;
    sem_post(&w->sem);
    while (!w->parked && w->running && !w->failed)
        pthread_cond_wait(&w->cv, &w->lock);
    ok = w->running && !w->failed;
    pthread_mutex_unlock(&w->lock);
    return ok;
}

static void pw_pal_io_unpark(struct pw_pal_io *w)
{
    pthread_mutex_lock(&w->lock);
    w->hold = false;
    w->parked = false;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->lock);
}

/* the writer plays out what is queued, the last write padded with silence; false if the thread is stopping or failed */
static bool pw_pal_io_drain(struct pw_pal_io *w)
{
    uint32_t ack;
    bool ok;

    pthread_mutex_lock(&w->lock);
    ack = w->drain_ack;
    w->drain_req = true;
    sem_post(&w->sem);
    while (w->drain_ack == ack && w->running && !w->failed)
        pthread_cond_wait(&w->cv, &w->lock);
    ok = w->drain_ack != ack;
    pthread_mutex_unlock(&w->lock);
    return ok;
}

/* the writer is parked: drop what is queued */
static void pw_pal_io_discard(struct pw_pal_io *w)
{
    uint32_t ridx;
    int32_t filled = spa_ringbuffer_get_read_index(&w->rb, &ridx);

    if (filled > 0)
        spa_ringbuffer_read_update(&w->rb, ridx + filled);
}

/* an offload node: wait for the process() that is inside pal_stream_write(), stream_ready is false for the next ones */
static void pw_pal_offload_quiesce(struct pw_userdata *udata)
{
    pthread_mutex_lock(&udata->wr_lock);
    pthread_mutex_unlock(&udata->wr_lock);
}

/* PAL flushes these stream types only (a low latency stream ignores it) */
static bool pw_pal_flush_supported(const struct pw_userdata *udata)
{
    if (udata->stream_attributes == NULL)
        return false;
    switch (udata->stream_attributes->type) {
    case PAL_STREAM_DEEP_BUFFER:
    case PAL_STREAM_PCM_OFFLOAD:
    case PAL_STREAM_PLAYBACK_BUS:
    case PAL_STREAM_COMPRESSED:
        return true;
    default:
        return false;
    }
}

/* Control steps: stream_lock held, stream current; *gone is set if it was closed meanwhile.
 * They return 0, or an error after which the stream is to be closed. */
static int pw_pal_pctl_pause_locked(const struct pw_pal_helper_arg *a, bool *gone)
{
    struct pw_userdata *udata = a->udata;
    struct pw_pal_io *w = pw_pal_io_get_locked(udata);
    int rc;

    *gone = false;
    if (w == NULL)
        __atomic_store_n(&udata->stream_ready, false, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&udata->stream_lock);

    /* what was handed over before the pause is played, as a PCM sink does when a client corks */
    if (w != NULL)
        pw_pal_io_drain(w);
    else
        pw_pal_offload_quiesce(udata);
    if (w != NULL && !pw_pal_io_park(w))
        rc = -ECANCELED;
    else
        rc = PW_PAL_CTL_CALL(w, pal_stream_pause(a->handle));

    pthread_mutex_lock(&udata->stream_lock);
    pw_pal_io_unref(w);
    if (!pw_pal_helper_current(a)) {
        *gone = true;
        return rc;
    }
    if (rc == 0) {
        udata->pal_paused = true;
        pw_log_info("%s: PAL stream paused", pw_pal_node_name(udata));
    } else if (rc == -ECANCELED) {
        pw_log_error("%s: could not pause the PAL stream, closing it", pw_pal_node_name(udata));
    } else {
        pw_log_error("%s: pal_stream_pause failed: %d, closing the stream and not pausing it again",
                     pw_pal_node_name(udata), rc);
        udata->no_pal_pause = true;
    }
    return rc;
}

static int pw_pal_pctl_resume_locked(const struct pw_pal_helper_arg *a, bool *gone)
{
    struct pw_userdata *udata = a->udata;
    struct pw_pal_io *w = pw_pal_io_get_locked(udata);
    int rc;

    pthread_mutex_unlock(&udata->stream_lock);
    rc = PW_PAL_CTL_CALL(w, pal_stream_resume(a->handle));
    pthread_mutex_lock(&udata->stream_lock);

    *gone = !pw_pal_helper_current(a);
    if (!*gone && rc == 0) {
        udata->pal_paused = false;
        pw_log_info("%s: PAL stream resumed", pw_pal_node_name(udata));
        if (w != NULL)
            pw_pal_io_unpark(w);
        else
            __atomic_store_n(&udata->stream_ready, true, __ATOMIC_SEQ_CST);
    } else if (!*gone) {
        pw_log_error("%s: pal_stream_resume failed: %d, closing the stream and not pausing it again",
                     pw_pal_node_name(udata), rc);
        udata->no_pal_pause = true;
    }
    pw_pal_io_unref(w);
    return rc;
}

/*
 * Flush: drop the queue and, where PAL supports it, what the DSP holds.  PAL flushes a
 * paused stream only, so a running one is paused and resumed by the next step.  Without
 * PAL flush (low latency) only the queue is dropped.
 */
static int pw_pal_pctl_flush_locked(const struct pw_pal_helper_arg *a, bool *gone)
{
    struct pw_userdata *udata = a->udata;
    const bool was_paused = udata->pal_paused;
    const bool pal_flush = udata->pause_enabled && !udata->no_pal_pause && pw_pal_flush_supported(udata);
    struct pw_pal_io *w = pw_pal_io_get_locked(udata);
    bool paused_here = false;
    int rc = 0, frc = 0;

    *gone = false;
    udata->flush_req = false;
    if (w == NULL && !was_paused)
        __atomic_store_n(&udata->stream_ready, false, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&udata->stream_lock);

    if (!was_paused) {
        if (w == NULL)
            pw_pal_offload_quiesce(udata);
        else if (!pw_pal_io_park(w))
            rc = -ECANCELED;
    }
    if (rc == 0) {
        if (w != NULL)
            pw_pal_io_discard(w);
        if (pal_flush) {
            if (!was_paused) {
                rc = PW_PAL_CTL_CALL(w, pal_stream_pause(a->handle));
                paused_here = rc == 0;
            }
            if (rc == 0)
                frc = PW_PAL_CTL_CALL(w, pal_stream_flush(a->handle));
        }
    }

    pthread_mutex_lock(&udata->stream_lock);
    pw_pal_io_unref(w);
    if (!pw_pal_helper_current(a)) {
        *gone = true;
        return rc;
    }
    if (paused_here)
        udata->pal_paused = true;
    if (rc == -ECANCELED) {
        pw_log_error("%s: could not pause the PAL stream for the flush, closing it", pw_pal_node_name(udata));
    } else if (rc != 0) {
        pw_log_error("%s: pal_stream_pause for the flush failed: %d, closing the stream and not pausing it again",
                     pw_pal_node_name(udata), rc);
        udata->no_pal_pause = true;
    } else {
        if (frc)
            pw_log_warn("%s: pal_stream_flush failed: %d", pw_pal_node_name(udata), frc);
        else
            pw_log_info("%s: flushed%s", pw_pal_node_name(udata), pal_flush ? "" : " (queue only)");
        if (!udata->pal_paused) {
            /* nothing was paused: the node goes on */
            if (w != NULL)
                pw_pal_io_unpark(w);
            else
                __atomic_store_n(&udata->stream_ready, true, __ATOMIC_SEQ_CST);
        }
    }
    return rc;
}

/*
 * Drain: play what was handed over to its end.  A PCM writer plays out its queue; an
 * offload stream is drained by PAL (partially, keeping the decoder state).  A failed
 * drain does not close the stream.
 */
static int pw_pal_pctl_drain_locked(const struct pw_pal_helper_arg *a, bool *gone)
{
    struct pw_userdata *udata = a->udata;
    struct pw_pal_io *w;
    int rc;

    *gone = false;
    udata->drain_req = false;
    if (udata->want_paused || udata->pal_paused)
        return 0;
    w = pw_pal_io_get_locked(udata);
    pthread_mutex_unlock(&udata->stream_lock);

    rc = w != NULL ? (pw_pal_io_drain(w) ? 0 : -ECANCELED) : pal_stream_drain(a->handle, PAL_DRAIN_PARTIAL);

    pthread_mutex_lock(&udata->stream_lock);
    pw_pal_io_unref(w);
    if (!pw_pal_helper_current(a))
        *gone = true;
    else if (rc != 0)
        pw_log_warn("%s: drain failed: %d", pw_pal_node_name(udata), rc);
    else
        pw_log_info("%s: drained", pw_pal_node_name(udata));
    return 0;
}

static void *pw_pal_pctl_thread(void *arg)
{
    struct pw_pal_helper_arg *a = arg;
    struct pw_userdata *udata = a->udata;
    pal_device_id_t reset_ids[MAX_DEVICES];
    uint32_t reset_n = 0;

    pthread_mutex_lock(&udata->stream_lock);
    for (;;) {
        bool gone = false;
        int act, rc;

        if (!pw_pal_helper_current(a))
            break;
        /* Order: pause, flush, resume, a route change recorded in switch_pending, drain. */
        if (udata->want_paused && !udata->pal_paused)
            act = PW_PAL_PCTL_PAUSE;
        else if (udata->flush_req)
            act = PW_PAL_PCTL_FLUSH;
        else if (!udata->want_paused && udata->pal_paused)
            act = PW_PAL_PCTL_RESUME;
        else if (udata->switch_pending && !udata->want_paused && !udata->pal_paused &&
                 udata->stream_ready && !udata->switcher_running)
            act = PW_PAL_PCTL_SWITCH;
        else if (udata->drain_req)
            act = PW_PAL_PCTL_DRAIN;
        else {
            udata->pctl_running = false;
            break;
        }

        switch (act) {
        case PW_PAL_PCTL_PAUSE:
            rc = pw_pal_pctl_pause_locked(a, &gone);
            break;
        case PW_PAL_PCTL_FLUSH:
            rc = pw_pal_pctl_flush_locked(a, &gone);
            break;
        case PW_PAL_PCTL_RESUME:
            rc = pw_pal_pctl_resume_locked(a, &gone);
            break;
        case PW_PAL_PCTL_SWITCH:
            udata->switch_pending = false;
            rc = pw_pal_switch_devices_locked(a, &gone);
            if (!gone && rc != 0) {
                /* the stream stays open on the devices it had: the card is told, nothing is closed */
                reset_n = udata->active_no_of_devices;
                memcpy(reset_ids, udata->active_device_id, sizeof(reset_ids));
                rc = 0;
            }
            break;
        default:
            rc = pw_pal_pctl_drain_locked(a, &gone);
            break;
        }
        if (gone)
            break;
        if (rc != 0) {
            /* a cold start with the next buffer, as before pausing existed */
            pw_pal_close_stream_locked(udata);
            break;
        }
    }
    pthread_mutex_unlock(&udata->stream_lock);

    if (reset_n)
        pw_pal_card_node_devices_reset(pw_context_get_main_loop(udata->context),
                udata->card_binding, reset_ids, reset_n);
    pw_pal_helper_end(a);
    return NULL;
}

/* caller holds stream_lock, the stream is open: start the control thread unless it runs */
static int pw_pal_start_pctl_locked(struct pw_userdata *udata)
{
    struct pw_pal_helper_arg *a;

    if (udata->pctl_running)
        return 0;
    a = pw_pal_helper_new(udata);
    if (a == NULL)
        return -ENOMEM;
    udata->pctl_running = true;
    if (pw_pal_helper_run(pw_pal_pctl_thread, a) != 0) {
        udata->pctl_running = false;
        pw_log_error("could not create the pause/resume thread");
        return -EAGAIN;
    }
    return 0;
}

/*
 * The node left STREAMING (main loop).  True: the stream stays open and a control thread
 * pauses it.  False: it cannot be paused and the caller closes it.
 */
static bool pw_pal_pause_stream(struct pw_userdata *udata)
{
    bool paused = false;

    pthread_mutex_lock(&udata->stream_lock);
    if (udata->pause_enabled && !udata->no_pal_pause && udata->isplayback &&
        udata->stream_handle != NULL && udata->stream_ready && !udata->stop_requested &&
        (udata->is_offload || udata->io != NULL)) {
        udata->want_paused = true;
        paused = pw_pal_start_pctl_locked(udata) == 0;
        if (!paused)
            udata->want_paused = false;
    }
    pthread_mutex_unlock(&udata->stream_lock);
    return paused;
}

/*
 * The node entered STREAMING (main loop).  True: an open playback stream exists and a
 * control thread resumes it if paused.  False: the caller starts one.
 */
static bool pw_pal_resume_stream(struct pw_userdata *udata)
{
    bool handled = false, close_it = false;

    pthread_mutex_lock(&udata->stream_lock);
    if (udata->isplayback && udata->stream_handle != NULL) {
        udata->want_paused = false;
        if (!udata->pal_paused && !udata->pctl_running)
            handled = true;     /* the pause never happened */
        else if (pw_pal_start_pctl_locked(udata) == 0)
            handled = true;
        else
            close_it = true;    /* cannot resume it: cold start */
    }
    pthread_mutex_unlock(&udata->stream_lock);
    if (close_it)
        close_pal_stream(udata);
    return handled;
}

/* a Flush or Drain command; main loop */
static void pw_pal_stream_command(void *d, const struct spa_command *command)
{
    struct pw_userdata *udata = d;
    const uint32_t id = SPA_NODE_COMMAND_ID(command);

    if (udata->is_sva || !udata->isplayback ||
        (id != SPA_NODE_COMMAND_Flush && id != SPA_NODE_COMMAND_Drain))
        return;
    pthread_mutex_lock(&udata->stream_lock);
    if (udata->stream_handle != NULL && udata->stream_ready) {
        if (id == SPA_NODE_COMMAND_Flush)
            udata->flush_req = true;
        else
            udata->drain_req = true;
        if (pw_pal_start_pctl_locked(udata) != 0) {
            udata->flush_req = false;
            udata->drain_req = false;
        }
    }
    pthread_mutex_unlock(&udata->stream_lock);
}

static void *pw_pal_starter_thread(void *arg)
{
    struct pw_pal_helper_arg *a = arg;
    struct pw_userdata *udata = a->udata;
    pal_device_id_t reset_ids[MAX_DEVICES];
    uint32_t reset_n = 0;
    struct pw_pal_io *io = NULL;
    bool current, gone;
    int rc;

    pthread_mutex_lock(&udata->stream_lock);
    current = pw_pal_helper_current(a);
    if (current)
        io = pw_pal_io_get_locked(udata);
    pthread_mutex_unlock(&udata->stream_lock);
    if (!current)
        goto out;

    if (!pw_pal_wait_closers(udata, a)) {
        pw_pal_io_unref(io);
        goto out;
    }
    rc = PW_PAL_CTL_CALL(io, pal_stream_start(a->handle));
    pw_pal_io_unref(io);
    if (rc == 0)
        rc = pw_pal_set_aac_decoder_config(udata);

    pthread_mutex_lock(&udata->stream_lock);
    current = pw_pal_helper_current(a);
    if (rc != 0) {
        pw_log_error("starter thread: PAL stream startup failed %d", rc);
        pthread_mutex_unlock(&udata->stream_lock);
        if (current)
            close_pal_stream(udata);
        goto out;
    }
    if (!current) {
        pthread_mutex_unlock(&udata->stream_lock);
        goto out;
    }
    /* a volume that differs from PAL's default (1.0) and was saved while the node was idle or starting */
    pw_pal_apply_volume_locked(udata, true);
    pw_log_info("%s: PAL stream started", pw_pal_node_name(udata));
    /* a route that changed while pal_stream_start() ran is applied before the stream is declared ready */
    udata->switch_pending = false;
    rc = pw_pal_switch_devices_locked(a, &gone);
    if (gone) {
        pthread_mutex_unlock(&udata->stream_lock);
        goto out;
    }
    if (rc != 0) {
        reset_n = udata->active_no_of_devices;
        memcpy(reset_ids, udata->active_device_id, sizeof(reset_ids));
    }
    __sync_synchronize();
    udata->stream_ready = true;
    pthread_mutex_unlock(&udata->stream_lock);

    if (reset_n)
        pw_pal_card_node_devices_reset(pw_context_get_main_loop(udata->context),
                udata->card_binding, reset_ids, reset_n);
out:
    pw_pal_helper_end(a);
    return NULL;
}

/* applies a route change to a started stream; one at a time, the main loop only records the wanted devices */
static void *pw_pal_switcher_thread(void *arg)
{
    struct pw_pal_helper_arg *a = arg;
    struct pw_userdata *udata = a->udata;
    pal_device_id_t reset_ids[MAX_DEVICES];
    uint32_t reset_n = 0;
    bool gone = false;
    int rc;

    pthread_mutex_lock(&udata->stream_lock);
    if (pw_pal_helper_current(a)) {
        rc = pw_pal_switch_devices_locked(a, &gone);
        if (!gone) {
            udata->switcher_running = false;
            if (rc != 0) {
                reset_n = udata->active_no_of_devices;
                memcpy(reset_ids, udata->active_device_id, sizeof(reset_ids));
            }
        }
    }
    pthread_mutex_unlock(&udata->stream_lock);

    if (reset_n)
        pw_pal_card_node_devices_reset(pw_context_get_main_loop(udata->context),
                udata->card_binding, reset_ids, reset_n);
    pw_pal_helper_end(a);
    return NULL;
}

/* stream_lock held, stream started.  Start the device switcher unless one runs (it then
 * applies this change too); without a thread the switch is made here, on the main loop. */
static int pw_pal_start_switcher_locked(struct pw_userdata *udata)
{
    struct pw_pal_helper_arg *a;

    if (udata->switcher_running)
        return 0;
    udata->switcher_running = true;
    a = pw_pal_helper_new(udata);
    if (a != NULL && pw_pal_helper_run(pw_pal_switcher_thread, a) == 0)
        return 0;
    udata->switcher_running = false;
    pw_log_warn("no thread for the device switch, switching on the main loop");
    return pw_pal_apply_devices_locked(udata) ? -EIO : 0;
}

static void pw_pal_destroy_stream(void *d)
{
    struct pw_userdata *udata = d;

    spa_hook_remove(&udata->stream_listener);
    udata->stream = NULL;
    udata->buf_io = NULL;
    /* pw_stream_new() owns stream_props: forget them or they are freed twice. */
    udata->stream_props = NULL;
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
/* The gain PAL applies: 0.0 silence, 1.0 none.  As in the PulseAudio plugin, the loudest
 * channel volume; PAL cannot amplify, so above 1.0 is limited. */
static float pw_pal_node_gain(const struct pw_userdata *udata)
{
    float peak = 1.0f;
    uint32_t i;

    if (udata->vol_mute)
        return 0.0f;
    if (udata->vol_n_ch > 0) {
        peak = 0.0f;
        for (i = 0; i < udata->vol_n_ch; i++)
            peak = SPA_MAX(peak, udata->vol_ch[i]);
    }
    return SPA_CLAMPF(peak * udata->vol_master, 0.0f, 1.0f);
}

/*
 * Send the node's volume to the started PAL stream; stream_lock held.  at_start: just
 * returned from pal_stream_start(); a new stream is at full volume, so nothing is sent
 * for gain 1.0 unmuted.  A change while running is always sent.
 */
static int pw_pal_apply_volume_locked(struct pw_userdata *udata, bool at_start)
{
    struct pal_volume_data *volume;
    const struct pal_channel_info *ch;
    uint32_t no_vol_pair, channel_mask = 1, i;
    float gain;
    int rc;

    if (!udata->vol_set || udata->is_sva ||
        udata->stream_handle == NULL || udata->stream_attributes == NULL)
        return 0;

    if (at_start && pw_pal_node_gain(udata) >= 1.0f)
        return 0;

    ch = udata->isplayback ? &udata->stream_attributes->out_media_config.ch_info :
                             &udata->stream_attributes->in_media_config.ch_info;
    no_vol_pair = SPA_MIN((uint32_t)ch->channels, (uint32_t)SPA_N_ELEMENTS(ch->ch_map));
    if (no_vol_pair == 0)
        return 0;

    volume = calloc(1, sizeof(uint32_t) + sizeof(struct pal_channel_vol_kv) * no_vol_pair);
    if (volume == NULL)
        return -ENOMEM;

    for (i = 0; i < no_vol_pair; i++)
        channel_mask |= ch->ch_map[i];
    channel_mask <<= 1;

    gain = pw_pal_node_gain(udata);
    volume->no_of_volpair = no_vol_pair;
    for (i = 0; i < no_vol_pair; i++) {
        volume->volume_pair[i].channel_mask = channel_mask;
        volume->volume_pair[i].vol = gain;
    }
    rc = pal_stream_set_volume(udata->stream_handle, volume);
    free(volume);

    if (rc != 0)
        pw_log_warn("node '%s': PAL refused the volume %.3f: %d",
                udata->stream_props ? pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME) : "",
                gain, rc);
    else
        pw_log_info("node '%s': PAL volume %.3f%s",
                udata->stream_props ? pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME) : "",
                gain, udata->vol_mute ? " (muted)" : "");
    return rc;
}

/* Take volume, mute and channelVolumes from a Props object; stream_lock held.  True if something was set. */
static bool pw_pal_volume_store_locked(struct pw_userdata *udata, const struct spa_pod *props)
{
    const struct spa_pod_prop *p;
    bool seen = false;

    SPA_POD_OBJECT_FOREACH((const struct spa_pod_object *)props, p) {
        switch (p->key) {
        case SPA_PROP_volume:
            if (spa_pod_get_float(&p->value, &udata->vol_master) == 0)
                seen = true;
            break;
        case SPA_PROP_mute:
            if (spa_pod_get_bool(&p->value, &udata->vol_mute) == 0)
                seen = true;
            break;
        case SPA_PROP_channelVolumes: {
            uint32_t n = spa_pod_copy_array(&p->value, SPA_TYPE_Float,
                    udata->vol_ch, SPA_N_ELEMENTS(udata->vol_ch));
            if (n > 0) {
                udata->vol_n_ch = n;
                seen = true;
            }
            break;
        }
        }
    }
    if (seen)
        udata->vol_set = true;
    return seen;
}

/*
 * Publish the node's volume as Props of its pw_stream: with no-dsp there is no
 * audioconvert to hold it and wpctl reads 0.00.  Main loop, no stream_lock.  Not called
 * from the param_changed of a Props write, where the adapter is still passing that write
 * on; pw_pal_volume_props_request() defers it to the next main-loop turn.
 */
static void pw_pal_volume_props_publish(struct pw_userdata *udata)
{
    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod_frame f;
    const struct spa_pod *pod;
    float vols[SPA_AUDIO_MAX_CHANNELS], master;
    uint32_t n, i;
    bool mute;

    if (udata->is_sva || udata->stream == NULL)
        return;

    pthread_mutex_lock(&udata->stream_lock);
    master = udata->vol_master;
    mute = udata->vol_mute;
    n = SPA_MIN(udata->vol_n_ch, (uint32_t)SPA_N_ELEMENTS(vols));
    memcpy(vols, udata->vol_ch, n * sizeof(vols[0]));
    pthread_mutex_unlock(&udata->stream_lock);

    if (n == 0) {
        n = udata->format.info.raw.channels ? udata->format.info.raw.channels :
            udata->info.channels ? udata->info.channels : 2;
        n = SPA_MIN(n, (uint32_t)SPA_N_ELEMENTS(vols));
        for (i = 0; i < n; i++)
            vols[i] = 1.0f;
    }

    spa_pod_builder_push_object(&b, &f, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    spa_pod_builder_prop(&b, SPA_PROP_volume, 0);
    spa_pod_builder_float(&b, master);
    spa_pod_builder_prop(&b, SPA_PROP_mute, 0);
    spa_pod_builder_bool(&b, mute);
    spa_pod_builder_prop(&b, SPA_PROP_channelVolumes, 0);
    spa_pod_builder_array(&b, sizeof(float), SPA_TYPE_Float, n, vols);
    pod = spa_pod_builder_pop(&b, &f);
    if (pod == NULL || b.state.offset > b.size)
        return;

    pw_stream_update_params(udata->stream, &pod, 1);
}

/*
 * A Voice UI node has no volume, but with no-dsp nothing else answers a Props enumeration,
 * and WirePlumber's activation of the node (which every later link and default waits for)
 * fails on it.  Publish a Props whose only property is an empty "params" struct; a Props
 * object with no property is dropped.  Main loop.
 */
static void pw_pal_sva_props_publish(struct pw_userdata *udata)
{
    uint8_t buf[128];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod_frame f, f2;
    const struct spa_pod *pod;

    spa_pod_builder_push_object(&b, &f, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    spa_pod_builder_prop(&b, SPA_PROP_params, 0);
    spa_pod_builder_push_struct(&b, &f2);
    spa_pod_builder_pop(&b, &f2);
    pod = spa_pod_builder_pop(&b, &f);
    if (pod != NULL && b.state.offset <= b.size)
        pw_stream_update_params(udata->stream, &pod, 1);
}

static void pw_pal_volume_props_event(void *data, uint64_t count)
{
    pw_pal_volume_props_publish(data);
}

/* Publish the volume Props on the next turn of the main loop. */
static void pw_pal_volume_props_request(struct pw_userdata *udata)
{
    if (udata->vol_event != NULL)
        pw_loop_signal_event(pw_context_get_main_loop(udata->context), udata->vol_event);
}

/* A volume was set on a sink or source: keep it for the next stream and send it to a
 * running one.  Returns 0 or the PAL error.  Not for Voice UI: PAL has no volume there. */
static int pw_pal_volume_set(struct pw_userdata *udata, const struct spa_pod *props)
{
    int rc = 0;
    bool stored;

    if (udata->is_sva)
        return 0;

    pthread_mutex_lock(&udata->stream_lock);
    stored = pw_pal_volume_store_locked(udata, props);
    if (stored && udata->stream_handle != NULL && udata->stream_ready)
        rc = pw_pal_apply_volume_locked(udata, false);
    pthread_mutex_unlock(&udata->stream_lock);

    if (stored)
        pw_pal_volume_props_request(udata);
    return rc;
}


/* ═══════════════════════════════════════════════════════════════
 * SVA PAL stream callback — receives detection events from DSP
 * ═══════════════════════════════════════════════════════════════ */
struct sva_detect_ctx {
    uint32_t conf;
    uint64_t kw_start_ms;
    uint64_t kw_end_ms;
};

/* Runs on the pw_stream's own loop thread (via pw_loop_invoke below) —
 * pal_stream_callback fires on PAL/GSL's callback thread, and
 * pw_stream_set_param() is not safe to call from any other thread. */
static int sva_push_detection_on_loop(struct spa_loop *loop, bool async,
                                       uint32_t seq, const void *data,
                                       size_t size, void *user_data)
{
    struct pw_userdata *udata = user_data;
    const struct sva_detect_ctx *ctx = data;
    char conf_str[16], kws_str[24], kwe_str[24];

    (void)loop; (void)async; (void)seq; (void)size;

    snprintf(conf_str, sizeof(conf_str), "%u", ctx->conf);
    snprintf(kws_str, sizeof(kws_str), "%llu", (unsigned long long)ctx->kw_start_ms);
    snprintf(kwe_str, sizeof(kwe_str), "%llu", (unsigned long long)ctx->kw_end_ms);

    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod_frame f[2];

    spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    spa_pod_builder_prop(&b, SPA_PROP_params, 0);
    spa_pod_builder_push_struct(&b, &f[1]);
    spa_pod_builder_string(&b, "sva.status");          spa_pod_builder_string(&b, "detected");
    spa_pod_builder_string(&b, "sva.detect.conf");     spa_pod_builder_string(&b, conf_str);
    spa_pod_builder_string(&b, "sva.detect.kw_start"); spa_pod_builder_string(&b, kws_str);
    spa_pod_builder_string(&b, "sva.detect.kw_end");   spa_pod_builder_string(&b, kwe_str);
    spa_pod_builder_pop(&b, &f[1]);
    const struct spa_pod *pod = spa_pod_builder_pop(&b, &f[0]);

    pw_stream_set_param(udata->stream, SPA_PARAM_Props, pod);
    pw_log_warn("[SVA] Detection event pushed to client via SPA_PROP_params");
    return 0;
}

/* Actively pull the LAB buffer from PAL, mirroring pal_input_device.cpp's
 * PALInputDevice::Read(): pal_stream_read() is a synchronous, caller-driven
 * pull with no dependency on a connected pw_stream client, so we don't wait
 * for pw_pal_process_stream() to be scheduled by the graph. Called directly
 * on PAL's callback thread right after lab_draining is armed. */
static void sva_lab_drain_now(struct pw_userdata *udata)
{
    uint8_t chunk[SVA_LAB_READ_CHUNK];
    struct pal_buffer pal_buf;
    ssize_t rc;

    while (udata->sva_rt.lab_draining &&
           udata->sva_rt.lab_bytes_read < udata->sva_rt.lab_bytes_total) {
        uint32_t remaining = udata->sva_rt.lab_bytes_total - udata->sva_rt.lab_bytes_read;
        uint32_t want = SPA_MIN((uint32_t)sizeof(chunk), remaining);

        memset(&pal_buf, 0, sizeof(pal_buf));
        pal_buf.buffer = chunk;
        pal_buf.size = want;

        rc = pal_stream_read(udata->sva_pal_handle, &pal_buf);
        if (rc < 0) {
            pw_log_error("[SVA] LAB active pal_stream_read failed: %zd", rc);
            break;
        }
        if (rc == 0)
            continue;

        if (udata->sva_rt.lab_bytes_read == 0)
            pw_log_warn("[SVA] LAB active read: first chunk received, %zd bytes", rc);

        if (udata->sva_rt.lab_dump_fp)
            fwrite(chunk, 1, (size_t)rc, udata->sva_rt.lab_dump_fp);

        udata->sva_rt.lab_bytes_read += (uint32_t)rc;
    }

    udata->sva_rt.lab_draining = false;
    pw_log_warn("[SVA] LAB drain complete: %u bytes", udata->sva_rt.lab_bytes_read);
    if (udata->sva_rt.lab_dump_fp) {
        fclose(udata->sva_rt.lab_dump_fp);
        udata->sva_rt.lab_dump_fp = NULL;
        pw_log_warn("[SVA] LAB dump: file closed, pull it off-device to verify audio");
    }
}

static int32_t sva_pal_stream_callback(pal_stream_handle_t *stream_handle,
                                    uint32_t event_id,
                                    uint32_t *event_data,
                                    uint32_t event_data_size,
                                    uint64_t cookie)
{
    (void)stream_handle; (void)event_data_size;
    struct pw_userdata *udata = (struct pw_userdata *)cookie;

    pw_log_warn("[SVA] pal_stream_callback event_id=%u event_data=%p",
                event_id, (void *)event_data);

    if (!udata || !event_data) {
        pw_log_warn("[SVA] pal_stream_callback: NULL udata or event_data");
        return 0;
    }

    struct pal_st_phrase_recognition_event *phrase_event =
        (struct pal_st_phrase_recognition_event *)((void *)event_data);
    struct pal_st_recognition_event *event = &phrase_event->common;

    pw_log_warn("[SVA] ════════════════════════════════════════");
    pw_log_warn("[SVA] *** KEYWORD DETECTED ***");
    pw_log_warn("[SVA]   status              = %d", event->status);
    pw_log_warn("[SVA]   type                = %d", (int)event->type);
    pw_log_warn("[SVA]   capture_available   = %s",
                event->capture_available ? "true" : "false");
    pw_log_warn("[SVA]   capture_delay_ms    = %d", event->capture_delay_ms);
    pw_log_warn("[SVA]   capture_preamble_ms = %d", event->capture_preamble_ms);
    pw_log_warn("[SVA]   data_size           = %u", event->data_size);
    pw_log_warn("[SVA]   media_config.sr     = %u", event->media_config.sample_rate);
    pw_log_warn("[SVA]   media_config.ch     = %u", event->media_config.ch_info.channels);

    /* Extract confidence from phrase_extras[] */
    uint32_t conf = 0;
    uint64_t kw_end_ms = 0, kw_start_ms = 0;

    if (event->type == PAL_SOUND_MODEL_TYPE_KEYPHRASE &&
        phrase_event->num_phrases > 0) {
        conf = phrase_event->phrase_extras[0].confidence_level;
        pw_log_warn("[SVA]   phrase[0].id         = %u",
                    phrase_event->phrase_extras[0].id);
        pw_log_warn("[SVA]   phrase[0].confidence = %u%%", conf);
    }

    /* Derive keyword window from capture timestamps */
    kw_end_ms   = (uint64_t)(event->capture_delay_ms > 0 ? event->capture_delay_ms : 0);
    kw_start_ms = kw_end_ms > 750 ? kw_end_ms - 750 : 0;

    pw_log_warn("[SVA]   kw_start = %llu ms", (unsigned long long)kw_start_ms);
    pw_log_warn("[SVA]   kw_end   = %llu ms", (unsigned long long)kw_end_ms);
    pw_log_warn("[SVA] ════════════════════════════════════════");

    /* Store in runtime state */
    udata->sva_rt.detection_pending    = true;
    udata->sva_rt.detection_confidence = conf;
    udata->sva_rt.kwd_start_ts        = kw_start_ms;
    udata->sva_rt.kwd_end_ts          = kw_end_ms;

    /* Update state machine */
    sva_set_state(udata, SVA_STATE_DETECTED);

    if (udata->sva_cfg.lab_enabled && event->capture_available) {
          uint32_t bytes_per_ms = (udata->sva_cfg.sample_rate * udata->sva_cfg.channels *
                                    (udata->sva_cfg.bit_width / 8)) / 1000;
          udata->sva_rt.lab_bytes_total = bytes_per_ms * udata->sva_cfg.lab_duration;
          udata->sva_rt.lab_bytes_read  = 0;
          udata->sva_rt.lab_draining    = true;
          pw_log_warn("[SVA] LAB drain armed: target=%u bytes (%u ms)",
                      udata->sva_rt.lab_bytes_total, udata->sva_cfg.lab_duration);

          if (udata->sva_rt.lab_dump_fp) {
              fclose(udata->sva_rt.lab_dump_fp);
              udata->sva_rt.lab_dump_fp = NULL;
          }
          char dump_path[320];
          snprintf(dump_path, sizeof(dump_path), "%s/sva_lab_dump_%ld.pcm",
                    SVA_DEBUG_DUMP_LOCATION, (long)time(NULL));
          udata->sva_rt.lab_dump_fp = fopen(dump_path, "wb");
          if (udata->sva_rt.lab_dump_fp) {
              pw_log_warn("[SVA] LAB dump: writing raw PCM to %s "
                          "(rate=%u ch=%u bits=%u)", dump_path,
                          udata->sva_cfg.sample_rate, udata->sva_cfg.channels,
                          udata->sva_cfg.bit_width);
          } else {
              pw_log_error("[SVA] LAB dump: failed to open %s: %m", dump_path);
          }

          if (udata->sva_pal_handle)
              sva_lab_drain_now(udata);
          else
              udata->sva_rt.lab_draining = false;
    } else {
          udata->sva_rt.lab_draining = false;
    }

    struct sva_detect_ctx ctx = {
        .conf        = conf,
        .kw_start_ms = kw_start_ms,
        .kw_end_ms   = kw_end_ms,
    };
    pw_loop_invoke(pw_context_get_main_loop(udata->context),
                   sva_push_detection_on_loop, 0, &ctx, sizeof(ctx),
                   false, udata);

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

/* ═══════════════════════════════════════════════════════════════
 * sva_load_sound_model() — Open PAL + Load Keyphrase Model
 * ═══════════════════════════════════════════════════════════════ */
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

    /* 2. Open PAL Stream — WITH callback for detection events */

    if (udata->stream_attributes) {
        free(udata->stream_attributes);
        udata->stream_attributes = NULL;
    }
    udata->stream_attributes = calloc(1, sizeof(struct pal_stream_attributes));
    struct pal_stream_attributes *stream_attr = udata->stream_attributes;
    memset(stream_attr, 0, sizeof(*stream_attr));
    stream_attr->type                                = PAL_STREAM_VOICE_UI;
    stream_attr->info.voice_rec_info.version         = 1;
    stream_attr->flags                               = 0;
    stream_attr->direction                           = PAL_AUDIO_INPUT;
    stream_attr->in_media_config.sample_rate         = udata->sva_cfg.sample_rate ? udata->sva_cfg.sample_rate : SVA_SAMPLE_RATE;
    stream_attr->in_media_config.bit_width           = SVA_BIT_WIDTH;
    stream_attr->in_media_config.aud_fmt_id          = PAL_AUDIO_FMT_DEFAULT_PCM;
    stream_attr->in_media_config.ch_info.channels    = udata->sva_cfg.channels ? udata->sva_cfg.channels : 1;
    stream_attr->in_media_config.ch_info.ch_map[0]   = PAL_CHMAP_CHANNEL_FL;

    /* Build pal_device fresh */
    if (udata->pal_device) {
        free(udata->pal_device);
        udata->pal_device = NULL;
    }
    udata->no_of_devices = 1;
    udata->pal_device = calloc(1, sizeof(struct pal_device));
    memset(udata->pal_device, 0, sizeof(struct pal_device));
    udata->pal_device->id                      = PAL_DEVICE_IN_HANDSET_VA_MIC;
    udata->pal_device->config.sample_rate      = PW_DEFAULT_SAMPLE_RATE;
    udata->pal_device->config.bit_width        = SVA_BIT_WIDTH;
    udata->pal_device->config.ch_info.channels = udata->sva_cfg.channels ? udata->sva_cfg.channels : 1;
    udata->pal_device->config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
    udata->pal_device->config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;
    udata->pal_device->config.aud_fmt_id       = PAL_AUDIO_FMT_DEFAULT_PCM;

    rc = pal_stream_open(stream_attr, udata->no_of_devices, udata->pal_device,
                        0, NULL,
                        sva_pal_stream_callback, (uint64_t)udata,
                        &udata->sva_pal_handle);
    if (rc != 0 || !udata->sva_pal_handle) {
        pw_log_error("SVA: pal_stream_open FAILED rc=%d", rc);
        return rc;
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
    /* phrase[0]: id=1 (PDK6 HeySnapdragon phrase ID is 1, not 0) */
    phrase_sm->num_phrases = 1;
    phrase_sm->phrases[0].id               = SVA_PHRASE_ID;
    phrase_sm->phrases[0].recognition_mode = PAL_RECOGNITION_MODE_VOICE_TRIGGER;
    phrase_sm->phrases[0].num_users        = 0;
    /* Copy .uim binary after header */
    memcpy((uint8_t *)phrase_sm + sm_hdr_size,
        udata->sva_cfg.model_data, udata->sva_cfg.model_size);
    pw_log_warn("SVA: LOAD_SOUND_MODEL payload_size=%u sm_hdr=%zu model=%u phrase_id=1",
                sound_model_payload->payload_size,
                sm_hdr_size, udata->sva_cfg.model_size);
    rc = pal_stream_set_param(udata->sva_pal_handle,
                            PAL_PARAM_ID_LOAD_SOUND_MODEL,
                            (void *)sound_model_payload);
    free(sound_model_payload);
    
    pw_log_warn("SVA: LOAD_SOUND_MODEL rc=%d", rc);
    if (rc != 0) {
        pw_log_error("SVA: LOAD_SOUND_MODEL FAILED rc=%d", rc);
        pal_stream_close(udata->sva_pal_handle);
        udata->sva_pal_handle = NULL;
        return rc;
    }
    pw_log_warn("SVA: Sound model LOADED (KEYPHRASE type, %u bytes)", udata->sva_cfg.model_size);
    return 0;
}


/* SPA node methods for SVA — enables spa_node_emit_param_changed */

static int sva_node_add_listener(void *object,
                                 struct spa_hook *listener,
                                 const struct spa_node_events *events,
                                 void *data)
{
    struct pw_userdata *udata = object;
    struct spa_hook_list save;
    spa_hook_list_isolate(&udata->hooks, &save, listener, events, data);
   
    struct spa_param_info param_info[2];
    param_info[0] = SPA_PARAM_INFO(SPA_PARAM_Props, SPA_PARAM_INFO_READ | SPA_PARAM_INFO_SERIAL);
    param_info[0].user = udata->props_serial;
    param_info[1] = SPA_PARAM_INFO(SPA_PARAM_EnumFormat, SPA_PARAM_INFO_READ);
    struct spa_node_info ninfo = SPA_NODE_INFO_INIT();
    ninfo.max_output_ports = 1;
    ninfo.change_mask = SPA_NODE_CHANGE_MASK_FLAGS | SPA_NODE_CHANGE_MASK_PARAMS;
    ninfo.flags = SPA_NODE_FLAG_RT;
    ninfo.params = param_info;
    ninfo.n_params = 2;

    spa_node_emit_info(&udata->hooks, &ninfo);
    spa_hook_list_join(&udata->hooks, &save);

    pw_log_warn("SVA: Node listener added and initial info emitted");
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
    if (next_state == SVA_STATE_IDLE)
        memset(udata->sva_cfg.model_path, 0, sizeof(udata->sva_cfg.model_path));
    sva_emit_props_changed(udata);
}

static int sva_node_set_param(void *object, uint32_t id,
                              uint32_t flags, const struct spa_pod *param)
{
    struct pw_userdata *udata = object;

    if (id != SPA_PARAM_Props || param == NULL)
        return 0;

    /* Parse props from POD */
    struct spa_pod_object *obj = (struct spa_pod_object *)param;
    struct spa_pod_prop *prop;
    bool model_path_updated = false;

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
                        snprintf(udata->sva_cfg.model_path, sizeof(udata->sva_cfg.model_path), "%s", str_val);
                        model_path_updated = true;
                    }
                } else if (spa_streq(key, "sva.confidence.level")) {
                    if (spa_pod_get_int(value, &int_val) == 0)
                        udata->sva_cfg.confidence_level = int_val;
                    else if (spa_pod_get_string(value, &str_val) == 0)
                        udata->sva_cfg.confidence_level = atoi(str_val);
                } else if (spa_streq(key, "sva.lab.duration")) {
                    if (spa_pod_get_int(value, &int_val) == 0)
                        udata->sva_cfg.lab_duration = int_val;
                    else if (spa_pod_get_string(value, &str_val) == 0)
                        udata->sva_cfg.lab_duration = atoi(str_val);
                } else if (spa_streq(key, "sva.lab.enabled")) {
                    if (spa_pod_get_string(value, &str_val) == 0)
                        udata->sva_cfg.lab_enabled = spa_streq(str_val, "true");
                } else if (spa_streq(key, "sva.mode")) {
                    if (spa_pod_get_string(value, &str_val) == 0)
                        snprintf(udata->sva_cfg.mode, sizeof(udata->sva_cfg.mode), "%s", str_val);
                } else if (spa_streq(key, "sva.reset")) {
                      bool val = false;
                      if (spa_pod_get_bool(value, &val) == 0 && val) {
                          pw_log_warn("SVA: sva.reset requested — releasing PAL resources");
                          close_pal_stream(udata);
                          sva_set_state(udata, SVA_STATE_IDLE);
                          return 0;
                      }
                } else if (spa_streq(key, "sva.restart")) {
                      bool val = false;
                      if (spa_pod_get_bool(value, &val) == 0 && val) {
                          if (udata->sva_pal_handle &&
                              (udata->sva_state == SVA_STATE_DETECTED ||
                               udata->sva_state == SVA_STATE_ACTIVE)) {
                              pw_log_warn("SVA: sva.restart requested — restarting "
                                          "recognition, model stays loaded");
                              int rc = pal_stream_start(udata->sva_pal_handle);
                              if (rc == 0) {
                                  sva_set_state(udata, SVA_STATE_ACTIVE);
                                  pw_log_warn("SVA: Recognition RESTARTED");
                              } else {
                                  pw_log_error("SVA: sva.restart FAILED rc=%d", rc);
                              }
                          } else {
                              pw_log_warn("SVA: sva.restart requested but no model "
                                          "loaded (state=%d) — ignoring", udata->sva_state);
                          }
                          return 0;
                      }
                }

                iter = value;
            }
        }
    }

    pw_log_warn("SVA: ===== Props received (via spa_node) =====");
    pw_log_warn("SVA:   model.path       = %s",
                udata->sva_cfg.model_path[0] ? udata->sva_cfg.model_path : "(not set)");
    pw_log_warn("SVA:   confidence.level = %u", udata->sva_cfg.confidence_level);
    pw_log_warn("SVA:   lab.enabled      = %d", udata->sva_cfg.lab_enabled);
    pw_log_warn("SVA:   lab.duration     = %u", udata->sva_cfg.lab_duration);
    pw_log_warn("SVA:   mode             = %s", udata->sva_cfg.mode);
    pw_log_warn("SVA: ==========================================");

    if (model_path_updated && udata->sva_cfg.model_path[0] != '\0' &&
        udata->sva_state != SVA_STATE_IDLE) {
        pw_log_warn("SVA: New model path received while active (state=%d) — "
                    "releasing previous session before reload", udata->sva_state);
        close_pal_stream(udata);
        sva_set_state(udata, SVA_STATE_IDLE);
    }

    if (udata->sva_state == SVA_STATE_IDLE && udata->sva_cfg.model_path[0] != '\0') {
        int rc = sva_load_sound_model(udata);
        if (rc != 0) {
            pw_log_error("SVA: Model load FAILED (rc=%d), staying IDLE", rc);
            sva_emit_props_changed(udata);
            return rc;
        }
        sva_set_state(udata, SVA_STATE_LOADED);
        pw_log_warn("SVA: Sound model LOADED to ADSP successfully");
                 /* ──── Recognition Config with Opaque Data ──── */
        
        {
            uint32_t num_phrases = 1;

            uint32_t opaque_size = sizeof(struct st_param_header) +
                                sizeof(struct st_confidence_levels_info_v2) +
                                sizeof(struct st_param_header) +
                                sizeof(struct st_hist_buffer_info);

            uint32_t rc_config_size = sizeof(struct pal_st_recognition_config) + opaque_size;

            pal_param_payload *rec_payload = calloc(1,
                sizeof(pal_param_payload) + rc_config_size);
            if (!rec_payload) {
                pw_log_error("SVA: OOM for rec config");
                pal_stream_close(udata->sva_pal_handle);
                udata->sva_pal_handle = NULL;
                return -ENOMEM;
            }
            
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

            /* phrase[0]: id=1, num_levels=0 */
            rec_cfg->phrases[0].id               = SVA_PHRASE_ID;
            rec_cfg->phrases[0].recognition_modes = PAL_RECOGNITION_MODE_VOICE_TRIGGER;
            rec_cfg->phrases[0].confidence_level  = udata->sva_cfg.confidence_level;
            rec_cfg->phrases[0].num_levels        = 0;  /* no user verification */

            /* Opaque: confidence levels */
            uint8_t *payload_ptr = (uint8_t *)rec_cfg + rec_cfg->data_offset;

            struct st_param_header *hdr = (struct st_param_header *)payload_ptr;
            hdr->key_id       = ST_PARAM_KEY_CONFIDENCE_LEVELS;
            hdr->payload_size = sizeof(struct st_confidence_levels_info_v2);
            payload_ptr += sizeof(struct st_param_header);

            struct st_confidence_levels_info_v2 *conf_info =
                (struct st_confidence_levels_info_v2 *)payload_ptr;
            conf_info->version          = ST_CONFIG_VERSION_V2;
            conf_info->num_sound_models = SVA_NUM_SOUND_MODELS;  /* GMM + PDK + USER */

            /* GMM */
            conf_info->conf_levels[0].sm_id         = ST_SM_ID_SVA_F_STAGE_GMM;
            conf_info->conf_levels[0].num_kw_levels = num_phrases;
            conf_info->conf_levels[0].kw_levels[0].kw_level       = (int32_t)udata->sva_cfg.confidence_level;
            conf_info->conf_levels[0].kw_levels[0].num_user_levels = 0;

            /* PDK */
            conf_info->conf_levels[1].sm_id         = ST_SM_ID_SVA_S_STAGE_PDK;
            conf_info->conf_levels[1].num_kw_levels = num_phrases;
            conf_info->conf_levels[1].kw_levels[0].kw_level       = SVA_PDK_CONFIDENCE_LEVEL;
            conf_info->conf_levels[1].kw_levels[0].num_user_levels = 0;

            /* USER */
            conf_info->conf_levels[2].sm_id         = ST_SM_ID_SVA_S_STAGE_USER;
            conf_info->conf_levels[2].num_kw_levels = num_phrases;
            conf_info->conf_levels[2].kw_levels[0].kw_level       = 0;
            conf_info->conf_levels[2].kw_levels[0].num_user_levels = 0;

            payload_ptr += sizeof(struct st_confidence_levels_info_v2);

            /* Opaque: history buffer */
            hdr = (struct st_param_header *)payload_ptr;
            hdr->key_id       = ST_PARAM_KEY_HISTORY_BUFFER_CONFIG;
            hdr->payload_size = sizeof(struct st_hist_buffer_info);
            payload_ptr += sizeof(struct st_param_header);

            struct st_hist_buffer_info *hist = (struct st_hist_buffer_info *)payload_ptr;
            hist->version                   = ST_CONFIG_VERSION_V2;
            hist->hist_buffer_duration_msec = SVA_HIST_BUFFER_DURATION_MSEC;
            hist->pre_roll_duration_msec    = SVA_PREROLL_DURATION_MSEC;

            pw_log_warn("SVA: RecConfig: conf=%u lab=%d hist=%dms num_models=%d phrase_id=%d",
                        udata->sva_cfg.confidence_level, udata->sva_cfg.lab_enabled,
                        SVA_HIST_BUFFER_DURATION_MSEC, SVA_NUM_SOUND_MODELS, SVA_PHRASE_ID);

            rc = pal_stream_set_param(udata->sva_pal_handle,
                                    PAL_PARAM_ID_RECOGNITION_CONFIG,
                                    rec_payload);
            free(rec_payload);
            if (rc != 0) {
                pw_log_error("SVA: RECOGNITION_CONFIG FAILED rc=%d", rc);
                pal_stream_close(udata->sva_pal_handle);
                udata->sva_pal_handle = NULL;
                return rc;
            }
            pw_log_warn("SVA: Recognition config set successfully");
        }
        /* ──── END Recognition Config ──── */
        /* 5. Start recognition — arms DSP for keyword detection */
        pw_log_warn("SVA: pal_stream_start enter");
        rc = pal_stream_start(udata->sva_pal_handle);
        if (rc != 0) {
            pw_log_error("SVA: pal_stream_start FAILED rc=%d", rc);
            pal_stream_close(udata->sva_pal_handle);
            udata->sva_pal_handle = NULL;
            return rc;
        }
        sva_set_state(udata, SVA_STATE_ACTIVE);
        pw_log_warn("SVA: Recognition STARTED — listening for keyword");
        return 0;
    }

    sva_emit_props_changed(udata);

    return 0;
}

static int sva_node_enum_params(void *object, int seq,
                                uint32_t id, uint32_t start, uint32_t num,
                                const struct spa_pod *filter)
{
    struct pw_userdata *udata = object;
    uint8_t buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_result_node_params result;

    result.id = id;
    result.next = start;

    if (id == SPA_PARAM_Props && start == 0) {
        struct spa_pod_frame f[2];

        spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
        spa_pod_builder_prop(&b, SPA_PROP_params, 0);
        spa_pod_builder_push_struct(&b, &f[1]);
            spa_pod_builder_string(&b, "sva.state");
            switch (udata->sva_state) {
            case SVA_STATE_IDLE:    spa_pod_builder_string(&b, "idle"); break;
            case SVA_STATE_LOADED:  spa_pod_builder_string(&b, "loaded"); break;
            case SVA_STATE_ACTIVE:  spa_pod_builder_string(&b, "active"); break;
            case SVA_STATE_DETECTED: spa_pod_builder_string(&b, "detected"); break;
            default:                spa_pod_builder_string(&b, "unknown"); break;
            }
            spa_pod_builder_string(&b, "sva.model.path");
            spa_pod_builder_string(&b, udata->sva_cfg.model_path[0]
                                        ? udata->sva_cfg.model_path : "(none)");
            spa_pod_builder_string(&b, "sva.confidence.level");
            spa_pod_builder_int(&b, udata->sva_cfg.confidence_level);
            spa_pod_builder_string(&b, "sva.mode");
            spa_pod_builder_string(&b, udata->sva_cfg.mode);
        spa_pod_builder_pop(&b, &f[1]);
        result.param = spa_pod_builder_pop(&b, &f[0]);
        result.next++;
        spa_node_emit_result(&udata->hooks, seq, 0, SPA_RESULT_TYPE_NODE_PARAMS, &result);
    }

    if (id == SPA_PARAM_EnumFormat && start == 0) {
        result.param = spa_format_audio_raw_build(&b, id, &(struct spa_audio_info_raw) {
            .format = SPA_AUDIO_FORMAT_S16_LE,
            .rate = udata->sva_cfg.sample_rate,
            .channels = udata->sva_cfg.channels,
            .position = { SPA_AUDIO_CHANNEL_MONO },
        });
        result.next++;
        spa_node_emit_result(&udata->hooks, seq, 0, SPA_RESULT_TYPE_NODE_PARAMS, &result);
    }

    return 0;
}

static const struct spa_node_methods sva_node_impl = {
    SPA_VERSION_NODE_METHODS,
    .add_listener = sva_node_add_listener,
    .set_param = sva_node_set_param,
    .enum_params = sva_node_enum_params,
};

static int sva_create_impl_node(struct pw_userdata *udata)
{
    struct pw_properties *node_props;
    spa_hook_list_init(&udata->hooks);
    node_props = pw_properties_new(
        PW_KEY_NODE_NAME, "pal_source_voice_ui",
        PW_KEY_NODE_DESCRIPTION, "PAL SVA Voice Activation",
        PW_KEY_MEDIA_CLASS, "Audio/Source/Virtual",
        "node.autoconnect", "false",
        "priority.session", "0",
        PW_KEY_MEDIA_ROLE, "VoiceUI",
        PW_KEY_NODE_VIRTUAL, "true",
        NULL);
    udata->impl_node = pw_context_create_node(udata->context, node_props, 0);
    udata->node_iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Node, SPA_VERSION_NODE, &sva_node_impl, udata);
    pw_impl_node_set_implementation(udata->impl_node, (struct spa_node *)&udata->node_iface);
    pw_impl_node_register(udata->impl_node, NULL);
    /* Initialize IDs and Metadata */
    udata->sva_node_id = pw_global_get_id(pw_impl_node_get_global(udata->impl_node));
    udata->sva_metadata = pw_context_create_metadata(udata->context, "sva.events", NULL, 0);
    if (udata->sva_metadata) {
        pw_impl_metadata_register(udata->sva_metadata, NULL);
        /* Push initial IDLE state to metadata bus */
        sva_emit_props_changed(udata);
    }
    pw_log_warn("SVA: Node (id=%u) and Metadata registered", udata->sva_node_id);
    return 0;
}

/* the stream is gone for the plugin (closed, or left to a closer thread); caller holds stream_lock */
static void pw_pal_forget_stream_locked(struct pw_userdata *udata)
{
    udata->stream_handle = NULL;
    udata->switch_pending = false;
    /* a helper thread that is still inside a PAL call finds its stream gone and leaves these alone */
    udata->switcher_running = false;
    udata->want_paused = false;
    udata->pal_paused = false;
    udata->flush_req = false;
    udata->drain_req = false;
    udata->pctl_running = false;
}

/* Close the open PAL stream; stream_lock held.  A closer thread stops and closes it. */
static int pw_pal_close_stream_locked(struct pw_userdata *udata)
{
    struct pw_pal_io *w = NULL;
    int rc = -1;

    if (udata->stream_handle) {
        pw_log_debug("closing PAL stream handle=%p offload=%d",
                udata->stream_handle, udata->is_offload);
        udata->pal_ready = false;
        udata->pal_wait_logged = false;

        if (udata->isplayback && !udata->stream_ready) {
            /* The starter is inside pal_stream_start(): tell it to skip the volume and exit;
             * pal_stream_stop below unblocks it. */
            udata->stop_requested = true;
            __sync_synchronize();
            pw_log_info("playback: stop requested while starter thread running");
        }
        /* Ask the I/O thread to stop; a closer thread waits for it, then stops and closes. */
        if (udata->io) {
            /* a process() that has the lock is only copying a buffer */
            pthread_mutex_lock(&udata->io_lock);
            w = udata->io;
            udata->io = NULL;
            pthread_mutex_unlock(&udata->io_lock);
            pw_pal_io_request_stop(w);
        }
        rc = pw_pal_close_in_background(w, udata->stream_handle, udata->active_device_id,
                                        udata->active_no_of_devices,
                                        udata->stream_attributes->type,
                                        udata->stream_attributes->direction);
        if (rc == 0) {
            pw_pal_forget_stream_locked(udata);
            return 0;
        }
        /* no thread: wait here */
        pw_log_error("could not close the stream in the background (%d), waiting", rc);
        if (w)
            pw_pal_io_reap(w);
        rc = pal_stream_stop(udata->stream_handle);
        if (rc) {
            pw_log_error("pal_stream_stop failed for %p error %d", udata->stream_handle, rc);
        }
        rc = pal_stream_close(udata->stream_handle);
        if (rc)
            pw_log_error("could not close sink handle %p, error %d", udata->stream_handle, rc);
        pw_pal_forget_stream_locked(udata);
    }
    else
        rc = 0;

    return rc;
}

static int close_pal_stream(struct pw_userdata *udata)
{
    int rc;

    if (udata->is_sva) {
        if (udata->sva_pal_handle) {
            pal_stream_stop(udata->sva_pal_handle);
            pal_stream_close(udata->sva_pal_handle);
            udata->sva_pal_handle = NULL;
        }
        udata->sva_rt.lab_draining = false;
        if (udata->sva_rt.lab_dump_fp) {
            fclose(udata->sva_rt.lab_dump_fp);
            udata->sva_rt.lab_dump_fp = NULL;
            pw_log_warn("[SVA] LAB dump: file closed (stream torn down "
                        "mid-drain, %u/%u bytes captured)",
                        udata->sva_rt.lab_bytes_read, udata->sva_rt.lab_bytes_total);
        }
        return 0;
    }

    pthread_mutex_lock(&udata->stream_lock);
    rc = pw_pal_close_stream_locked(udata);
    pthread_mutex_unlock(&udata->stream_lock);

    return rc;
}
/*
 * PCM format of the client as PAL wants it: the nodes offer it so the client's adapter
 * converts nothing.  PAL has no float format, so a float client's adapter converts to an
 * integer one, leaving rate and channels alone.
 */
static const struct {
    uint32_t        spa_format;
    uint32_t        bit_width;
    pal_audio_fmt_t pal_format;
} pw_pal_pcm_formats[] = {
    { SPA_AUDIO_FORMAT_S16_LE,    16, PAL_AUDIO_FMT_PCM_S16_LE  },
    { SPA_AUDIO_FORMAT_S24_LE,    24, PAL_AUDIO_FMT_PCM_S24_3LE },  /* packed, 3 bytes */
    { SPA_AUDIO_FORMAT_S24_32_LE, 24, PAL_AUDIO_FMT_PCM_S24_LE  },  /* 24 bits in 32 */
    { SPA_AUDIO_FORMAT_S32_LE,    32, PAL_AUDIO_FMT_PCM_S32_LE  },
};

static const uint32_t pw_pal_pcm_rates[] = {
    8000, 11025, 16000, 22050, 24000, 32000, 44100, 48000,
    88200, 96000, 176400, 192000,
};

/* positions to assume when the client did not give any, per channel count */
static const uint32_t pw_pal_default_layout[PW_PAL_MAX_PCM_CHANNELS][PW_PAL_MAX_PCM_CHANNELS] = {
    { SPA_AUDIO_CHANNEL_MONO },
    { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR },
    { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC },
    { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR },
    { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_RL,
      SPA_AUDIO_CHANNEL_RR },
    { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_LFE,
      SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR },
    { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_LFE,
      SPA_AUDIO_CHANNEL_RC, SPA_AUDIO_CHANNEL_SL, SPA_AUDIO_CHANNEL_SR },
    { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_LFE,
      SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR, SPA_AUDIO_CHANNEL_SL, SPA_AUDIO_CHANNEL_SR },
};

static size_t pw_stream_get_buffer_size(struct pw_userdata *udata,
        struct pal_media_config spec, pal_stream_type_t type);
static int pw_pal_get_frame_size(const struct spa_audio_info_raw *audio_info);

static bool pw_pal_lookup_pcm_format(uint32_t spa_format, uint32_t *bit_width,
        pal_audio_fmt_t *pal_format)
{
    size_t i;

    for (i = 0; i < SPA_N_ELEMENTS(pw_pal_pcm_formats); i++) {
        if (pw_pal_pcm_formats[i].spa_format != spa_format)
            continue;
        if (bit_width)
            *bit_width = pw_pal_pcm_formats[i].bit_width;
        if (pal_format)
            *pal_format = pw_pal_pcm_formats[i].pal_format;
        return true;
    }
    return false;
}

/* PAL channel id for a PipeWire channel position, 0 if PAL has none */
static uint8_t pw_pal_channel_to_pal(uint32_t spa_channel)
{
    switch (spa_channel) {
    case SPA_AUDIO_CHANNEL_MONO:
    case SPA_AUDIO_CHANNEL_FL:   return PAL_CHMAP_CHANNEL_FL;
    case SPA_AUDIO_CHANNEL_FR:   return PAL_CHMAP_CHANNEL_FR;
    case SPA_AUDIO_CHANNEL_FC:   return PAL_CHMAP_CHANNEL_C;
    case SPA_AUDIO_CHANNEL_LFE:  return PAL_CHMAP_CHANNEL_LFE;
    case SPA_AUDIO_CHANNEL_LFE2: return PAL_CHMAP_CHANNEL_LFE2;
    case SPA_AUDIO_CHANNEL_RL:   return PAL_CHMAP_CHANNEL_LB;
    case SPA_AUDIO_CHANNEL_RR:   return PAL_CHMAP_CHANNEL_RB;
    case SPA_AUDIO_CHANNEL_RC:   return PAL_CHMAP_CHANNEL_RC;
    case SPA_AUDIO_CHANNEL_SL:   return PAL_CHMAP_CHANNEL_LS;
    case SPA_AUDIO_CHANNEL_SR:   return PAL_CHMAP_CHANNEL_RS;
    case SPA_AUDIO_CHANNEL_FLC:  return PAL_CHMAP_CHANNEL_FLC;
    case SPA_AUDIO_CHANNEL_FRC:  return PAL_CHMAP_CHANNEL_FRC;
    case SPA_AUDIO_CHANNEL_TC:   return PAL_CHMAP_CHANNEL_TC;
    case SPA_AUDIO_CHANNEL_TFL:  return PAL_CHMAP_CHANNEL_TFL;
    case SPA_AUDIO_CHANNEL_TFC:  return PAL_CHMAP_CHANNEL_TFC;
    case SPA_AUDIO_CHANNEL_TFR:  return PAL_CHMAP_CHANNEL_TFR;
    case SPA_AUDIO_CHANNEL_TRL:  return PAL_CHMAP_CHANNEL_TBL;
    case SPA_AUDIO_CHANNEL_TRR:  return PAL_CHMAP_CHANNEL_TBR;
    default:                     return 0;
    }
}

/* Channel map: the client's positions when PAL knows all of them, else the usual layout. */
static void pw_pal_fill_channel_map(const struct spa_audio_info_raw *raw,
        struct pal_channel_info *ci)
{
    const uint32_t *pos = raw->position;
    bool use_default = (raw->flags & SPA_AUDIO_FLAG_UNPOSITIONED) != 0;
    uint32_t i;

    for (i = 0; !use_default && i < raw->channels; i++)
        if (pw_pal_channel_to_pal(pos[i]) == 0)
            use_default = true;
    if (use_default)
        pos = pw_pal_default_layout[raw->channels - 1];

    memset(ci, 0, sizeof(*ci));
    ci->channels = raw->channels;
    for (i = 0; i < raw->channels; i++)
        ci->ch_map[i] = pw_pal_channel_to_pal(pos[i]);
}

/*
 * What the node offers; unpinned fields are choices, preferred first.  A source's choices
 * carry DONT_FIXATE so PipeWire does not fixate them against the client, and a fixed
 * default (pw_pal_build_pcm_default_format) is offered last as the fallback.
 */
static const struct spa_pod *pw_pal_build_pcm_enum_format(struct spa_pod_builder *b,
        uint32_t id, const struct pw_userdata *udata)
{
    const struct spa_audio_info_raw *def = &udata->info;
    struct spa_pod_frame f[2];
    uint32_t def_format = SPA_AUDIO_FORMAT_S16_LE;
    size_t i;

    if (pw_pal_lookup_pcm_format(def->format, NULL, NULL))
        def_format = def->format;

    spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_Format, id);
    spa_pod_builder_add(b,
            SPA_FORMAT_mediaType,    SPA_POD_Id(SPA_MEDIA_TYPE_audio),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            0);

    spa_pod_builder_prop(b, SPA_FORMAT_AUDIO_format,
            (!udata->isplayback && !udata->pin_format) ? SPA_POD_PROP_FLAG_DONT_FIXATE : 0);
    if (udata->pin_format) {
        spa_pod_builder_id(b, def->format);
    } else {
        spa_pod_builder_push_choice(b, &f[1], SPA_CHOICE_Enum, 0);
        spa_pod_builder_id(b, def_format);
        for (i = 0; i < SPA_N_ELEMENTS(pw_pal_pcm_formats); i++)
            spa_pod_builder_id(b, pw_pal_pcm_formats[i].spa_format);
        spa_pod_builder_pop(b, &f[1]);
    }

    spa_pod_builder_prop(b, SPA_FORMAT_AUDIO_rate,
            (!udata->isplayback && !udata->pin_rate) ? SPA_POD_PROP_FLAG_DONT_FIXATE : 0);
    if (udata->pin_rate) {
        spa_pod_builder_int(b, def->rate);
    } else {
        spa_pod_builder_push_choice(b, &f[1], SPA_CHOICE_Enum, 0);
        spa_pod_builder_int(b, def->rate);
        for (i = 0; i < SPA_N_ELEMENTS(pw_pal_pcm_rates); i++)
            spa_pod_builder_int(b, pw_pal_pcm_rates[i]);
        spa_pod_builder_pop(b, &f[1]);
    }

    spa_pod_builder_prop(b, SPA_FORMAT_AUDIO_channels,
            (!udata->isplayback && !udata->pin_channels) ? SPA_POD_PROP_FLAG_DONT_FIXATE : 0);
    if (udata->pin_channels) {
        spa_pod_builder_int(b, def->channels);
        spa_pod_builder_prop(b, SPA_FORMAT_AUDIO_position, 0);
        spa_pod_builder_array(b, sizeof(uint32_t), SPA_TYPE_Id,
                def->channels, def->position);
    } else {
        spa_pod_builder_push_choice(b, &f[1], SPA_CHOICE_Range, 0);
        spa_pod_builder_int(b, SPA_CLAMP(def->channels, 1, PW_PAL_MAX_PCM_CHANNELS));
        spa_pod_builder_int(b, 1);
        spa_pod_builder_int(b, PW_PAL_MAX_PCM_CHANNELS);
        spa_pod_builder_pop(b, &f[1]);
    }

    return spa_pod_builder_pop(b, &f[0]);
}

/* The node's own default as one fixed format; see above for why a source offers it. */
static const struct spa_pod *pw_pal_build_pcm_default_format(struct spa_pod_builder *b,
        uint32_t id, const struct pw_userdata *udata)
{
    struct spa_audio_info_raw def = udata->info;

    if (!pw_pal_lookup_pcm_format(def.format, NULL, NULL))
        def.format = SPA_AUDIO_FORMAT_S16_LE;
    if (def.channels < 1 || def.channels > PW_PAL_MAX_PCM_CHANNELS) {
        def.channels = SPA_CLAMP(def.channels, 1, PW_PAL_MAX_PCM_CHANNELS);
        SPA_FLAG_SET(def.flags, SPA_AUDIO_FLAG_UNPOSITIONED);
    }
    return spa_format_audio_raw_build(b, id, &def);
}

/* Fill the PAL media config from the negotiated format and size the buffers; stream_lock
 * held, right before pal_stream_open(). */
static int pw_pal_apply_negotiated_format(struct pw_userdata *udata)
{
    const struct spa_audio_info_raw *raw = &udata->format.info.raw;
    struct pal_media_config *mc;
    uint32_t bit_width;
    pal_audio_fmt_t pal_format;
    int frame_size;

    if (!udata->follow_format ||
        udata->format.media_type != SPA_MEDIA_TYPE_audio ||
        udata->format.media_subtype != SPA_MEDIA_SUBTYPE_raw)
        return 0;

    if (!pw_pal_lookup_pcm_format(raw->format, &bit_width, &pal_format) ||
        raw->rate == 0 || raw->channels == 0 || raw->channels > PW_PAL_MAX_PCM_CHANNELS) {
        pw_log_error("negotiated format not supported by PAL: format %u, %u Hz, %u channel(s)",
                raw->format, raw->rate, raw->channels);
        return -EINVAL;
    }
    frame_size = pw_pal_get_frame_size(raw);
    if (frame_size <= 0)
        return -EINVAL;

    mc = udata->isplayback ? &udata->stream_attributes->out_media_config :
                             &udata->stream_attributes->in_media_config;
    mc->sample_rate = raw->rate;
    mc->bit_width   = bit_width;
    mc->aud_fmt_id  = pal_format;
    pw_pal_fill_channel_map(raw, &mc->ch_info);

    udata->frame_size = frame_size;
    if (udata->isplayback)
        udata->sink_buf_size = pw_stream_get_buffer_size(udata, *mc, udata->stream_type);
    else
        udata->source_buf_size = PW_DEFAULT_CAPTURE_QUANTUM_FRAMES * udata->frame_size;

    return 0;
}

static void pw_pal_stream_start(struct pw_userdata *udata)
{
    int rc = 0;
    pal_buffer_config_t out_buf_cfg, in_buf_cfg;
    struct pw_pal_helper_arg *sa;
    pal_stream_handle_t *open_handle;
    uint32_t open_gen;

    /* the stream of the same PAL type that this node closed is still going: pw_pal_start_event() calls again */
    if (pw_pal_start_deferred(udata))
        return;

    /* Open with the route's devices under the lock, so a route change sees no stream or a
     * starting one (and defers the switch). */
    pthread_mutex_lock(&udata->stream_lock);
    if (udata->stream_handle != NULL) {
        /* a deferred open that another start has overtaken */
        pthread_mutex_unlock(&udata->stream_lock);
        return;
    }
    udata->pal_ready = false;
    udata->pal_wait_logged = false;
    rc = pw_pal_apply_negotiated_format(udata);
    if (rc) {
        pthread_mutex_unlock(&udata->stream_lock);
        pw_log_error("Could not set up the PAL stream format %d", rc);
        goto exit;
    }
    rc = pal_stream_open(udata->stream_attributes, udata->no_of_devices, udata->pal_device,
         0, NULL, pa_pal_out_cb, (uint64_t)udata, &udata->stream_handle);

    if (rc) {
        udata->stream_handle = NULL;
        pthread_mutex_unlock(&udata->stream_lock);
        pw_log_error("Could not open output stream %d", rc);
        goto exit;
    }
    udata->active_no_of_devices = udata->no_of_devices;
    memcpy(udata->active_device_id, udata->pal_device_id, sizeof(udata->active_device_id));
    udata->switch_pending = false;
    udata->switcher_running = false;
    udata->want_paused = false;
    udata->pal_paused = false;
    udata->flush_req = false;
    udata->drain_req = false;
    udata->pctl_running = false;
    open_gen = ++udata->open_gen;
    open_handle = udata->stream_handle;
    {
        const struct pal_media_config *mc = udata->isplayback ?
                &udata->stream_attributes->out_media_config :
                &udata->stream_attributes->in_media_config;

        pw_log_info("%s: pal_stream_open: stream type %d, %u device(s), first PAL device id %u, "
                "%u Hz, %u channel(s), %u bit (PAL format 0x%x)",
                pw_pal_node_name(udata),
                (int)udata->stream_attributes->type, udata->no_of_devices,
                udata->pal_device_id[0], mc->sample_rate, (unsigned)mc->ch_info.channels,
                mc->bit_width, (unsigned)mc->aud_fmt_id);
    }
    /* a volume set from now on waits for pal_stream_start() to return */
    udata->stream_ready = false;
    if (udata->isplayback)
        udata->stop_requested = false;
    pthread_mutex_unlock(&udata->stream_lock);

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
        pw_pal_wait_closers(udata, NULL);
        rc = pal_stream_start(udata->stream_handle);
        if (rc) {
            pw_log_error("pal_stream_start failed, error %d\n", rc);
            goto cleanup;
        }
        /* Send a volume saved while idle; later changes go straight to PAL. */
        pthread_mutex_lock(&udata->stream_lock);
        pw_pal_apply_volume_locked(udata, true);
        __sync_synchronize();
        udata->stream_ready = true;
        pthread_mutex_unlock(&udata->stream_lock);
    } else {
        /* PCM playback: the writer thread makes the pal_stream_write() calls; it idles until
         * process() queues data. */
        if (!udata->is_offload) {
            pthread_mutex_lock(&udata->stream_lock);
            rc = pw_pal_io_start(udata);
            pthread_mutex_unlock(&udata->stream_lock);
            if (rc)
                goto cleanup;
        }
        /* playback: start asynchronously so RT thread is never blocked.
         * process() will send silence until stream_ready becomes true. */
        udata->stream_ready   = false;
        udata->stop_requested = false;
        __sync_synchronize();
        sa = pw_pal_helper_new(udata);
        if (!sa) {
            rc = -ENOMEM;
            goto cleanup;
        }
        sa->handle = open_handle;
        sa->gen = open_gen;
        if (pw_pal_helper_run(pw_pal_starter_thread, sa) != 0) {
            pw_log_error("could not create the starter thread");
            rc = -EAGAIN;
            goto cleanup;
        }
    }

    if (!udata->isplayback) {
        /* capture: the reader thread does the blocking pal_stream_read() calls */
        pthread_mutex_lock(&udata->stream_lock);
        rc = pw_pal_io_start(udata);
        pthread_mutex_unlock(&udata->stream_lock);
        if (rc)
            goto cleanup;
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

/*
 * Main loop: the last close of this node's PAL type and direction has finished, so the
 * deferred open (pw_pal_start_deferred()) goes ahead unless the node left STREAMING; its
 * next Start asks again.
 */
static void pw_pal_start_event(void *data, uint64_t count)
{
    struct pw_userdata *udata = data;
    const char *error;

    if (pw_stream_get_state(udata->stream, &error) != PW_STREAM_STATE_STREAMING ||
        udata->stream_handle != NULL)
        return;
    pw_pal_stream_start(udata);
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
              pw_log_error("[SVA] stream unconnected/error — releasing PAL resources");
              close_pal_stream(udata);
              sva_set_state(udata, SVA_STATE_IDLE);
        }
        break;
    case PW_STREAM_STATE_PAUSED:
        /* a playback stream is paused where PAL can, anything else is closed */
        if (!udata->is_sva && !pw_pal_pause_stream(udata)) {
            close_pal_stream(udata);
        }
        break;
    case PW_STREAM_STATE_STREAMING:
        /* a paused stream is resumed; without an open stream a new one is started */
        if (!udata->is_sva && !pw_pal_resume_stream(udata)) {
            pw_pal_stream_start(udata);
        }
        break;
    default:
        break;
    }
}

static void pw_pal_process_stream(void *d)
{
    struct pw_userdata *udata = d;
    struct pw_buffer *buf;
    struct spa_data *bd;
    void *data;
    uint32_t offs, size;
    struct pal_buffer pal_buf;
    int rc = 0;

    if ((buf = pw_stream_dequeue_buffer(udata->stream)) == NULL) {
        pw_log_error("out of buffers: %m");
        return;
    }

    bd = &buf->buffer->datas[0];
    memset(&pal_buf, 0, sizeof(struct pal_buffer));
    if (udata->isplayback) {
        offs = SPA_MIN(bd->chunk->offset, bd->maxsize);
        size = SPA_MIN(bd->chunk->size, bd->maxsize - offs);
        data = SPA_PTROFF(bd->data, offs, void);

        /* A cycle carries what the graph asks for.  The first buffer is silence spanning the whole
         * link buffer (8192 frames); written to PAL it would put 170 ms of silence before the
         * first audio. */
        if (!udata->is_offload && udata->frame_size > 0) {
            struct pw_time tm;

            pw_stream_get_time_n(udata->stream, &tm, sizeof(tm));
            if (tm.size > 0 && size / udata->frame_size > tm.size)
                size = tm.size * udata->frame_size;
        }

        /* wait until pal_stream_start has returned in the starter thread */
        if (!udata->stream_ready) {
            pw_stream_queue_buffer(udata->stream, buf);
            return;
        }

        pal_buf.buffer = data;
        pal_buf.size = size;

        if (udata->stream_handle == NULL && size > 0 &&
            udata->format.media_type == SPA_MEDIA_TYPE_audio) {
            pw_pal_stream_start(udata);
            if (!udata->is_offload && !udata->stream_ready) {
                /* the starter thread is inside pal_stream_start(): nothing to write to yet */
                pw_stream_queue_buffer(udata->stream, buf);
                return;
            }
        }

        if (udata->stream_handle && size > 0 && !udata->is_offload) {
            /* PCM: queue it for the writer thread, which does the blocking PAL write */
            size -= size % udata->frame_size;
            if (size > 0) {
                int res = pw_pal_writer_queue(udata, data, size);

                if (res == PW_PAL_WQ_OK) {
                    buf->size = size / udata->frame_size;
                } else if (res == PW_PAL_WQ_FAILED) {
                    /* the PAL write failed: close the stream, the next buffer opens it again */
                    close_pal_stream(udata);
                }
            }
        } else if (udata->stream_handle && size > 0) {
            if (udata->is_offload && !udata->pal_ready) {
                if (!udata->pal_wait_logged) {
                    pw_log_info("PAL compressed stream has no write-ready callback yet; attempting initial write");
                    udata->pal_wait_logged = true;
                }
            }
            
            /* A pause takes wr_lock to wait for a write in flight and none starts after it: a write
             * into a paused PAL stream blocks with PAL's mutex held. */
            pthread_mutex_lock(&udata->wr_lock);
            if (!__atomic_load_n(&udata->stream_ready, __ATOMIC_SEQ_CST)) {
                pthread_mutex_unlock(&udata->wr_lock);
                pw_stream_queue_buffer(udata->stream, buf);
                return;
            }
            rc = pal_stream_write(udata->stream_handle, &pal_buf);
            pthread_mutex_unlock(&udata->wr_lock);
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
    } else {
        uint32_t quantum_size = buf->requested ? buf->requested * udata->frame_size : bd->maxsize;
        uint32_t to_copy;

        data = bd->data;

        /* what the reader thread has read from PAL; nothing here waits for PAL */
        to_copy = pw_pal_reader_pop(udata, data, quantum_size);

        if (to_copy < quantum_size)
            memset((uint8_t *)data + to_copy, 0, quantum_size - to_copy);

        bd->chunk->size   = quantum_size;
        bd->chunk->stride = udata->frame_size;
        bd->chunk->offset = 0;
        buf->size = quantum_size / udata->frame_size;
    }

    /* write buffer contents here */
    pw_stream_queue_buffer(udata->stream, buf);
}

static void pw_pal_change_stream_param(void *data, uint32_t id, const struct spa_pod *param) {
    struct pw_userdata *udata = data;
    const char *error = NULL;

    if (param == NULL) {
        if (id == SPA_PARAM_Format)
            close_pal_stream(udata);
        return;
    }

        if (udata->is_sva && id == SPA_PARAM_Props) {
        struct spa_pod_object *obj = (struct spa_pod_object *)param;
        struct spa_pod_prop *prop;
        bool model_path_updated = false;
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
                            snprintf(udata->sva_cfg.model_path, sizeof(udata->sva_cfg.model_path), "%s", str_val);
                            model_path_updated = true;
                        }
                    } else if (spa_streq(key, "sva.confidence.level")) {
                        if (spa_pod_get_int(value, &int_val) == 0)
                            udata->sva_cfg.confidence_level = int_val;
                        else if (spa_pod_get_string(value, &str_val) == 0)
                            udata->sva_cfg.confidence_level = atoi(str_val);
                    } else if (spa_streq(key, "sva.lab.duration")) {
                        if (spa_pod_get_int(value, &int_val) == 0)
                            udata->sva_cfg.lab_duration = int_val;
                    } else if (spa_streq(key, "sva.lab.enabled")) {
                        if (spa_pod_get_string(value, &str_val) == 0)
                            udata->sva_cfg.lab_enabled = spa_streq(str_val, "true");
                    } else if (spa_streq(key, "sva.mode")) {
                        if (spa_pod_get_string(value, &str_val) == 0)
                            snprintf(udata->sva_cfg.mode, sizeof(udata->sva_cfg.mode), "%s", str_val);
                    } else if (spa_streq(key, "sva.reset")) {
                       bool val = false;
                       if (spa_pod_get_bool(value, &val) == 0 && val) {
                          pw_log_warn("SVA: sva.reset requested — releasing PAL resources");
                          close_pal_stream(udata);
                          sva_set_state(udata, SVA_STATE_IDLE);
                          return;
                        }
                   } else if (spa_streq(key, "sva.restart")) {
                       bool val = false;
                       if (spa_pod_get_bool(value, &val) == 0 && val) {
                          if (udata->sva_pal_handle &&
                              (udata->sva_state == SVA_STATE_DETECTED ||
                               udata->sva_state == SVA_STATE_ACTIVE)) {
                              pw_log_warn("SVA: sva.restart requested — restarting "
                                          "recognition, model stays loaded");
                              int rc = pal_stream_start(udata->sva_pal_handle);
                              if (rc == 0) {
                                  sva_set_state(udata, SVA_STATE_ACTIVE);
                                  pw_log_warn("SVA: Recognition RESTARTED");
                              } else {
                                  pw_log_error("SVA: sva.restart FAILED rc=%d", rc);
                              }
                          } else {
                              pw_log_warn("SVA: sva.restart requested but no model "
                                          "loaded (state=%d) — ignoring", udata->sva_state);
                          }
                          return;
                        }
                   }
                    iter = value;
                }
            }
        }
        pw_log_warn("SVA: Props received via pw_stream param_changed");
        pw_log_warn("SVA:   model.path = %s", udata->sva_cfg.model_path[0] ? udata->sva_cfg.model_path : "(not set)");
        pw_log_warn("SVA:   confidence = %u", udata->sva_cfg.confidence_level);
        /* Trigger model load if IDLE and path is set; if a new model path
         * arrives while a previous session is LOADED/ACTIVE/DETECTED,
         * release it first instead of silently ignoring the request. */
        if (model_path_updated && udata->sva_cfg.model_path[0] != '\0' &&
            udata->sva_state != SVA_STATE_IDLE) {
            pw_log_warn("SVA: New model path received while active (state=%d) — "
                        "releasing previous session before reload", udata->sva_state);
            close_pal_stream(udata);
            sva_set_state(udata, SVA_STATE_IDLE);
        }
        if (udata->sva_state == SVA_STATE_IDLE && udata->sva_cfg.model_path[0] != '\0') {
            int rc = sva_load_sound_model(udata);
            if (rc == 0) {
                sva_set_state(udata, SVA_STATE_LOADED);
                rc = sva_set_recognition_config(udata);
                if (rc != 0) {
                    pw_log_error("SVA: RECOGNITION_CONFIG FAILED rc=%d", rc);
                    pal_stream_close(udata->sva_pal_handle);
                    udata->sva_pal_handle = NULL;
                    return;
                }
                rc = pal_stream_start(udata->sva_pal_handle);
                if (rc == 0) {
                    sva_set_state(udata, SVA_STATE_ACTIVE);
                    pw_log_warn("SVA: Recognition STARTED");
                }
            }
        }
        return;
    }
    if (id == SPA_PARAM_Props) {
        /* volume and mute written on the node (wpctl, pactl, pw-cli) */
        if (spa_pod_is_object_type(param, SPA_TYPE_OBJECT_Props))
            pw_pal_volume_set(udata, param);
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
            if (spa_format_audio_raw_parse(param, &udata->format.info.raw) < 0) {
                pw_log_error("can't parse the negotiated audio format");
                return;
            }
            /* The choices are not fixated, so the Format WirePlumber puts on an idle node is empty;
             * the real one arrives with the link. */
            if (udata->follow_format &&
                (udata->format.info.raw.format == SPA_AUDIO_FORMAT_UNKNOWN ||
                 udata->format.info.raw.rate == 0 ||
                 udata->format.info.raw.channels == 0)) {
                pw_log_debug("%s: no fixed format yet",
                        udata->stream_props ? pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME) : "");
                return;
            }
            pw_log_info("%s: negotiated format %s, %u Hz, %u channel(s)%s",
                    udata->stream_props ? pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME) : "",
                    spa_debug_type_find_short_name(spa_type_audio_format,
                            udata->format.info.raw.format),
                    udata->format.info.raw.rate, udata->format.info.raw.channels,
                    udata->follow_format ? ", PAL stream opens with it" : "");
        } else {
            if (spa_format_audio_parse(param, &udata->format) < 0)
                return;
            pw_pal_update_offload_codec_from_format(udata, &udata->format);
            pw_log_info("negotiated compressed format subtype=%u codec=%s rate=%u channels=%u",
                    udata->format.media_subtype,
                    pw_properties_get(udata->stream_props, "codec.type"),
                    udata->codec_sample_rate, udata->codec_channels);
        }
        if (pw_stream_get_state(udata->stream, &error) == PW_STREAM_STATE_STREAMING &&
            udata->stream_handle == NULL)
            pw_pal_stream_start(udata);
    }
}

/*
 * A capture node must not start a link with a buffer id left in its IO area.  When a link
 * goes away the stream clears the id only if the area says HAVE_DATA, so a consumer that
 * just returned its last buffer leaves NEED_DATA and the id behind; the next link returns
 * that stale id and a buffer is queued twice (every (buffers + 1)th block of a recording
 * repeats).  Cleared when the area is handed over and when the buffers arrive; main loop.
 */
static void pw_pal_capture_reset_io(struct pw_userdata *udata)
{
    struct spa_io_buffers *io = udata->buf_io;

    if (!udata->isplayback && io != NULL &&
        io->status != SPA_STATUS_HAVE_DATA && io->buffer_id != SPA_ID_INVALID) {
        pw_log_debug("%s: dropped stale buffer id %u from the io area",
                udata->stream_props ? pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME) : "",
                io->buffer_id);
        io->buffer_id = SPA_ID_INVALID;
    }
}

static void pw_pal_stream_io_changed(void *data, uint32_t id, void *area, uint32_t size)
{
    struct pw_userdata *udata = data;

    if (id != SPA_IO_Buffers)
        return;
    udata->buf_io = (area != NULL && size >= sizeof(struct spa_io_buffers)) ? area : NULL;
    pw_pal_capture_reset_io(udata);
}

static void pw_pal_stream_add_buffer(void *data, struct pw_buffer *buffer)
{
    pw_pal_capture_reset_io(data);
}

static const struct pw_stream_events pw_pal_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .destroy = pw_pal_destroy_stream,
    .state_changed = pw_pal_change_stream_state,
    .io_changed = pw_pal_stream_io_changed,
    .add_buffer = pw_pal_stream_add_buffer,
    .process = pw_pal_process_stream,
    .param_changed = pw_pal_change_stream_param,
    .command = pw_pal_stream_command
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

    if (udata->stream == NULL) {
        int err = -errno;

        /* pw_stream_new() frees the properties also when it fails */
        udata->stream_props = NULL;
        return err;
    }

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
    } else if (udata->follow_format) {
        params[n_params++] = pw_pal_build_pcm_enum_format(&b,
                        SPA_PARAM_EnumFormat, udata);
        if (!udata->isplayback)
            params[n_params++] = pw_pal_build_pcm_default_format(&b,
                            SPA_PARAM_EnumFormat, udata);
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
              PW_STREAM_FLAG_RT_PROCESS,
              params, n_params);

    /* pw_stream_connect() replaces the stream's params: publish the volume after it. */
    if (res >= 0 && udata->is_sva)
        pw_pal_sva_props_publish(udata);
    if (res >= 0 && !udata->is_sva) {
        udata->vol_event = pw_loop_add_event(pw_context_get_main_loop(udata->context),
                pw_pal_volume_props_event, udata);
        pw_pal_volume_props_publish(udata);
        pthread_mutex_lock(&pw_pal_closers_lock);
        udata->start_event = pw_loop_add_event(pw_context_get_main_loop(udata->context),
                pw_pal_start_event, udata);
        pthread_mutex_unlock(&pw_pal_closers_lock);
        if (udata->start_event == NULL)
            pw_log_warn("no event for a deferred pal_stream_open: it will not wait for a close of the same PAL type");
    }

    if (udata->is_offload)
        pw_stream_set_active(udata->stream, true);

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
    /* no route change may reach the node while it is torn down */
    pw_pal_card_unbind_node(udata->card_binding);
    udata->card_binding = NULL;
    /* no deferred open may run for a node that is torn down; its own close below is not waited for */
    pw_pal_start_event_destroy(udata);
    close_pal_stream(udata);
    /* A closer thread may still run PAL callbacks that carry this node's pointer. */
    pw_pal_wait_for_closers();
    if (udata->sva_cfg.model_data) {
        free(udata->sva_cfg.model_data);
        udata->sva_cfg.model_data = NULL;
    }
    if (udata->sva_metadata) {
        pw_impl_metadata_destroy(udata->sva_metadata);
        udata->sva_metadata = NULL;
    }
    if (udata->impl_node) {
        pw_impl_node_destroy(udata->impl_node);
        udata->impl_node = NULL;
    }

    if (udata->vol_event) {
        pw_loop_destroy_source(pw_context_get_main_loop(udata->context), udata->vol_event);
        udata->vol_event = NULL;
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
    if (udata->jack_fd >= 0)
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
    pthread_mutex_destroy(&udata->stream_lock);
    pthread_mutex_destroy(&udata->io_lock);
    pthread_mutex_destroy(&udata->wr_lock);
    /* Give the pal_init() reference back; the last one makes PAL stop and join its threads. */
    if (udata->pal_inited) {
        pw_pal_wait_for_closers();
        pal_deinit();
    }
    free(udata);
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
/* A sink's latency is one buffer of its type as in the PulseAudio plugin (5 ms low
 * latency, 20 ms deep buffer), through node.latency unless configured. */
static void pw_pal_set_default_latency(struct pw_userdata *udata)
{
    uint32_t ms;
    char lat[32];

    if (!udata->isplayback || udata->is_sva || udata->is_offload)
        return;
    if (pw_properties_get(udata->stream_props, PW_KEY_NODE_LATENCY) != NULL)
        return;

    switch (udata->stream_type) {
    case PAL_STREAM_LOW_LATENCY:
        ms = PW_LOW_LATENCY_BUFFER_DURATION_MS;
        break;
    case PAL_STREAM_DEEP_BUFFER:
        ms = PW_DEEP_BUFFER_BUFFER_DURATION_MS;
        break;
    default:
        return;
    }
    snprintf(lat, sizeof(lat), "%u/%u", PW_DEFAULT_SAMPLE_RATE / 1000 * ms, PW_DEFAULT_SAMPLE_RATE);
    pw_properties_set(udata->stream_props, PW_KEY_NODE_LATENCY, lat);
}

static void pw_pal_fill_device(struct pw_userdata *udata, uint32_t i, pal_device_id_t id)
{
    struct pal_device *dev = &udata->pal_device[i];

    memset(dev, 0, sizeof(*dev));
    dev->id = id;

    if (!udata->is_sva) {
        dev->config.sample_rate = 48000;
        dev->config.bit_width = 16;
        dev->config.ch_info.channels = 2;
        dev->config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
        dev->config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;
        dev->config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S16_LE;
    } else {
        dev->config.sample_rate = PW_DEFAULT_SAMPLE_RATE;
        dev->config.bit_width = SVA_BIT_WIDTH;
        dev->config.ch_info.channels = PW_DEFAULT_SAMPLE_CHANNELS;
        dev->config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
        dev->config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;
        dev->config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S16_LE;
    }
}

static void pw_pal_fill_stream_info(struct pw_userdata *udata)
{
    udata->stream_attributes = calloc(1, sizeof(struct pal_stream_attributes));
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
    /* room for the largest route, so a later route change never reallocates */
    udata->pal_device = calloc(MAX_DEVICES, sizeof(struct pal_device));

    for (uint32_t i = 0; i < udata->no_of_devices; i++)
        pw_pal_fill_device(udata, i, udata->pal_device_id[i]);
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
    bool connected;
    int rc;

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
    return pw_pal_jack_open(udata->jack_name);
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

/*
 * Card callbacks, on the main loop.  A route picks the PAL devices of a node, never the
 * stream type (fixed at open by media.role and stream.props).
 */
static int pw_pal_card_set_devices(void *data, const pal_device_id_t *ids, uint32_t n_ids)
{
    struct pw_userdata *udata = data;
    int rc = 0;
    uint32_t i;

    if (n_ids == 0 || n_ids > MAX_DEVICES)
        return -EINVAL;

    pthread_mutex_lock(&udata->stream_lock);

    if (pw_pal_devices_equal(ids, n_ids, udata->pal_device_id, udata->no_of_devices))
        goto out;

    udata->no_of_devices = n_ids;
    for (i = 0; i < n_ids; i++) {
        udata->pal_device_id[i] = ids[i];
        pw_pal_fill_device(udata, i, ids[i]);
    }

    if (udata->stream_handle == NULL) {
        /* no PAL stream: the next open uses these devices */
        pw_log_debug("route change without a PAL stream, devices kept for the next open");
        goto out;
    }
    if (udata->isplayback && !udata->stream_ready) {
        /* the starter thread is inside pal_stream_start(); do not wait for it
         * on the main loop, it applies the switch when it is done */
        udata->switch_pending = true;
        pw_log_debug("route change while the stream is starting, deferred");
        goto out;
    }
    if (udata->want_paused || udata->pal_paused) {
        /* a paused stream is not moved; the control thread switches it after the resume */
        udata->switch_pending = true;
        pw_log_debug("route change while the stream is paused, deferred");
        goto out;
    }
    /* The device switcher thread calls pal_stream_set_device(), which waits for PAL's I/O in
     * flight; if PAL refuses, the card goes back to the devices the stream runs on. */
    rc = pw_pal_start_switcher_locked(udata);
    if (rc)
        rc = -EIO;
out:
    pthread_mutex_unlock(&udata->stream_lock);
    return rc;
}

/*
 * pipewire-pulse sends volume and mute of a card device through the Route param.  They
 * are handled like a Props write on the node; a capture node leaves volume to PipeWire.
 */
static int pw_pal_card_set_props(void *data, const struct spa_pod *props)
{
    struct pw_userdata *udata = data;
    const struct spa_pod_prop *p;
    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod_frame f;
    const struct spa_pod *pod;
    if (!spa_pod_is_object_type(props, SPA_TYPE_OBJECT_Props))
        return -EINVAL;
    if (udata->stream == NULL)
        return -EIO;

    spa_pod_builder_push_object(&b, &f, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    SPA_POD_OBJECT_FOREACH((const struct spa_pod_object *)props, p) {
        switch (p->key) {
        case SPA_PROP_volume:
        case SPA_PROP_mute:
        case SPA_PROP_channelVolumes:
            spa_pod_builder_prop(&b, p->key, 0);
            spa_pod_builder_primitive(&b, &p->value);
            break;
        }
    }
    pod = spa_pod_builder_pop(&b, &f);
    if (b.state.offset > b.size)
        return -ENOSPC;

    /* A volume PAL refuses stays saved and is sent at the next start; the route switch still succeeds. */
    pw_pal_volume_set(udata, pod);
    return pw_stream_set_param(udata->stream, SPA_PARAM_Props, pod);
}

static const struct pw_pal_card_node_ops pw_pal_card_ops = {
    .set_devices = pw_pal_card_set_devices,
    .set_props = pw_pal_card_set_props,
};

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
    const char *str, *value, *role, *card_name;
    int res = 0;

    PW_LOG_TOPIC_INIT(log_topic);

    udata = calloc(1, sizeof(struct pw_userdata));
    if (udata == NULL)
        return -errno;
    udata->jack_fd = -1;
    udata->vol_master = 1.0f;
    pthread_mutex_init(&udata->stream_lock, NULL);
    pthread_mutex_init(&udata->io_lock, NULL);
    pthread_mutex_init(&udata->wr_lock, NULL);
    if (args == NULL)
        args = "";

    props = pw_properties_new_string(args);
    if (props == NULL) {
        res = -errno;
        pw_log_error( "can't create properties: %m");
        goto error;
    }

    /* A module with card.routes is the PAL card (owner of the routes), not a node; the nodes
     * bind to it by name. */
    if (pw_properties_get(props, "card.routes") != NULL) {
        res = agm_init();
        if (res == 0)
            res = pal_init();
        if (res != 0) {
            pw_log_error("%s: agm/pal init failed: %d", __func__, res);
            res = res < 0 ? res : -EIO;
        } else {
            /* The card holds the pal_init() reference until its module is destroyed; if it could not
             * be created the reference is still ours. */
            res = pw_pal_card_module_init(module, props);
            if (res < 0)
                pal_deinit();
        }
        pw_properties_free(props);
        pthread_mutex_destroy(&udata->stream_lock);
        pthread_mutex_destroy(&udata->io_lock);
        pthread_mutex_destroy(&udata->wr_lock);
        free(udata);
        return res;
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
    udata->pal_inited = true;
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

    card_name = pw_properties_get(props, "card.name");
    if (card_name != NULL && udata->is_sva) {
        res = -EINVAL;
        pw_log_error("a Voice UI node cannot be bound to a card");
        goto error;
    }

    if ((str = pw_properties_get(props, "jack-name")) != NULL) {
        if (card_name != NULL)
            pw_log_warn("jack-name is ignored on a node bound to card '%s'", card_name);
        else
            snprintf(udata->jack_name, sizeof(udata->jack_name), "%s", str);
    }

    pw_pal_set_props(udata, props, PW_KEY_AUDIO_RATE);
    pw_pal_set_props(udata, props, PW_KEY_AUDIO_CHANNELS);
    pw_pal_set_props(udata, props, SPA_KEY_AUDIO_POSITION);
    pw_pal_set_props(udata, props, PW_KEY_NODE_NAME);
    pw_pal_set_props(udata, props, PW_KEY_NODE_DESCRIPTION);
    pw_pal_set_props(udata, props, PW_KEY_NODE_GROUP);
    pw_pal_set_props(udata, props, PW_KEY_NODE_LATENCY);
    pw_pal_set_default_latency(udata);
    pw_pal_set_props(udata, props, PW_KEY_NODE_VIRTUAL);
    pw_pal_set_props(udata, props, PW_KEY_MEDIA_CLASS);

    if (udata->isplayback && !udata->is_sva) {
        /* PAL applies a playback node's volume, so clamp what the stream's adapter applies to unity
         * (50 % would play at 25 %); it still stores and reports the volume.  Capture is not
         * clamped: PAL's volume there is a calibration level. */
        if (pw_properties_get(udata->stream_props, "channelmix.min-volume") == NULL)
            pw_properties_set(udata->stream_props, "channelmix.min-volume", "1.0");
        if (pw_properties_get(udata->stream_props, "channelmix.max-volume") == NULL)
            pw_properties_set(udata->stream_props, "channelmix.max-volume", "1.0");
    }

    pw_pal_fetch_audio_info(udata->stream_props, &udata->info);
    /* pal.pause = false: a corked playback stream is closed as before, nothing is paused in PAL */
    str = pw_properties_get(udata->stream_props, "pal.pause");
    if (str == NULL)
        str = pw_properties_get(props, "pal.pause");
    udata->pause_enabled = udata->isplayback && !udata->is_sva && (str == NULL || spa_atob(str));
    udata->pin_rate     = pw_properties_get(udata->stream_props, PW_KEY_AUDIO_RATE) != NULL;
    udata->pin_channels = pw_properties_get(udata->stream_props, PW_KEY_AUDIO_CHANNELS) != NULL;
    udata->pin_format   = pw_properties_get(udata->stream_props, PW_KEY_AUDIO_FORMAT) != NULL;
    udata->follow_format = !udata->is_sva && !udata->is_offload &&
            !(udata->pin_rate && udata->pin_channels && udata->pin_format);
    if (udata->follow_format)
        pw_log_info("node '%s': the PAL stream opens with the format PipeWire negotiates "
                "(fixed by the configuration: rate %s, channels %s, sample format %s)",
                pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME),
                udata->pin_rate ? "yes" : "no", udata->pin_channels ? "yes" : "no",
                udata->pin_format ? "yes" : "no");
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
        pw_log_info("SVA: VoiceUI node initialized");
        udata->sva_state = SVA_STATE_IDLE;
        /* Parse SVA config from module args */
        if ((str = pw_properties_get(props, "sva.sound.model.path")) != NULL)
            snprintf(udata->sva_cfg.model_path, sizeof(udata->sva_cfg.model_path), "%s", str);
        if ((str = pw_properties_get(props, "sva.confidence.level")) != NULL)
            udata->sva_cfg.confidence_level = atoi(str);
        else
            udata->sva_cfg.confidence_level = SVA_PDK_CONFIDENCE_LEVEL_DEFAULT;
        if ((str = pw_properties_get(props, "sva.lab.duration")) != NULL)
            udata->sva_cfg.lab_duration = atoi(str);
        else
            udata->sva_cfg.lab_duration = SVA_LAB_DURATION;
        if ((str = pw_properties_get(props, "sva.lab.enabled")) != NULL)
            udata->sva_cfg.lab_enabled = spa_streq(str, "true");
        else
            udata->sva_cfg.lab_enabled = true;
        if ((str = pw_properties_get(props, "sva.mode")) != NULL)
            snprintf(udata->sva_cfg.mode, sizeof(udata->sva_cfg.mode), "%s", str);
        else
            snprintf(udata->sva_cfg.mode, sizeof(udata->sva_cfg.mode), "NLPI");
        if ((str = pw_properties_get(props, "sva.sample.rate")) != NULL)
            udata->sva_cfg.sample_rate = atoi(str);
        else
            udata->sva_cfg.sample_rate = SVA_SAMPLE_RATE;
        if ((str = pw_properties_get(props, "sva.channels")) != NULL)
            udata->sva_cfg.channels = atoi(str);
        else
            udata->sva_cfg.channels = 1;
        if ((str = pw_properties_get(props, "sva.bit.width")) != NULL)
            udata->sva_cfg.bit_width = atoi(str);
        else
            udata->sva_cfg.bit_width = SVA_BIT_WIDTH;
        pw_log_info("SVA config: model=%s confidence=%u mode=%s sr=%u ch=%u",
                    udata->sva_cfg.model_path,
                    udata->sva_cfg.confidence_level,
                    udata->sva_cfg.mode,
                    udata->sva_cfg.sample_rate,
                    udata->sva_cfg.channels);
        /* Create pw_stream for SVA (same as other source nodes) */
        pw_pal_fill_stream_info(udata);
        if ((res = pw_pal_create_stream(udata)) < 0)
            goto error;
        pw_impl_module_add_listener(module, &udata->module_listener,
                                    &pw_pal_events_module, udata);
        /* Auto-load model if path provided in module args */
        if (udata->sva_state == SVA_STATE_IDLE && udata->sva_cfg.model_path[0] != '\0') {
            int rc = sva_load_sound_model(udata);
            if (rc != 0) {
                pw_log_error("SVA: Model load failed rc=%d, waiting for pw-voiceui", rc);
                return 0;  /* module alive, stream registered, retry via param_changed */
            }
            sva_set_state(udata, SVA_STATE_LOADED);
            pw_log_warn("SVA: Sound model LOADED to ADSP successfully");
            rc = sva_set_recognition_config(udata);
            if (rc != 0) {
                pw_log_error("SVA: RECOGNITION_CONFIG FAILED rc=%d", rc);
                pal_stream_close(udata->sva_pal_handle);
                udata->sva_pal_handle = NULL;
                return 0;
            }
            
            /* ──── END Recognition Config ──── */
            /* Start recognition */
            rc = pal_stream_start(udata->sva_pal_handle);
            if (rc != 0) {
                pw_log_error("SVA: pal_stream_start FAILED rc=%d", rc);
                pal_stream_close(udata->sva_pal_handle);
                udata->sva_pal_handle = NULL;
                return 0;
            }
            sva_set_state(udata, SVA_STATE_ACTIVE);
            pw_log_warn("SVA: Recognition STARTED — listening for keyword");
        } else {
            pw_log_warn("SVA: No model path — waiting for runtime trigger via pw-voiceui");
        }
        return 0;   
    }

    if (card_name != NULL) {
        uint32_t card_device, card_id;

        /* the PAL devices come from the route that is active on the card */
        card_device = pw_pal_get_u32(props, "card.profile.device", SPA_ID_INVALID);
        if (card_device == SPA_ID_INVALID) {
            res = -EINVAL;
            pw_log_error("a node on card '%s' needs card.profile.device", card_name);
            goto error;
        }
        udata->card_binding = pw_pal_card_bind_node(card_name, card_device,
                udata->isplayback, &pw_pal_card_ops, udata,
                udata->pal_device_id, &udata->no_of_devices, &card_id);
        if (udata->card_binding == NULL) {
            res = -errno;
            if (res == -ENODEV) {
                /* The target lacks this device (pw-pal-targets.conf): leave the node out, not an error. */
                pw_log_info("node '%s' is not created: card '%s' has no route "
                        "for device %u on this target",
                        pw_properties_get(props, PW_KEY_NODE_NAME), card_name,
                        card_device);
                res = 0;
            }
            goto error;
        }
        /* these two keys tie the node to the route of the card */
        pw_properties_setf(udata->stream_props, PW_KEY_DEVICE_ID, "%u", card_id);
        pw_properties_setf(udata->stream_props, "card.profile.device", "%u", card_device);
        pw_log_info("node '%s' on card '%s' device %u, PAL device %u",
                pw_properties_get(props, PW_KEY_NODE_NAME), card_name,
                card_device, udata->pal_device_id[0]);
    }

    pw_pal_fill_stream_info(udata);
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
