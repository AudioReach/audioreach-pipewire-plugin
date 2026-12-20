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
#include "pw-pal-plugin.h"
#include "pw-pal-sva.h"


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
#define DEV_INPUT_DIR "/dev/input"
#define FILE_PREFIX "event"
#define PW_DEFAULT_CAPTURE_QUANTUM_FRAMES 1024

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

int close_pal_stream(struct pw_userdata *udata)
{
    int rc = -1;
    if (udata->is_sva)
        return sva_close_stream(udata);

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

    if (udata->is_sva) {
        pw_pal_sva_stream_state_changed(udata, old, state);
        return;
    }

    switch (state) {
    case PW_STREAM_STATE_ERROR:
    case PW_STREAM_STATE_UNCONNECTED:
        pw_impl_module_schedule_destroy(udata->module);
        break;
    case PW_STREAM_STATE_PAUSED:
        close_pal_stream(udata);
        break;
    case PW_STREAM_STATE_STREAMING:
        pw_pal_stream_start(udata);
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
        uint32_t max_size = buf->requested ? SPA_MIN(buf->requested * udata->frame_size, bd->maxsize) : bd->maxsize;
        uint32_t out_size = 0;

        pw_pal_sva_process(udata, bd->data, max_size, &out_size);
        size = out_size;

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
    if (rc < 0)
        pw_log_error("pw_stream_queue_buffer failed: %s", spa_strerror(rc));
}

static int pw_pal_sva_pod_value_to_string(const struct spa_pod *value, char *buf, size_t buf_size)
{
    const char *str_val;
    int32_t int_val;
    int64_t long_val;
    bool bool_val;

    if (spa_pod_get_string(value, &str_val) == 0) {
        snprintf(buf, buf_size, "%s", str_val);
        return 0;
    }
    if (spa_pod_get_bool(value, &bool_val) == 0) {
        snprintf(buf, buf_size, "%s", bool_val ? "true" : "false");
        return 0;
    }
    if (spa_pod_get_int(value, &int_val) == 0) {
        snprintf(buf, buf_size, "%d", int_val);
        return 0;
    }
    if (spa_pod_get_long(value, &long_val) == 0) {
        snprintf(buf, buf_size, "%lld", (long long)long_val);
        return 0;
    }
    return -EINVAL;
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

        SPA_POD_OBJECT_FOREACH(obj, prop) {
            if (prop->key != SPA_PROP_params)
                continue;
            const struct spa_pod *iter;
            const struct spa_pod *params_struct = &prop->value;
            if (!spa_pod_is_struct(params_struct))
                continue;
            SPA_POD_STRUCT_FOREACH(params_struct, iter) {
                const char *key;
                char val_buf[256];

                if (spa_pod_get_string(iter, &key) < 0)
                    break;
                const struct spa_pod *value = spa_pod_next(iter);
                if (!value)
                    break;
                if (pw_pal_sva_pod_value_to_string(value, val_buf, sizeof(val_buf)) == 0)
                    pw_pal_sva_set_param(udata, key, val_buf);
                iter = value;
            }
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
    if (udata->is_sva)
        pw_pal_sva_stream_drained(udata);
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
    if (udata->is_offload) {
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

    if (udata->is_sva)
        pw_pal_sva_destroy(udata);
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
        udata->info.format = SPA_AUDIO_FORMAT_S16_LE;
        udata->info.rate = SVA_SAMPLE_RATE;
        udata->info.channels = SVA_CHANNELS;
        udata->info.position[0] = SPA_AUDIO_CHANNEL_MONO;
        udata->frame_size = SVA_FRAME_SIZE_BYTES;
        if ((res = pw_pal_fill_stream_info(udata)) < 0)
            goto error;
        if ((res = pw_pal_create_stream(udata)) < 0)
            goto error;
        pw_impl_module_add_listener(module, &udata->module_listener, &pw_pal_events_module, udata);
        if ((res = pw_pal_sva_init(udata)) < 0)
            goto error;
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