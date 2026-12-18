# PAL node KPI measurement

The PAL module can measure the start-up, the steady state and the real-time behaviour of
its nodes (`pal_sink_*`, `pal_source_*`) on the target. It is off unless the PipeWire
process has `PW_PAL_KPI=1` in its environment; with it off, the cost is one branch on a
global at each hook.

Everything is measured at the plugin's own boundaries with `CLOCK_MONOTONIC`: the PAL
API calls, the `process()` callback of the stream and the ring buffer between `process()`
and the I/O thread. Nothing here can see inside PAL, AGM or the DSP. Read the section
*What is not measured* before quoting a number.

## Using it

On the target, as root, with `tools/pal-kpi-run.sh` and `tools/pal-kpi-report.py` copied
over:

    pal-kpi-run.sh -e                 # drop-in for pipewire.service, restart the audio stack
    pal-kpi-run.sh -c 10 -w 10 -s 60  # cold, warm, steady and concurrent scenarios, then the report
    pal-kpi-run.sh -d                 # remove the drop-in again

The sink clients play at volume 0.1 (`-V`). The volume scales the samples in the client
before they reach the PAL node, so the PAL calls and their timing do not change.

By hand: set these in the environment of `pipewire.service` (a drop-in under
`pipewire.service.d/`), restart it, and run any client.

| variable | meaning |
|----------|---------|
| `PW_PAL_KPI=1` | measure |
| `PW_PAL_KPI_FILE=path` | append the lines to this file; without it they go to the PipeWire log at info level (`pw-metadata -n settings 0 log.level 3`), where the journal's rate limit can drop some |
| `PW_PAL_KPI_INTERVAL=s` | seconds between the summaries of a running stream, default 10, 0 for only the final one |

Install the module before the restart: `Restart=on-failure` brings PipeWire back at once
after a `systemctl kill`, with whatever module is installed then.

Then `pal-kpi-report.py [--min-up S] [--cold-idle-ms MS] [--json out.json] [--sessions] file`
turns the lines into the tables below. It needs only Python 3 and accepts the KPI file or
a journal dump of the PipeWire process.

## What a line is

Every line starts with `KPI ` and has `key=value` fields; times are `CLOCK_MONOTONIC` in
ns, histogram values are in the unit named in the line.

| line | when | content |
|------|------|---------|
| `boot` | once, at module load | the cost of the measurement itself (below) |
| `api` | each PAL call of the control path | node, stream number, call, begin, duration, return value: `agm_init`, `pal_init`, `pal_stream_open`, `pal_stream_set_buffer_size`, `pal_stream_start`, `pal_stream_set_device`, `io_thread_join`, `pal_stream_stop`, `pal_stream_close` |
| `cfg` | when the I/O thread of a stream starts | rate, frame size, ring size, period or chunk, PAL buffer size and count, `others_open` and `idle_ms` for the cold/warm class |
| `tl` | `partial=1` at the first PAL write or read, `partial=0` with the final summary | the timestamps of the start-up |
| `cnt`, `cbc`, `hist` | every interval, `final=0`, and once at the end, `final=1` | counters of the I/O thread, counters of `process()`, and the histograms |

A *session* is one stream of one node from `pal_stream_open()` to its close; `sess` counts
them per node, `gseq` over all nodes.

## A. Start-up

The `tl` line carries the timestamps, the report derives the stages:

| stage | from | to |
|-------|------|----|
| request | the PipeWire stream goes to STREAMING | |
| `pal_stream_open` | begin | end |
| `set_buffer_size` | open done | return |
| hand-off to start | `set_buffer_size` done | `pal_stream_start` begins (the starter thread, or the main loop for a source) |
| `pal_stream_start` | begin | return |
| open..start done | `pal_stream_open` begins | `pal_stream_start` returns: the time to bring the PAL graph up |
| start done..first buffer | `pal_stream_start` returned | sink: `process()` queued the first buffer; source: the first PAL read began |
| first buffer..1st write | sink: first buffer queued | the first `pal_stream_write()` began (the writer waits until it has one PAL period) |
| 1st PAL write or read | the call begins | the call returns |
| request..1st write begin, done | request | the first write began, returned |
| request..1st read done | request | the first `pal_stream_read()` returned a buffer |
| request..1st data to graph | request | `process()` handed the first captured data to the graph |
| main loop in PAL | `pal_stream_open` begins | `set_buffer_size` returns for a sink (the start runs in the starter thread), `pal_stream_start` returns for a source (it runs on the main loop): how long PAL blocks the main loop |

*Cold* is a start with no other PAL stream open and none closed in the last
`--cold-idle-ms` (1000 ms by default), or none yet since PipeWire started. *Warm* is the
same with a close less than that ago. *Concurrent* is a start while a stream of another
node is open. The class comes from `others_open` and `idle_ms` of the `cfg` line.

Audio lost at the start (`notready`, `notready_frames`): a sink's `process()` calls while
`pal_stream_start()` has not returned yet. PAL cannot take the data, so it is dropped; it
is the beginning of what the client played, not an underrun later on.

## B. Playback

| value | meaning |
|-------|---------|
| write | duration of one `pal_stream_write()`: from the call to the moment PAL has accepted the buffer. The PCM path has no other completion event |
| queue wait | from `process()` queueing the first byte of a PAL write to the write beginning: software latency of the ring and of the period size |
| queue+write | the same until the write returned |
| gap | from the end of a write to the beginning of the next |
| `gap>PAL queue` | gaps longer than all PAL buffers last (`pal_buf_count` x period): the DSP's queue may have run dry. PAL reports no underrun on this path, so this is the closest count there is |
| `errors`, `retried` | failed PAL calls, calls repeated because a control call held PAL's mutex |
| `slow`, `held_up` | calls far longer than their data, and those that overlapped a control call of the same stream |
| `dropped`, `trimmed` | buffers `process()` dropped because the ring was full, times old data was dropped to get back to the present |
| `padded`, `drained` | bytes of silence that filled the last write, bytes played out at the stop |

## C. Capture

| value | meaning |
|-------|---------|
| read | duration of one `pal_stream_read()`, which returns when PAL has a buffer of audio, so about one read period |
| ring age | how long the newest sample that `process()` hands to the graph had been in the ring since the PAL read that produced it returned: the software queueing latency of the capture path. It does not include the time the audio was in the DSP, in AGM or in PAL before the read |
| `prefill` | `process()` calls before the first read returned: the start, not an underrun |
| `short_cb` | `process()` calls that found less than a quantum in the ring after the first data: the graph got silence for the rest. Right after the first data it is still the start (the next read has not returned yet); later it is an underrun of the source |
| `dropped` | reads thrown away because `process()` did not take them (the ring was full): an overrun |
| `gap>PAL buffers` | no PAL read for longer than all PAL buffers last: PAL's buffers may have overflowed |

The report's *silence at the start* table adds the frames of `prefill` and of `short_cb` for the
sessions that are shorter than `--min-up`, so all of it is the start: on the board both
capture nodes give the graph 42.7 ms (two quanta of 1024 frames) of silence before the first
data. Only a `short_cb` in a longer session, away from the start, is an underrun of the source.

This is only the software part of a mic-to-application latency: from a PAL read returning
to the graph getting the data. How long a sample was in the DSP and in PAL before the read
(up to one read period for the oldest sample of a buffer) is not seen, and neither is the
time it was captured.

## D. Real-time behaviour of `process()`

The deadline of a stream is the quantum divided by the stream rate:
`size / rate`, with `size` from `pw_time` in the stream's own rate (2.667 ms for 128
frames at 48 kHz, 21.33 ms for 1024).

| value | meaning |
|-------|---------|
| avg, min, p50, p95, p99, max | duration of `process()`, from its entry to its return |
| load % | duration / deadline |
| exec overrun | `process()` ran longer than the deadline |
| sched miss | `process()` ended after the deadline counted from the start of the graph cycle (`pw_time.now`) without having run longer than the deadline: it was started late |
| wake | from the start of the graph cycle to the call of `process()` |
| jitter | `|time between two calls - deadline|`, for calls of the same quantum |
| gaps | intervals above ten deadlines (the stream was paused, or the graph stopped); left out of the jitter |
| quantum changes | the deadline changed |

## E. Buffers

Period, PAL buffer count and size, ring size, and the fill of the ring: for a sink the
frames in the ring after each push of `process()`, for a source the frames in it before
each pop. `tsq_lost` counts timestamps that could not be queued (the timestamp queue holds
1024); the queue and age values are then missing for those, never wrong.

## Percentiles

Histograms are log-linear: exact below 64, 32 buckets per power of two above. A percentile
is the top of its bucket, at most 3.2 % above the true value and never above the maximum
seen; the minimum, maximum, count and sum, so the average, are exact. Several sessions are
combined by the worst percentile and the pooled average, never by averaging percentiles.

## Cost of the measurement

The `boot` line measures it on the machine at start-up: a clock read, the statistics of
one `process()` call, those of one PAL call, one histogram sample. Per `process()` call the
module reads the clock twice, updates the statistics and, for the ring, adds one or two
histogram samples; `pal-kpi-report.py` adds them up and gives the share of the shortest
deadline. Statistics have one writer each and are read by the I/O
thread for the periodic summary with relaxed atomics: no lock, no allocation after the
stream started.

## What is not measured

- **Audible latency.** The first PAL write returning is the moment PAL accepted the first
  PCM buffer, not the moment the speaker plays it. The first sample at the microphone is
  not seen either. Nothing here is an acoustic or an end-to-end latency, and the numbers
  must not be quoted as one.
- **The inside of PAL.** Graph open, configure, prepare and start are all inside
  `pal_stream_open()` and `pal_stream_start()`; their parts can only be read from the
  AGM and PAL logs, which are not part of this measurement.
- **Completion of a buffer.** A write or read returning is the only completion the PCM
  path reports. `pa_pal_out_cb` is not a per-buffer completion.
- **Underruns of the DSP.** PAL does not report them on the PCM path; `gap>PAL queue` and
  `short_cb` are the proxies.
- **Calls before the I/O thread exists.** `process()` calls between STREAMING and the
  start of the I/O thread are in the start-up timeline (`first_cb`) and in `notready`, but
  not in the histograms.
- **The quantum is shared.** The graph runs every node at the quantum of its driver, so
  the deadline of a node can change with other clients; `quantum changes` counts it.
- **A different clock.** All times are from the module's `CLOCK_MONOTONIC`; `pw_time.now`
  (the cycle start) was checked to be on the same clock: the wake time is small and
  positive on the target.

## Goals

The 2026-12-02 mail gives 32.15 ms for a speaker cold start, 10.44 ms continuous, 16.18 ms
for a record cold start and 1.09 ms continuous. The method of the APT measurement is not
known here, so the closest values in this measurement are the request to the first write
or read returning for the cold starts. They are comparisons, not the same measurement.
