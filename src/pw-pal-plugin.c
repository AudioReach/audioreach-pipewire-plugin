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
#include "pw-pal-kpi.h"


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

/*
 * Set by a thread that is inside pal_stream_start(), _stop() or _set_device().
 * They wait for the mutex that pal_stream_write() and _read() hold while they wait
 * for the DSP.  The I/O thread uses this only to tell "PAL is busy with the
 * stream" from "the DSP does not take data" (logging, how long a failed call is
 * retried), never for locking.  Part of struct pw_pal_io, so it outlives the node;
 * every access is __atomic_*.
 */
struct pw_pal_ctl {
    const char *what;       /* the last control call: "pal_stream_start", ... */
    int         active;     /* control calls in progress */
    uint64_t    begin_ns;   /* when the latest run of them began (see PW_PAL_CTL_JOIN_MS) */
    uint64_t    end_ns;     /* when the last one returned */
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
    struct spa_audio_info_raw info;
    uint32_t frame_size;
    struct spa_audio_info format;

    /*
     * Open PAL with the format the client negotiated; `info` is then only the
     * preferred one.  audio.rate, audio.channels and audio.format in the node
     * properties pin a field.  Not used for Voice UI and compressed offload.
     */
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

    /*
     * Card routing.  The stream type is fixed at open; a route only changes the PAL
     * devices.  stream_lock serialises the device switch against open/close and the
     * starter thread, and is never held across pal_stream_start().
     *   pal_device_id, no_of_devices, pal_device   devices the route wants
     *   active_device_id, active_no_of_devices     devices the stream runs on
     *   switch_pending  a switch that came in while the starter was inside
     *                   pal_stream_start(); the starter applies it
     *   ctl_helpers     helper threads inside a PAL control call without stream_lock;
     *                   while there is one, closing leaves the stop to a closer thread
     *   switcher_running  the device switcher thread exists
     * The last two belong to one open stream: pal_stream_open() resets them and a
     * helper of an earlier stream leaves them alone (pw_pal_helper_current()).
     */
    struct pw_pal_card_binding *card_binding;
    pthread_mutex_t stream_lock;
    bool switch_pending;
    uint32_t ctl_helpers;
    bool switcher_running;
    pal_device_id_t active_device_id[MAX_DEVICES];
    uint32_t active_no_of_devices;

    /*
     * Volume last set on the node (a Props write or the volume of a Route), kept under
     * stream_lock for the node's life.  It is sent to PAL when the stream has started
     * and on every change; until one is set PAL keeps its default.  vol_set: received;
     * vol_master, vol_ch (vol_n_ch values), vol_mute: Props volume, channelVolumes, mute.
     */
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
    /*
     * The IO_Buffers area of the node's port, as the stream gave it to io_changed
     * (NULL while the port has no link).  Only a capture node uses it, see
     * pw_pal_capture_reset_io().
     */
    struct spa_io_buffers *buf_io;
    bool pal_ready;
    bool pal_wait_logged;

    struct spa_source *jack_src;
    struct spa_source *vol_event;   /* publishes the volume Props on the main loop */
    /*
     * A pal_stream_open that waits for the close of a stream of the same PAL type (pw_pal_start_deferred()): start_event
     * runs the start on the main loop when the closer thread is done; start_waiting and start_next are the node's place
     * in pw_pal_start_waiters, start_deferred_ns the time it was deferred (log only).  The first three are guarded by
     * pw_pal_closers_lock.
     */
    struct spa_source *start_event;
    struct pw_userdata *start_next;
    bool start_waiting;
    uint64_t start_deferred_ns;
    int jack_fd;
    char jack_name[MAX_NAME_LENGTH];

    /* playback starter thread */
    pthread_t       starter_thread;
    volatile bool   stream_ready;     /* set true once pal_stream_start returns */
    uint32_t        start_dropped;    /* frames process() got while pal_stream_start() ran */
    volatile bool   stop_requested;   /* set true when stream must stop */
    uint32_t        open_gen;         /* bumped on every pal_stream_open, under stream_lock */

    /* this node holds one reference taken by pal_init(), to be given back with pal_deinit() */
    bool            pal_inited;

    /* the KPI measurement (pw-pal-kpi.h): the start of the node's PAL stream up to the I/O thread, and PAL's events */
    struct pw_pal_kpi_tl kpi_tl;
    uint32_t        kpi_others, kpi_gseq;
    int64_t         kpi_idle_ms;
    uint32_t        kpi_pal_events;

    /*
     * The thread of a PCM node that makes the blocking PAL calls: the writer of a sink
     * (the compressed offload sink writes from process()) and the reader of a source.
     * Called from process() they would block the data loop that every node of the graph
     * shares, so process() only copies between its buffer and a ring.  Set by
     * pw_pal_stream_start(), cleared by close_pal_stream(), both under stream_lock;
     * process() reads it without the lock.
     */
    struct pw_pal_io *io;
    /* process() is between taking the io pointer and the end of the copy */
    volatile int    io_users;

    /*
     * Pause, resume, flush and drain of the open playback stream, made by the control
     * thread (pw_pal_pctl_thread()), never on the main loop or in process().  A node
     * that leaves STREAMING keeps its stream open and paused, so that the next start is
     * a resume.  All under stream_lock; pal_stream_open() and
     * pw_pal_forget_stream_locked() reset it, except pause_enabled and no_pal_pause.
     *   pause_enabled  node property pal.pause (default true)
     *   no_pal_pause   a pause or resume failed once: this node closes on pause
     *   want_paused, pal_paused  the wanted and the actual state
     *   flush_req, drain_req     commands still to do
     *   pctl_running   the control thread exists
     *   wr_users       process() calls of an offload node between deciding to call
     *                  pal_stream_write() and its return
     */
    bool            pause_enabled;
    bool            no_pal_pause;
    bool            want_paused;
    bool            pal_paused;
    bool            flush_req;
    bool            drain_req;
    bool            pctl_running;
    volatile int    wr_users;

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
/*
 * The thread that makes the blocking PAL calls of a node (see struct pw_userdata,
 * io).  Everything it uses lives in this struct so that it can outlive the stream:
 * closing a stream that is stuck in a PAL call must not block the main loop
 * (pw_pal_close_in_background()).
 *
 * One producer and one consumer, no lock.  A sink: process() produces and a
 * semaphore wakes the thread.  A source: the thread produces and waits in
 * pal_stream_read().
 *
 * What one thread writes and another reads while the stream runs (running, failed,
 * chunk, hold, parked, drain_req, drain_ack, ctl.active) is accessed with __atomic_*
 * only.  The statistics have one writer and are read after pw_pal_io_reap().
 */
struct pw_pal_io {
    pthread_t       thread;
    pal_stream_handle_t *handle;
    bool            capture;    /* a source: the thread reads from PAL */
    uint32_t        frame_size;
    uint32_t        rate;
    bool            running;    /* cleared to stop the thread */
    bool            failed;     /* sink: pal_stream_write() failed, process() closes the stream */
    /* sink: size of the last buffer process() queued; source: size of a read */
    uint32_t        chunk;
    /*
     * sink: size of every PAL write, the buffer size of the stream type
     * (pw_stream_get_buffer_size()).  The writer waits for that much data and
     * hands PAL exactly that, whatever size the graph's buffers have.  0: no
     * fixed size, PAL gets pieces of `chunk`.
     */
    uint32_t        period;
    struct spa_ringbuffer rb;
    uint8_t        *buf;
    uint32_t        size;       /* power of two */
    sem_t           sem;        /* sink only */
    uint32_t        dropped;    /* sink: buffers process() dropped; source: reads the thread dropped; ring full */
    uint32_t        trimmed;    /* times the consumer dropped old data that stayed queued (a lag) */
    uint64_t        drained;    /* sink: bytes played out when the stream was stopped */
    uint32_t        padded;     /* sink: bytes of silence that filled up the last write */
    uint32_t        slow;       /* PAL calls that took far longer than their data */
    uint32_t        errors;     /* source: reads that failed */
    uint64_t        bytes;      /* bytes handed to PAL, or read from it */
    uint64_t        max_ns;     /* longest single PAL call */
    /* start, stop and device switch of the same PAL stream, see struct pw_pal_ctl */
    struct pw_pal_ctl ctl;
    uint32_t        held_up;    /* PAL calls that had to wait for one of them */
    uint32_t        retried;    /* failed PAL calls that were tried again because of one */
    uint64_t        held_ns;    /* when the last held-up call returned */
    uint32_t        held_ms;    /* how long that call was held up */
    const char     *held_what;  /* by which control call */
    /*
     * sink pause, flush and drain, see pw_pal_pctl_thread().
     *   hold       the writer starts no PAL write.  Set before the stream is paused:
     *              a write into a paused stream blocks with PAL's mutex held and the
     *              resume would wait behind it.  A stream closed while held does not
     *              play out its queue.
     *   parked     the writer has seen hold and is in no PAL write
     *   drain_req  play out the queue now; drain_ack counts the times the writer did
     *   refs       the stream, until the closer has joined the thread, and a control
     *              thread that waits for the writer
     */
    bool            hold;
    bool            parked;
    bool            drain_req;
    uint32_t        drain_ack;
    int             refs;
    uint64_t        flushed;    /* bytes a Flush command dropped from the queue */
    /* the KPI measurement of this stream, NULL when it is off */
    struct pw_pal_kpi *kpi;
};

static inline bool pw_pal_io_running(const struct pw_pal_io *w)
{
    return __atomic_load_n(&w->running, __ATOMIC_SEQ_CST);
}

static inline bool pw_pal_io_failed(const struct pw_pal_io *w)
{
    return __atomic_load_n(&w->failed, __ATOMIC_SEQ_CST);
}

static inline uint32_t pw_pal_io_chunk(const struct pw_pal_io *w)
{
    return __atomic_load_n(&w->chunk, __ATOMIC_SEQ_CST);
}

/* room of the ring, in frames: about 0.7 s at 48 kHz, far more than ever queued */
#define PW_PAL_IO_RING_FRAMES 32768
/* the ring of a source holds this many reads */
#define PW_PAL_IO_CAPTURE_READS 8
/* a PAL call that takes this many times as long as the audio in it is reported */
#define PW_PAL_IO_SLOW_FACTOR 4
#define PW_PAL_IO_SLOW_MIN_MS 100
/* shutdown waits at most this long for streams that are closing in the background */
#define PW_PAL_CLOSER_WAIT_MS 20000
/*
 * At most this long a PAL stream waits before pal_stream_start() for the streams that
 * are closing on the same devices (pw_pal_wait_closers()); a close takes about 60 to
 * 120 ms for the deep buffer sink on the target.
 */
#define PW_PAL_START_GATE_MS 500

static uint64_t pw_pal_now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void pw_pal_io_thread_init(const char *name)
{
    int res;

    prctl(PR_SET_NAME, name, 0, 0, 0);
    /*
     * Like the PulseAudio plugin's I/O threads, ask for the realtime priority
     * PipeWire uses for its own threads.  Without rtkit or rlimits this fails,
     * and the thread simply runs at normal priority.
     */
    res = pw_thread_utils_acquire_rt((struct spa_thread *)pthread_self(), -1);
    if (res < 0)
        pw_log_info("%s: no realtime priority (%s)", name, spa_strerror(res));
}

/* a failed PAL call is tried again for this long if a start, stop or device switch is the likely reason */
#define PW_PAL_IO_CTL_RETRY_MS 1000
/* ... and a control call that ended this long ago still counts as the reason */
#define PW_PAL_IO_CTL_GRACE_MS 200

/* control calls that follow each other within this long hold the I/O thread up as one */
#define PW_PAL_CTL_JOIN_MS 50

/*
 * A control call is noted in the I/O struct of the stream it is for.  w is NULL when the stream has none (a
 * compressed offload stream, a capture stream that is not started yet): nothing is then held up by it.  The caller
 * holds a reference to w (pw_pal_io_get_locked()) until pw_pal_ctl_end().
 */
static __thread const char *kpi_ctl_what;
static __thread uint64_t kpi_ctl_t0;

static void pw_pal_ctl_begin(struct pw_pal_io *w, const char *what)
{
    struct pw_pal_ctl *c;
    const uint64_t now = pw_pal_now_ns();

    if (w == NULL)
        return;
    kpi_ctl_what = what;
    kpi_ctl_t0 = now;
    c = &w->ctl;
    __atomic_store_n(&c->what, what, __ATOMIC_RELAXED);
    if (__atomic_fetch_add(&c->active, 1, __ATOMIC_SEQ_CST) == 0 &&
        now - __atomic_load_n(&c->end_ns, __ATOMIC_RELAXED) > (uint64_t)PW_PAL_CTL_JOIN_MS * 1000000ull)
        __atomic_store_n(&c->begin_ns, now, __ATOMIC_RELAXED);
}

static void pw_pal_ctl_end(struct pw_pal_io *w, int rc)
{
    struct pw_pal_ctl *c;
    const uint64_t now = pw_pal_now_ns();

    if (w == NULL)
        return;
    c = &w->ctl;
    if (w->kpi != NULL)
        pw_pal_kpi_api(w->kpi->node, w->kpi->sess, kpi_ctl_what, kpi_ctl_t0, now, rc);
    __atomic_store_n(&c->end_ns, now, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&c->active, 1, __ATOMIC_SEQ_CST);
}

/*
 * How long the PAL call of the I/O thread that ran from t0 to t1 was held up
 * by a control call of the same stream: the time the two overlapped, 0 when
 * they did not.  *what names the control call.
 */
static uint32_t pw_pal_io_held_up(const struct pw_pal_io *w, uint64_t t0, uint64_t t1,
        const char **what)
{
    const struct pw_pal_ctl *c = &w->ctl;
    uint64_t b, e;

    b = __atomic_load_n(&c->begin_ns, __ATOMIC_RELAXED);
    e = __atomic_load_n(&c->active, __ATOMIC_SEQ_CST) > 0 ? t1 :
        __atomic_load_n(&c->end_ns, __ATOMIC_RELAXED);
    if (b == 0 || e < t0 || b > t1)
        return 0;
    *what = __atomic_load_n(&c->what, __ATOMIC_RELAXED);
    return (uint32_t)((SPA_MIN(e, t1) - SPA_MAX(b, t0)) / 1000000ull);
}

/* did a control call run in the PW_PAL_IO_CTL_GRACE_MS before `now`, or is one running? */
static bool pw_pal_io_ctl_recent(const struct pw_pal_io *w, uint64_t now, const char **what)
{
    const struct pw_pal_ctl *c = &w->ctl;

    if (__atomic_load_n(&c->begin_ns, __ATOMIC_RELAXED) == 0)
        return false;
    if (__atomic_load_n(&c->active, __ATOMIC_SEQ_CST) == 0 &&
        now > __atomic_load_n(&c->end_ns, __ATOMIC_RELAXED) + (uint64_t)PW_PAL_IO_CTL_GRACE_MS * 1000000ull)
        return false;
    *what = __atomic_load_n(&c->what, __ATOMIC_RELAXED);
    return true;
}

/*
 * PAL's stream mutex is not fair: a start, stop or switch that waits for it can
 * lose to the next read or write again and again, since the I/O thread is back at
 * the mutex within microseconds.  So while a control call waits, the I/O thread
 * sleeps this long after each of its own calls; the ring queues the audio meanwhile.
 */
#define PW_PAL_IO_CTL_YIELD_US 1000

static void pw_pal_io_yield_to_ctl(const struct pw_pal_io *w)
{
    if (__atomic_load_n(&w->ctl.active, __ATOMIC_SEQ_CST) > 0)
        usleep(PW_PAL_IO_CTL_YIELD_US);
}

/* one PAL call that moved n bytes in t0..t1: count it, and report it if it was far too slow */
static void pw_pal_io_account(struct pw_pal_io *w, const char *call, uint32_t n,
        uint64_t t0, uint64_t t1, uint64_t *last_warn_ns)
{
    uint64_t audio_ns = (uint64_t)(n / w->frame_size) * 1000000000ull / w->rate;
    uint64_t slow_ns = SPA_MAX(audio_ns * PW_PAL_IO_SLOW_FACTOR,
                               (uint64_t)PW_PAL_IO_SLOW_MIN_MS * 1000000ull);

    w->bytes += n;
    if (t1 - t0 > w->max_ns)
        w->max_ns = t1 - t0;
    if (t1 - t0 > slow_ns) {
        const char *what = NULL;
        uint32_t held = pw_pal_io_held_up(w, t0, t1, &what);

        w->slow++;
        if (held) {
            /* the wait was PAL's own: the DSP is not to blame, and the audio queued meanwhile is late */
            w->held_up++;
            w->held_ns = t1;
            w->held_ms = held;
            w->held_what = what;
        }
        if (t1 - *last_warn_ns > 1000000000ull) {
            *last_warn_ns = t1;
            if (held)
                pw_log_warn("%s of %u bytes (%u ms of audio) took %u ms, %u ms of it waiting for %s",
                            call, n, (uint32_t)(audio_ns / 1000000ull),
                            (uint32_t)((t1 - t0) / 1000000ull), held, what);
            else
                pw_log_warn("%s of %u bytes (%u ms of audio) took %u ms", call, n,
                            (uint32_t)(audio_ns / 1000000ull), (uint32_t)((t1 - t0) / 1000000ull));
        }
    }
}

/* the counters the I/O thread keeps for itself, for the KPI summary */
static const char *pw_pal_node_name(const struct pw_userdata *udata);

static void pw_pal_kpi_ioc_of(const struct pw_pal_io *w, struct pw_pal_kpi_ioc *c)
{
    c->bytes = w->bytes;
    c->max_ns = w->max_ns;
    c->dropped = w->dropped;
    c->trimmed = w->trimmed;
    c->errors = w->errors;
    c->slow = w->slow;
    c->retried = w->retried;
    c->held_up = w->held_up;
    c->padded = w->padded;
    c->drained = w->drained;
}

/* the I/O thread: the periodic KPI summary, when it is due */
static void pw_pal_io_kpi_tick(struct pw_pal_io *w)
{
    struct pw_pal_kpi_ioc c;

    if (w->kpi == NULL)
        return;
    pw_pal_kpi_ioc_of(w, &c);
    pw_pal_kpi_tick(w->kpi, &c, pw_pal_kpi_now());
}

/*
 * A sink's queue is empty most of the time.  What stays queued for a whole window
 * is a lag (the DSP stopped taking data, or its clock is slower than the graph's),
 * and playing it would keep the stream late: the oldest part is dropped and one PAL
 * write stays.  A burst, however large, is empty again before the window ends.
 */
#define PW_PAL_IO_LAG_WINDOW_MS 100
/*
 * a queue that never gets below this many PAL writes, and not below this many
 * ms either, is a lag.  The graph and the DSP are not locked to each other, so
 * a queue of a couple of LL writes (a few ms) comes and goes in normal play;
 * dropping audio for that would lose data to save a few ms.
 */
#define PW_PAL_IO_LAG_WRITES 3
#define PW_PAL_IO_LAG_MIN_MS 40
/* closing a stream plays out what is queued, for at most this long */
#define PW_PAL_IO_DRAIN_MAX_MS 500

struct pw_pal_lag {
    uint64_t start_ns;  /* start of the window */
    uint32_t min;       /* the least that was queued since then, in bytes */
};

/*
 * queued: bytes in the ring; n: bytes of one PAL write.  Returns how many bytes
 * of the oldest data to drop, normally none.
 */
static uint32_t pw_pal_writer_lag(struct pw_pal_io *w, struct pw_pal_lag *lag,
        uint32_t queued, uint32_t n, uint64_t now_ns)
{
    const uint32_t fs = w->frame_size;
    const uint64_t chunk_ns = (uint64_t)(pw_pal_io_chunk(w) / fs) * 1000000000ull / w->rate;
    const uint64_t window_ns = SPA_MAX((uint64_t)PW_PAL_IO_LAG_WINDOW_MS * 1000000ull, 2 * chunk_ns);
    uint32_t skip = 0, limit;

    if (lag->start_ns == 0) {
        lag->start_ns = now_ns;
        lag->min = queued;
        return 0;
    }
    if (queued < lag->min)
        lag->min = queued;
    if (now_ns - lag->start_ns < window_ns)
        return 0;

    limit = SPA_MAX(PW_PAL_IO_LAG_WRITES * n,
            (uint32_t)((uint64_t)w->rate * PW_PAL_IO_LAG_MIN_MS / 1000) * fs);
    if (lag->min > limit) {
        skip = lag->min - n;
        skip -= skip % fs;
        if (w->held_ns && now_ns - w->held_ns < 2 * window_ns)
            /* what queued up while PAL was busy with the stream is late and would stay late */
            pw_log_warn("playback writer: %u ms of audio stayed queued after a write waited %u ms for %s, "
                        "dropped the oldest %u ms",
                        (uint32_t)((uint64_t)(lag->min / fs) * 1000 / w->rate), w->held_ms,
                        w->held_what, (uint32_t)((uint64_t)(skip / fs) * 1000 / w->rate));
        else
            pw_log_warn("playback writer: %u ms of audio stayed queued for %u ms (the DSP did not take "
                        "data, or its clock is slower than the graph's), dropped the oldest %u ms",
                        (uint32_t)((uint64_t)(lag->min / fs) * 1000 / w->rate),
                        (uint32_t)(window_ns / 1000000ull),
                        (uint32_t)((uint64_t)(skip / fs) * 1000 / w->rate));
        w->trimmed++;
    }
    lag->start_ns = now_ns;
    lag->min = queued - skip;
    return skip;
}

/* one blocking write to PAL; a short write is continued, a failed one marks the stream failed */
static int pw_pal_writer_write(struct pw_pal_io *w, const uint8_t *data, uint32_t n,
        uint64_t *last_warn_ns, uint64_t first_q)
{
    uint32_t off = 0;
    int empty = 0;
    uint64_t first_err_ns = 0;
    const char *err_what = NULL;

    while (off < n) {
        struct pal_buffer pal_buf;
        const char *what = NULL;
        uint64_t t0, t1;
        int rc;

        memset(&pal_buf, 0, sizeof(pal_buf));
        pal_buf.buffer = (void *)(data + off);
        pal_buf.size = n - off;
        t0 = pw_pal_now_ns();
        rc = pal_stream_write(w->handle, &pal_buf);
        t1 = pw_pal_now_ns();

        if (rc < 0) {
            /*
             * A write that fails while PAL starts, stops or moves the stream
             * is not a dead stream: keep the data and try again for a while
             * (the ring queues what process() delivers meanwhile).  Without
             * such a control call, or when it does not pass, the stream is
             * closed and opened again by the next buffer.
             */
            if (pw_pal_io_running(w) && pw_pal_io_ctl_recent(w, t1, &what) &&
                t1 - (first_err_ns ? first_err_ns : t1) < (uint64_t)PW_PAL_IO_CTL_RETRY_MS * 1000000ull) {
                if (first_err_ns == 0) {
                    first_err_ns = t1;
                    err_what = what;
                    w->retried++;
                    pw_log_info("pal_stream_write failed: %d while PAL is busy with %s, trying again", rc, what);
                }
                usleep(2000);
                continue;
            }
            pw_log_error("pal_stream_write failed: %d", rc);
            __atomic_store_n(&w->failed, true, __ATOMIC_SEQ_CST);
            return rc;
        }
        if (rc == 0) {
            /* PAL took nothing: give it a moment, but not for ever */
            if (++empty > 1000) {
                pw_log_error("pal_stream_write takes no data");
                __atomic_store_n(&w->failed, true, __ATOMIC_SEQ_CST);
                return -EIO;
            }
            usleep(1000);
            continue;
        }
        empty = 0;
        if (first_err_ns != 0) {
            /* PAL gave the stream back after refusing it: for the lag rule this was a wait like a slow call */
            w->held_up++;
            w->held_ns = t1;
            w->held_ms = (uint32_t)((t1 - first_err_ns) / 1000000ull);
            w->held_what = err_what;
            pw_log_info("pal_stream_write passed again after %u ms", w->held_ms);
            first_err_ns = 0;
        }
        rc = SPA_MIN((uint32_t)rc, n - off);
        pw_pal_io_account(w, "pal_stream_write", rc, t0, t1, last_warn_ns);
        if (w->kpi) {
            /* the wait of the first byte in the ring counts for the first call of a buffer only */
            pw_pal_kpi_io_call(w->kpi, t0, t1, rc, off == 0 ? first_q : 0);
        }
        off += rc;
        pw_pal_io_yield_to_ctl(w);
    }
    return 0;
}

/*
 * The writer was asked to stop: play what is queued instead of dropping it, a rest
 * shorter than one PAL write padded with silence.  Bounded, so that a DSP that takes
 * no data cannot hold the stream open.  upto: the ring's write index to play up to,
 * for a Drain on a node that goes on playing; NULL plays everything.
 */
static void pw_pal_writer_flush(struct pw_pal_io *w, uint8_t *tmp, uint64_t *last_warn_ns,
        const uint32_t *upto)
{
    const uint32_t fs = w->frame_size;
    const uint64_t deadline = pw_pal_now_ns() + (uint64_t)PW_PAL_IO_DRAIN_MAX_MS * 1000000ull;

    for (;;) {
        uint32_t ridx, n, take;
        int32_t queued = spa_ringbuffer_get_read_index(&w->rb, &ridx);

        if (upto != NULL && (int32_t)(*upto - ridx) < queued)
            queued = (int32_t)(*upto - ridx);
        if (queued < (int32_t)fs)
            break;
        if (pw_pal_now_ns() > deadline) {
            pw_log_warn("playback writer: stopped after %d ms, %u ms of the queue was not played",
                        PW_PAL_IO_DRAIN_MAX_MS,
                        (uint32_t)((uint64_t)(queued / fs) * 1000 / w->rate));
            break;
        }
        n = w->period ? w->period : SPA_MAX(pw_pal_io_chunk(w), fs);
        take = SPA_MIN((uint32_t)queued - (uint32_t)queued % fs, n);
        spa_ringbuffer_read_data(&w->rb, w->buf, w->size, ridx & (w->size - 1), tmp, take);
        spa_ringbuffer_read_update(&w->rb, ridx + take);
        if (w->period && take < n) {
            memset(tmp + take, 0, n - take);
            w->padded += n - take;
            take = n;
        }
        if (pw_pal_writer_write(w, tmp, take, last_warn_ns, 0) < 0)
            break;
        w->drained += take;
    }
}

static void *pw_pal_writer_thread(void *arg)
{
    struct pw_pal_io *w = arg;
    const uint32_t fs = w->frame_size;
    struct pw_pal_lag lag = { 0, 0 };
    uint64_t last_warn_ns = 0, t_start = pw_pal_now_ns();
    bool first = true;
    uint8_t *tmp;

    pw_pal_io_thread_init("pal-writer");

    tmp = malloc(w->size);
    if (!tmp) {
        pw_log_error("writer thread: malloc failed");
        __atomic_store_n(&w->failed, true, __ATOMIC_SEQ_CST);
        goto out;
    }
    pw_log_info("playback writer thread started, ring %u bytes (%u frames), PAL writes of %u bytes (%u frames, %u ms)",
                w->size, w->size / fs, w->period, w->period / fs,
                (uint32_t)((uint64_t)(w->period / fs) * 1000 / w->rate));

    while (pw_pal_io_running(w)) {
        struct timespec ts;

        /* woken by process() for every buffer; the timeout only bounds a missed stop */
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        sem_timedwait(&w->sem, &ts);
        pw_pal_io_kpi_tick(w);

        while (pw_pal_io_running(w)) {
            uint32_t ridx, n, skip;
            int32_t filled;

            /*
             * Between two PAL writes: a control thread that is about to pause the PAL
             * stream asks for no more of them (hold).  The thread comes to rest here
             * with `parked` set, and the control thread may then work on the ring.
             * parked is cleared before hold is read, so that a stale parked from an
             * earlier pause never says "at rest" to the next one.
             */
            __atomic_store_n(&w->parked, false, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&w->hold, __ATOMIC_SEQ_CST)) {
                /* what is queued when it goes on is not a lag: a new window starts then */
                lag.start_ns = 0;
                if (w->kpi)
                    w->kpi->t_prev_end = 0;     /* the rest is not a gap of the writer */
                __atomic_store_n(&w->parked, true, __ATOMIC_SEQ_CST);
                break;
            }
            if (__atomic_load_n(&w->drain_req, __ATOMIC_SEQ_CST)) {
                /* a Drain command: play out what is queued now, also the rest that is shorter than a PAL write */
                uint32_t upto;

                spa_ringbuffer_get_write_index(&w->rb, &upto);
                pw_pal_writer_flush(w, tmp, &last_warn_ns, &upto);
                __atomic_store_n(&w->drain_req, false, __ATOMIC_SEQ_CST);
                __atomic_add_fetch(&w->drain_ack, 1, __ATOMIC_SEQ_CST);
                continue;
            }

            filled = spa_ringbuffer_get_read_index(&w->rb, &ridx);
            if (filled < 0)
                filled = 0;
            /* what PAL gets in one write: the buffer size of the stream type, else what process() queued */
            n = w->period ? w->period : SPA_MAX(pw_pal_io_chunk(w), fs);

            skip = pw_pal_writer_lag(w, &lag, (uint32_t)filled, n, pw_pal_now_ns());
            if (skip) {
                ridx += skip;
                spa_ringbuffer_read_update(&w->rb, ridx);
                filled -= skip;
            }

            if (w->period) {
                /* a short rest waits in the ring for the next buffer of the graph */
                if ((uint32_t)filled < n)
                    break;
            } else {
                n = SPA_MIN((uint32_t)filled, n);
                n -= n % fs;
                if (n == 0)
                    break;
            }
            spa_ringbuffer_read_data(&w->rb, w->buf, w->size, ridx & (w->size - 1), tmp, n);
            spa_ringbuffer_read_update(&w->rb, ridx + n);

            /* when process() queued the first byte of this write */
            if (pw_pal_writer_write(w, tmp, n, &last_warn_ns,
                                    w->kpi ? pw_pal_kpi_tsq_when(&w->kpi->tsq, ridx) : 0) < 0)
                goto out;
            if (first) {
                /* the start of the audio in PAL: the cold-start measurements read this line */
                first = false;
                pw_log_info("playback writer: first PAL write of %u bytes done %u ms after the thread started",
                            n, (uint32_t)((pw_pal_now_ns() - t_start) / 1000000ull));
            }
        }
    }
    /*
     * Asked to stop: nothing more is queued by now, play what is.  Not into a paused
     * PAL stream, or one that is being paused: such a write blocks (see hold).
     */
    if (!__atomic_load_n(&w->hold, __ATOMIC_SEQ_CST)) {
        pw_pal_writer_flush(w, tmp, &last_warn_ns, NULL);
    } else {
        uint32_t ridx;
        int32_t queued = spa_ringbuffer_get_read_index(&w->rb, &ridx);

        pw_log_info("playback writer: stopped with the PAL stream paused, %u ms of the queue was not played",
                    queued > 0 ? (uint32_t)((uint64_t)queued / fs * 1000 / w->rate) : 0);
    }
out:
    free(tmp);
    pw_log_info("playback writer thread exited");
    return NULL;
}

/*
 * Capture reader thread: reads from PAL one period at a time and queues what
 * it got for process().  pal_stream_read() returns the number of bytes it
 * read, which can be fewer than the buffer holds.
 */
static void *pw_pal_reader_thread(void *arg)
{
    struct pw_pal_io *w = arg;
    const uint32_t fs = w->frame_size;
    uint64_t last_warn_ns = 0, last_err_ns = 0, t_start = pw_pal_now_ns();
    bool first = true;
    uint8_t *tmp;

    pw_pal_io_thread_init("pal-reader");

    tmp = calloc(1, pw_pal_io_chunk(w));
    if (!tmp) {
        pw_log_error("reader thread: malloc failed");
        __atomic_store_n(&w->failed, true, __ATOMIC_SEQ_CST);
        goto out;
    }
    pw_log_info("capture reader thread started, ring %u bytes, %u bytes per read", w->size, pw_pal_io_chunk(w));

    while (pw_pal_io_running(w)) {
        struct pal_buffer pal_buf;
        uint64_t t0, t1;
        uint32_t widx, n;
        int32_t filled;
        int rc;

        memset(&pal_buf, 0, sizeof(pal_buf));
        pal_buf.buffer = tmp;
        pal_buf.size = pw_pal_io_chunk(w);
        t0 = pw_pal_now_ns();
        rc = pal_stream_read(w->handle, &pal_buf);
        t1 = pw_pal_now_ns();

        if (rc < 0) {
            const char *what = NULL;

            w->errors++;
            if (t1 - last_err_ns > 1000000000ull) {
                last_err_ns = t1;
                /* a read that fails while PAL starts, stops or moves the stream is expected to pass */
                if (pw_pal_io_ctl_recent(w, t1, &what))
                    pw_log_info("pal_stream_read failed: %d while PAL is busy with %s, trying again",
                                rc, what);
                else
                    pw_log_error("pal_stream_read failed: %d (%u failed so far)", rc, w->errors);
            }
            /* do not spin on a stream that keeps failing; process() gives silence meanwhile */
            usleep(5000);
            continue;
        }
        n = SPA_MIN((uint32_t)rc, pw_pal_io_chunk(w));
        n -= n % fs;
        if (n == 0) {
            usleep(1000);
            continue;
        }
        pw_pal_io_account(w, "pal_stream_read", n, t0, t1, &last_warn_ns);
        if (w->kpi) {
            pw_pal_kpi_io_call(w->kpi, t0, t1, n, 0);
            pw_pal_io_kpi_tick(w);
        }
        pw_pal_io_yield_to_ctl(w);
        if (first) {
            /* the first audio from PAL: the cold-start measurements read this line */
            first = false;
            pw_log_info("capture reader: first PAL read of %u bytes done %u ms after the thread started",
                        n, (uint32_t)((t1 - t_start) / 1000000ull));
        }

        filled = spa_ringbuffer_get_write_index(&w->rb, &widx);
        if (filled < 0 || (uint32_t)filled > w->size || n > w->size - (uint32_t)filled) {
            /* process() does not take the data: it is not running */
            if ((w->dropped++ & 0xff) == 0)
                pw_log_warn("capture ring is full, a read of %u bytes dropped (%u so far)", n, w->dropped);
            continue;
        }
        if (w->kpi) {
            /* the audio is as old as the end of the read; process() asks for the time of what it takes */
            pw_pal_kpi_tsq_push(&w->kpi->tsq, widx + n, t1);
            if (pw_pal_kpi_get(&w->kpi->t_first_push) == 0)
                __atomic_store_n(&w->kpi->t_first_push, t1, __ATOMIC_RELAXED);
        }
        spa_ringbuffer_write_data(&w->rb, w->buf, w->size, widx & (w->size - 1), tmp, n);
        spa_ringbuffer_write_update(&w->rb, widx + n);
    }
out:
    free(tmp);
    pw_log_info("capture reader thread exited");
    return NULL;
}

/* caller holds stream_lock, the PAL stream is open, frame_size is set */
static int pw_pal_io_start(struct pw_userdata *udata)
{
    struct pw_pal_io *w;
    const struct pal_media_config *mc;
    bool capture = !udata->isplayback;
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
    if (capture)
        want = (uint64_t)PW_PAL_IO_CAPTURE_READS * udata->source_buf_size;
    else
        want = (uint64_t)PW_PAL_IO_RING_FRAMES * udata->frame_size;
    while (sz < want && sz < (1u << 30))
        sz <<= 1;
    w = calloc(1, sizeof(*w));
    if (w == NULL)
        return -ENOMEM;
    w->buf = calloc(1, sz);
    if (w->buf == NULL) {
        free(w);
        return -ENOMEM;
    }
    mc = capture ? &udata->stream_attributes->in_media_config :
                   &udata->stream_attributes->out_media_config;
    w->size = sz;
    w->handle = udata->stream_handle;
    w->capture = capture;
    w->frame_size = udata->frame_size;
    w->rate = mc->sample_rate ? mc->sample_rate : 48000;
    if (capture)
        __atomic_store_n(&w->chunk, udata->source_buf_size, __ATOMIC_SEQ_CST);
    else if (udata->sink_buf_size >= udata->frame_size && udata->sink_buf_size <= sz / 8)
        w->period = udata->sink_buf_size - udata->sink_buf_size % udata->frame_size;
    spa_ringbuffer_init(&w->rb);
    sem_init(&w->sem, 0, 0);
    w->refs = 1;
    if (pw_pal_kpi_on) {
        w->kpi = calloc(1, sizeof(*w->kpi));
        if (w->kpi == NULL)
            pw_log_warn("%s: no memory for the KPI of this stream, it is not measured", pw_pal_node_name(udata));
        else
            pw_pal_kpi_session_begin(w->kpi, pw_pal_node_name(udata), capture, udata->open_gen, w->rate,
                                     udata->frame_size, sz / udata->frame_size,
                                     capture ? 0 : w->period / udata->frame_size,
                                     capture ? udata->source_buf_size / udata->frame_size : 0,
                                     capture ? udata->source_buf_size : udata->sink_buf_size,
                                     capture ? udata->source_buf_count : udata->sink_buf_count,
                                     &udata->kpi_tl, udata->kpi_others, udata->kpi_idle_ms, udata->kpi_gseq);
    }
    __atomic_store_n(&w->running, true, __ATOMIC_SEQ_CST);
    __sync_synchronize();
    if (pthread_create(&w->thread, NULL, capture ? pw_pal_reader_thread : pw_pal_writer_thread, w) != 0) {
        sem_destroy(&w->sem);
        free(w->kpi);
        free(w->buf);
        free(w);
        pw_log_error("could not create the %s thread", capture ? "capture reader" : "playback writer");
        return -EAGAIN;
    }
    __atomic_store_n(&udata->io, w, __ATOMIC_RELEASE);
    return 0;
}

/*
 * A reference is taken by a control thread under stream_lock while the stream
 * still owns the struct, so that the closer thread's reap cannot free it from
 * under the control thread's wait for the writer.
 */
static void pw_pal_io_unref(struct pw_pal_io *w)
{
    if (__atomic_sub_fetch(&w->refs, 1, __ATOMIC_SEQ_CST) == 0) {
        sem_destroy(&w->sem);
        free(w->kpi);
        free(w->buf);
        free(w);
    }
}

/* caller holds stream_lock: the I/O struct of the open stream with a reference taken, or NULL */
static struct pw_pal_io *pw_pal_io_get_locked(struct pw_userdata *udata)
{
    struct pw_pal_io *w = udata->io;

    if (w != NULL)
        __atomic_add_fetch(&w->refs, 1, __ATOMIC_SEQ_CST);
    return w;
}

/* the thread has returned or is about to: join it, report, release the stream's reference */
static void pw_pal_io_reap(struct pw_pal_io *w)
{
    pthread_join(w->thread, NULL);
    if (w->capture)
        pw_log_info("capture reader stopped: %" PRIu64 " bytes read, %u read(s) dropped "
                    "(ring full), %u trimmed after a stall, %u read error(s), %u slow read(s) "
                    "(%u waited for a PAL start/stop/switch), longest read %u ms",
                    w->bytes, w->dropped, w->trimmed, w->errors, w->slow, w->held_up,
                    (uint32_t)(w->max_ns / 1000000ull));
    else
        pw_log_info("playback writer stopped: %" PRIu64 " bytes written (%" PRIu64 " of them at the stop, "
                    "%u bytes of silence to round up the last write), %u buffer(s) dropped (ring full), "
                    "%u lag trim(s), %u slow write(s) (%u waited for a PAL start/stop/switch, %u failed and "
                    "were retried), longest write %u ms",
                    w->bytes, w->drained, w->padded, w->dropped, w->trimmed, w->slow, w->held_up,
                    w->retried, (uint32_t)(w->max_ns / 1000000ull));
    if (w->kpi != NULL) {
        struct pw_pal_kpi_ioc c;

        pw_pal_kpi_ioc_of(w, &c);
        pw_pal_kpi_final(w->kpi, &c);
    }
    pw_pal_io_unref(w);
}

/*
 * Ask the thread to stop.  It plays out what is queued (a writer) and returns;
 * it is joined by pw_pal_io_reap(), in the closer thread.  This does not wait:
 * the thread can be inside a PAL call that takes as long as PAL or the DSP
 * wants, and the main loop must not wait for it.
 */
static void pw_pal_io_request_stop(struct pw_pal_io *w)
{
    __atomic_store_n(&w->running, false, __ATOMIC_SEQ_CST);
    __sync_synchronize();
    sem_post(&w->sem);
}

/* PAL streams that are being stopped and closed by a closer thread */
static int pw_pal_pending_closers;
/*
 * detached helper threads that may still touch a node: the playback starter,
 * the device switcher and the pause, resume, flush and drain thread.  They
 * are counted from before pthread_create() until after their last use of the
 * node, so that pw_pal_wait_for_closers() holds the node and the module back
 * until they are gone.
 */
static int pw_pal_pending_ctl;

static int pw_pal_pending_threads(void)
{
    return __atomic_load_n(&pw_pal_pending_closers, __ATOMIC_SEQ_CST) +
           __atomic_load_n(&pw_pal_pending_ctl, __ATOMIC_SEQ_CST);
}

struct pw_pal_closer_arg {
    struct pw_pal_io *io;
    pal_stream_handle_t  *handle;
    struct pw_pal_closer_arg *next;     /* pw_pal_closers, under pw_pal_closers_lock */
    pal_device_id_t       dev[MAX_DEVICES];     /* devices the stream ran on */
    uint32_t              n_dev;
    uint32_t              type;                 /* PAL stream type and direction, see pw_pal_start_deferred() */
    uint32_t              dir;
    char                  node[48];             /* for the KPI lines */
    uint32_t              sess;
};

/*
 * The closer threads that have not finished, with the devices of their streams.
 * Streams of one device share its DSP backend: pal_stream_start() returned -ENODEV
 * (-19) on the target while the previous stream of the same device was being stopped
 * or closed.  A start waits for these (pw_pal_wait_closers()); an open of the same
 * PAL type and direction is deferred (pw_pal_start_deferred()).  The nodes with a
 * deferred open are on pw_pal_start_waiters; the last closer of their type and
 * direction signals their start_event.  Both lists and start_event, start_waiting
 * and start_next are guarded by pw_pal_closers_lock.
 */
static pthread_mutex_t pw_pal_closers_lock = PTHREAD_MUTEX_INITIALIZER;
static struct pw_pal_closer_arg *pw_pal_closers;
static struct pw_userdata *pw_pal_start_waiters;

/* is a stream of this PAL stream type and direction being stopped or closed?  pw_pal_closers_lock held */
static bool pw_pal_closing_type_locked(uint32_t type, uint32_t dir)
{
    const struct pw_pal_closer_arg *c;

    for (c = pw_pal_closers; c; c = c->next)
        if (c->type == type && c->dir == dir)
            return true;
    return false;
}

/* pw_pal_closers_lock held: run the deferred opens whose PAL type and direction has no closer left */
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

static void pw_pal_closers_unlink(struct pw_pal_closer_arg *c)
{
    struct pw_pal_closer_arg **pp;

    pthread_mutex_lock(&pw_pal_closers_lock);
    for (pp = &pw_pal_closers; *pp; pp = &(*pp)->next) {
        if (*pp == c) {
            *pp = c->next;
            break;
        }
    }
    pw_pal_wake_deferred_starts_locked();
    pthread_mutex_unlock(&pw_pal_closers_lock);
}

/* is a stream that ran on one of these devices being stopped or closed? */
static bool pw_pal_closing_on(const pal_device_id_t *ids, uint32_t n)
{
    const struct pw_pal_closer_arg *c;
    bool busy = false;
    uint32_t i, j;

    pthread_mutex_lock(&pw_pal_closers_lock);
    for (c = pw_pal_closers; c && !busy; c = c->next)
        for (i = 0; i < c->n_dev && !busy; i++)
            for (j = 0; j < n; j++)
                if (c->dev[i] == ids[j]) {
                    busy = true;
                    break;
                }
    pthread_mutex_unlock(&pw_pal_closers_lock);
    return busy;
}

static void *pw_pal_closer_thread(void *arg)
{
    struct pw_pal_closer_arg *c = arg;
    uint64_t t0 = pw_pal_now_ns(), t1, t2, t3;
    int rc, rc_stop;

    /*
     * The PAL call in flight (the I/O thread's, or a start or device switch of
     * a helper thread) returns when PAL or the DSP lets go of it; PAL cannot
     * stop the stream before.
     */
    if (c->io)
        pw_pal_io_reap(c->io);
    t1 = pw_pal_now_ns();
    rc = rc_stop = pal_stream_stop(c->handle);
    if (rc)
        pw_log_error("pal_stream_stop failed for %p error %d", c->handle, rc);
    t2 = pw_pal_now_ns();
    rc = pal_stream_close(c->handle);
    if (rc)
        pw_log_error("could not close sink handle %p, error %d", c->handle, rc);
    t3 = pw_pal_now_ns();
    if (pw_pal_kpi_on) {
        pw_pal_kpi_api(c->node, c->sess, "io_thread_join", t0, t1, 0);
        pw_pal_kpi_api(c->node, c->sess, "pal_stream_stop", t1, t2, rc_stop);
        pw_pal_kpi_api(c->node, c->sess, "pal_stream_close", t2, t3, rc);
        pw_pal_kpi_stream_closed();
    }
    pw_log_info("PAL stream %p closed in the background: I/O thread ended after %u ms, "
                "pal_stream_stop took %u ms, pal_stream_close took %u ms",
                c->handle, (uint32_t)((t1 - t0) / 1000000ull),
                (uint32_t)((t2 - t1) / 1000000ull), (uint32_t)((t3 - t2) / 1000000ull));
    pw_pal_closers_unlink(c);
    free(c);
    __atomic_sub_fetch(&pw_pal_pending_closers, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

/*
 * Stop and close a PAL stream behind the main loop's back: the I/O thread (w,
 * already asked to stop; NULL if the stream has none) can be inside a PAL call for as
 * long as the DSP wants, a helper thread can hold PAL's mutex, and stop and close take
 * time of their own.  The closer joins the I/O thread, then stops and closes.  The
 * node can open a new stream at once; that one does not start before this closer is
 * done on the same devices (pw_pal_wait_closers()) and is not opened before it when
 * both have the same PAL type and direction (pw_pal_start_deferred()).  ids, n, type
 * and dir are the devices, PAL stream type and direction of the stream.
 */
static int pw_pal_close_in_background(struct pw_pal_io *w, pal_stream_handle_t *handle,
                                      const pal_device_id_t *ids, uint32_t n,
                                      uint32_t type, uint32_t dir, const char *node, uint32_t sess)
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
    snprintf(c->node, sizeof(c->node), "%s", node ? node : "-");
    c->sess = sess;
    pthread_mutex_lock(&pw_pal_closers_lock);
    c->next = pw_pal_closers;
    pw_pal_closers = c;
    pthread_mutex_unlock(&pw_pal_closers_lock);
    __atomic_add_fetch(&pw_pal_pending_closers, 1, __ATOMIC_SEQ_CST);
    if (pthread_create(&t, NULL, pw_pal_closer_thread, c) != 0) {
        __atomic_sub_fetch(&pw_pal_pending_closers, 1, __ATOMIC_SEQ_CST);
        pw_pal_closers_unlink(c);
        free(c);
        return -EAGAIN;
    }
    pthread_detach(t);
    pw_log_debug("PAL stream %p is stopped and closed in the background", handle);
    return 0;
}

/* before pal_deinit() and before the module is unloaded: no closer thread may still run */
void pw_pal_wait_for_closers(void)
{
    int i;

    for (i = 0; i < PW_PAL_CLOSER_WAIT_MS / 10 && pw_pal_pending_threads() > 0; i++)
        usleep(10000);
    if (pw_pal_pending_threads() > 0)
        pw_log_error("a PAL stream is still closing or being paused after %d ms", PW_PAL_CLOSER_WAIT_MS);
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
    if (w->kpi) {
        /* before the bytes are published: the writer asks for the time of a byte it can see */
        const uint64_t now = pw_pal_kpi_now();

        pw_pal_kpi_tsq_push(&w->kpi->tsq, widx + size, now);
        pw_pal_kpi_hist_add(&w->kpi->fill, ((uint32_t)filled + size) / w->frame_size);
        if (pw_pal_kpi_get(&w->kpi->t_first_push) == 0)
            __atomic_store_n(&w->kpi->t_first_push, now, __ATOMIC_RELAXED);
    }
    spa_ringbuffer_write_data(&w->rb, w->buf, w->size, widx & (w->size - 1), data, size);
    spa_ringbuffer_write_update(&w->rb, widx + size);
    __atomic_store_n(&w->chunk, size, __ATOMIC_SEQ_CST);
    sem_post(&w->sem);
    return true;
}

enum { PW_PAL_WQ_OK, PW_PAL_WQ_FULL, PW_PAL_WQ_NONE, PW_PAL_WQ_FAILED };

/*
 * process(): queue a buffer.  The writer may be closed and freed by the main
 * loop at any time, so the pointer is only used between the two counter
 * updates, and close_pal_stream() waits for the counter to drop to zero after
 * it has taken the pointer away.  What happens in between is a copy.
 */
static int pw_pal_writer_queue(struct pw_userdata *udata, const void *data, uint32_t size)
{
    struct pw_pal_io *w;
    int res;

    __atomic_add_fetch(&udata->io_users, 1, __ATOMIC_SEQ_CST);
    w = __atomic_load_n(&udata->io, __ATOMIC_SEQ_CST);
    if (w == NULL)
        res = PW_PAL_WQ_NONE;
    else if (pw_pal_io_failed(w))
        res = PW_PAL_WQ_FAILED;
    else if (pw_pal_writer_push(w, data, size))
        res = PW_PAL_WQ_OK;
    else
        res = PW_PAL_WQ_FULL;
    __atomic_sub_fetch(&udata->io_users, 1, __ATOMIC_SEQ_CST);
    return res;
}

/*
 * process() of a source: take up to size bytes the reader has queued and return how
 * many.  Guarded like pw_pal_writer_queue(), as the main loop may free the reader at
 * any time.  A backlog of several periods means process() did not run for a while:
 * the old part is dropped and the newest couple of periods are kept.
 */
static uint32_t pw_pal_reader_pop(struct pw_userdata *udata, void *data, uint32_t size)
{
    struct pw_pal_io *w;
    uint32_t n = 0;

    __atomic_add_fetch(&udata->io_users, 1, __ATOMIC_SEQ_CST);
    w = __atomic_load_n(&udata->io, __ATOMIC_SEQ_CST);
    if (w != NULL) {
        const uint32_t fs = w->frame_size;
        uint32_t ridx, hi, keep;
        int32_t filled = spa_ringbuffer_get_read_index(&w->rb, &ridx);

        hi = SPA_MIN(4 * pw_pal_io_chunk(w), w->size / 2);
        keep = SPA_MIN(2 * pw_pal_io_chunk(w), w->size / 4);
        if (filled > (int32_t)hi) {
            uint32_t skip = (uint32_t)filled - keep;

            skip -= skip % fs;
            if ((w->trimmed++ & 0xff) == 0)
                pw_log_warn("capture: %u ms of audio was queued, dropped %u ms (%u times)",
                            (uint32_t)((uint64_t)filled / fs * 1000 / w->rate),
                            (uint32_t)((uint64_t)skip / fs * 1000 / w->rate), w->trimmed);
            ridx += skip;
            spa_ringbuffer_read_update(&w->rb, ridx);
            filled -= skip;
        }
        if (w->kpi)
            pw_pal_kpi_hist_add(&w->kpi->fill, filled > 0 ? (uint32_t)filled / fs : 0);
        if (filled > 0) {
            n = SPA_MIN((uint32_t)filled, size);
            n -= n % fs;
            spa_ringbuffer_read_data(&w->rb, w->buf, w->size, ridx & (w->size - 1), data, n);
            spa_ringbuffer_read_update(&w->rb, ridx + n);
        }
        if (w->kpi) {
            struct pw_pal_kpi *k = w->kpi;
            const uint64_t now = pw_pal_kpi_now();

            if (n > 0) {
                /* how long ago PAL returned the newest sample that goes to the graph now */
                const uint64_t t = pw_pal_kpi_tsq_when(&k->tsq, ridx + n - 1);

                if (t != 0 && now >= t)
                    pw_pal_kpi_hist_add(&k->age, now - t);
                if (pw_pal_kpi_get(&k->t_first_deliver) == 0)
                    __atomic_store_n(&k->t_first_deliver, now, __ATOMIC_RELAXED);
            }
            if (n < size && n == 0 && pw_pal_kpi_get(&k->t_first_deliver) == 0) {
                /* before the first read of PAL has returned: the start of the stream, not an underrun */
                pw_pal_kpi_inc(&k->cb_prefill, 1);
                pw_pal_kpi_inc(&k->cb_prefill_frames, size / fs);
            } else if (n < size) {
                /* the graph got silence for the rest: an underrun of this source */
                pw_pal_kpi_inc(&k->cb_short, 1);
                pw_pal_kpi_inc(&k->cb_short_frames, (size - n) / fs);
            }
        }
    }
    __atomic_sub_fetch(&udata->io_users, 1, __ATOMIC_SEQ_CST);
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

/*
 * Redirect the open PAL stream to the devices a route asked for; the stream type and
 * attributes stay.  Called with stream_lock held on a started stream.  On failure the
 * wanted devices go back to the ones the stream is on.
 */
static int pw_pal_apply_devices_locked(struct pw_userdata *udata)
{
    uint64_t t_k0;
    uint32_t i;
    int rc;

    if (pw_pal_devices_equal(udata->pal_device_id, udata->no_of_devices,
                udata->active_device_id, udata->active_no_of_devices))
        return 0;

    pw_log_info("%s: pal_stream_set_device: %u device(s), first id %u -> %u",
            udata->stream_props ? pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME) : "",
            udata->no_of_devices, udata->active_device_id[0], udata->pal_device_id[0]);

    t_k0 = pw_pal_now_ns();
    rc = pal_stream_set_device(udata->stream_handle, udata->no_of_devices,
            udata->pal_device);
    if (pw_pal_kpi_on)
        pw_pal_kpi_api(pw_pal_node_name(udata), udata->open_gen, "pal_stream_set_device", t_k0,
                       pw_pal_now_ns(), rc);
    if (rc) {
        pw_log_error("pal_stream_set_device failed: %d, staying on device %u",
                rc, udata->active_device_id[0]);
        udata->no_of_devices = udata->active_no_of_devices;
        for (i = 0; i < udata->no_of_devices; i++) {
            udata->pal_device_id[i] = udata->active_device_id[i];
            pw_pal_fill_device(udata, i, udata->pal_device_id[i]);
        }
        return rc;
    }
    udata->active_no_of_devices = udata->no_of_devices;
    memcpy(udata->active_device_id, udata->pal_device_id, sizeof(udata->active_device_id));
    return 0;
}

/*
 * What a helper thread (the playback starter, the device switcher) was launched for.
 * It runs detached and may run after its stream was closed, or closed and opened
 * again, so it keeps its own copy of the handle and of the open generation and
 * checks both under stream_lock before it touches anything.
 */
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

/*
 * Before pal_stream_start(): wait, at most PW_PAL_START_GATE_MS, for the streams
 * that are being stopped or closed on the devices of this one (pw_pal_closers); a
 * start that overlaps one returns -ENODEV on the target.  Called without stream_lock.
 * A helper thread (a != NULL) gets false when its stream was closed meanwhile; the
 * capture start (a == NULL) runs on the main loop and waits there.
 */
static bool pw_pal_wait_closers(struct pw_userdata *udata, const struct pw_pal_helper_arg *a)
{
    pal_device_id_t ids[MAX_DEVICES];
    uint64_t t0 = 0;
    uint32_t n;

    for (;;) {
        bool current = true;

        pthread_mutex_lock(&udata->stream_lock);
        if (a)
            current = pw_pal_helper_current(a);
        n = udata->active_no_of_devices;
        memcpy(ids, udata->active_device_id, sizeof(ids));
        pthread_mutex_unlock(&udata->stream_lock);
        if (!current)
            return false;
        if (!pw_pal_closing_on(ids, n))
            break;
        if (t0 == 0) {
            t0 = pw_pal_now_ns();
            pw_log_info("pal_stream_start waits for the PAL stream that is closing on the same device");
        } else if (pw_pal_now_ns() - t0 > (uint64_t)PW_PAL_START_GATE_MS * 1000000ull) {
            pw_log_warn("a PAL stream is still closing on the same device after %d ms, starting anyway",
                        PW_PAL_START_GATE_MS);
            return true;
        }
        usleep(1000);
    }
    if (t0)
        pw_log_info("pal_stream_start waited %u ms for the PAL stream that was closing on the same device",
                    (uint32_t)((pw_pal_now_ns() - t0) / 1000000ull));
    return true;
}

/*
 * Before pal_stream_open(): is a stream of the same PAL type and direction still
 * being closed?  PAL gives a new stream the lowest free instance number and takes it
 * back at close, so while the old stream is closing the new one gets instance 2, for
 * which the target has no graph (pal_stream_start returns -19).
 *
 * True: the open is deferred.  The node goes on pw_pal_start_waiters, the closer that
 * ends the last close of this type and direction signals start_event, and
 * pw_pal_start_event() runs the start on the main loop; nothing waits for a time.
 * False: open now (two streams really open at once still get instances 1 and 2).
 * Called without stream_lock.
 */
static bool pw_pal_start_deferred(struct pw_userdata *udata)
{
    uint32_t type = udata->stream_attributes->type, dir = udata->stream_attributes->direction;
    bool deferred = false, first = false;

    pthread_mutex_lock(&pw_pal_closers_lock);
    if (udata->start_event != NULL && pw_pal_closing_type_locked(type, dir)) {
        deferred = true;
        if (!udata->start_waiting) {
            udata->start_waiting = true;
            udata->start_deferred_ns = pw_pal_now_ns();
            udata->start_next = pw_pal_start_waiters;
            pw_pal_start_waiters = udata;
            first = true;
        }
    }
    pthread_mutex_unlock(&pw_pal_closers_lock);
    if (first)
        pw_log_info("pal_stream_open is deferred until the PAL stream of the same type that is closing is gone "
                    "(PAL would give the new one instance 2)");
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
 * Move the stream to the devices the route asked for (pal_device_id) when it runs on
 * others (active_device_id).  Called by a helper thread on a started stream with
 * stream_lock held; returns with it held.  The lock is dropped around
 * pal_stream_set_device(), which waits for the I/O in flight, and the loop goes on
 * until the stream runs on what is wanted.  *gone is set when the stream was closed
 * or reopened meanwhile.  Returns 0, or the PAL error after the wanted devices were
 * put back to the active ones, so that the node never claims devices PAL refused.
 */
static int pw_pal_switch_devices_locked(const struct pw_pal_helper_arg *a, bool *gone)
{
    struct pw_userdata *udata = a->udata;
    struct pal_device devs[MAX_DEVICES];
    pal_device_id_t ids[MAX_DEVICES];
    struct pw_pal_io *w;
    uint32_t n, i;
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
        pw_log_info("%s: pal_stream_set_device: %u device(s), first id %u -> %u",
                udata->stream_props ? pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME) : "",
                n, udata->active_device_id[0], ids[0]);
        udata->ctl_helpers++;
        w = pw_pal_io_get_locked(udata);
        pthread_mutex_unlock(&udata->stream_lock);

        pw_pal_ctl_begin(w, "pal_stream_set_device");
        rc = pal_stream_set_device(a->handle, n, devs);
        pw_pal_ctl_end(w, rc);
        if (w != NULL)
            pw_pal_io_unref(w);

        pthread_mutex_lock(&udata->stream_lock);
        if (!pw_pal_helper_current(a)) {
            *gone = true;
            return rc;
        }
        udata->ctl_helpers--;
        if (rc) {
            pw_log_error("pal_stream_set_device failed: %d, staying on device %u",
                    rc, udata->active_device_id[0]);
            udata->no_of_devices = udata->active_no_of_devices;
            for (i = 0; i < udata->no_of_devices; i++) {
                udata->pal_device_id[i] = udata->active_device_id[i];
                pw_pal_fill_device(udata, i, udata->pal_device_id[i]);
            }
            return rc;
        }
        udata->active_no_of_devices = n;
        memcpy(udata->active_device_id, ids, n * sizeof(ids[0]));
    }
}

/*
 * Pause, resume, flush and drain of the open PAL playback stream.  They take the
 * stream mutex like a write, so one control thread per open stream makes them; the
 * main loop only records what is wanted (want_paused, flush_req, drain_req).
 *
 * A write into a paused PCM stream blocks in the driver with PAL's mutex held, and
 * the resume would wait behind it.  So the writer is asked to rest between two PAL
 * writes (hold) before the pause and is let go after the resume; process() goes on
 * queueing.  An offload node writes from process(): stream_ready is cleared and the
 * pause waits for the process() calls already past that check (wr_users).
 *
 * What fails here closes the stream, as before; a failed pause or resume also turns
 * the pause off for the node (no_pal_pause).
 */
#define PW_PAL_PCTL_PARK_MS 1000

enum { PW_PAL_PCTL_PAUSE, PW_PAL_PCTL_RESUME, PW_PAL_PCTL_FLUSH, PW_PAL_PCTL_DRAIN, PW_PAL_PCTL_SWITCH };

/* the writer comes to rest between PAL writes; false if it does not within `ms` or is not running */
static bool pw_pal_io_park(struct pw_pal_io *w, uint32_t ms)
{
    const uint64_t deadline = pw_pal_now_ns() + (uint64_t)ms * 1000000ull;

    __atomic_store_n(&w->hold, true, __ATOMIC_SEQ_CST);
    sem_post(&w->sem);
    while (!__atomic_load_n(&w->parked, __ATOMIC_SEQ_CST)) {
        if (!pw_pal_io_running(w) || pw_pal_io_failed(w) || pw_pal_now_ns() > deadline)
            return false;
        usleep(500);
    }
    /* a stream that is being closed is not to be paused: its handle goes away behind the closer thread */
    return pw_pal_io_running(w) && !pw_pal_io_failed(w);
}

static void pw_pal_io_unpark(struct pw_pal_io *w)
{
    __atomic_store_n(&w->hold, false, __ATOMIC_SEQ_CST);
    sem_post(&w->sem);
}

/*
 * The writer plays out what is queued, with the last write padded with silence to the size of
 * a PAL write (PAL's own drain does nothing for PCM).  False if it did not within the bound or is
 * not running.  Control thread only: one request at a time.
 */
static bool pw_pal_io_drain(struct pw_pal_io *w)
{
    const uint64_t deadline = pw_pal_now_ns() + (uint64_t)(PW_PAL_IO_DRAIN_MAX_MS + 500) * 1000000ull;
    const uint32_t ack0 = __atomic_load_n(&w->drain_ack, __ATOMIC_SEQ_CST);

    __atomic_store_n(&w->drain_req, true, __ATOMIC_SEQ_CST);
    sem_post(&w->sem);
    while (__atomic_load_n(&w->drain_ack, __ATOMIC_SEQ_CST) == ack0) {
        if (!pw_pal_io_running(w) || pw_pal_io_failed(w) || pw_pal_now_ns() > deadline)
            return false;
        usleep(500);
    }
    return true;
}

/* the writer is parked: drop what is queued; returns bytes */
static uint32_t pw_pal_io_discard(struct pw_pal_io *w)
{
    uint32_t ridx;
    int32_t filled = spa_ringbuffer_get_read_index(&w->rb, &ridx);

    if (filled <= 0)
        return 0;
    spa_ringbuffer_read_update(&w->rb, ridx + filled);
    w->flushed += filled;
    return (uint32_t)filled;
}

/* an offload node: no process() is inside pal_stream_write() any more (stream_ready is false) */
static bool pw_pal_offload_quiesce(struct pw_userdata *udata, uint32_t ms)
{
    const uint64_t deadline = pw_pal_now_ns() + (uint64_t)ms * 1000000ull;

    while (__atomic_load_n(&udata->wr_users, __ATOMIC_SEQ_CST) > 0) {
        if (pw_pal_now_ns() > deadline)
            return false;
        usleep(500);
    }
    return true;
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

static const char *pw_pal_node_name(const struct pw_userdata *udata)
{
    return udata->stream_props ? pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME) : "";
}

/*
 * The steps below are called by the control thread with stream_lock held and
 * the stream current; each returns with the lock held.  *gone is set when the
 * stream was closed meanwhile (nothing is left to do, the state is not touched).
 * They return 0, or a PAL error after which the stream is to be closed.
 */
static int pw_pal_pctl_pause_locked(const struct pw_pal_helper_arg *a, bool *gone)
{
    struct pw_userdata *udata = a->udata;
    struct pw_pal_io *w = pw_pal_io_get_locked(udata);
    uint64_t t0 = pw_pal_now_ns();
    int rc = 0;

    *gone = false;
    if (w == NULL)
        __atomic_store_n(&udata->stream_ready, false, __ATOMIC_SEQ_CST);
    udata->ctl_helpers++;
    pthread_mutex_unlock(&udata->stream_lock);

    /*
     * What is queued was handed over before the node paused: it is played, as a PCM sink
     * plays what it has when a client corks.  Left in the ring it would sound after the
     * resume, behind the new audio for good.
     */
    if (w != NULL && !pw_pal_io_drain(w))
        pw_log_warn("%s: the queue was not played out before the pause", pw_pal_node_name(udata));

    if (w != NULL ? !pw_pal_io_park(w, PW_PAL_PCTL_PARK_MS) :
                    !pw_pal_offload_quiesce(udata, PW_PAL_PCTL_PARK_MS)) {
        pw_log_warn("%s: the PAL writes did not stop for the pause", pw_pal_node_name(udata));
        rc = -ETIMEDOUT;
    } else {
        pw_pal_ctl_begin(w, "pal_stream_pause");
        rc = pal_stream_pause(a->handle);
        pw_pal_ctl_end(w, rc);
    }

    pthread_mutex_lock(&udata->stream_lock);
    if (w != NULL)
        pw_pal_io_unref(w);
    if (!pw_pal_helper_current(a)) {
        *gone = true;
        return rc;
    }
    udata->ctl_helpers--;
    if (rc == 0) {
        udata->pal_paused = true;
        pw_log_info("%s: PAL stream paused after %u ms", pw_pal_node_name(udata),
                    (uint32_t)((pw_pal_now_ns() - t0) / 1000000ull));
    } else if (rc == -ETIMEDOUT) {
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
    uint64_t t0 = pw_pal_now_ns();
    int rc;

    *gone = false;
    udata->ctl_helpers++;
    pthread_mutex_unlock(&udata->stream_lock);

    pw_pal_ctl_begin(w, "pal_stream_resume");
    rc = pal_stream_resume(a->handle);
    pw_pal_ctl_end(w, rc);

    pthread_mutex_lock(&udata->stream_lock);
    if (w != NULL && (rc != 0 || !pw_pal_helper_current(a)))
        pw_pal_io_unref(w);
    if (!pw_pal_helper_current(a)) {
        *gone = true;
        return rc;
    }
    udata->ctl_helpers--;
    if (rc != 0) {
        pw_log_error("%s: pal_stream_resume failed: %d, closing the stream and not pausing it again",
                     pw_pal_node_name(udata), rc);
        udata->no_pal_pause = true;
        return rc;
    }
    udata->pal_paused = false;
    if (w != NULL) {
        pw_pal_io_unpark(w);
        pw_pal_io_unref(w);
    } else {
        __atomic_store_n(&udata->stream_ready, true, __ATOMIC_SEQ_CST);
    }
    pw_log_info("%s: PAL stream resumed after %u ms", pw_pal_node_name(udata),
                (uint32_t)((pw_pal_now_ns() - t0) / 1000000ull));
    return 0;
}

/*
 * A Flush command: what is queued is dropped, and where PAL supports it what the DSP
 * holds.  PAL flushes a paused stream only, so a running stream is paused and left
 * for the next step of the thread to resume.  Where PAL does not flush (low latency)
 * the queue is dropped and the stream goes on.
 */
static int pw_pal_pctl_flush_locked(const struct pw_pal_helper_arg *a, bool *gone)
{
    struct pw_userdata *udata = a->udata;
    const bool was_paused = udata->pal_paused;
    const bool pal_flush = udata->pause_enabled && !udata->no_pal_pause && pw_pal_flush_supported(udata);
    struct pw_pal_io *w = pw_pal_io_get_locked(udata);
    uint32_t dropped = 0;
    bool paused_here = false;
    int rc = 0, frc = 0;

    *gone = false;
    udata->flush_req = false;
    if (w == NULL && !was_paused)
        __atomic_store_n(&udata->stream_ready, false, __ATOMIC_SEQ_CST);
    udata->ctl_helpers++;
    pthread_mutex_unlock(&udata->stream_lock);

    if (!was_paused && (w != NULL ? !pw_pal_io_park(w, PW_PAL_PCTL_PARK_MS) :
                                    !pw_pal_offload_quiesce(udata, PW_PAL_PCTL_PARK_MS))) {
        pw_log_warn("%s: the PAL writes did not stop for the flush", pw_pal_node_name(udata));
        rc = -ETIMEDOUT;
    } else {
        if (w != NULL)
            dropped = pw_pal_io_discard(w);
        if (pal_flush) {
            if (!was_paused) {
                pw_pal_ctl_begin(w, "pal_stream_pause");
                rc = pal_stream_pause(a->handle);
                pw_pal_ctl_end(w, rc);
                paused_here = rc == 0;
            }
            if (rc == 0) {
                pw_pal_ctl_begin(w, "pal_stream_flush");
                frc = pal_stream_flush(a->handle);
                pw_pal_ctl_end(w, frc);
            }
        }
    }

    pthread_mutex_lock(&udata->stream_lock);
    if (!pw_pal_helper_current(a)) {
        if (w != NULL)
            pw_pal_io_unref(w);
        *gone = true;
        return rc;
    }
    udata->ctl_helpers--;
    if (paused_here)
        udata->pal_paused = true;
    if (rc == -ETIMEDOUT) {
        pw_log_error("%s: could not pause the PAL stream for the flush, closing it", pw_pal_node_name(udata));
    } else if (rc != 0) {
        pw_log_error("%s: pal_stream_pause for the flush failed: %d, closing the stream and not pausing it again",
                     pw_pal_node_name(udata), rc);
        udata->no_pal_pause = true;
    } else {
        pw_log_info("%s: flush: dropped %u ms of queued audio%s%s", pw_pal_node_name(udata),
                    w != NULL && w->rate && w->frame_size ?
                        (uint32_t)((uint64_t)dropped / w->frame_size * 1000 / w->rate) : 0,
                    pal_flush ? (frc ? ", pal_stream_flush failed" : ", pal_stream_flush done") : "",
                    pal_flush || was_paused ? "" : " (PAL does not flush this stream type)");
        if (frc)
            pw_log_warn("%s: pal_stream_flush failed: %d", pw_pal_node_name(udata), frc);
        if (!udata->pal_paused) {
            /* nothing was paused: the node goes on */
            if (w != NULL)
                pw_pal_io_unpark(w);
            else
                __atomic_store_n(&udata->stream_ready, true, __ATOMIC_SEQ_CST);
        }
    }
    if (w != NULL)
        pw_pal_io_unref(w);
    return rc;
}

/*
 * A Drain command: the audio that was handed over is played to its end.  A PCM
 * writer plays out its queue (PAL's drain does nothing for PCM); an offload stream
 * is drained by PAL, partially, which keeps the decoder state.  A paused stream has
 * nothing to play out.
 */
static int pw_pal_pctl_drain_locked(const struct pw_pal_helper_arg *a, bool *gone)
{
    struct pw_userdata *udata = a->udata;
    struct pw_pal_io *w;
    uint64_t t0 = pw_pal_now_ns();
    int rc = 0;

    *gone = false;
    udata->drain_req = false;
    if (udata->want_paused || udata->pal_paused) {
        pw_log_info("%s: drain: the stream is paused, nothing to play out", pw_pal_node_name(udata));
        return 0;
    }
    w = pw_pal_io_get_locked(udata);
    udata->ctl_helpers++;
    pthread_mutex_unlock(&udata->stream_lock);

    if (w != NULL) {
        if (!pw_pal_io_drain(w))
            rc = -ETIMEDOUT;
    } else {
        pw_pal_ctl_begin(w, "pal_stream_drain");
        rc = pal_stream_drain(a->handle, PAL_DRAIN_PARTIAL);
        pw_pal_ctl_end(w, rc);
    }

    pthread_mutex_lock(&udata->stream_lock);
    if (w != NULL)
        pw_pal_io_unref(w);
    if (!pw_pal_helper_current(a)) {
        *gone = true;
        return 0;
    }
    udata->ctl_helpers--;
    /* a drain that fails is no reason to close the stream */
    if (rc != 0)
        pw_log_warn("%s: drain failed: %d", pw_pal_node_name(udata), rc);
    else
        pw_log_info("%s: drain: done after %u ms", pw_pal_node_name(udata),
                    (uint32_t)((pw_pal_now_ns() - t0) / 1000000ull));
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
        /*
         * Order: pause, flush of the paused stream, resume, a route change that was only
         * recorded in switch_pending (while paused, while an offload flush had stream_ready
         * cleared, or after a cork and uncork that paused nothing), then a drain.  A switcher
         * thread that is running applies the route itself.
         */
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

        if (act == PW_PAL_PCTL_SWITCH) {
            udata->switch_pending = false;
            rc = pw_pal_switch_devices_locked(a, &gone);
            if (gone)
                break;
            if (rc != 0) {
                /* the stream stays open on the devices it had: the card is told, nothing is closed */
                reset_n = udata->active_no_of_devices;
                memcpy(reset_ids, udata->active_device_id, sizeof(reset_ids));
            }
            continue;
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
    free(a);
    __atomic_sub_fetch(&pw_pal_pending_ctl, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

/* caller holds stream_lock, the stream is open: start the control thread unless it runs */
static int pw_pal_start_pctl_locked(struct pw_userdata *udata)
{
    struct pw_pal_helper_arg *a;
    pthread_t t;

    if (udata->pctl_running)
        return 0;
    a = calloc(1, sizeof(*a));
    if (a == NULL)
        return -ENOMEM;
    a->udata = udata;
    a->handle = udata->stream_handle;
    a->gen = udata->open_gen;
    udata->pctl_running = true;
    __atomic_add_fetch(&pw_pal_pending_ctl, 1, __ATOMIC_SEQ_CST);
    if (pthread_create(&t, NULL, pw_pal_pctl_thread, a) != 0) {
        __atomic_sub_fetch(&pw_pal_pending_ctl, 1, __ATOMIC_SEQ_CST);
        udata->pctl_running = false;
        free(a);
        pw_log_error("could not create the pause/resume thread");
        return -EAGAIN;
    }
    pthread_detach(t);
    return 0;
}

/*
 * The node left STREAMING.  Main loop.  True: the PAL stream stays open and a
 * control thread pauses it.  False: it cannot be paused (a source, a stream
 * that is still starting, the pause is off or failed before) and the caller
 * closes it.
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
 * The node entered STREAMING.  Main loop.  True: it has an open PAL playback
 * stream, which a control thread resumes if it was paused; nothing is left to
 * start.  False: no stream, the caller starts one.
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
    if (udata->stream_handle == NULL || !udata->stream_ready) {
        pw_log_debug("%s: %s command without a started PAL stream", pw_pal_node_name(udata),
                     id == SPA_NODE_COMMAND_Flush ? "Flush" : "Drain");
    } else {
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
    uint64_t t_start, t_end;
    bool current, gone;
    int rc;

    pthread_mutex_lock(&udata->stream_lock);
    current = pw_pal_helper_current(a);
    if (current) {
        udata->ctl_helpers++;
        io = pw_pal_io_get_locked(udata);
    }
    pthread_mutex_unlock(&udata->stream_lock);
    if (!current) {
        pw_log_info("starter thread: the stream was closed before it could be started");
        goto out;
    }

    if (!pw_pal_wait_closers(udata, a)) {
        /* forget_stream_locked() reset ctl_helpers with the stream */
        pw_log_info("starter thread: the stream was closed while it waited to start");
        if (io != NULL)
            pw_pal_io_unref(io);
        goto out;
    }
    pw_log_info("starter thread: calling pal_stream_start");
    t_start = pw_pal_now_ns();
    pw_pal_ctl_begin(io, "pal_stream_start");
    rc = pal_stream_start(a->handle);
    t_end = pw_pal_now_ns();
    pw_pal_ctl_end(io, rc);
    if (io != NULL && io->kpi != NULL) {
        io->kpi->tl.start_b = t_start;
        io->kpi->tl.start_e = t_end;
    } else if (pw_pal_kpi_on) {
        /* a stream without I/O thread (compressed offload): the call is all there is to see */
        pw_pal_kpi_api(pw_pal_node_name(udata), a->gen, "pal_stream_start", t_start, t_end, rc);
    }
    if (io != NULL)
        pw_pal_io_unref(io);
    if (rc == 0)
        pw_log_info("starter thread: pal_stream_start returned after %u ms",
                    (uint32_t)((t_end - t_start) / 1000000ull));
    if (rc == 0)
        rc = pw_pal_set_aac_decoder_config(udata);

    pthread_mutex_lock(&udata->stream_lock);
    current = pw_pal_helper_current(a);
    if (current)
        udata->ctl_helpers--;
    if (rc != 0) {
        pw_log_error("starter thread: PAL stream startup failed %d", rc);
        pthread_mutex_unlock(&udata->stream_lock);
        if (current)
            close_pal_stream(udata);
        goto out;
    }

    /*
     * A route may have changed while pal_stream_start() ran: apply it before the stream
     * is declared ready.  stream_ready is set in the same locked section that finds
     * nothing left to switch, so a switch is either seen here or applied by the switcher.
     */
    if (!current) {
        pthread_mutex_unlock(&udata->stream_lock);
        pw_log_info("starter thread: the stream was closed while it was starting");
        goto out;
    }
    /*
     * A volume that differs from PAL's default (1.0) and was saved while the
     * node was idle or the stream was starting.  No volume is sent otherwise.
     */
    pw_pal_apply_volume_locked(udata, true);
    pw_log_debug("starter thread: PAL stream started and configured");
    udata->switch_pending = false;
    rc = pw_pal_switch_devices_locked(a, &gone);
    if (gone) {
        pthread_mutex_unlock(&udata->stream_lock);
        pw_log_info("starter thread: the stream was closed while it was starting");
        goto out;
    }
    if (rc != 0) {
        reset_n = udata->active_no_of_devices;
        memcpy(reset_ids, udata->active_device_id, sizeof(reset_ids));
    }
    /* volume set must happen after stream is started */
    __sync_synchronize();
    udata->stream_ready = true;
    {
        const uint32_t lost = __atomic_exchange_n(&udata->start_dropped, 0, __ATOMIC_RELAXED);
        const uint32_t rate = udata->stream_attributes ?
                udata->stream_attributes->out_media_config.sample_rate : 0;

        if (lost && rate)
            pw_log_info("playback: %u ms of audio arrived while PAL was starting and was not played",
                        (uint32_t)((uint64_t)lost * 1000 / rate));
    }
    pthread_mutex_unlock(&udata->stream_lock);

    if (reset_n)
        pw_pal_card_node_devices_reset(pw_context_get_main_loop(udata->context),
                udata->card_binding, reset_ids, reset_n);
out:
    free(a);
    /* the last use of the node: the destroy of the node may go on now */
    __atomic_sub_fetch(&pw_pal_pending_ctl, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

/*
 * The device switcher applies a route change to a started stream.  The main loop only
 * records the wanted devices and starts this thread, one at a time.  A switch that
 * fails is reported to the card like the starter's, with the devices the stream
 * stays on.
 */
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
    free(a);
    __atomic_sub_fetch(&pw_pal_pending_ctl, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

/*
 * Caller holds stream_lock; the stream is open and started.  Starts the device
 * switcher unless one runs, which then also applies this change when its PAL
 * call returns.  Without a thread the switch is made here, on the main loop.
 */
static int pw_pal_start_switcher_locked(struct pw_userdata *udata)
{
    struct pw_pal_helper_arg *a;
    pthread_t t;

    if (udata->switcher_running)
        return 0;
    a = calloc(1, sizeof(*a));
    if (a != NULL) {
        a->udata = udata;
        a->handle = udata->stream_handle;
        a->gen = udata->open_gen;
        udata->switcher_running = true;
        __atomic_add_fetch(&pw_pal_pending_ctl, 1, __ATOMIC_SEQ_CST);
        if (pthread_create(&t, NULL, pw_pal_switcher_thread, a) == 0) {
            pthread_detach(t);
            return 0;
        }
        __atomic_sub_fetch(&pw_pal_pending_ctl, 1, __ATOMIC_SEQ_CST);
        udata->switcher_running = false;
        free(a);
    }
    pw_log_warn("no thread for the device switch, switching on the main loop");
    return pw_pal_apply_devices_locked(udata) ? -EIO : 0;
}

static void pw_pal_destroy_stream(void *d)
{
    struct pw_userdata *udata = d;

    spa_hook_remove(&udata->stream_listener);
    udata->stream = NULL;
    udata->buf_io = NULL;
    /*
     * pw_stream_new() gave the stream ownership of stream_props and the stream
     * frees them as it goes away.  Forget them here, or pw_pal_userdata_destroy()
     * frees them a second time and PipeWire aborts when it stops.
     */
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
    if (pw_pal_kpi_on) {
        /* PAL tells of WRITE_READY, DRAIN_READY, READ_DONE, ERROR ...: the PCM path does not wait for them */
        const uint32_t n = __atomic_add_fetch(&udata->kpi_pal_events, 1, __ATOMIC_RELAXED);

        if (n <= 32 || n % 1024 == 0)
            pw_pal_kpi_log("evt node=%s n=%u event_id=0x%x size=%u t_ns=%" PRIu64, pw_pal_node_name(udata), n,
                           event_id, event_size, pw_pal_kpi_now());
    }

    return 0;
}
/*
 * The gain PAL applies: 0.0 is silence, 1.0 no attenuation.  Sent as the PulseAudio
 * plugin does: one value, the loudest of the channel volumes.  Props are linear
 * amplitudes.  PAL cannot amplify, so anything above 1.0 is limited.
 */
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
 * Send the volume of the node to the started PAL stream.  The caller holds
 * stream_lock.  at_start: the starter or the start of a source has just returned
 * from pal_stream_start(); otherwise stream_ready is set.  Nothing is sent when no
 * volume was set.  A new stream is at full volume, so at_start also sends nothing for
 * gain 1.0 and not muted; a volume set while the stream runs is always sent, also 1.0.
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

/*
 * Take volume, mute and channelVolumes out of a Props object and keep them; what it
 * does not mention stays.  Caller holds stream_lock.  True when something was set.
 */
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
 * Publish the volume of a sink or source node as the Props of its pw_stream so that
 * the graph can read it back: with node.features.audio.no-dsp there is no audioconvert
 * in front of the node to hold it, and wpctl reads 0.00 and set-volume writes
 * nothing.  What is written comes back through param_changed to pw_pal_volume_set().
 * Main loop only (pw_stream_update_params()), without stream_lock.
 *
 * Not called from the param_changed that delivers a Props write: the adapter is still
 * handing that write on to its audioconvert, and publishing from inside it left the
 * convert node at its old volume for the first write.  pw_pal_volume_props_request()
 * defers it to the next turn of the main loop, which also folds a burst into one.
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

/*
 * A volume was set on a sink or a source node: keep it for the next stream
 * and, when a stream is running, hand it to PAL for that stream.  Returns 0 or
 * the PAL error of a stream that is running.  The Voice UI node is left out:
 * it is a keyword detection stream and PAL has no volume for it.
 */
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

#define SVA_LAB_READ_CHUNK 4096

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
    udata->ctl_helpers = 0;
    udata->switcher_running = false;
    udata->want_paused = false;
    udata->pal_paused = false;
    udata->flush_req = false;
    udata->drain_req = false;
    udata->pctl_running = false;
}

/*
 * Close the open PAL stream; caller holds stream_lock.  The stream is gone for
 * the plugin when this returns 0: a closer thread stops and closes it.
 */
static int pw_pal_close_stream_locked(struct pw_userdata *udata)
{
    struct pw_pal_io *w = NULL;
    uint64_t t_k0, t_k1;
    int rc = -1, rc_k;

    if (udata->stream_handle) {
        pw_log_debug("closing PAL stream handle=%p offload=%d",
                udata->stream_handle, udata->is_offload);
        udata->pal_ready = false;
        udata->pal_wait_logged = false;

        if (udata->isplayback && !udata->stream_ready) {
            /* starter thread still running inside pal_stream_start.
             * Signal it to skip volume and exit quickly, then
             * pal_stream_stop below will unblock it. */
            udata->stop_requested = true;
            __sync_synchronize();
            pw_log_info("playback: stop requested while starter thread running");
        }
        /*
         * No PAL write or read may be in flight when the stream is stopped and closed, and
         * none may hold the main loop: ask the I/O thread to stop here and let a closer
         * thread wait for it, then stop and close.
         */
        if (udata->io) {
            w = udata->io;

            __atomic_store_n(&udata->io, NULL, __ATOMIC_SEQ_CST);
            /* a process() that took the pointer before is only copying a buffer */
            while (__atomic_load_n(&udata->io_users, __ATOMIC_SEQ_CST) > 0)
                usleep(100);
            pw_pal_io_request_stop(w);
        }
        rc = pw_pal_close_in_background(w, udata->stream_handle, udata->active_device_id,
                                        udata->active_no_of_devices,
                                        udata->stream_attributes->type,
                                        udata->stream_attributes->direction,
                                        pw_pal_node_name(udata), udata->open_gen);
        if (rc == 0) {
            pw_pal_forget_stream_locked(udata);
            return 0;
        }
        /* no thread: wait here */
        pw_log_error("could not close the stream in the background (%d), waiting", rc);
        if (w)
            pw_pal_io_reap(w);
        t_k0 = pw_pal_now_ns();
        rc = rc_k = pal_stream_stop(udata->stream_handle);
        if (rc) {
            pw_log_error("pal_stream_stop failed for %p error %d", udata->stream_handle, rc);
        }
        t_k1 = pw_pal_now_ns();
        rc = pal_stream_close(udata->stream_handle);
        if (rc)
            pw_log_error("could not close sink handle %p, error %d", udata->stream_handle, rc);
        if (pw_pal_kpi_on) {
            pw_pal_kpi_api(pw_pal_node_name(udata), udata->open_gen, "pal_stream_stop", t_k0, t_k1, rc_k);
            pw_pal_kpi_api(pw_pal_node_name(udata), udata->open_gen, "pal_stream_close", t_k1,
                           pw_pal_now_ns(), rc);
            pw_pal_kpi_stream_closed();
        }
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
 * PCM format of the client, as PAL wants it.  The nodes offer these formats so that
 * the client's adapter has nothing to convert and the PAL stream is opened with the
 * negotiated values; rate conversion and channel mixing happen in the DSP graph.
 * PAL has no float format, so a float client's adapter converts to an integer one,
 * leaving rate and channels alone.
 */
#define PW_PAL_MAX_PCM_CHANNELS 8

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

/*
 * Channel map for the negotiated format: the client's positions when PAL knows all of
 * them, otherwise the usual layout for that channel count.
 */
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
 * What the node offers its peer.  Every field the configuration did not pin is a
 * choice; the first value is the preferred one.  A sink is the input port and the
 * client's adapter offers its format first, so plain choices match it.
 *
 * A source is the output port: PipeWire fixates its offer to the first value of every
 * choice and tries that against the client, whose adapter would then convert.  The
 * choices of a source are therefore marked SPA_POD_PROP_FLAG_DONT_FIXATE.  Such an
 * offer has nothing fixed, and WirePlumber would put an empty Format on the idle node,
 * which the first client refuses; a fixed default (pw_pal_build_pcm_default_format) is
 * offered last and PipeWire falls back to it only when the client matches nothing else.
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

/*
 * Fill the PAL media config from the negotiated format and size the buffers for it.
 * Caller holds stream_lock and calls this right before pal_stream_open(), so the
 * stream is opened with the format that is current, whichever thread opens it.
 */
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
    uint64_t t_open0 = 0, t_open1 = 0, t_buf1 = 0;

    /* the stream of the same PAL type that this node closed is still going: pw_pal_start_event() calls again */
    if (pw_pal_start_deferred(udata))
        return;

    /*
     * Open with the devices of the current route.  Under the lock so that a
     * route change sees either no stream (and only records the devices) or a
     * stream that is marked as starting (and defers the switch).
     */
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
    t_open0 = pw_pal_now_ns();
    rc = pal_stream_open(udata->stream_attributes, udata->no_of_devices, udata->pal_device,
         0, NULL, pa_pal_out_cb, (uint64_t)udata, &udata->stream_handle);
    t_open1 = pw_pal_now_ns();

    if (rc) {
        udata->stream_handle = NULL;
        pthread_mutex_unlock(&udata->stream_lock);
        pw_log_error("Could not open output stream %d", rc);
        if (pw_pal_kpi_on)
            pw_pal_kpi_api(pw_pal_node_name(udata), udata->open_gen + 1, "pal_stream_open", t_open0, t_open1, rc);
        goto exit;
    }
    udata->active_no_of_devices = udata->no_of_devices;
    memcpy(udata->active_device_id, udata->pal_device_id, sizeof(udata->active_device_id));
    udata->switch_pending = false;
    udata->ctl_helpers = 0;
    udata->switcher_running = false;
    udata->want_paused = false;
    udata->pal_paused = false;
    udata->flush_req = false;
    udata->drain_req = false;
    udata->pctl_running = false;
    open_gen = ++udata->open_gen;
    open_handle = udata->stream_handle;
    if (pw_pal_kpi_on) {
        /* the node's timeline of this stream starts here; STREAMING and the first process() are already in it */
        udata->kpi_tl.open_b = t_open0;
        udata->kpi_tl.open_e = t_open1;
        udata->kpi_tl.setbuf_e = udata->kpi_tl.start_b = udata->kpi_tl.start_e = 0;
        udata->kpi_others = pw_pal_kpi_stream_opened();
        udata->kpi_idle_ms = pw_pal_kpi_idle_ms(t_open0);
        udata->kpi_gseq = pw_pal_kpi_next_gseq();
    }
    {
        const struct pal_media_config *mc = udata->isplayback ?
                &udata->stream_attributes->out_media_config :
                &udata->stream_attributes->in_media_config;

        pw_log_info("%s: pal_stream_open: stream type %d, %u device(s), first PAL device id %u, "
                "%u Hz, %u channel(s), %u bit (PAL format 0x%x)",
                udata->stream_props ? pw_properties_get(udata->stream_props, PW_KEY_NODE_NAME) : "",
                (int)udata->stream_attributes->type, udata->no_of_devices,
                udata->pal_device_id[0], mc->sample_rate, (unsigned)mc->ch_info.channels,
                mc->bit_width, (unsigned)mc->aud_fmt_id);
    }
    /* a volume set from now on waits for pal_stream_start() to return */
    udata->stream_ready = false;
    __atomic_store_n(&udata->start_dropped, 0, __ATOMIC_RELAXED);
    if (udata->isplayback)
        udata->stop_requested = false;
    pthread_mutex_unlock(&udata->stream_lock);
    if (pw_pal_kpi_on)
        pw_pal_kpi_api(pw_pal_node_name(udata), open_gen, "pal_stream_open", t_open0, t_open1, 0);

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

    t_buf1 = pw_pal_now_ns();
    rc = pal_stream_set_buffer_size(udata->stream_handle, &in_buf_cfg, &out_buf_cfg);
    if (pw_pal_kpi_on) {
        udata->kpi_tl.setbuf_e = pw_pal_now_ns();
        pw_pal_kpi_api(pw_pal_node_name(udata), open_gen, "pal_stream_set_buffer_size", t_buf1,
                       udata->kpi_tl.setbuf_e, rc);
    }
    if(rc) {
        pw_log_error("pal_stream_set_buffer_size failed\n");
        goto cleanup;
    }
    if (!udata->isplayback) {
        /* capture: start synchronously then launch reader thread */
        uint64_t t_start;

        pw_pal_wait_closers(udata, NULL);
        t_start = pw_pal_now_ns();
        rc = pal_stream_start(udata->stream_handle);
        if (pw_pal_kpi_on) {
            udata->kpi_tl.start_b = t_start;
            udata->kpi_tl.start_e = pw_pal_now_ns();
            pw_pal_kpi_api(pw_pal_node_name(udata), open_gen, "pal_stream_start", t_start,
                           udata->kpi_tl.start_e, rc);
        }
        if (rc) {
            pw_log_error("pal_stream_start failed, error %d\n", rc);
            goto cleanup;
        }
        pw_log_info("capture: pal_stream_start returned after %u ms",
                (uint32_t)((pw_pal_now_ns() - t_start) / 1000000ull));
        /*
         * Same as the starter thread of a playback stream: a volume saved
         * while the node was idle is sent now, and a volume set from here on
         * goes straight to PAL.
         */
        pthread_mutex_lock(&udata->stream_lock);
        pw_pal_apply_volume_locked(udata, true);
        __sync_synchronize();
        udata->stream_ready = true;
        pthread_mutex_unlock(&udata->stream_lock);
    } else {
        /*
         * PCM playback: the writer thread does the blocking pal_stream_write()
         * calls.  It idles until process() queues data, which it does only
         * once the stream is ready.
         */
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
        sa = calloc(1, sizeof(*sa));
        if (!sa) {
            rc = -ENOMEM;
            goto cleanup;
        }
        sa->udata = udata;
        sa->handle = open_handle;
        sa->gen = open_gen;
        __atomic_add_fetch(&pw_pal_pending_ctl, 1, __ATOMIC_SEQ_CST);
        if (pthread_create(&udata->starter_thread, NULL,
                           pw_pal_starter_thread, sa) != 0) {
            __atomic_sub_fetch(&pw_pal_pending_ctl, 1, __ATOMIC_SEQ_CST);
            free(sa);
            pw_log_error("could not create the starter thread");
            rc = -EAGAIN;
            goto cleanup;
        }
        /* detach: thread cleans itself up, we never join on main thread */
        pthread_detach(udata->starter_thread);
        pw_log_info("playback starter thread launched (detached)");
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
 * Main loop: the last close of this node's PAL stream type and direction has finished (pw_pal_wake_deferred_starts_locked()),
 * so the open that was deferred (pw_pal_start_deferred()) goes ahead.  A node that left STREAMING meanwhile is not started:
 * its next Start asks again.  A stream that another start has opened meanwhile is left alone by pw_pal_stream_start().
 */
static void pw_pal_start_event(void *data, uint64_t count)
{
    struct pw_userdata *udata = data;
    const char *error;

    if (pw_stream_get_state(udata->stream, &error) != PW_STREAM_STATE_STREAMING ||
        udata->stream_handle != NULL)
        return;
    pw_log_info("pal_stream_open goes ahead: the PAL stream of the same type that was closing is gone, %u ms after "
                "the open was deferred", (uint32_t)((pw_pal_now_ns() - udata->start_deferred_ns) / 1000000ull));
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
        if (pw_pal_kpi_on && !udata->is_sva && udata->stream_handle == NULL) {
            /* the timeline of the stream that this opens: the request is now */
            __atomic_store_n(&udata->kpi_tl.first_cb, 0, __ATOMIC_RELAXED);
            udata->kpi_tl.streaming = pw_pal_kpi_now();
        }
        /* a paused stream is resumed; without an open stream a new one is started */
        if (!udata->is_sva && !pw_pal_resume_stream(udata)) {
            pw_pal_stream_start(udata);
        }
        break;
    default:
        break;
    }
}

static void pw_pal_process_stream_body(void *d)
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

        /*
         * A cycle carries as many frames as the graph asks of the stream, in
         * the stream's rate.  The first buffer of a stream is the exception:
         * it is silence that spans the whole link buffer (8192 frames) while
         * the graph cycles at 1024, and writing it to PAL would put 170 ms of
         * silence in front of the first real audio.
         */
        if (!udata->is_offload && udata->frame_size > 0) {
            struct pw_time tm;

            pw_stream_get_time_n(udata->stream, &tm, sizeof(tm));
            if (tm.size > 0 && size / udata->frame_size > tm.size)
                size = tm.size * udata->frame_size;
        }

        /* wait until pal_stream_start has returned in the starter thread */
        if (!udata->stream_ready) {
            /* stream not ready yet: this audio has nowhere to go, count it */
            if (!udata->is_offload && udata->frame_size > 0)
                __atomic_add_fetch(&udata->start_dropped, size / udata->frame_size, __ATOMIC_RELAXED);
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
                if (udata->frame_size > 0)
                    __atomic_add_fetch(&udata->start_dropped, size / udata->frame_size, __ATOMIC_RELAXED);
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
            
            /*
             * A pause of the stream (stream_ready false) waits for the writes that are
             * past this point (wr_users), and no new one starts: a write into a paused
             * PAL stream blocks with PAL's stream mutex held.
             */
            __atomic_add_fetch(&udata->wr_users, 1, __ATOMIC_SEQ_CST);
            if (!__atomic_load_n(&udata->stream_ready, __ATOMIC_SEQ_CST)) {
                __atomic_sub_fetch(&udata->wr_users, 1, __ATOMIC_SEQ_CST);
                pw_stream_queue_buffer(udata->stream, buf);
                return;
            }
            rc = pal_stream_write(udata->stream_handle, &pal_buf);
            __atomic_sub_fetch(&udata->wr_users, 1, __ATOMIC_SEQ_CST);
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

/*
 * process() with the KPI measurement: the body is timed from outside so that none of its
 * returns is missed.  The stream's own time report from before the call has the start of
 * the graph cycle, which the call's start is compared with.
 */
static void pw_pal_process_stream(void *d)
{
    struct pw_userdata *udata = d;
    struct pw_time tm;
    struct pw_pal_io *w;
    uint64_t t0, t1;
    uint32_t dropped0;

    if (SPA_LIKELY(!pw_pal_kpi_on)) {
        pw_pal_process_stream_body(d);
        return;
    }
    memset(&tm, 0, sizeof(tm));
    pw_stream_get_time_n(udata->stream, &tm, sizeof(tm));
    dropped0 = __atomic_load_n(&udata->start_dropped, __ATOMIC_RELAXED);
    t0 = pw_pal_kpi_now();
    if (__atomic_load_n(&udata->kpi_tl.first_cb, __ATOMIC_RELAXED) == 0)
        __atomic_store_n(&udata->kpi_tl.first_cb, t0, __ATOMIC_RELAXED);
    pw_pal_process_stream_body(d);
    t1 = pw_pal_kpi_now();

    __atomic_add_fetch(&udata->io_users, 1, __ATOMIC_SEQ_CST);
    w = __atomic_load_n(&udata->io, __ATOMIC_SEQ_CST);
    if (w != NULL && w->kpi != NULL) {
        const uint32_t dropped = __atomic_load_n(&udata->start_dropped, __ATOMIC_RELAXED);

        /* the stream's own copy of the timeline was taken when its I/O thread started, perhaps before the first cycle */
        if (__atomic_load_n(&w->kpi->tl.first_cb, __ATOMIC_RELAXED) == 0)
            __atomic_store_n(&w->kpi->tl.first_cb, __atomic_load_n(&udata->kpi_tl.first_cb, __ATOMIC_RELAXED),
                             __ATOMIC_RELAXED);
        pw_pal_kpi_cb(w->kpi, t0, t1, &tm);
        if (dropped != dropped0) {
            /* audio that came before pal_stream_start() returned: it had nowhere to go */
            pw_pal_kpi_inc(&w->kpi->cb_notready, 1);
            pw_pal_kpi_inc(&w->kpi->cb_notready_frames, dropped - dropped0);
        }
    }
    __atomic_sub_fetch(&udata->io_users, 1, __ATOMIC_SEQ_CST);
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
            /*
             * The offer's choices are not fixated (see
             * pw_pal_build_pcm_enum_format), so the format that
             * WirePlumber puts on an idle node has nothing in it.  The
             * real format arrives with the link.
             */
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
 * A capture node must not start a link with a buffer id left in its IO area.
 *
 * A pw_stream that produces data gets a buffer back when the consumer sets
 * io->buffer_id with NEED_DATA.  When a link goes away the stream clears the id only
 * if the area still says HAVE_DATA, so a consumer that has just returned its last
 * buffer leaves NEED_DATA and the id behind.  The next link returns that stale id
 * too: one buffer is queued twice, process() gets it twice in a row and overwrites
 * the block the consumer is still reading (every (buffers + 1)th block of a recording
 * is a copy of the one before).  Nothing has been returned when the buffers are set
 * up, so an id that is not data on its way is stale: it is cleared when the area is
 * handed over and again when the buffers arrive.  Written only here, in the main
 * loop, while the node is not running.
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

    /*
     * pw_stream_connect() replaces all params of the stream, so the volume
     * Props can only be published after it.
     */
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
    /*
     * A stream that was stuck in a write is closed by a background thread; PAL
     * callbacks of it may still carry this node's pointer until it is closed.
     */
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
    /*
     * Give the pal_init() reference back now that this node has no PAL stream left.  The
     * last reference makes PAL stop and join its own threads (ResourceManager::deinit).
     */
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
/*
 * The PulseAudio plugin gives a sink a fixed latency of one buffer of its type: 5 ms
 * for low latency, 20 ms for deep buffer.  PipeWire's equivalent is node.latency,
 * which the graph follows; a configured node.latency stays as it is.
 */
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
 * Card callbacks.  They run on the main loop.
 *
 * The route decides which PAL devices a node uses.  It never decides the PAL
 * stream type: that is fixed in stream_attributes when the stream is opened
 * and comes from media.role / stream.props, not from the route.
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
    /*
     * pal_stream_set_device() waits for the write or read PAL has in flight
     * and the I/O thread waits for it in turn, so it is not called here:
     * the main loop would stand still for as long as PAL takes.  The device
     * switcher thread makes the switch; if PAL refuses it, the card is told
     * to go back to the devices the stream runs on.
     */
    rc = pw_pal_start_switcher_locked(udata);
    if (rc)
        rc = -EIO;
out:
    pthread_mutex_unlock(&udata->stream_lock);
    return rc;
}

/*
 * pipewire-pulse sends volume and mute of a device that belongs to a card through
 * the Route param instead of the node.  They are treated like a write on the node: a
 * playback node keeps them, sets them on its PAL stream, and its own Props follow.
 * A capture node leaves the volume to PipeWire.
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

    /*
     * A volume that PAL refuses stays saved and is sent again when the stream
     * starts; the route itself was switched, so that is no reason to fail it.
     */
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
    uint64_t t_init0, t_init1;
    int res = 0;

    PW_LOG_TOPIC_INIT(log_topic);
    pw_pal_kpi_init();

    udata = calloc(1, sizeof(struct pw_userdata));
    if (udata == NULL)
        return -errno;
    udata->jack_fd = -1;
    udata->vol_master = 1.0f;
    pthread_mutex_init(&udata->stream_lock, NULL);
    if (args == NULL)
        args = "";

    props = pw_properties_new_string(args);
    if (props == NULL) {
        res = -errno;
        pw_log_error( "can't create properties: %m");
        goto error;
    }

    /*
     * A module with card.routes is the PAL card (the device that owns the
     * routes), not a PAL node.  The nodes that follow bind to it by name.
     */
    if (pw_properties_get(props, "card.routes") != NULL) {
        t_init0 = pw_pal_now_ns();
        res = agm_init();
        t_init1 = pw_pal_now_ns();
        if (res == 0)
            res = pal_init();
        if (pw_pal_kpi_on) {
            pw_pal_kpi_api("card", 0, "agm_init", t_init0, t_init1, res);
            pw_pal_kpi_api("card", 0, "pal_init", t_init1, pw_pal_now_ns(), res);
        }
        if (res != 0) {
            pw_log_error("%s: agm/pal init failed: %d", __func__, res);
            res = res < 0 ? res : -EIO;
        } else {
            /*
             * The card keeps the pal_init() reference for as long as it lives
             * and gives it back when its module is destroyed.  If it could not
             * be created the reference is still ours.
             */
            res = pw_pal_card_module_init(module, props);
            if (res < 0)
                pal_deinit();
        }
        pw_properties_free(props);
        pthread_mutex_destroy(&udata->stream_lock);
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
    t_init0 = pw_pal_now_ns();
    res = agm_init();
    t_init1 = pw_pal_now_ns();
    if (pw_pal_kpi_on)
        pw_pal_kpi_api(pw_properties_get(props, PW_KEY_NODE_NAME), 0, "agm_init", t_init0, t_init1, res);
    if (res) {
        pw_log_error("%s: agm init failed\n", __func__);
        goto error;
    }
    res = pal_init();
    if (pw_pal_kpi_on)
        pw_pal_kpi_api(pw_properties_get(props, PW_KEY_NODE_NAME), 0, "pal_init", t_init1, pw_pal_now_ns(), res);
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
        /*
         * PAL applies the volume of a playback node, and the stream's adapter would apply it
         * again as software volume (50 % would play at 25 %).  Clamping what the adapter
         * applies to unity keeps it out of the way while it goes on storing and reporting the
         * volume that was set; mute is left to it.  Capture nodes are not clamped: PAL's
         * volume is a calibration level for playback graphs, so the software volume of the
         * adapter stays as the fallback.
         */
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
                /*
                 * The target does not have this device (pw-pal-targets.conf).
                 * Not an error: the node is left out and PipeWire starts.
                 */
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
