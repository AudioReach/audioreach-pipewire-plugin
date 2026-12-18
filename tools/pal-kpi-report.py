#!/usr/bin/env python3
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause
"""
Turn the "KPI ..." lines of the PAL module (src/pw-pal-kpi.c) into the KPI tables.

    pal-kpi-report.py [--min-up S] [--cold-idle-ms MS] [--json out.json] [--sessions] file...

The input is the file named by PW_PAL_KPI_FILE, or a journal dump of the PipeWire
process (any prefix before "KPI " is ignored).  Several files and several PipeWire
runs ("KPI boot" lines) can be mixed.  Python 3, no other packages.

Everything is computed from the raw timestamps and histograms the module writes;
docs/pal-kpi.md says what each value is and what it is not.  All times are the
module's CLOCK_MONOTONIC, in ns in the raw lines, ms or us here.
"""
import argparse
import json
import re
import sys

LINE = re.compile(r'KPI (\w+) (.*)$')


def conv(v):
    try:
        return int(v)
    except ValueError:
        try:
            return float(v)
        except ValueError:
            return v


def parse_kv(s):
    d = {}
    for tok in s.split():
        if '=' in tok:
            k, v = tok.split('=', 1)
            d[k] = conv(v)
    return d


class Sess:
    def __init__(self, boot, node, sess):
        self.boot, self.node, self.sess = boot, node, sess
        self.cfg = {}
        self.tl = {}
        self.tl_final = False
        self.cnt = {}
        self.cbc = {}
        self.hist = {}
        self.final = False
        self.api = []

    @property
    def cap(self):
        return self.cfg.get('dir') == 'c'


def load(paths):
    boots = []
    sessions = {}
    boot = -1
    for path in paths:
        with open(path, errors='replace') as f:
            for line in f:
                m = LINE.search(line)
                if not m:
                    continue
                kind, rest = m.group(1), m.group(2)
                kv = parse_kv(rest)
                if kind == 'boot':
                    boot += 1
                    kv['apis'] = []
                    boots.append(kv)
                    continue
                if boot < 0:
                    boot = 0
                    boots.append({'apis': []})
                if kind == 'evt':
                    continue
                node, sn = kv.get('node'), kv.get('sess')
                if kind == 'api' and sn == 0:
                    boots[boot]['apis'].append(kv)
                    continue
                key = (boot, node, sn)
                s = sessions.get(key)
                if s is None:
                    s = sessions[key] = Sess(boot, node, sn)
                if kind == 'cfg':
                    s.cfg = kv
                elif kind == 'api':
                    s.api.append(kv)
                elif kind == 'tl':
                    if kv.get('partial') == 0:
                        s.tl, s.tl_final = kv, True
                    elif not s.tl_final:
                        s.tl = kv
                elif kind == 'cnt':
                    s.cnt = kv
                    s.final = s.final or kv.get('final') == 1
                elif kind == 'cbc':
                    s.cbc = kv
                elif kind == 'hist':
                    s.hist[kv['name']] = kv
    return boots, [sessions[k] for k in sorted(sessions, key=lambda k: (k[0], sessions[k].cfg.get('gseq', 1 << 30)))]


def ms(a, b):
    """b - a in ms, None if either is missing"""
    if not a or not b or b < a:
        return None
    return (b - a) / 1e6


def stages(s):
    """The startup of a stream, from the raw timestamps; all ms, None where not measured"""
    t = s.tl
    if not t:
        return {}
    req = t.get('streaming') or t.get('open_b')
    o = {}
    o['pre_open'] = ms(req, t.get('open_b'))
    o['open'] = ms(t.get('open_b'), t.get('open_e'))
    o['set_buffer'] = ms(t.get('open_e'), t.get('setbuf_e'))
    o['pre_start'] = ms(t.get('setbuf_e'), t.get('start_b'))
    o['start'] = ms(t.get('start_b'), t.get('start_e'))
    o['graph_startup'] = ms(t.get('open_b'), t.get('start_e'))
    o['first_cb'] = ms(req, t.get('first_cb'))
    o['open_first_done'] = ms(t.get('open_b'), t.get('first_io_e'))
    if s.cap:
        o['to_first_read'] = ms(t.get('start_e'), t.get('first_io_b'))
        o['first_call'] = ms(t.get('first_io_b'), t.get('first_io_e'))
        o['req_first_call_done'] = ms(req, t.get('first_io_e'))
        o['req_first_deliver'] = ms(req, t.get('first_deliver'))
        o['main_loop_pal'] = ms(t.get('open_b'), t.get('start_e'))
    else:
        o['to_first_data'] = ms(t.get('start_e'), t.get('first_push'))
        o['first_fill'] = ms(t.get('first_push'), t.get('first_io_b'))
        o['first_call'] = ms(t.get('first_io_b'), t.get('first_io_e'))
        o['req_first_call_begin'] = ms(req, t.get('first_io_b'))
        o['req_first_call_done'] = ms(req, t.get('first_io_e'))
        o['main_loop_pal'] = ms(t.get('open_b'), t.get('setbuf_e'))
    return o


def klass(s, cold_idle_ms):
    if s.cfg.get('others_open', 0) > 0:
        return 'concurrent'
    idle = s.cfg.get('idle_ms', -1)
    if idle < 0 or idle >= cold_idle_ms:
        return 'cold'
    return 'warm'


def med(xs):
    xs = sorted(x for x in xs if x is not None)
    if not xs:
        return None
    n = len(xs)
    return xs[n // 2] if n % 2 else (xs[n // 2 - 1] + xs[n // 2]) / 2


def rng(xs):
    xs = [x for x in xs if x is not None]
    return (min(xs), max(xs)) if xs else (None, None)


def f(v, d=2):
    if v is None:
        return '-'
    return ('%.' + str(d) + 'f') % v


def table(head, rows, out):
    if not rows:
        return
    w = [max(len(str(r[i])) for r in [head] + rows) for i in range(len(head))]
    out.append('| ' + ' | '.join(str(h).ljust(w[i]) for i, h in enumerate(head)) + ' |')
    out.append('|' + '|'.join('-' * (x + 2) for x in w) + '|')
    for r in rows:
        out.append('| ' + ' | '.join(str(c).ljust(w[i]) for i, c in enumerate(r)) + ' |')
    out.append('')


def h(s, name):
    return s.hist.get(name)


def hv(s, name, key, scale=1.0):
    x = s.hist.get(name)
    return None if x is None else x[key] * scale


def report(boots, sess, args):
    out, js = [], {}
    nodes = sorted(set(s.node for s in sess))
    cls = {id(s): klass(s, args.cold_idle_ms) for s in sess}

    # ------------------------------------------------------------------ environment
    out.append('## Measurement set-up')
    out.append('')
    out.append('%d PipeWire run(s), %d PAL stream sessions; a session is one pal_stream_open() to close of a node.' %
               (len(boots), len(sess)))
    out.append('')
    rows = []
    for i, b in enumerate(boots):
        init = {}
        for a in b['apis']:           # the card's first, the nodes' later calls are no-ops
            init.setdefault(a['call'], a['dur_us'] / 1000.0)
        rows.append([i, f(init.get('agm_init'), 3), f(init.get('pal_init'), 3), f(b.get('clock_ns'), 1),
                     f(b.get('cb_stats_ns'), 1), f(b.get('io_stats_ns'), 1), f(b.get('hist_add_ns'), 1),
                     b.get('interval_s', '-')])
    table(['run', 'agm_init ms', 'pal_init ms', 'clock read ns', 'stats per process() ns',
           'stats per PAL call ns', 'one histogram add ns', 'summary every s'], rows, out)
    ovh = None
    for b in boots:
        if 'clock_ns' in b:
            ovh = 2 * b['clock_ns'] + b['cb_stats_ns'] + 2 * b['hist_add_ns']
    if ovh is not None:
        dl = [s.cbc.get('deadline_us') for s in sess if s.cbc.get('deadline_us')]
        out.append('Estimated cost of the measurement per process() call: 2 clock reads + the statistics + fill/age '
                   'histograms = about %.0f ns%s.' % (ovh, (' (%.4f %% of the shortest deadline, %.0f us)' %
                                                           (ovh / 1000.0 / min(dl) * 100, min(dl))) if dl else ''))
        out.append('')
        js['overhead_ns_per_cb'] = ovh

    # ------------------------------------------------------------------ A: startup
    out.append('## A. Startup (per node; median [min..max] over the sessions of the class, ms)')
    out.append('')
    out.append('cold = no other PAL stream open and none closed in the last %d ms (or none yet); warm = the same '
               'with a close less than that ago; concurrent = another PAL stream was open.' % args.cold_idle_ms)
    out.append('')
    js['startup'] = {}
    for dirn, title, cols in (
            ('p', 'Playback', [('open', 'pal_stream_open'), ('set_buffer', 'set_buffer_size'),
                               ('pre_start', 'hand-off to start'), ('start', 'pal_stream_start'),
                               ('graph_startup', 'open..start done'), ('open_first_done', 'open..1st write done'),
                               ('to_first_data', 'start done..first buffer'),
                               ('first_fill', 'first buffer..1st PAL write'), ('first_call', '1st PAL write'),
                               ('req_first_call_begin', 'request..1st write begin'),
                               ('req_first_call_done', 'request..1st write done'),
                               ('main_loop_pal', 'main loop in PAL')]),
            ('c', 'Capture', [('open', 'pal_stream_open'), ('set_buffer', 'set_buffer_size'),
                              ('pre_start', 'wait before start'), ('start', 'pal_stream_start'),
                              ('graph_startup', 'open..start done'), ('open_first_done', 'open..1st read done'),
                              ('to_first_read', 'start done..1st read'),
                              ('first_call', '1st PAL read'), ('req_first_call_done', 'request..1st read done'),
                              ('req_first_deliver', 'request..1st data to graph'),
                              ('main_loop_pal', 'main loop in PAL')])):
        rows = []
        for n in nodes:
            for c in ('cold', 'warm', 'concurrent'):
                ss = [s for s in sess if s.node == n and (s.cfg.get('dir') == dirn) and cls[id(s)] == c and s.tl]
                if not ss:
                    continue
                st = [stages(s) for s in ss]
                row = [n, c, len(ss)]
                rec = {}
                for key, _ in cols:
                    vs = [x.get(key) for x in st]
                    m, (lo, hi) = med(vs), rng(vs)
                    row.append('-' if m is None else '%s [%s..%s]' % (f(m, 1), f(lo, 1), f(hi, 1)))
                    rec[key] = {'median': m, 'min': lo, 'max': hi, 'n': len([x for x in vs if x is not None])}
                rows.append(row)
                js['startup'].setdefault(n, {})[c] = rec
        if rows:
            out.append('### ' + title)
            out.append('')
            table(['node', 'class', 'n'] + [c[1] for c in cols], rows, out)
    out.append('The "request" is the PipeWire stream reaching STREAMING.  The first PAL write or read '
               'returning is the first PCM buffer accepted by PAL or delivered by PAL: it is **not** the moment '
               'sound comes out of the speaker or enters the microphone, which the plugin cannot see.')
    out.append('')
    # audio lost while pal_stream_start runs
    lost = {}
    for s in sess:
        if not s.cap and s.cbc:
            lost.setdefault(s.node, []).append(s.cbc.get('notready_frames', 0) * 1000.0 / s.cfg.get('rate', 48000))
    rows = [[n, len(v), f(med(v), 1), f(max(v), 1)] for n, v in sorted(lost.items())]
    if rows:
        out.append('Audio the client sent while pal_stream_start() was still running (dropped: PAL cannot take it yet), ms:')
        out.append('')
        table(['node', 'sessions', 'median', 'max'], rows, out)

    # silence that the graph got at the start of a capture stream
    quiet = {}
    for s in sess:
        if s.cap and s.cbc and s.cnt and s.cnt.get('up_ms', 0) < args.min_up * 1000:
            fr = s.cbc.get('prefill_frames', 0) + s.cbc.get('short_frames', 0)
            quiet.setdefault(s.node, []).append((s.cbc.get('prefill', 0), s.cbc.get('short_cb', 0),
                                                  fr * 1000.0 / s.cfg.get('rate', 48000)))
    rows = [[n, len(v), f(med([x[0] for x in v]), 0), f(med([x[1] for x in v]), 0), f(med([x[2] for x in v]), 1),
             f(max(x[2] for x in v), 1)] for n, v in sorted(quiet.items())]
    if rows:
        js['capture_start'] = {r[0]: r[1:] for r in rows}
        out.append('Silence the graph got at the start of a capture stream (sessions shorter than %g s, so all of it '
                   'is the start): process() calls before the first read returned (prefill) and the calls that '
                   'found less than a quantum right after the first data (short), ms of audio:' % args.min_up)
        out.append('')
        table(['node', 'sessions', 'prefill cb (median)', 'short cb (median)', 'silence ms (median)', 'max'], rows, out)

    # ------------------------------------------------------------------ B/C: steady state
    steady = [s for s in sess if s.cnt and s.cnt.get('up_ms', 0) >= args.min_up * 1000 and s.cbc.get('cb_n', 0) > 0]
    js['steady'] = {}
    for dirn, title in (('p', 'B. Playback'), ('c', 'C. Capture')):
        ss = [s for s in steady if s.cfg.get('dir') == dirn]
        if not ss:
            continue
        out.append('## %s (sessions of at least %g s; worst percentile over the sessions of a node)' % (title, args.min_up))
        out.append('')
        rows = []
        for n in nodes:
            xs = [s for s in ss if s.node == n]
            if not xs:
                continue
            def worst(name, key):
                v = [hv(s, name, key) for s in xs]
                v = [x for x in v if x is not None]
                return max(v) if v else None

            def pooled_avg(name):
                num = sum(h(s, name)['avg'] * h(s, name)['n'] for s in xs if h(s, name))
                den = sum(h(s, name)['n'] for s in xs if h(s, name))
                return num / den if den else None
            tot = lambda k, src='cnt': sum(getattr(s, src).get(k, 0) for s in xs)
            r = [n, len(xs), round(sum(s.cnt.get('up_ms', 0) for s in xs) / 1000.0),
                 f(pooled_avg('call'), 1), f(worst('call', 'p50'), 1), f(worst('call', 'p95'), 1),
                 f(worst('call', 'p99'), 1), f(worst('call', 'max'), 1)]
            if dirn == 'p':
                r += [f(pooled_avg('wait_q'), 0), f(worst('wait_q', 'p99'), 0), f(worst('wait_q', 'max'), 0),
                      f(pooled_avg('accept_q'), 0), f(worst('accept_q', 'max'), 0),
                      f(worst('gap', 'max'), 0)]
            else:
                r += [f(pooled_avg('age'), 0), f(worst('age', 'p99'), 0), f(worst('age', 'max'), 0),
                      f(worst('gap', 'p99'), 1), f(worst('gap', 'max'), 1)]
            r += [tot('errors'), tot('retried'), tot('slow'), tot('dropped'), tot('trimmed'), tot('gap_over_q')]
            if dirn == 'c':
                r += [tot('short_cb', 'cbc'), tot('prefill', 'cbc')]
            else:
                r += [tot('notready', 'cbc')]
            rows.append(r)
            js['steady'].setdefault(n, {})['io'] = r
        if dirn == 'p':
            table(['node', 'sessions', 's', 'write avg us', 'p50', 'p95', 'p99', 'max',
                   'queue wait avg us', 'p99', 'max', 'queue+write avg us', 'max', 'max gap us',
                   'errors', 'retried', 'slow', 'dropped', 'trimmed', 'gap>PAL queue', 'notready cb'], rows, out)
            out.append('write = duration of one pal_stream_write() call (it returns when PAL has taken the buffer); '
                       'queue wait = from process() queueing the first byte of a write until the write began; '
                       'queue+write = until it returned; gap = between two writes; gap>PAL queue counts gaps longer '
                       'than all PAL buffers last (a possible underrun of the DSP queue).  PAL reports no underrun '
                       'on the PCM path, so there is no direct count.')
        else:
            table(['node', 'sessions', 's', 'read avg us', 'p50', 'p95', 'p99', 'max',
                   'ring age avg us', 'p99', 'max', 'gap p99 us', 'gap max us',
                   'errors', 'retried', 'slow', 'dropped', 'trimmed', 'gap>PAL buffers', 'short cb (underrun)',
                   'prefill cb'], rows, out)
            out.append('read = duration of one pal_stream_read() call, which waits for PAL to have a buffer of '
                       'audio (about one read period); ring age = how long the newest sample handed to the graph '
                       'had been in the ring since its read returned (software queueing latency, not hardware or DSP '
                       'capture latency); dropped = reads thrown away because the ring was full (overrun); '
                       'short cb = process() calls that found less than a quantum after the first data '
                       '(an underrun of the source, but also the start of a stream: see the silence table in A '
                       'for the sessions that are all start); prefill = calls before the first read returned.')
        out.append('')

    # ------------------------------------------------------------------ D: real time
    if steady:
        out.append('## D. Real-time behaviour of process() (data loop)')
        out.append('')
        rows = []
        js['rt'] = {}
        for s in steady:
            cb, dl = s.hist.get('cb'), s.cbc.get('deadline_us')
            if not cb or not dl:
                continue
            n = s.cbc['cb_n']
            rows.append([s.node, s.sess, cls[id(s)], '%d' % round(s.cnt['up_ms'] / 1000.0), f(dl, 1), n,
                         f(cb['avg'], 2), f(cb['min'], 2), f(cb['p50'], 2), f(cb['p95'], 2), f(cb['p99'], 2),
                         f(cb['max'], 2),
                         f(cb['avg'] / dl * 100, 3), f(cb['p99'] / dl * 100, 3), f(cb['max'] / dl * 100, 3),
                         s.cbc['exec_overrun'], s.cbc['sched_miss'],
                         f(hv(s, 'wake', 'avg'), 1), f(hv(s, 'wake', 'p99'), 1), f(hv(s, 'wake', 'max'), 1),
                         f(hv(s, 'jitter', 'p50'), 1), f(hv(s, 'jitter', 'p99'), 1), f(hv(s, 'jitter', 'max'), 1),
                         s.cbc.get('gaps', 0)])
            js['rt'][s.node + '#%d' % s.sess] = rows[-1]
        table(['node', 'sess', 'started', 's', 'deadline us', 'calls', 'avg us', 'min', 'p50', 'p95', 'p99', 'max',
               'load % avg', 'load % p99', 'load % max', 'exec overruns', 'sched misses',
               'wake avg us', 'p99', 'max', 'jitter p50 us', 'p99', 'max', 'gaps'], rows, out)
        out.append('deadline = quantum frames / stream rate; load = process() duration / deadline; an exec overrun '
                   'is a process() call longer than the deadline, a sched miss a call that ended after the deadline '
                   'counted from the start of its graph cycle without itself being longer than it (it was started '
                   'late); wake = from the graph cycle start to the call of process(); jitter = |time between two '
                   'calls - deadline| for calls of the same quantum, gaps = intervals above 10 deadlines (stream '
                   'paused or graph stopped), left out of the jitter.')
        out.append('')

    # ------------------------------------------------------------------ main loop
    def call_ms(s, name):
        v = [a['dur_us'] / 1000.0 for a in s.api if a['call'] == name]
        return v[0] if v else None

    rows = []
    js['main_loop'] = {}
    for n in nodes:
        ss = [x for x in sess if x.node == n and x.tl]
        if not ss:
            continue
        cap = ss[0].cap
        on_loop, start, stop_close = [], [], []
        for x in ss:
            o, b, st = call_ms(x, 'pal_stream_open'), call_ms(x, 'pal_stream_set_buffer_size'), call_ms(x, 'pal_stream_start')
            sp, cl = call_ms(x, 'pal_stream_stop'), call_ms(x, 'pal_stream_close')
            if None in (o, b, st):
                continue
            on_loop.append(o + b + (st if cap else 0))
            start.append(None if cap else st)
            if sp is not None and cl is not None:
                stop_close.append(sp + cl)
        rec = {'on_loop': (med(on_loop), max(on_loop) if on_loop else None),
               'start_moved': (med(start), max([v for v in start if v is not None], default=None)),
               'stop_close_moved': (med(stop_close), max(stop_close) if stop_close else None)}
        js['main_loop'][n] = rec
        rows.append([n, len(on_loop),
                     '%s / %s' % (f(rec['on_loop'][0], 1), f(rec['on_loop'][1], 1)),
                     '-' if cap else '%s / %s' % (f(rec['start_moved'][0], 1), f(rec['start_moved'][1], 1)),
                     '%s / %s' % (f(rec['stop_close_moved'][0], 1), f(rec['stop_close_moved'][1], 1))])
    if rows:
        out.append('## Main loop and PAL calls (median / max over all sessions, ms)')
        out.append('')
        table(['node', 'sessions', 'PAL time on the main loop at a start', 'pal_stream_start in the starter thread',
               'stop + close in the closer thread'], rows, out)
        out.append('A playback node opens and sets the buffer size on the main loop and starts in the starter '
                   'thread; a capture node opens, sets the buffer size and starts on the main loop.  Stop and '
                   'close of every node run in the closer thread.  The last two columns are the PAL time that '
                   'would otherwise be spent on the main loop.')
        out.append('')

    # ------------------------------------------------------------------ E: buffers
    if sess:
        out.append('## E. Buffers')
        out.append('')
        rows = []
        seen = set()
        for s in sess:
            c = s.cfg
            if not c or s.node in seen:
                continue
            seen.add(s.node)
            rate = c.get('rate', 48000)
            per = c.get('chunk_frames') if s.cap else c.get('period_frames')
            fills = [x.hist['fill'] for x in sess if x.node == s.node and 'fill' in x.hist]
            fill = {'p50': med([x['p50'] for x in fills]), 'p99': max([x['p99'] for x in fills], default=0),
                    'max': max([x['max'] for x in fills], default=0)} if fills else None
            rows.append([s.node, c.get('dir'), rate, per, f((per or 0) * 1000.0 / rate, 2),
                         c.get('pal_buf_count'), c.get('pal_buf_bytes'), f((per or 0) * (c.get('pal_buf_count') or 0) *
                                                                         1000.0 / rate, 2),
                         c.get('ring_frames'), f(c.get('ring_frames', 0) * 1000.0 / rate, 1),
                         f(fill['p50'], 0) if fill else '-', f(fill['p99'], 0) if fill else '-',
                         f(fill['max'], 0) if fill else '-', s.cnt.get('tsq_lost', 0)])
        table(['node', 'dir', 'rate', 'PAL period frames', 'ms', 'PAL buffers', 'bytes each', 'PAL queue ms',
               'ring frames', 'ms', 'fill p50 frames', 'p99', 'max', 'timestamps lost'], rows, out)
        out.append('fill = frames in the ring between process() and the I/O thread (sink: after a push, source: '
                   'before a pop); the median of the sessions\' medians and the worst p99 and maximum.')
        out.append('')

    # ------------------------------------------------------------------ control calls
    calls = {}
    for s in sess:
        for a in s.api:
            calls.setdefault((a['call']), []).append(a['dur_us'] / 1000.0)
    skip = ('pal_stream_open', 'pal_stream_set_buffer_size')
    rows = [[k, len(v), f(med(v), 2), f(min(v), 2), f(max(v), 2)] for k, v in sorted(calls.items()) if k not in skip]
    rows += [[k, len(v), f(med(v), 2), f(min(v), 2), f(max(v), 2)] for k, v in sorted(calls.items()) if k in skip]
    if rows:
        out.append('## PAL calls (all sessions, ms)')
        out.append('')
        table(['call', 'n', 'median', 'min', 'max'], rows, out)
        out.append('io_thread_join = the closer waiting for the I/O thread (a sink plays out its queue).')
        out.append('')

    js['sessions'] = [{'run': s.boot, 'node': s.node, 'sess': s.sess, 'class': cls[id(s)],
                       'up_ms': s.cnt.get('up_ms'), 'stages': stages(s)} for s in sess]
    if args.sessions:
        out.append('## Sessions')
        out.append('')
        rows = []
        for s in sess:
            c = s.cfg
            rows.append([s.boot, s.node, s.sess, c.get('gseq'), cls[id(s)], c.get('others_open'), c.get('idle_ms'),
                         s.cnt.get('up_ms'), s.cbc.get('cb_n'), 'final' if s.final else 'running'])
        table(['run', 'node', 'sess', 'gseq', 'class', 'others open', 'idle ms', 'up ms', 'process() calls', 'state'],
              rows, out)
    return '\n'.join(out), js


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('files', nargs='+')
    ap.add_argument('--min-up', type=float, default=5.0, help='shortest session (s) for the steady-state tables')
    ap.add_argument('--cold-idle-ms', type=int, default=1000,
                    help='idle time since the last PAL close from which a start is cold')
    ap.add_argument('--json', help='write the computed numbers here')
    ap.add_argument('--sessions', action='store_true', help='list every session')
    args = ap.parse_args()
    boots, sess = load(args.files)
    if not sess:
        sys.exit('no KPI lines found: PW_PAL_KPI=1 and PW_PAL_KPI_FILE set in the environment of pipewire.service?')
    text, js = report(boots, sess, args)
    print(text)
    if args.json:
        with open(args.json, 'w') as fh:
            json.dump(js, fh, indent=1, default=str)


if __name__ == '__main__':
    main()
