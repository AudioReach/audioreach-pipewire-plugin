/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>

#include <pipewire/log.h>

#include "pw-pal-kpi.h"

PW_LOG_TOPIC_STATIC(kpi_topic, "log:pw-pal-kpi");
#define PW_LOG_TOPIC_DEFAULT kpi_topic

bool pw_pal_kpi_on;

static uint32_t kpi_interval_s = 10;
static int kpi_fd = -1;
static pthread_mutex_t kpi_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t kpi_open_streams;
static uint32_t kpi_gseq;
static uint64_t kpi_last_close_ns;

uint64_t pw_pal_kpi_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/*
 * What the measurement itself costs on this machine, so that it is known when the
 * numbers are read: a clock read, one process() worth of statistics, one I/O call's.
 * Run once at start-up, on a scratch struct, with the clock the measurements use.
 */
static void selftest(void)
{
    struct pw_pal_kpi *k = calloc(1, sizeof(*k));
    struct pw_time tm;
    const int N = 20000;
    uint64_t t0, t1, t2, t3, t4, sink = 0;
    int i;

    if (k == NULL)
        return;
    memset(&tm, 0, sizeof(tm));
    k->rate = 48000;
    k->period_frames = 240;
    k->capture = true;
    k->chunk_frames = 1024;
    k->frame_size = 8;
    k->t_first_sub_b = 1;       /* no timeline line for the scratch struct */
    t0 = pw_pal_kpi_now();
    for (i = 0; i < N; i++)
        sink += pw_pal_kpi_now();
    t1 = pw_pal_kpi_now();
    for (i = 0; i < N; i++) {
        const uint64_t a = pw_pal_kpi_now();

        tm.now = (int64_t)a - 20000;
        tm.size = 1024;
        pw_pal_kpi_cb(k, a, a + 50000 + (uint64_t)(i % 97) * 100, &tm);
    }
    t2 = pw_pal_kpi_now();
    for (i = 0; i < N; i++) {
        const uint64_t a = pw_pal_kpi_now();

        pw_pal_kpi_io_call(k, a, a + 1000000 + (uint64_t)(i % 89) * 1000, 8192, a - 100000);
    }
    t3 = pw_pal_kpi_now();
    for (i = 0; i < N; i++)
        pw_pal_kpi_hist_add(&k->fill, (uint64_t)(i % 4096));
    t4 = pw_pal_kpi_now();
    pw_pal_kpi_log("boot pid=%d mono_ns=%" PRIu64 " wall_s=%lld interval_s=%u clock_ns=%.1f cb_stats_ns=%.1f "
                   "io_stats_ns=%.1f hist_add_ns=%.1f (%" PRIu64 ")",
                   (int)getpid(), t4, (long long)time(NULL), kpi_interval_s,
                   (double)(t1 - t0) / N, (double)(t2 - t1) / N - (double)(t1 - t0) / N,
                   (double)(t3 - t2) / N - (double)(t1 - t0) / N, (double)(t4 - t3) / N, sink & 1);
    free(k);
}

/*
 * PW_PAL_KPI=1          measure
 * PW_PAL_KPI_INTERVAL   seconds between the summaries of a running stream, default 10, 0: only at the end
 * PW_PAL_KPI_FILE       append the lines here instead of the PipeWire log; the log level and the
 *                       journal's rate limit then cannot lose any
 */
void pw_pal_kpi_init(void)
{
    const char *v = getenv("PW_PAL_KPI");
    const char *f;

    if (pw_pal_kpi_on || v == NULL || v[0] == '\0' || v[0] == '0')
        return;
    PW_LOG_TOPIC_INIT(kpi_topic);
    if ((v = getenv("PW_PAL_KPI_INTERVAL")) != NULL && v[0] != '\0')
        kpi_interval_s = (uint32_t)strtoul(v, NULL, 10);
    f = getenv("PW_PAL_KPI_FILE");
    if (f != NULL && f[0] != '\0') {
        kpi_fd = open(f, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (kpi_fd < 0)
            pw_log_warn("PW_PAL_KPI_FILE %s: %m, using the PipeWire log", f);
    }
    pw_pal_kpi_on = true;
    pw_log_info("KPI measurement on: summary every %u s%s", kpi_interval_s,
                kpi_fd >= 0 ? ", lines go to PW_PAL_KPI_FILE" : "");
    selftest();
}

void pw_pal_kpi_log(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    int n;

    n = snprintf(line, sizeof(line), "KPI ");
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    if (n >= (int)sizeof(line) - 1)
        n = sizeof(line) - 2;
    if (kpi_fd >= 0) {
        line[n++] = '\n';
        /* one write() of an O_APPEND file is one line, also from several threads */
        if (write(kpi_fd, line, n) < 0)
            pw_log_info("%s", line);
    } else {
        line[n] = '\0';
        pw_log_info("%s", line);
    }
}

void pw_pal_kpi_api(const char *node, uint32_t sess, const char *call, uint64_t t0, uint64_t t1, int rc)
{
    pw_pal_kpi_log("api node=%s sess=%u call=%s t_ns=%" PRIu64 " dur_us=%.3f rc=%d",
                   node ? node : "-", sess, call, t0, (double)(t1 - t0) / 1000.0, rc);
}

uint32_t pw_pal_kpi_stream_opened(void)
{
    uint32_t n;

    pthread_mutex_lock(&kpi_lock);
    n = kpi_open_streams++;
    pthread_mutex_unlock(&kpi_lock);
    return n;
}

void pw_pal_kpi_stream_closed(void)
{
    pthread_mutex_lock(&kpi_lock);
    if (kpi_open_streams > 0)
        kpi_open_streams--;
    kpi_last_close_ns = pw_pal_kpi_now();
    pthread_mutex_unlock(&kpi_lock);
}

int64_t pw_pal_kpi_idle_ms(uint64_t now)
{
    int64_t ms;

    pthread_mutex_lock(&kpi_lock);
    ms = kpi_last_close_ns ? (int64_t)((now - kpi_last_close_ns) / 1000000ull) : -1;
    pthread_mutex_unlock(&kpi_lock);
    return ms;
}

uint32_t pw_pal_kpi_next_gseq(void)
{
    uint32_t n;

    pthread_mutex_lock(&kpi_lock);
    n = ++kpi_gseq;
    pthread_mutex_unlock(&kpi_lock);
    return n;
}

void pw_pal_kpi_session_begin(struct pw_pal_kpi *k, const char *node, bool capture, uint32_t sess,
                              uint32_t rate, uint32_t frame_size, uint32_t ring_frames,
                              uint32_t period_frames, uint32_t chunk_frames,
                              uint32_t buf_size, uint32_t buf_count, const struct pw_pal_kpi_tl *tl,
                              uint32_t others_open, int64_t idle_ms, uint32_t gseq)
{
    snprintf(k->node, sizeof(k->node), "%s", node ? node : "-");
    k->capture = capture;
    k->sess = sess;
    k->gseq = gseq;
    k->rate = rate;
    k->frame_size = frame_size;
    k->ring_frames = ring_frames;
    k->period_frames = period_frames;
    k->chunk_frames = chunk_frames;
    k->pal_buf_size = buf_size;
    k->pal_buf_count = buf_count;
    k->others_open = others_open;
    k->idle_ms = idle_ms;
    k->tl = *tl;
    k->t_begin = pw_pal_kpi_now();
    k->next_report_ns = k->t_begin + (uint64_t)kpi_interval_s * 1000000000ull;
    k->jit_min_ns = INT64_MAX;
    k->jit_max_ns = INT64_MIN;
    pw_pal_kpi_log("cfg node=%s dir=%c sess=%u gseq=%u rate=%u frame_bytes=%u ring_frames=%u "
                   "period_frames=%u chunk_frames=%u pal_buf_bytes=%u pal_buf_count=%u "
                   "others_open=%u idle_ms=%" PRId64,
                   k->node, capture ? 'c' : 'p', sess, gseq, rate, frame_size, ring_frames,
                   period_frames, chunk_frames, buf_size, buf_count, others_open, idle_ms);
}

void pw_pal_kpi_cb(struct pw_pal_kpi *k, uint64_t t0, uint64_t t1, const struct pw_time *tm)
{
    const uint64_t dur = t1 - t0;

    pw_pal_kpi_inc(&k->cb_n, 1);
    pw_pal_kpi_hist_add(&k->cb, dur);

    if (tm != NULL && tm->size > 0 && k->rate > 0) {
        /* the graph asks for tm->size frames of the stream's rate each cycle: that is the period */
        const uint64_t dl = tm->size * 1000000000ull / k->rate;

        if (k->deadline_ns != 0 && dl != k->deadline_ns)
            pw_pal_kpi_inc(&k->cb_q_changes, 1);
        __atomic_store_n(&k->deadline_ns, dl, __ATOMIC_RELAXED);
        if (dur > dl)
            pw_pal_kpi_inc(&k->cb_exec_overrun, 1);
        /*
         * tm->now is the start of the graph cycle on the same clock: the call
         * started this late, and if it ended after the period without having
         * run longer than it, the cycle was missed by being scheduled late.
         */
        if (tm->now > 0 && (int64_t)t0 >= tm->now) {
            pw_pal_kpi_hist_add(&k->wake, t0 - (uint64_t)tm->now);
            if (t1 - (uint64_t)tm->now > dl && dur <= dl)
                pw_pal_kpi_inc(&k->cb_sched_miss, 1);
        }
        /* the jitter is against the period, so only between calls of the same one */
        if (k->prev_cb_ns != 0 && k->prev_deadline_ns == dl) {
            const int64_t dt = (int64_t)(t0 - k->prev_cb_ns);

            if ((uint64_t)dt < 10 * dl) {
                const int64_t j = dt - (int64_t)dl;

                pw_pal_kpi_hist_add(&k->jit, (uint64_t)(j < 0 ? -j : j));
                if (j < k->jit_min_ns)
                    __atomic_store_n(&k->jit_min_ns, j, __ATOMIC_RELAXED);
                if (j > k->jit_max_ns)
                    __atomic_store_n(&k->jit_max_ns, j, __ATOMIC_RELAXED);
            } else {
                pw_pal_kpi_inc(&k->cb_gap, 1);
            }
        }
        k->prev_deadline_ns = dl;
    } else {
        pw_pal_kpi_inc(&k->cb_nosize, 1);
    }
    k->prev_cb_ns = t0;
}

void pw_pal_kpi_io_call(struct pw_pal_kpi *k, uint64_t t0, uint64_t t1, uint32_t n, uint64_t first_q)
{
    pw_pal_kpi_inc(&k->calls, 1);
    pw_pal_kpi_hist_add(&k->call, t1 - t0);
    if (k->t_prev_end != 0 && t0 >= k->t_prev_end) {
        const uint64_t gap = t0 - k->t_prev_end;

        pw_pal_kpi_hist_add(&k->gap, gap);
        /*
         * No PAL call for longer than all of PAL's buffers last: a sink's queue in the DSP
         * can have run dry, a source's buffers can have overflowed.  A shorter gap is not
         * a failure: the data comes in quanta, so the calls are not evenly spaced.
         */
        if (k->rate > 0) {
            const uint64_t per = k->capture ? k->chunk_frames : k->period_frames;
            const uint64_t depth = per * (k->pal_buf_count ? k->pal_buf_count : 1) * 1000000000ull / k->rate;

            if (per > 0 && gap > depth)
                pw_pal_kpi_inc(&k->gap_over_q, 1);
        }
    }
    k->t_prev_end = t1;
    if (k->capture && n < k->chunk_frames * k->frame_size)
        pw_pal_kpi_inc(&k->short_calls, 1);
    if (first_q != 0 && t0 >= first_q) {
        pw_pal_kpi_hist_add(&k->wait_q, t0 - first_q);
        pw_pal_kpi_hist_add(&k->accept_q, t1 - first_q);
    }
    if (k->t_first_sub_b == 0) {
        k->t_first_sub_b = t0;
        k->t_first_sub_e = t1;
        pw_pal_kpi_log("tl node=%s dir=%c sess=%u partial=1 streaming=%" PRIu64 " first_cb=%" PRIu64
                       " open_b=%" PRIu64 " open_e=%" PRIu64 " setbuf_e=%" PRIu64 " start_b=%" PRIu64
                       " start_e=%" PRIu64 " first_push=%" PRIu64 " first_io_b=%" PRIu64
                       " first_io_e=%" PRIu64,
                       k->node, k->capture ? 'c' : 'p', k->sess, k->tl.streaming,
                       k->tl.first_cb, k->tl.open_b, k->tl.open_e, k->tl.setbuf_e,
                       k->tl.start_b, k->tl.start_e, pw_pal_kpi_get(&k->t_first_push), t0, t1);
    }
}

static uint64_t hist_pct(const struct pw_pal_kpi_hist *h, uint64_t n, double pct)
{
    const uint64_t max = __atomic_load_n(&h->max, __ATOMIC_RELAXED);
    const uint64_t min = __atomic_load_n(&h->min, __ATOMIC_RELAXED);
    uint64_t want = (uint64_t)(pct / 100.0 * (double)n + 0.999999), seen = 0, hi;
    uint32_t i;

    if (want < 1)
        want = 1;
    for (i = 0; i < PW_PAL_KPI_BUCKETS; i++) {
        seen += __atomic_load_n(&h->b[i], __ATOMIC_RELAXED);
        if (seen >= want)
            break;
    }
    if (i >= PW_PAL_KPI_BUCKETS)
        return max;
    if (i < 64) {
        hi = i;
    } else {
        const uint32_t shift = i / 32 + 4 - 5;

        hi = ((uint64_t)(32 + i % 32) << shift) + (1ull << shift) - 1;
    }
    /* the top of the bucket is the most the value can be: never above what was seen */
    return hi > max ? max : hi < min ? min : hi;
}

static void report_hist(const struct pw_pal_kpi *k, bool final, const char *name,
                        const struct pw_pal_kpi_hist *h, const char *unit, double div)
{
    const uint64_t n = __atomic_load_n(&h->n, __ATOMIC_ACQUIRE);

    if (n == 0)
        return;
    pw_pal_kpi_log("hist node=%s dir=%c sess=%u final=%d name=%s unit=%s n=%" PRIu64
                   " avg=%.3f min=%.3f p50=%.3f p95=%.3f p99=%.3f max=%.3f",
                   k->node, k->capture ? 'c' : 'p', k->sess, final, name, unit, n,
                   (double)__atomic_load_n(&h->sum, __ATOMIC_RELAXED) / (double)n / div,
                   (double)__atomic_load_n(&h->min, __ATOMIC_RELAXED) / div,
                   (double)hist_pct(h, n, 50) / div, (double)hist_pct(h, n, 95) / div,
                   (double)hist_pct(h, n, 99) / div,
                   (double)__atomic_load_n(&h->max, __ATOMIC_RELAXED) / div);
}

static void report(struct pw_pal_kpi *k, const struct pw_pal_kpi_ioc *c, bool final, uint64_t now)
{
    const char dir = k->capture ? 'c' : 'p';
    const int64_t jmin = __atomic_load_n(&k->jit_min_ns, __ATOMIC_RELAXED);
    const int64_t jmax = __atomic_load_n(&k->jit_max_ns, __ATOMIC_RELAXED);

    pw_pal_kpi_log("cnt node=%s dir=%c sess=%u final=%d up_ms=%" PRIu64 " calls=%" PRIu64
                   " bytes=%" PRIu64 " errors=%u retried=%u slow=%u held_up=%u dropped=%u trimmed=%u "
                   "gap_over_q=%" PRIu64 " short_calls=%" PRIu64 " tsq_lost=%u padded_bytes=%u drained_bytes=%u",
                   k->node, dir, k->sess, final, (uint64_t)((now - k->t_begin) / 1000000ull),
                   pw_pal_kpi_get(&k->calls), c->bytes, c->errors, c->retried, c->slow, c->held_up,
                   c->dropped, c->trimmed, pw_pal_kpi_get(&k->gap_over_q), pw_pal_kpi_get(&k->short_calls),
                   __atomic_load_n(&k->tsq.lost, __ATOMIC_RELAXED), c->padded, c->drained);
    pw_pal_kpi_log("cbc node=%s dir=%c sess=%u final=%d cb_n=%" PRIu64 " deadline_us=%.3f exec_overrun=%" PRIu64
                   " sched_miss=%" PRIu64 " nosize=%" PRIu64 " gaps=%" PRIu64 " quantum_changes=%" PRIu64
                   " notready=%" PRIu64 " notready_frames=%" PRIu64 " prefill=%" PRIu64
                   " prefill_frames=%" PRIu64 " short_cb=%" PRIu64
                   " short_frames=%" PRIu64 " jit_min_us=%.3f jit_max_us=%.3f",
                   k->node, dir, k->sess, final, pw_pal_kpi_get(&k->cb_n),
                   (double)__atomic_load_n(&k->deadline_ns, __ATOMIC_RELAXED) / 1000.0,
                   pw_pal_kpi_get(&k->cb_exec_overrun), pw_pal_kpi_get(&k->cb_sched_miss),
                   pw_pal_kpi_get(&k->cb_nosize), pw_pal_kpi_get(&k->cb_gap),
                   pw_pal_kpi_get(&k->cb_q_changes), pw_pal_kpi_get(&k->cb_notready),
                   pw_pal_kpi_get(&k->cb_notready_frames), pw_pal_kpi_get(&k->cb_prefill),
                   pw_pal_kpi_get(&k->cb_prefill_frames), pw_pal_kpi_get(&k->cb_short),
                   pw_pal_kpi_get(&k->cb_short_frames),
                   jmin == INT64_MAX ? 0.0 : (double)jmin / 1000.0,
                   jmax == INT64_MIN ? 0.0 : (double)jmax / 1000.0);
    report_hist(k, final, "call", &k->call, "us", 1000.0);
    report_hist(k, final, "gap", &k->gap, "us", 1000.0);
    report_hist(k, final, "wait_q", &k->wait_q, "us", 1000.0);
    report_hist(k, final, "accept_q", &k->accept_q, "us", 1000.0);
    report_hist(k, final, "cb", &k->cb, "us", 1000.0);
    report_hist(k, final, "wake", &k->wake, "us", 1000.0);
    report_hist(k, final, "jitter", &k->jit, "us", 1000.0);
    report_hist(k, final, "fill", &k->fill, "frames", 1.0);
    report_hist(k, final, "age", &k->age, "us", 1000.0);
    if (final)
        pw_pal_kpi_log("tl node=%s dir=%c sess=%u partial=0 streaming=%" PRIu64 " first_cb=%" PRIu64
                       " open_b=%" PRIu64 " open_e=%" PRIu64 " setbuf_e=%" PRIu64 " start_b=%" PRIu64
                       " start_e=%" PRIu64 " first_push=%" PRIu64 " first_io_b=%" PRIu64
                       " first_io_e=%" PRIu64 " first_deliver=%" PRIu64 " end=%" PRIu64,
                       k->node, dir, k->sess, k->tl.streaming, k->tl.first_cb, k->tl.open_b,
                       k->tl.open_e, k->tl.setbuf_e, k->tl.start_b, k->tl.start_e,
                       pw_pal_kpi_get(&k->t_first_push), k->t_first_sub_b, k->t_first_sub_e,
                       pw_pal_kpi_get(&k->t_first_deliver), now);
}

void pw_pal_kpi_tick(struct pw_pal_kpi *k, const struct pw_pal_kpi_ioc *c, uint64_t now)
{
    if (kpi_interval_s == 0 || now < k->next_report_ns)
        return;
    k->next_report_ns = now + (uint64_t)kpi_interval_s * 1000000000ull;
    report(k, c, false, now);
}

void pw_pal_kpi_final(struct pw_pal_kpi *k, const struct pw_pal_kpi_ioc *c)
{
    report(k, c, true, pw_pal_kpi_now());
}
