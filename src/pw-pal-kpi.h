/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef PW_PAL_KPI_H
#define PW_PAL_KPI_H

/*
 * KPI measurements of the PAL nodes, off unless the PipeWire process has
 * PW_PAL_KPI=1 in its environment.  Everything here is taken at the plugin's own
 * boundaries with CLOCK_MONOTONIC: the PAL calls (open, set_buffer_size, start,
 * write, read, pause, resume, stop, close), the process() callback and the ring
 * between process() and the I/O thread.  What happens inside PAL, AGM and the DSP is
 * not visible from here; a PAL call that returns is the only "completion" the PCM
 * path has, and it is not the moment the audio is heard.  docs/pal-kpi.md says
 * what each value means and what it does not.
 *
 * Hot path: one branch on pw_pal_kpi_on when off; when on, a clock read, a bucket
 * index and a few relaxed stores per sample.  The statistics have one writer each
 * (the data loop, or the I/O thread) and are read by the I/O thread for the
 * periodic summary, so there is no lock and no allocation after the stream starts.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include <pipewire/stream.h>

extern bool pw_pal_kpi_on;

/* reads the environment; called once from the module init */
void pw_pal_kpi_init(void);
uint64_t pw_pal_kpi_now(void);
/* one KPI line to PW_PAL_KPI_FILE, or to the PipeWire log at info level */
void pw_pal_kpi_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/*
 * Log-linear histogram of a 64-bit value (ns, frames, ...): exact below 64, then
 * 32 buckets per power of two, so a percentile is at most 3.2 % high.  Values from
 * 2^37 on count in the last bucket.  The minimum, maximum, count and sum are exact.
 */
#define PW_PAL_KPI_MSB_MAX      36
#define PW_PAL_KPI_BUCKETS      ((PW_PAL_KPI_MSB_MAX - 4 + 1) * 32)

struct pw_pal_kpi_hist {
    uint64_t n, sum, min, max;
    uint32_t b[PW_PAL_KPI_BUCKETS];
};

static inline uint32_t pw_pal_kpi_bucket(uint64_t v)
{
    uint32_t msb;

    if (v < 64)
        return (uint32_t)v;
    msb = 63 - (uint32_t)__builtin_clzll(v);
    if (msb > PW_PAL_KPI_MSB_MAX)
        return PW_PAL_KPI_BUCKETS - 1;
    return (msb - 4) * 32 + (uint32_t)((v >> (msb - 5)) & 31);
}

/* one writer; the periodic summary reads from another thread, hence the atomics */
static inline void pw_pal_kpi_hist_add(struct pw_pal_kpi_hist *h, uint64_t v)
{
    const uint32_t i = pw_pal_kpi_bucket(v);
    const uint64_t n = __atomic_load_n(&h->n, __ATOMIC_RELAXED);

    __atomic_store_n(&h->b[i], __atomic_load_n(&h->b[i], __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&h->sum, __atomic_load_n(&h->sum, __ATOMIC_RELAXED) + v, __ATOMIC_RELAXED);
    if (n == 0 || v < __atomic_load_n(&h->min, __ATOMIC_RELAXED))
        __atomic_store_n(&h->min, v, __ATOMIC_RELAXED);
    if (v > __atomic_load_n(&h->max, __ATOMIC_RELAXED))
        __atomic_store_n(&h->max, v, __ATOMIC_RELAXED);
    __atomic_store_n(&h->n, n + 1, __ATOMIC_RELEASE);
}

/* a counter with one writer */
static inline void pw_pal_kpi_inc(uint64_t *c, uint64_t by)
{
    __atomic_store_n(c, __atomic_load_n(c, __ATOMIC_RELAXED) + by, __ATOMIC_RELAXED);
}

static inline uint64_t pw_pal_kpi_get(const uint64_t *c)
{
    return __atomic_load_n(c, __ATOMIC_RELAXED);
}

/*
 * Times at which the bytes of the ring were queued: the producer pushes (index after
 * the push, time) before it publishes the bytes, the consumer asks when the byte at
 * an index went in.  That gives the time a buffer waited in the ring without any
 * per-buffer id in the ring itself.  A full queue loses the entry (counted).
 */
#define PW_PAL_KPI_TSQ 1024

struct pw_pal_kpi_tsq {
    uint32_t head, tail, lost;
    uint32_t end[PW_PAL_KPI_TSQ];
    uint64_t t[PW_PAL_KPI_TSQ];
};

static inline void pw_pal_kpi_tsq_push(struct pw_pal_kpi_tsq *q, uint32_t end, uint64_t t)
{
    const uint32_t h = __atomic_load_n(&q->head, __ATOMIC_RELAXED);

    if (h - __atomic_load_n(&q->tail, __ATOMIC_ACQUIRE) >= PW_PAL_KPI_TSQ) {
        __atomic_store_n(&q->lost, q->lost + 1, __ATOMIC_RELAXED);
        return;
    }
    q->end[h % PW_PAL_KPI_TSQ] = end;
    q->t[h % PW_PAL_KPI_TSQ] = t;
    __atomic_store_n(&q->head, h + 1, __ATOMIC_RELEASE);
}

/* the time the byte at ring index idx was queued, 0 if unknown; idx must not go back */
static inline uint64_t pw_pal_kpi_tsq_when(struct pw_pal_kpi_tsq *q, uint32_t idx)
{
    uint32_t tl = __atomic_load_n(&q->tail, __ATOMIC_RELAXED);
    const uint32_t h = __atomic_load_n(&q->head, __ATOMIC_ACQUIRE);
    uint64_t t = 0;

    while (tl != h && (int32_t)(q->end[tl % PW_PAL_KPI_TSQ] - idx) <= 0)
        tl++;
    if (tl != h)
        t = q->t[tl % PW_PAL_KPI_TSQ];
    __atomic_store_n(&q->tail, tl, __ATOMIC_RELEASE);
    return t;
}

/*
 * The steps of one PAL stream's start that happen before its I/O thread exists.  The
 * node keeps them (one writer at a time: the main loop, the data loop or the starter)
 * and the stream's struct copies them when the I/O thread is created.
 */
struct pw_pal_kpi_tl {
    uint64_t streaming;         /* the PipeWire stream went to STREAMING */
    uint64_t first_cb;          /* first process() call after that */
    uint64_t open_b, open_e;    /* pal_stream_open() */
    uint64_t setbuf_e;          /* pal_stream_set_buffer_size() returned */
    uint64_t start_b, start_e;  /* pal_stream_start() */
};

/* the numbers of the node's PAL stream that struct pw_pal_io keeps for its own use */
struct pw_pal_kpi_ioc {
    uint64_t bytes, max_ns;
    uint32_t dropped, trimmed, errors, slow, retried, held_up, padded, drained;
};

/*
 * One PAL stream, from the start of its I/O thread to the stop.  Allocated by
 * pw_pal_io_start() when the KPI are on and freed with the stream's struct.
 */
struct pw_pal_kpi {
    /* identity and configuration, set before the thread starts */
    char        node[48];
    bool        capture;
    uint32_t    sess, gseq;     /* the node's stream number, and the number among all nodes */
    uint32_t    rate, frame_size, ring_frames, period_frames, chunk_frames;
    uint32_t    pal_buf_size, pal_buf_count;
    uint32_t    others_open;    /* PAL streams of other nodes open when this one was opened */
    int64_t     idle_ms;        /* since the last PAL stream of any node was closed, -1 none yet */
    uint64_t    t_begin;        /* the I/O thread was created */
    uint64_t    next_report_ns;
    struct pw_pal_kpi_tl tl;
    bool        start_logged;

    /* the I/O thread (the writer or the reader), the first PAL write or read */
    uint64_t    t_first_sub_b, t_first_sub_e;
    uint64_t    t_prev_end;
    uint64_t    calls, gap_over_q, short_calls;
    struct pw_pal_kpi_hist call;    /* duration of a pal_stream_write()/pal_stream_read() */
    struct pw_pal_kpi_hist gap;     /* the I/O thread between two PAL calls */
    struct pw_pal_kpi_hist wait_q;  /* sink: queued by process() until the PAL write began */
    struct pw_pal_kpi_hist accept_q;/* sink: queued by process() until the PAL write returned */
    struct pw_pal_kpi_tsq  tsq;
    uint64_t    t_first_push;       /* process() queued the first buffer / the reader the first read */

    /* process(), on the data loop */
    uint64_t    cb_n, cb_nosize, cb_exec_overrun, cb_sched_miss, cb_gap, cb_q_changes;
    uint64_t    cb_notready, cb_notready_frames;
    uint64_t    cb_short, cb_short_frames;      /* source: process() had less than a quantum, after the first data */
    uint64_t    cb_prefill, cb_prefill_frames;  /* source: process() before the first read of PAL returned */
    uint64_t    deadline_ns, prev_deadline_ns, prev_cb_ns;
    int64_t     jit_min_ns, jit_max_ns;
    uint64_t    t_first_deliver;
    struct pw_pal_kpi_hist cb;      /* duration of process() */
    struct pw_pal_kpi_hist wake;    /* from the cycle start of the graph to the call of process() */
    struct pw_pal_kpi_hist jit;     /* |time between two calls - quantum duration| */
    struct pw_pal_kpi_hist fill;    /* frames in the ring: sink after a push, source before a pop */
    struct pw_pal_kpi_hist age;     /* source: newest byte of a pop was read from PAL this long ago */
};

/* the stream's lifecycle */
void pw_pal_kpi_session_begin(struct pw_pal_kpi *k, const char *node, bool capture, uint32_t sess,
                              uint32_t rate, uint32_t frame_size, uint32_t ring_frames,
                              uint32_t period_frames, uint32_t chunk_frames,
                              uint32_t buf_size, uint32_t buf_count, const struct pw_pal_kpi_tl *tl,
                              uint32_t others_open, int64_t idle_ms, uint32_t gseq);
/* process() ran from t0 to t1; tm is the stream's time report from just before it */
void pw_pal_kpi_cb(struct pw_pal_kpi *k, uint64_t t0, uint64_t t1, const struct pw_time *tm);
/* the I/O thread: a PAL call from t0 to t1 moved n bytes; first_q: when its first byte was queued, or 0 */
void pw_pal_kpi_io_call(struct pw_pal_kpi *k, uint64_t t0, uint64_t t1, uint32_t n, uint64_t first_q);
/* the summary: periodic from the I/O thread (when due), final once the thread has been joined */
void pw_pal_kpi_tick(struct pw_pal_kpi *k, const struct pw_pal_kpi_ioc *c, uint64_t now);
void pw_pal_kpi_final(struct pw_pal_kpi *k, const struct pw_pal_kpi_ioc *c);

/*
 * PAL streams of all nodes, for the cold or warm start of the next one: opened returns
 * how many were open before this one, closed notes the time of the close, idle_ms is
 * the time since the last close (-1: none yet), next_gseq numbers the streams.
 */
uint32_t pw_pal_kpi_stream_opened(void);
void pw_pal_kpi_stream_closed(void);
int64_t pw_pal_kpi_idle_ms(uint64_t now);
uint32_t pw_pal_kpi_next_gseq(void);

/* one PAL API call: node, stream number, call, begin (ns), duration, return value */
void pw_pal_kpi_api(const char *node, uint32_t sess, const char *call, uint64_t t0, uint64_t t1, int rc);

#endif /* PW_PAL_KPI_H */
