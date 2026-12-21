# PAL card: logical sinks and sources with selectable ports

The PAL card exposes the PAL audio endpoints as logical nodes that have
ports, the model PulseAudio's `module-pal-card` presents. It replaces the
earlier configuration with one node per endpoint (`pal_sink_headset_ll`,
`pal_sink_speaker_ll`, ...), whose file `pw-pal-plugin.conf` is no longer
shipped. The plugin itself still takes the per-node arguments, so a
configuration of your own that creates such nodes works as before.

## Model

```
 card "pal_card"  (SPA device, device.api = pal)
 |
 |-- routes (EnumRoute): speaker, headphones, speaker+headphones, dp, hdmi, dp1,
 |                       builtin-mic, headset-mic
 |
 |-- logical device 0  pal_sink_ll        Audio/Sink    PAL stream type LOW_LATENCY
 |-- logical device 1  pal_sink_db        Audio/Sink    PAL stream type DEEP_BUFFER
 |-- logical device 2  pal_sink_compress  Audio/Sink    PAL stream type COMPRESSED
 |-- logical device 3  pal_source_db      Audio/Source  PAL stream type DEEP_BUFFER
 `-- logical device 4  pal_source_raw     Audio/Source  PAL stream type RAW

 pal_source_voice_ui (Voice UI / SVA) is deliberately not part of the card.
```

Two things are kept apart on purpose:

* The PAL **stream type** belongs to the node. It is chosen when the stream is
  opened (`media.role`, `compress.offload`, capture "raw") and never changes.
* The PAL **device id** belongs to the route (`pal.device = OUT_WIRED_HEADSET`,
  ...). Changing the route calls `pal_stream_set_device()` on the stream that
  is already open. The stream is not closed or recreated.

Every logical device has its own active route, like one port per PulseAudio
sink, and the card publishes it as a `Route` for that device. The devices move
together: a route that is chosen for one node is applied to every other node
of the same direction that the route can serve (see "One route for all nodes"
below).

The card only uses standard PipeWire interfaces: a device with `EnumProfile`,
`Profile`, `EnumRoute` and `Route` params, and nodes carrying `device.id` and
`card.profile.device`. Because of that, WirePlumber, `pipewire-pulse`,
`wpctl`, `pactl`, `pw-cli` and desktop mixers work without any PAL-specific
client code.

## Enabling it

1. `make install` puts the files below in place. `pw-pal-card.conf` creates the
   card and its nodes. Do not add a second configuration that creates PAL nodes
   for the same endpoints.
2. The card module is first in the file. The nodes find the card by
   `card.name` when they load, so keep that order.
   A file of the same name in `~/.config/pipewire/pipewire.conf.d/` does not
   replace the installed one under `/usr/share/pipewire/pipewire.conf.d/`
   (PipeWire 1.6.9). PipeWire loads both and joins their `context.modules`,
   the card is created twice, and PipeWire refuses to start
   (`card 'pal_card' exists already`). To use a changed copy, point
   `PIPEWIRE_CONFIG_DIR` at a directory that holds all the files, or edit the
   installed one.
3. The WirePlumber hook in `configs/wireplumber/` keeps a chosen route (see
   "Policy" below).
4. `configs/pw-pal-targets.conf` publishes only the routes the target supports
   (see "Supported devices per target" below).

Files installed by `make install`:

| File in the repository | Installed in |
|---|---|
| `configs/pw-pal-card.conf`, `configs/pw-pal-targets.conf`, `configs/pw-pal-rates.conf` | `/usr/share/pipewire/pipewire.conf.d/` |
| `configs/pal-compress-offload-sink.conf` | `/usr/share/pipewire/pipewire-pulse.conf.d/` |
| `configs/wireplumber/50-pal-keep-route.conf`, `configs/wireplumber/51-pal-no-dsp.conf`, `configs/wireplumber/52-pal-prefer-card.conf` | `/usr/share/wireplumber/wireplumber.conf.d/` |
| `configs/wireplumber/pal-keep-route.lua`, `configs/wireplumber/pal-prefer-card.lua` | `/usr/share/wireplumber/scripts/device/` |

`pw-pal-rates.conf` and `51-pal-no-dsp.conf` change how formats are negotiated
for the whole system, see [pal-audio-format.md](pal-audio-format.md); delete
them from the installed directories to go back to the PipeWire defaults.

### PAL or ALSA

The PAL card and the ALSA card of the SoC are alternatives, and neither is
required. Every `libpipewire-module-pal` entry in `pw-pal-card.conf` has the
flags `ifexists nofail`, and the two commands of
`pal-compress-offload-sink.conf` have `nofail`: an image without the module, or
a board where PAL does not initialise, starts PipeWire without the PAL nodes.

`configs/wireplumber/pal-prefer-card.lua` (loaded by `52-pal-prefer-card.conf`)
decides what WirePlumber does with the ALSA card when it starts:

| PAL card | ALSA card of the SoC (`alsa_card.platform-*`) | `node.features.audio.no-dsp` |
|---|---|---|
| exists | profile `off`: no ALSA sink or source, the card is still listed by `pw-cli` | as configured (`51-pal-no-dsp.conf` turns it on) |
| missing | untouched: the sink and source PipeWire finds | turned off at run time |

Other ALSA cards (USB, PCI, Bluetooth) are never touched. PAL and the ALSA card
open the same backend PCM devices, so with the PAL card present the ALSA card
is not wanted; the card is switched off, not disabled, so its profile can still
be set by hand. No-dsp is turned off without the PAL card because it runs the
adapter of every node in passthrough, and the ALSA sink of an AudioReach board
is then never activated: WirePlumber waits for a port whose format cannot be
read, and sets no default sink or source (this is not caused by the plugin; it
was seen on every restart without the PAL card).

The PAL card is looked up once, when WirePlumber has read the registry; an ALSA
card created before that is switched off afterwards. The PAL module is loaded
when PipeWire starts, so a card created later (a module loaded by hand) is not
noticed until WirePlumber restarts. The setting is changed at run time and
nothing is saved. Remove `52-pal-prefer-card.conf` to have both cards.

## Who does what

| Concern | Owner |
|---|---|
| Detect jack, headset mic and DP/HDMI plug and unplug | the card (evdev `EV_SW`, same switches as the per-node `jack-name` code) |
| Publish availability | the card, as `available` on each route |
| Choose the route when something plugs in | WirePlumber (`device/find-best-routes`) |
| Keep a route the user chose | WirePlumber, with `configs/wireplumber/pal-keep-route.lua` |
| Carry out a route change | the card: resolve PAL devices, `pal_stream_set_device()`, update state, notify |
| Leave a route that disappeared | the card, immediately, to the best remaining route |
| Tell PAL a DP/HDMI endpoint came or went | the card (`pal.connection = true`) |

The card is the only watcher of a jack that it has a route for. Do not also
give that jack to a node with `jack-name`, or the jack is handled twice.
Nodes without a card keep their own jack handling.

A board can have the connector and no input device that reports it. When no
input device matches the `jack` name of a route, the card cannot see the plug,
and a route that waited for it would stay unavailable for ever. So a route
without `pal.connection` is then taken as always available, and the log says
so. A route with `pal.connection = true` (DP, HDMI) stays unavailable, because
PAL has to be told when the display is connected and without the plug event
that cannot be done. `jack = "..."` names a part of the evdev device name, so
check `/sys/class/input/input*/name` on the board for the real name.

An input device only counts as the jack when its name contains the `jack` text
and it reports switch events (`EV_SW`): a keyboard, a button device or an HDMI
CEC device that happens to carry the same words in its name is skipped, so it
cannot hide the real jack that comes later in the directory. A jack whose
input device disappears (the kernel reports an error or hang-up on it) is
taken as unplugged: nothing reports its state any more, so its routes become
unavailable, the nodes move to the best remaining route and PAL is told that a
`pal.connection` endpoint is gone.

A route without a `jack` is always there and nothing will ever report it
later, so for such a route with `pal.connection = true` PAL is told that it is
connected when the card starts. It is told that it is disconnected when the
card goes, or when the card fails to start after that.

The priorities in `pw-pal-card.conf` put the speaker first, then the wired
headset, then DP and HDMI (and the built-in microphone before the headset
microphone). They decide the route at start-up and the route WirePlumber
falls back to, so a board with a speaker starts on it, also when no jack can
be read. They do not decide what happens when something is plugged in:
stock `device/find-best-routes` moves an output to an output route that has
just become available, whatever its priority. Plugging the headset or a
display therefore still moves playback to it, and unplugging it returns to
the speaker. Microphones have no such rule: only the priority counts, so a
plugged headset microphone is not selected until a user selects it or its
priority is raised above `builtin-mic`.

### Why a WirePlumber hook

Stock WirePlumber (`device/select-routes`) answers a change in the availability
of any route by picking the best route for every device of the card, and it
ignores the active routes. On the PAL card that moves a sink you had put on
"speaker" when you plug the headset microphone. `pal-keep-route.lua` runs after
`device/find-best-routes` and puts the current route back for each device where
the current route is still available and none of the routes that can serve that
device changed availability. Newly plugged outputs are still selected, and a
device whose route went away still gets the best remaining one. The hook only
touches cards with `device.api = pal`.

The script is installed as `scripts/device/pal-keep-route.lua` in the
WirePlumber data directory and `50-pal-keep-route.conf` in its
`wireplumber.conf.d/`. The hook was run on WirePlumber 0.5.21.
The scripts it hooks into (`select-routes.lua`, `find-best-routes.lua`,
`apply-routes.lua`) were compared with 0.5.8 and 0.5.14 and have the same hook
names and data. It was not run on those two versions.

## Changing a route

Manual selection and automatic selection use the same path: a `Route` param on
the card. For each logical device the card

1. resolves the route to PAL device ids,
2. refuses the request if the route is not available (`-ENODEV`), leaving
   everything unchanged,
3. calls `pal_stream_set_device()` on the open stream, or records the devices
   for the next open if there is no stream,
4. on failure keeps the previous route and returns the error,
5. only then updates the active route and emits the new `Route` and `info` to
   clients (that is how `pactl` and WirePlumber learn about it).

If the route that disappears is the active one, the card first moves to the
best remaining available route (not saved as a user choice), then tells PAL
the endpoint is gone (for routes with `pal.connection`). When a new endpoint
appears the card announces it to PAL before WirePlumber's choice arrives.

### One route for all nodes

When a client changes the route of one node, the card applies the same route to
every other node of the same direction that the route can serve. Putting
`pal_sink_db` on `headphones` puts `pal_sink_ll` and the offload sink on
`headphones`, and putting `pal_source_db` on `headset-mic` puts
`pal_source_raw` on it. Sinks and sources are separate: a sink change never
moves a source.

* A node that the route cannot serve stays where it is. Every output route
  of the shipped configuration lists all three sinks, so this applies to a
  route whose `devices` list leaves a sink out.
* Every node is switched on its own, with the same steps as above. If PAL
  refuses one of them, that node stays on its previous route, the card logs
  `device N stays on route ... while device M moved to ...`, and the others
  still move. The request that was sent is answered by the result for the node
  it named.
* Volume and mute are not copied, they belong to the node that was addressed
  (see Volume and mute).
* The followers are moved when the request moves the node it names, or when it
  carries `save = true` (`pactl`, desktop mixers). A request that leaves its
  node where it is and does not ask to save is not repeated on the others.
  WirePlumber sends exactly such requests: after a jack event it names a route
  for every node, among them a node that cannot use the new route and stays on
  the old one. Treating that as a user choice would pull the other sinks back to
  the old route. `wpctl set-route` sends no `save`, so to line all nodes up with
  it, name a node that is on a different route; `pactl set-sink-port` does it
  from any node.
* `card.route-sync = false` in the module arguments switches this off; each
  node then keeps its own route.

Automatic selection is not changed: after a jack event WirePlumber still names
a route for each node, and when a route disappears the card moves the nodes
that were on it to the best remaining route, each on its own.

### Threads and locking

* Each node has a `stream_lock` that serialises open, close, the bookkeeping
  of `set_device` and volume. It is not held across `pal_stream_start()` or
  `pal_stream_set_device()`.
* A route change that arrives while the stream is still starting (the start
  runs in a detached thread) is recorded and applied by that thread as soon as
  the start has finished, before the stream is declared ready.
* A route change on a started stream is carried out by a short-lived device
  switcher thread, not on the main loop (see "Start, stop and device switch
  while audio runs").
* A jack event that arrives during a switch is handled in order on the main
  loop. Several quick events are coalesced by WirePlumber and the card ends in
  the state of the last one (tested with 20 plug/unplug pairs).
* PCM playback is written to PAL, and PCM capture is read from PAL, by a thread
  of its own, not from `process()` (next two sections).

### Playback writer thread

`pal_stream_write()` returns when the DSP has taken the data, so one call lasts
about one period, and PAL holds the stream's mutex for that long. Called from
`process()` it blocks PipeWire's data loop, and every node of the graph shares
that loop. Two sinks that play at once (`pal_sink_ll` and `pal_sink_db` on the
speaker) then wait for each other's writes. On the Yocto target the sinks ran
into xruns continuously, one of them was silent for the first or last seconds of
a run, and a node could take 10 to 50 s to stop. A stack taken during such a
stall showed the main loop in `pw_impl_node_set_io()` waiting for the data loop,
and the data loop in `pal_stream_write()` → `gsl_dp_write()` →
`gsl_signal_timedwait()`.

So a PCM sink (not the compressed offload sink, whose write does not wait for
the DSP) copies the buffer into a ring in `process()` and a writer thread of the
node calls `pal_stream_write()`. The PulseAudio plugin's PAL sinks do the same
for compressed playback: a thread of their own writes what the sink thread
hands over.

The writer works on locks and a semaphore only. It has no timer, no deadline
and no retry interval: it sleeps until `process()` queues a buffer, a control
call ends or the stream is stopped, and a PAL call that takes long makes it
late, not wrong.

* The ring holds 32768 frames (about 0.7 s at 48 kHz). `process()` copies into
  it under a short mutex, posts the writer's semaphore and never waits for PAL.
  If the ring is full the new buffer is dropped and counted (`playback writer
  ring is full, buffer dropped`, logged for the first drop and then every 256th).
* PAL gets what the PulseAudio plugin gives it: one buffer of the stream type
  per `pal_stream_write()`, always the same size, never a piece of a graph
  buffer. The size is a duration of the stream's own format: 5 ms for low
  latency (`pal_sink_ll`), 20 ms for deep buffer (`pal_sink_db`) and 25 ms for the
  other types (at 48 kHz, 2 channels, 16 bit that is 960 and 3840 bytes for the
  first two). It is the same number the plugin passes to
  `pal_stream_set_buffer_size()` after the open. A graph buffer that is larger
  or smaller than that is cut into such writes; the part that does not fill a
  write waits in the ring for the next graph buffer. PAL has its own default per
  type (`PalDefs.h`: 5 ms for low latency and 40 ms for deep buffer); the
  plugin's values are the PulseAudio plugin's, and whether PAL's DSP buffers
  follow `pal_stream_set_buffer_size()` for each type was not checked on
  hardware.
* The size follows the stream. When the client's rate, channel count or sample
  format changes (a new client on the same sink), the PAL stream is closed and
  opened again with the new format, and the buffer size, the writer's
  PAL write size and the ring's frame size are recomputed from it before the
  open. The PipeWire buffers of the link are not renegotiated by the plugin.
* The first buffer of a stream is silence and can be much larger than a graph
  cycle (8192 frames, the limit of the link buffer, where the cycle is 1024).
  `process()` takes at most one graph cycle from a buffer
  (`pw_stream_get_time_n()`). Without that, 171 ms of silence went to PAL in
  front of the first audio, which is five times the 32.15 ms
  cold-start goal of the speaker.
* The thread is created when the PAL stream is started and joined by the closer
  thread when the stream is closed. It asks for the realtime priority PipeWire
  uses for its own threads and runs at normal priority if that is refused. It
  shows as `pal-writer` in `top -H`.
* **Depth, not time, bounds the lag.** The queue is one or two PAL writes long
  when all is well, and can be longer for a moment (a burst of graph buffers, a
  change of the graph's quantum). If the DSP stops taking data for a while, the
  queue grows and the stream would stay late for good. Before each write the
  thread therefore looks at how much is queued: if that is more than a quarter
  of the ring (about 0.17 s at 48 kHz, 2 channels, 16 bit) and more than one PAL
  write, it drops the oldest audio so that one PAL write stays (`playback is N
  bytes behind, dropped` in the log). A burst or the few ms of queue that the
  graph's and the DSP's clocks leave in normal play never reach that depth.
* A short write from PAL (fewer bytes than asked) is continued with the rest. A
  write that returns an error, or no data at all, ends the thread; `process()`
  then closes the stream and the next buffer opens it again, as before.
* Stopping does not throw away what is queued. When the stream is closed (end
  of the client, a new format, a route change that reopens it) the thread plays
  the rest of the queue as PAL writes and fills the last write up with silence,
  as the PulseAudio plugin's sink does for its last buffer. A paused stream is
  not written to (see "Pause, resume, flush and drain"). The play-out has no
  time limit of its own: it is at most the ring's content, and every write in it
  returns when the DSP takes the data. It does not wait for PAL or the DSP to
  play out what they already have: `pal_stream_drain()` is a no-op for PCM
  streams in `SessionAlsaPcm` and only an end-of-stream marker with
  `SessionAgm`, so the plugin does not call it for PCM streams (a `Drain`
  command is played out by this thread).
* Audio that arrives while PAL is still being started (the start runs in a
  thread, and `process()` returns the buffers unplayed until it is ready) is not
  queued. Queueing it would make the stream permanently late by the start time,
  which is the opposite of the continuous-latency goal (10.44 ms). The time from
  `pal_stream_open` to `<node>: PAL stream started` in the log is that start.
* Closing a stream does not wait on the main loop. The node takes the thread
  away from `process()` under the ring's mutex, asks it to stop (a flag, a
  condition variable and the semaphore), and a short-lived closer thread joins
  it, stops the PAL stream and closes it. A write in flight returns when the DSP
  lets go of it: PAL cannot stop a stream in the middle of a write. The node can
  open a new PAL stream at once, but the start of it waits for this close when
  both run on the same device (see "Start, stop and device switch while audio
  runs"). PipeWire's own shutdown, and the removal of a node, wait for such
  threads on a condition variable before `pal_deinit()` and have no time limit:
  a PAL call that never returns holds the shutdown up.

What the thread does not do: it cannot make a DSP that takes no data play. If a
write never returns the stream is silent until it does, and its close waits in
the background thread. The cause of the slow writes on the target (about 150 ms
for a 2048-frame buffer with two sinks on one speaker device) is in PAL, AGM or
the DSP graph and was not found.

### Capture reader thread

`pal_stream_read()` is the same kind of call as the write: it returns when the
DSP has filled the buffer, and PAL holds the stream's mutex for that long. A
PCM source (`pal_source_db`, `pal_source_raw` and the other PCM
sources, not the Voice UI node) therefore has a reader thread, `pal-reader` in
`top -H`, and `process()` only takes what the thread has queued. The playback
writer and the capture reader are one design with one set of code: the same
structure (`struct pw_pal_io`), the same ring between the thread and
`process()`, the same realtime request, the same gate for control calls, the
same background close. Only the direction of the ring and the PAL call differ.

* The ring holds eight PAL buffers (rounded up to a power of two) and is filled
  in chunks of the PAL buffer size (`pal_stream_read()` is asked for one PAL
  buffer each time). `process()` never waits; what the DSP has not delivered yet
  is filled with silence in the buffer it gives to PipeWire. A read that finds
  the ring full is dropped and counted (`capture ring is full, a read of N bytes
  dropped`).
* The number of bytes `pal_stream_read()` returns is the number that is queued.
  Earlier the plugin ignored the return value and queued a whole buffer every
  time, so a short read put stale bytes of the previous read into the stream.
* A read that fails or returns no data is logged (`pal_stream_read returned N`)
  and not repeated at once: the reader waits until a control call on the stream
  (a start, a device switch) has ended, or the stream is stopped, and then reads
  again. There is no retry timer. A capture graph that fails a read and comes
  back by itself, with no control call, is therefore not read again until the
  stream is stopped and started; the node gives silence meanwhile.
* If `process()` did not run for a while, the ring holds more than a few
  periods. `process()` drops the old part and keeps the newest two chunks when
  more than four are queued, so a source does not stay late for ever after a
  stall (`capture: dropped N bytes of queued audio` at debug level).
* Closing the stream does not wait on the main loop: the stop and the close
  are done by the same closer thread as for a playback stream, after the read
  in flight has returned. Before this change a recorder stopped inside a
  stalled read blocked the main loop until the read returned.
* The PAL start of a source runs on the main loop, before the thread is created
  (`pw_pal_stream_start()`), after the wait for closers on the same device.
* A capture node also clears a stale buffer id from its `SPA_IO_Buffers` area
  (`pw_pal_capture_reset_io()`, called when PipeWire hands the node its io area
  and its buffers). When a link goes away PipeWire's stream clears the id of
  the buffer the consumer returned last only if the area says `HAVE_DATA`; a
  consumer that has just returned its last buffer leaves `NEED_DATA` and a
  valid id, and the next link's first cycle returns that buffer a second time.
  The buffer is then in the stream's free queue twice, `process()` is given it
  twice in a row, and every (buffers + 1)th block of the recording (every 5th
  with the plugin's 4 buffers) is a copy of the block before it, the real block
  being lost: a recording sounds robotic. It depends on the state the previous
  consumer left, so the first recording after a PipeWire start is clean and the
  repeats start with the second one. The plugin only reads and clears the
  area through the public `io_changed` and `add_buffer` stream events; a
  playback node is not touched. The line `X: dropped stale buffer id N from the
  io area` is logged at debug level (`PIPEWIRE_DEBUG=4`) each time it acts.

What it does not do: like the writer, it cannot make a DSP that delivers no data
deliver. Capture of a stuck graph is silence until the read returns. On hardware
the reader was tried with the built-in microphone source; the behaviour of the
other capture graphs of the target (including the headset source, whose
`pal_stream_read()` fails on the target) has not been checked.

### Start, stop and device switch while audio runs

PAL takes one mutex per stream for `pal_stream_write()`, `pal_stream_read()`,
`pal_stream_start()`, `pal_stream_stop()` and `pal_stream_set_device()`, and a
read or a write keeps it for as long as it waits for the DSP. The calls wait
for each other: a start or a device switch holds the I/O thread's next write or
read up, and a write in flight holds the start, the stop and the switch up.
None of that may reach the main loop or `process()`, and none of it may end the
stream or lose audio that does not have to be lost. The plugin gets there with
a mutex and a condition variable per I/O thread and a global one for the
closers, and without any timeout.

* **The I/O thread stands aside for a control call.** The thread that makes a
  start, a device switch, a pause, a resume or a flush on a stream with an I/O
  thread counts the call in `ctl` (`PW_PAL_CTL_CALL()`) before it calls PAL and
  uncounts it after, and wakes the I/O thread. The I/O thread looks at that
  count and at the `hold` flag before every PAL write or read (`pw_pal_io_gate()`)
  and sleeps on the condition variable while a control call is counted or the
  stream is held. PAL's mutex is not fair, and an I/O thread that comes back to
  it within microseconds can starve a call that waits for it; with the gate no
  I/O call competes with the control call, and the I/O call in flight when the
  control call arrives is the only one it waits for. `process()` goes on
  queueing into the ring meanwhile.
* **A failed read waits for the end of a control call.** A PAL that answers an
  I/O call with an error while it starts, stops or moves the stream does not
  have a dead stream. The reader therefore waits for the next control call that
  ended after the failed read (`ctl_done` is counted and the condition variable
  broadcast) before it reads again. A write that fails ends the writer and the
  next buffer opens the stream again.
* **The switch is not made on the main loop.** `pw_pal_card_set_devices()` only
  records the wanted devices and starts the device switcher, one thread per
  stream at a time. The thread drops `stream_lock` around
  `pal_stream_set_device()`, so a volume or another route is not held up by it,
  and goes on until the stream runs on the devices that are wanted, so a second
  route change that arrives during the first switch is applied right after it.
  If PAL refuses a switch, the thread puts the wanted devices back to the ones
  the stream runs on and tells the card to go back to that route, as for a
  refusal during the start. The route change that started it has been answered
  already at that point, so a refusal shows in the log and in the card's
  `Route` a moment later, not in the reply of `wpctl set-route`.
* **Closing never waits for PAL.** The stop and the close of every stream are
  done by the background closer thread, whatever PAL is doing: a write or read
  in flight, a start or a switch of a helper (which holds PAL's mutex, so the
  stop waits for it there and not on the main loop). A helper finds its stream
  gone when its call returns and does nothing more.
* **A start waits for a close on the same device.** The streams of one PAL
  device share its DSP backend (the speaker's `MI2S-LPAIF_SDR-RX-PRIMARY`
  for both `pal_sink_ll` and `pal_sink_db`). On the target the
  `pal_stream_start()` of a new stream returned -19 (`ENODEV`) when the stop or
  the close of the previous stream of that device ran at the same time: a
  client whose format differs from the default one makes the plugin close the
  stream it has just started and open another at once, and the close of the
  first (its stop waits for its own 60 ms start) tore the backend down under
  the second start. The closer list therefore holds the devices of every stream
  being closed. The playback starter thread (and the capture start, which runs
  on the main loop) looks at that list before `pal_stream_start()` and, while a
  closer is left for one of its devices, waits on the condition variable that
  every closer broadcasts when it ends. There is no time limit. A stream that
  is closed while its starter waits is not started. The wait covers the closes
  that began before the start; one that begins while another stream's start is
  running on the same device is not covered. The capture start waits on the
  main loop, for about the time the close of the same device takes.
* **An open waits for a close of the same stream type.** PAL gives every
  stream the lowest free instance number of its stream type and direction when
  it is *opened* (`ResourceManager::getStreamInstanceID()`, the graph key
  `0xAB000000`) and takes it back when the stream is closed (`~StreamPCM`). A
  format change closes the node's PAL stream in the background and opens the
  next one at once, so for a moment the old stream still holds instance 1 and
  the new one is opened with instance 2. The ACDB of the target has no graph
  for it: `graph_open` logs `pcm_plug_open: failed to open plugin` and
  `pal_stream_start()` returns -19. The start wait above comes too late for
  this, the instance is fixed at the open. The closer list therefore also
  holds the PAL stream type and direction of the stream. Before
  `pal_stream_open()`, `pw_pal_stream_start()` asks `pw_pal_start_deferred()`:
  when a closer of that type and direction is left, the node goes on a list and
  `pw_pal_stream_start()` returns. The closer thread that ends the last close of
  that type and direction signals the node's event, and the main loop runs the
  start. There is no time limit and nothing blocks: the main loop and the data
  thread keep running while PAL closes, however long that takes. A node that
  left STREAMING meanwhile is not started (its next Start asks again), a stream
  another start has opened meanwhile is left alone, and a node that is torn
  down leaves the list first. Two streams that are really open at the same
  time (two clients on nodes of one PAL type, for example `pal_source_db`
  and a second capture client) still get instances 1 and 2: that needs the
  instance 2 graph in the ACDB and the plugin cannot change it.
* **What is lost.** Audio that arrives while `pal_stream_start()` runs is not
  played. After a long switch the writer's depth rule drops the oldest of what
  queued up, because that audio would stay late for good (`playback is N bytes
  behind, dropped`); a capture stream gets silence for the time of the switch. A
  switch or start that outlasts the ring (0.7 s) also drops buffers that do not
  fit. A switch that is short enough for the queue to stay under the depth rule
  loses nothing.
* **What can hang.** The waits above and the wait at shutdown have no time
  limit, which is what lets them be exact. The price is that a PAL call that
  never returns (a start, a stop, a write the DSP never takes) holds up what
  waits for it: the start of a stream on the same device, the destroy of the
  node and the shutdown of PipeWire. The main loop and `process()` are not among
  them, except for the start of a capture stream, which waits on the main loop
  for a close of the same device.

### Pause, resume, flush and drain

What reaches the plugin is the state of its `pw_stream`: `PAUSED` when no
client is linked to the node (a client that corks its stream does the same:
`pa_stream_cork()` in pipewire-pulse becomes `pw_stream_set_active(false)`),
and `STREAMING` when one is. A flush or a drain reaches a node the plugin owns
only as a node command (`pw-cli send-command <node-id> Flush '{}'`, or
`Drain`): `pw_stream_flush()` of a client goes to the node of the client's own
stream, which holds the client's buffer, and never to the sink.

The PulseAudio plugin does this for its compressed sink only (the flush
callback is `pal_stream_pause()` and `pal_stream_flush()`, the drain callback
is `pal_stream_drain(PAL_DRAIN_PARTIAL)`); its PCM sinks never pause. Here the
PCM sinks pause as well, because that keeps the DSP stream open and avoids the
PAL start time at every uncork. If anything of it fails the plugin does what
it did before: it closes the PAL stream, and the next buffer is a cold start.

A pause, a resume, a flush or a drain runs in a control thread of its own per
stream, so the main loop only records what is wanted and is never held up. The
thread does the steps in this order: pause, flush, resume, a route change that
waited, drain. Several commands that come in while it runs are folded into one
run. Its steps and the writer meet at two points: the writer's `hold` flag and
the drain request, both on the writer's mutex and condition variable.

* `PAUSED` asks the writer to play out what it has queued (a drain request that
  the writer answers when it has written up to the write position at the time of
  the request), then holds it: the writer rests between two PAL writes
  (`parked`), and only then does the thread call `pal_stream_pause()`. The
  writer is parked first on purpose: PAL keeps the stream mutex for the whole of
  a write, and a write into a paused PCM stream blocks, so the later
  `pal_stream_resume()` would wait behind it for ever. `process()` goes on
  queueing into the ring meanwhile. A compressed offload node writes from
  `process()`: it stops accepting buffers and waits for the writes already in
  flight (`wr_lock`) before the pause.
* `STREAMING` after a pause calls `pal_stream_resume()` and lets the writer go
  (`<node>: PAL stream resumed`). The PAL start time is not paid again. The
  pause is logged as `<node>: PAL stream paused`.
* `Flush` throws away what the writer has queued, with the writer held. For a
  deep buffer, PCM offload and compressed stream the plugin then calls
  `pal_stream_pause()`, `pal_stream_flush()` and `pal_stream_resume()`, so that
  what PAL holds is dropped as well (PAL flushes only a paused stream). A low
  latency stream ignores `pal_stream_flush()`, so there only the plugin's queue
  is dropped and the PAL stream is not paused (`<node>: flushed (queue only)`,
  otherwise `<node>: flushed`). A failed `pal_stream_flush()` is only a warning.
  A `Flush` of a corked stream drops the queue and flushes PAL, and the stream
  stays paused.
* `Drain` plays out the queue (`<node>: drained`). A PCM stream is drained by
  the writer up to the write position at the time of the command, so audio that
  keeps arriving does not make it run on. A compressed offload stream calls
  `pal_stream_drain(PAL_DRAIN_PARTIAL)`, as the PulseAudio plugin does. A drain
  of a corked stream has nothing to play out and is skipped.
* WirePlumber suspends a node that has been idle for about 5 s (the format is
  cleared). That closes a paused PAL stream; the writer is let go first, so
  nothing is written into the paused stream, and the next start is a cold
  start. Until then the PAL stream stays open, which costs power. The node
  property `pal.pause = false` turns the pause off for a node: `PAUSED` then
  closes the PAL stream as before. SVA and capture nodes never pause.
* A route change while the stream is paused waits for the resume and is applied
  after it.
* If `pal_stream_pause()`, `pal_stream_resume()` or the pause for a flush fails,
  the stream is closed (in the closer thread) and the node does not pause in
  PAL again; the next `STREAMING` is a cold start. A writer that cannot come to
  rest because it is stopping or has failed makes the pause fail the same way
  (`could not pause the PAL stream, closing it`), without switching the pause
  off.
* Audio that arrives while the PAL pause, flush or resume is slow fills the ring
  and is trimmed by the depth rule, which is the latency bound. With PAL calls of
  a few ms nothing is lost.
* The compressed offload paths (`wr_lock`, `pal_stream_drain`) were only
  reviewed, and nothing of this has been heard on hardware.

## Volume and mute

Every sink and every source node keeps its own volume, mute and channel
volumes for as long as the node lives, and PAL applies them to that node's
stream. The Voice UI node is the one exception (see the last bullet below):

* **Saved.** A volume set while no stream is open (an idle sink or source) is
  kept. The
  plugin sends no volume of its own: a new PAL stream runs at 1.0, and
  nothing is sent after `pal_stream_start()` unless the volume asks for
  something else.
* **Applied when the stream starts.** Right after `pal_stream_start()` returns
  (in the starter thread for a sink, in `pw_pal_stream_start()` for a source),
  and before the node is declared ready, a saved volume that differs from 1.0
  (a gain below 1.0, or mute) is sent with `pal_stream_set_volume()`. A
  volume that arrives while the stream is still starting is picked up there
  too. A saved gain of 1.0 is not sent: that is what PAL already has. This
  matters because WirePlumber writes a volume to every node (1.0 for a node
  that nobody has touched); that default does not reach PAL.
* **Applied while it runs.** A volume set while a stream is open
  (`wpctl set-volume`, `wpctl set-mute`) is sent to that node's stream at
  once, under the node's `stream_lock`, also when it is 1.0, because the
  stream may be at a lower volume. Other nodes are not touched; nothing is
  copied between nodes.

The volume is set from either place, both ending in the same code:

* a write on the node's `Props` (`wpctl set-volume`, `wpctl set-mute`,
  `pw-cli`, and `pactl` when the sink has no card);
* the card's `Route` with `save = true`, which is how `pipewire-pulse` writes
  the volume of a device that belongs to a card. The card hands the volume to
  the node, which also passes it on to its `Props` so that the node reads back
  what was set. The default volume WirePlumber writes when it applies a route
  has `save = false` and is ignored, so plugging headphones does not change the
  volume of a running stream.

What PAL gets, and what stays with PipeWire:

* PAL gets one gain between 0.0 and 1.0 for the stream: the loudest channel
  volume times the master volume, 0.0 when muted. These are the linear
  amplitudes of `Props`, so `wpctl set-volume 0.5` (which is a cubic 0.125)
  sends 0.125, the same loudness curve the software volume had. The
  PulseAudio plugin sends the volume as the mixer shows it (0.5 for 50 %)
  instead; if that curve is wanted here, the cube root of the gain is the one
  place to change, in `pw_pal_node_gain()`.
* PAL cannot amplify: 150 % in `pactl` is sent as 1.0 and is still read back
  as 150 %. A balance (different left and right volumes) is read back but PAL
  gets the louder value, as with the PulseAudio plugin.
* The adapter of a playback node is told to apply at most unity
  (`channelmix.min-volume` and `channelmix.max-volume` set to 1.0 in the stream
  properties, unless the node configuration sets them), so the volume is
  not applied twice: without this a node at 50 % would play at 25 %. The adapter
  goes on storing and reporting the volume, so clients read back what they set.
  Mute is applied by both, which does no harm. Capture nodes are not clamped:
  see the next bullet.
* PAL's volume is a calibration level chosen for playback (`VOLUME_LVL` in PAL's
  `PayloadBuilder`, sixteen levels), and `pal_stream_set_volume()` itself does
  not look at the direction of the stream. Whether a capture graph has a volume
  calibration for it depends on the ACDB data of the product, and PAL reports no
  error to the plugin when it has none. Source nodes are therefore sent the
  volume exactly like sinks, but their adapter is left alone, so in dsp mode the
  software volume of the convert node keeps working as before and is applied in
  addition if PAL applies the volume too (a source at 50 % may then record at
  25 %). With `51-pal-no-dsp.conf` there is no software volume and PAL is the
  only place the volume is applied: if the capture graph has no calibration for
  it, a source's volume reads back what was set and changes nothing in the audio.
  This was not tried on hardware.
* The node publishes its volume, mute and channel volumes as `Props` itself
  (sinks and sources, not the Voice UI node, through the public
  `pw_stream_update_params()`). It does so when the stream is created and again after every volume write,
  because the stream does not keep a `Props` it was given. In the default dsp
  mode the adapter's convert node already reports a volume, so the node then
  shows two identical `Props` objects (the convert node's first, which is the
  one `wpctl` reads). With `51-pal-no-dsp.conf` the adapter is in passthrough
  mode and has no convert node, so this is the only `Props` the node has:
  without it `wpctl status` showed `vol: 0.00` and `wpctl set-volume` did
  nothing. The publication is queued to the next turn of the main loop
  (`pw_loop_signal_event()`); done from inside the `param_changed` callback
  the first write while a stream ran did not reach the convert node in dsp mode.
* What the published `Props` hold: 1.0 for each channel until something is
  written, then what was written. The number of `channelVolumes` is the one
  last written (2 for `wpctl`), not the channel count of the stream, which does
  not matter because PAL gets one gain for all channels. `wpctl` reads and writes
  `channelVolumes` and ignores the master `volume`: `pw-cli set-param <node>
  Props '{ volume: 0.5 }'` reaches PAL (as the master, times the loudest
  channel) but `wpctl get-volume` does not show it.
* PAL refusing a volume is logged (`PAL refused the volume ...`) and the volume
  stays saved. It does not fail a route change.
* The Voice UI node (`pal_source_voice_ui`) has no volume of its own: it is a
  keyword detection stream, `StreamSoundTrigger` has no `setVolume`, and the
  node is not a normal capture. It keeps PipeWire's software volume as before.
  With `51-pal-no-dsp.conf` it has no volume at all (passthrough, no convert
  node): `wpctl status` shows `vol: 0.00` for it, and `wpctl set-volume` and
  `set-mute` change nothing. The plugin still publishes a `Props` for it, with
  an empty `params` struct and no volume property. Without any `Props` the
  enumeration of the node's `Props` fails, WirePlumber's activation of the node
  never ends, and WirePlumber sets no default sink or source and makes no link.
  (A `Props` object with no property is not accepted.)

## Audio format

The sample rate, channel count and bit width PAL is opened with follow the
client when the configuration for that is installed. This is separate
from routing and works with or without the card. See `pal-audio-format.md`.

## Supported devices per target

`pw-pal-card.conf` lists every route a board might have, and a given target has
only some of the PAL devices. `configs/pw-pal-targets.conf` says which, per
target, so the card publishes only the routes the target supports. It is
a PipeWire configuration fragment (installed next to `pw-pal-card.conf`):

```
pal.targets = [
    {   target = [ "qcs9100_ridesx" ]
        devices = [ OUT_SPEAKER OUT_AUX_DIGITAL IN_SPEAKER_MIC ]
    }
]
```

The target is chosen the way PAL chooses its own per-target files. The card
reads the name of the ALSA sound card (the text after the driver name in
`/proc/asound/cards`, first card that is not a USB card, as PAL does) and turns
it into the same key: `qcs9100-ridesx-snd-card` gives `qcs9100_ridesx`, the
suffix of PAL's `resourcemanager_qcs9100_ridesx.xml`. The entry is the first
that names, in this order, the key, the key without its last part (the
variant), and `default`.

A route is published only if every device in its `pal.device` is listed, so
`speaker+headphones` needs both `OUT_SPEAKER` and `OUT_WIRED_HEADSET`. A route
that is not published has no port, no jack watch and no PAL calls. A node whose
logical device is left without any route is not created (the log says so), and
PipeWire starts normally. A node on a device that no route lists at all is still
a configuration error, with or without a target entry. If no route is left the
card is still created, empty, and no node is.

| Situation | Result |
|---|---|
| no `pal.targets` anywhere | every route is published (info line) |
| sound card name unreadable or no entry for it, and no `default` | every route is published, with a warning naming the keys that were tried |
| entry found | only its routes are published |
| entry for the key exists but is malformed | the module fails and PipeWire does not start, like a malformed `card.routes` |
| a device name the card has no routes for | ignored, so a list copied from PAL's XML works as it is |
| a misspelt device name | ignored too; the route it should have enabled is logged as skipped, naming the device |

`pal.targets` may appear in several configuration files. They are searched in
the order PipeWire reads them, and for a key present in two files the first
one wins. Keys are case sensitive, like PAL's file names. The `card.sound-card`
argument of the card module replaces the name read from ALSA, to try another
target on a board or when the kernel's name differs from the one PAL expects.

The lists shipped in `configs/pw-pal-targets.conf` were generated from the
`in-device` and `out-device` ids in PAL's `configs/qcom/IoT/*/resourcemanager_*.xml`,
reduced to the devices the card can route. They say what PAL can open on a
target, not what is wired on a given board. Their keys are PAL's file names,
and whether a board's kernel reports a sound card name that produces the same
key has not been checked on hardware.

## Known limits

* `wpctl get-route` is not in every WirePlumber 0.5.x release. `wpctl
  set-route`, `pw-cli` and `pw-dump` work in all of them.
* `pactl set-sink-port` returns success even when the card refuses the route,
  because `pipewire-pulse` answers before the card does. Check `Active Port`.
* `pactl` does not list the compressed offload sink.
* With `51-pal-no-dsp.conf` the Voice UI node has no volume control (`vol: 0.00`
  in `wpctl status`), and the volume of the capture nodes only has an effect
  if the capture graph has a volume calibration; see "Volume and mute".
* PipeWire 1.4.2 (Debian trixie) does not compile `pw-pal-plugin.c`: it uses
  `spa_audio_info_mp3.channel_mode`, which that version does not have. This is
  not caused by the card code, which compiles against 1.4.2 and 1.6.12.
* Two PCM sinks and two sources were run together on the board without a
  plugin error and without a -19 from PAL, but the audio was not checked by
  ear; see "Playback writer thread" for what the thread can and cannot fix.
* The waits for a closing stream, for a start on the same device and at shutdown
  have no time limit, so a PAL call that never returns holds up the start of the
  next stream on that device, the removal of the node and the exit of PipeWire.
* PCM sinks and sources publish no `size` and `stride` in their `ParamBuffers`
  (inherited from `master`: the list has `SPA_PARAM_BUFFERS_blocks, 0`, and the
  bare `0` ends the pod after `buffers`, so what follows it is never built).
  The size of the link's buffers is therefore the client's, and the plugin
  does not renegotiate it when the stream format changes; the PAL write size
  follows the format regardless (see "Playback writer thread"). The offload
  node writes `SPA_POD_Int(1)` and is not affected.
* With the default `default.clock.allowed-rates` the graph runs at 48 kHz and
  the client is resampled. For PAL to be opened with the client's rate (and for
  the 5 ms and 20 ms writes to be what the graph delivers) the graph has to
  follow the client, which `pw-pal-rates.conf` does for 8 to 192 kHz. 352.8,
  384, 705.6 and 768 kHz are not in that list.
* The sound card name is read from `/proc/asound/cards` once, when the card
  module loads. PAL has to have found the card by then (it waits for it in
  `pal_init`), so the file exists on a real board.
* A corked PCM stream stays open in PAL until WirePlumber suspends the node
  (about 5 s); that is the price of an uncork without the PAL start time. A
  client that wants the cold start has to wait longer than that between runs,
  or set `pal.pause = false` on the node.
* A PAL `pause`, `flush` or `resume` that takes hundreds of ms makes the audio
  that arrives meanwhile queue up, and the part that does not fit in the ring or
  exceeds the depth rule is dropped. With calls of a few ms nothing is
  lost.
* A capture read that fails is not tried again until a control call on the
  stream ends or the stream is stopped (see "Capture reader thread").
* `Flush` and `Drain` reach a plugin sink only as node commands
  (`pw-cli send-command`); a client's `pw_stream_flush()` does not.
* A `pal.targets` file is read when PipeWire starts. Changing it needs a
  restart of PipeWire.

## Validation

Replace `<card>` with the card's global id and `<node>` with a node id. Both
are shown by `wpctl status` or the first command.

### Debug output

```
PIPEWIRE_DEBUG=3            # info level: everything listed below appears
WIREPLUMBER_DEBUG=2,s-device:4   # WirePlumber's route decisions and "keeping route"
journalctl --user -f -u pipewire -u wireplumber -u pipewire-pulse
```

Lines to look for (the system-wide service names differ on Yocto):

| Line | Meaning |
|---|---|
| `card 'pal_card' registered with N routes (device id <card>)` | card created |
| `node 'X' on card 'pal_card' device D, PAL device P` | node bound to logical device D |
| `jack 'Headset Jack': switches A -> B` | jack event (bitmask 1 = headphone, 2 = lineout, 4 = microphone) |
| `route 'R': availability A -> B` | availability change (1 = no, 2 = yes) |
| `device D: route 'A' -> 'B'` | route actually changed |
| `route 'R' is not available` | request refused |
| `jack 'J' not found: no plug detection for it` | no input device has that name (warning) |
| `route 'R' is always available: jack 'J' is not found` | the route is used without plug detection |
| `route 'R' stays unavailable: PAL needs its connection event` | a `pal.connection` route whose jack is missing |
| `route 'R': PAL device D connected` / `disconnected` | the card told PAL about a `pal.connection` endpoint (a plug event, or the start or the end of the card for a route without a jack) |
| `jack 'J': error or hang-up on the input device` | the input device of the jack went away; the jack is taken as unplugged (`switches A -> 0`) and its routes become unavailable |
| `X: pal_stream_open: stream type T, N device(s), first PAL device id P, R Hz, C channel(s), B bit (PAL format 0x..)` | **PAL stream type, device and format at open** (the format part is described in `pal-audio-format.md`) |
| `X: pal_stream_set_device: N device(s), first id A -> B` | **PAL device change on a running stream** |
| `pal_stream_set_device failed: E, staying on device A` | PAL refused; route unchanged (the card is told to go back, `device D: stream stayed on route ...`) |
| `playback is N bytes behind, dropped` | the DSP stopped taking data for a while; the writer dropped the oldest audio so that one PAL write stays |
| `playback writer ring is full, buffer dropped (N so far)` / `capture ring is full, a read of N bytes dropped (N so far)` | `process()` or the reader found the ring full; the first drop and then every 256th is logged |
| `pal_stream_write failed: E` | a write returned an error or no data; the writer ended and `process()` closes the stream, the next buffer opens it again |
| `pal_stream_read returned N` | a read failed or returned no data; the reader waits for the end of the next control call before it reads again |
| `X: dropped stale buffer id N from the io area` (debug level, `PIPEWIRE_DEBUG=4`) | a capture node cleared the id of a buffer the previous consumer had already returned; without it a recording repeats every 5th block |
| `<node>: PAL stream started` / `paused` / `resumed` | the end of the PAL start, pause or resume of a node; the time from `pal_stream_open` to `started` is the PAL start time |
| `<node>: flushed` / `flushed (queue only)` / `drained` | a `Flush` or `Drain` node command was carried out; `(queue only)` is a low latency stream, where PAL has no flush |
| `getSelectorValues: Instance: 2` (PAL's own log) | a stream was opened while another of its type and direction was still open; the plugin defers such an open until the close is done (see "Start, stop and device switch while audio runs"), so this line marks a case that was not covered |
| `keeping route 'R' on device ID D` (WirePlumber) | keep-route hook acted |
| `PAL card present, switching off alsa_card.platform-...` (WirePlumber) | the ALSA card of the SoC was switched off |
| `no PAL card: node.features.audio.no-dsp = false` (WirePlumber) | no PAL card; the ALSA card is used with the stock adapter |
| `sound card 'S': using the pal.targets entry 'K' with N supported PAL device(s)` | target entry chosen |
| `route 'R' skipped: PAL device D is not supported on sound card 'S' (pal.targets entry 'K')` | route not published |
| `pal.targets has no entry for sound card 'S' (tried ...): every route of the card is accepted` | nothing matched, no filtering |
| `node 'X' is not created: card 'C' has no route for device D on this target` | node left out |

PAL stream types: 1 low latency, 2 deep buffer, 3 compressed, 9 raw, 17 voice UI.
PAL device ids: 3 speaker, 4 wired headset, 9 aux digital (DP), 10 HDMI.

### Test cases

| # | Case | Commands | Expected |
|---|---|---|---|
| 1 | Card discovery | `pw-cli ls Device`<br>`pw-dump \| jq '.[] \| select(.info.props["device.api"]=="pal") \| {id, name: .info.props["device.name"]}'`<br>`wpctl status` | one `device.api = pal` device; nodes have `device.id = <card>` and `card.profile.device` 0 to 4 |
| 2 | Sinks and sources | `pactl list short sinks`<br>`pactl list short sources` | `pal_sink_ll`, `pal_sink_db`, `pal_source_db`, `pal_source_raw`, `pal_source_voice_ui` (the offload sink is not shown by pactl) |
| 3 | Routes | `pw-dump <card> \| jq '.[0].info.params.EnumRoute[] \| {index,name,direction,available,devices}'`<br>`pw-dump <card> \| jq '.[0].info.params.Route[] \| {device,index,name}'`<br>`pactl list sinks \| grep -E 'Active Port\|available'`<br>`wpctl get-route <node>` | all routes listed with their availability; one active route per logical device; ports visible in pactl |
| 4 | Manual switch, pactl | `pactl set-sink-port pal_sink_ll headphones`<br>`pactl set-source-port pal_source_db headset-mic` | with the endpoint plugged: `Active Port` changes, log shows `pal_stream_set_device ... A -> B` |
| 5 | Manual switch, wpctl / pw-cli | `wpctl set-route <node> <index>`<br>`pw-cli set-param <card> Route '{ index: <i>, device: <d>, save: true }'` | same as 4; `<index>` from EnumRoute, `<d>` is the logical device |
| 6 | Unavailable route | set a route whose jack is not plugged | `pw-cli` reports `No such device`; `pactl` reports success but `Active Port` and the log show the route was refused; no PAL call |
| 7 | Hotplug, headphones | plug the headset jack, then unplug | route `headphones` becomes available and is selected for the playback sinks; on unplug they return to `speaker`. A playing stream keeps the same PAL stream (no `pal_stream_close` / `pal_stream_open` lines) |
| 8 | Hotplug, headset mic | plug a headset with a mic while recording | `headset-mic` becomes available but stays unselected (`builtin-mic` has the higher priority) and recording continues; select `headset-mic` by hand, then unplug: the sources return to `builtin-mic` |
| 9 | Hotplug, DP / HDMI | connect and disconnect the display | log shows the PAL `DEVICE_CONNECTION` notification, then `set_device` to 9 or 10; on disconnect the card falls back first, then tells PAL |
| 10 | Fallback | select headphones, unplug them while playing | the streams move to `speaker`; the card moves every node that was on `headphones` |
| 11 | Keep user choice | with headphones plugged, put a sink on `speaker` (all sinks follow, test 33), then plug and unplug the headset mic | the sinks stay on `speaker`, no `set_device` for them (needs the WirePlumber hook) |
| 12 | Switch during playback | `pw-cat -p --raw --rate 48000 --channels 2 --format s16 --target pal_sink_ll /dev/zero &`, then test 4 | audio continues; same stream handle; stream type in the open line is unchanged |
| 13 | Switch during recording | `pw-cat -r --raw --rate 48000 --channels 2 --format s16 --target pal_source_db /dev/null &`, then test 4 | same as 12 |
| 14 | Concurrency | run two playbacks and two recordings, then plug and unplug the headset | each stream gets its own `set_device`; stream types are unchanged (1, 2, 2, 9) |
| 15 | PAL failure | make `pal_stream_set_device` fail for one device | log shows `staying on device A`; the card's `Route` still shows the previous route; the stream keeps playing |
| 16 | Switch during start | switch while a stream is still opening (slow start) | `set_device` is logged only after `pal_stream_start` has returned |
| 17 | Compressed offload (regression) | play MP3 or AAC to `pal_sink_compress` as before | log shows `stream type 3`; no PAL stream is opened while the node is idle; route switches use `set_device` |
| 18 | Voice UI (regression) | use `pw-voiceui` as before | `pal_source_voice_ui` has no `device.id`; it never appears in a route change |
| 19 | Nodes without the card | a configuration of your own that loads the module with per-node arguments and no `card.name` (the former `pw-pal-plugin.conf`, which is no longer shipped) | per-node behaviour and PAL call sequence unchanged, except that the volume 1.0 the plugin used to send after every start is gone (tests 41 and 49) |
| 20 | PAL routing check | during 4 to 14 run `PIPEWIRE_DEBUG=3 pipewire` and filter for `pal_stream_open` and `pal_stream_set_device` | the stream type at open never changes; only the device id changes |
| 21 | No targets file | start with `pw-pal-card.conf` only | all 8 routes published; info line `no pal.targets configured` |
| 22 | Target entry | add `pw-pal-targets.conf`; `cat /proc/asound/cards`, or put `card.sound-card = "qcs9100-ridesx-snd-card"` in the card module args; `PIPEWIRE_DEBUG=3 pipewire 2>&1 \| grep -E 'pw-pal-target\|skipped\|not created'` | `using the pal.targets entry 'qcs9100_ridesx'`; routes `speaker`, `dp` and `builtin-mic` only, the other five logged as skipped; all five nodes created |
| 23 | Jack of a dropped route | on that target plug the headset jack, then DP | the headset jack is not opened and nothing changes; DP makes `dp` available and the playback sinks move to it, with `DEVICE_CONNECTION` sent to PAL |
| 24 | Node without a route | an entry with only `OUT_SPEAKER` | `pal_source_db` and `pal_source_raw` are not created, logged as such; PipeWire starts and the sinks play |
| 25 | No supported route | an entry with only devices the card has no route for | `supports none of the routes`; the card exists with no routes, no PAL node is created, PipeWire and WirePlumber run |
| 26 | Lookup order | sound card `foo-bar-baz-snd-card` with entries `foo_bar`; sound card `unknown-board-snd-card` with only `default` | the first uses `foo_bar` (key without variant), the second uses `default` |
| 27 | No match | sound card `unknown-board-snd-card` and the shipped file; then no `/proc/asound/cards` at all | warning with the keys tried, or `the sound card name is unknown`; all routes published |
| 28 | Two files | an entry only in the second file; the same key in both | the second file's entry is found; for the same key the first file wins |
| 29 | Malformed entry | `{ target = "x" }` without `devices` for the sound card in use | error `needs a devices array`, then `could not load mandatory module "libpipewire-module-pal"`; PipeWire does not start |
| 30 | Misspelt device | `OUT_SPEKER` in a list | the `speaker` route is logged as skipped for `OUT_SPEAKER` |
| 31 | Jack not found | the `jack` of `headphones` and `headset-mic` names an input device that does not exist | warning `jack ... not found`, both routes logged as always available, `speaker` (the highest priority) is the active route of the playback sinks and `builtin-mic` of the sources, and the default sink and source are set |
| 32 | Jack not found, `pal.connection` | the `jack` of `dp` names an input device that does not exist | `route 'dp' stays unavailable`; no `DEVICE_CONNECTION` call to PAL; the other routes are unaffected |
| 33 | One route for all sinks | two playbacks on `pal_sink_ll` and `pal_sink_db`, headphones plugged; `wpctl set-route <pal_sink_db node> <speaker>` | the `Route` of devices 0, 1 and 2 is `speaker`; `set_device` is logged once for each running stream; no further route change follows (WirePlumber's reply is a no-op) |
| 34 | A node the route cannot serve | a copy of `dp` with `devices = [ 0 1 ]` in the config, DP plugged (WirePlumber puts devices 0 and 1 on it); `wpctl set-route <dev 0 node> <speaker>`, then `<dev 0 node> <dp>` again | the first moves devices 0, 1 and 2 to `speaker`; the second moves 0 and 1 to `dp`, device 2 (offload) stays on `speaker` |
| 35 | Sources | headset mic plugged; `wpctl set-route <pal_source_db node> <headset-mic>` | devices 3 and 4 are on `headset-mic`, the sinks are untouched |
| 36 | Automatic selection is not undone | with the same copy of `dp`, plug DP while the offload sink is on `speaker`; `pw-cli set-param <card> Route '{ index: <speaker>, device: 2, save: false }'` | after the plug devices 0 and 1 are on `dp` and stay there; the request for device 2 moves nothing. The same request with `save: true` moves all three to `speaker` |
| 37 | `pactl` | `pactl set-sink-port pal_sink_compress speaker`, then `pactl set-sink-port pal_sink_ll headphones` | all sinks that the route serves follow, whichever sink was named |
| 38 | PAL refuses one node | one playing stream on `pal_sink_db`, PAL fails `pal_stream_set_device` for the headphones device; `wpctl set-route <pal_sink_ll node> <headphones>` | devices 0 and 2 are on `headphones`, device 1 stays on `speaker` and keeps playing; the log shows `device 1 stays on route 'speaker' while device 0 moved to 'headphones'` |
| 39 | Unavailable route | `pw-cli set-param <card> Route '{ index: <dp>, device: 0, save: true }'` with DP unplugged | `No such device`; no device moves |
| 40 | Opt out | `card.route-sync = false` in the card module args; `wpctl set-route <pal_sink_db node> <speaker>` with headphones plugged | only device 1 moves |
| 41 | No volume after the start | start a playback on `pal_sink_ll` with WirePlumber running (it writes volume 1.0 and mute off to the node) and read the PAL calls after `pal_stream_start` | no `pal_stream_set_volume` at all: not the hardcoded 1.0 of the old plugin, and not WirePlumber's default 1.0 either (the early return for a unity gain in `pw_pal_apply_volume_locked()`) |
| 42 | Volume while running | playback of a tone on `pal_sink_ll`; `wpctl set-volume <node> 0.5`, `pactl set-sink-volume pal_sink_ll 30%`, `wpctl set-mute <node> 1`, then `0` | one `pal_stream_set_volume` for that stream each time: 0.125, 0.027, 0.000, 0.027; `wpctl get-volume` and `pactl get-sink-volume` read back 50 % and 30 %; the level of the audio that reaches PAL is unchanged, except for the mute |
| 43 | Saved for the next stream | stop the playback, `wpctl set-volume <node> 0.6`, start it again | nothing is sent while idle; after the next `pal_stream_start` the volume 0.216 is sent before the first write |
| 44 | Per node | two playbacks on `pal_sink_ll` and `pal_sink_db`, set the volume of one | only that stream gets a `pal_stream_set_volume` |
| 45 | Route volume | `pw-cli set-param <card> Route '{ index: 0, device: 0, save: true, props: { mute: false, channelVolumes: [0.5, 0.5] } }'`, then the same with `save: false` and 0.9 | the first is sent to PAL (0.5) and read back by `wpctl get-volume`; the second changes nothing |
| 46 | Limits | `pactl set-sink-volume pal_sink_ll 150%`, then `100% 40%` | PAL gets 1.0 both times; `pactl get-sink-volume` reads 150 % and then 100 % / 40 % |
| 48 | Capture (changed) | `wpctl set-volume <pal_source_db node> 0.5` while recording | one `pal_stream_set_volume` for the capture stream (0.125); the node reads back 0.50. Before the volume of all sources was handled by PAL this made no PAL call |
| 49 | Back to 1.0 while running | playback on `pal_sink_ll`, `wpctl set-volume <node> 0.5`, then `1.0` | both are sent (0.125, then 1.000): the stream was lower, so a set to 1.0 is not skipped |
| 50 | Back to 1.0 while idle | set 0.5 while running, stop, `wpctl set-volume <node> 1.0`, start again | nothing is sent at the start: PAL's own 1.0 is the right volume |
| 51 | Mute while idle | stop the playback, `wpctl set-mute <node> 1`, start again; then unmute while idle and start again | the first start sends 0.000 right after `pal_stream_start`; after the unmute the next start sends nothing |
| 52 | No-dsp, `wpctl` | `51-pal-no-dsp.conf` installed; `wpctl status`; then the sequences of tests 41, 42, 43, 50 and 51 on `pal_sink_ll` | the three sinks read `vol: 1.00` (0.00 before the plugin published its `Props`); the PAL calls are the ones of dsp mode: nothing at the start, 0.125 then 1.000 while running, 0.125 after the next start when saved while idle, 0.000 for a mute saved while idle |
| 53 | No-dsp, `pactl` and `pw-cli` | running playback on `pal_sink_ll`; `pactl set-sink-volume pal_sink_ll 40%`, then `pw-cli set-param <node> Props '{ volume: 0.5 }'`, then `pw-cli set-param <node> Props '{ channelVolumes: [ 0.2, 0.8 ] }'` | PAL gets 0.064, 0.032 (0.5 times the 0.064 still saved) and 0.400 (0.5 times 0.8); six `wpctl set-volume` in a row end at the last value (PAL 0.032, `wpctl get-volume` 0.40) |
| 54 | No-dsp, Voice UI | `wpctl get-volume`, `wpctl set-volume <pal_source_voice_ui node> 0.5`, `wpctl set-mute <node> 1` | the node reads 0.00 before and after (its `Props` has no volume property), and no PAL call is made (the capture nodes are test 58). Each restart of WirePlumber (`systemctl restart wireplumber`, repeated) sets a default sink and source |
| 55 | Four channels | no-dsp, a 4-channel s16 playback on `pal_sink_ll`; `wpctl set-volume <node> 0.5` | `pal_stream_open` with `ch=4`; one `pal_stream_set_volume` with n=4 and 0.125 on each channel; the node's `channelVolumes` read back as two entries of 0.125 |
| 56 | First write, dsp mode | dsp mode, running playback; the first write is `pw-cli set-param <node> Props '{ channelVolumes: [ 0.5, 0.5 ] }'`, then 0.4, then `wpctl set-volume <node> 0.7` | after each write both `Props` objects (the convert node's and the plugin's) hold the new value; `wpctl get-volume` reads 0.70 at the end |
| 57 | Churn and stop | eight rounds of two playbacks (`pal_sink_ll`, `pal_sink_db`) started, written with `wpctl set-volume` and `set-mute`, killed; then PipeWire stopped | the same PipeWire process afterwards, every `pal_stream_open` has its `pal_stream_close`, PipeWire exits and PAL deinit reaches refs=0, no core file |
| 58 | Capture nodes | `51-pal-no-dsp.conf` and again dsp mode; for `pal_source_db` and `pal_source_raw`: `wpctl get-volume`; idle `wpctl set-volume <node> 0.5`, record, then while recording `1.0`, `0.5`, `set-mute 1`, `set-mute 0`; stop, mute while idle, record; unmute, `1.0`, record | the nodes read 1.00 (0.00 before) in both modes; no PAL call while idle; right after `pal_stream_start` 0.125 (the saved one); then 1.000, 0.125, 0.000 and 0.125 while running; 0.000 right after the start when muted while idle; nothing at the start for 1.0 and unmuted. `pal_source_db` has n=2 (stereo), `pal_source_raw` n=1 in dsp mode |
| 59 | PAL present | board with the PAL card and an ALSA sound card, `pal-prefer-card.lua` installed; `systemctl restart wireplumber`, eight times; each time `wpctl status`, `pw-cli ls Node` | the ALSA card is listed as a device but has no sink or source (profile `off`); `pal_sink_ll` and `pal_source_db` are the defaults after every restart; the log shows `PAL card present, switching off` |
| 60 | PAL missing | move `pw-pal-card.conf` and `pal-compress-offload-sink.conf` out of `/usr/share/pipewire/...`, restart PipeWire, then WirePlumber eight times; play to the default sink with `pw-cat -p` | PipeWire starts; the ALSA sink exists and is the default sink after every restart; the log shows `no PAL card: node.features.audio.no-dsp = false`. Without `52-pal-prefer-card.conf` the sink exists but there is no default |
| 61 | PAL fails to load | add a file to `pipewire.conf.d/` with a module entry that cannot load (`libpipewire-module-pal` with `card.name = "pal_card"` again, a module that does not exist) and the flags `ifexists nofail`; restart PipeWire | PipeWire starts and the PAL card and nodes of `pw-pal-card.conf` are there |

On the Yocto target (WirePlumber 0.5.19, PAL 2.2.1) the sink part of the volume
change was run with the r4 package (a volume set while running, saved while idle
and applied at the next start, mute, and `pactl`): the PAL volume lines were as
expected and PAL refused nothing. The source volume (test 58) has not been tried
on hardware, so it is not known whether the capture graphs of the target honour
PAL's volume.

A part of the list was then run on a real board: Debian 13 on arm64, sound
card `GLYMUR-CRD`, PipeWire 1.6.9, WirePlumber 0.5.12, the real PAL, and the
installed package. The target entry came from the board's `/proc/asound/cards`
(`GLYMUR_CRD`, seven routes, `dp1` skipped). Tests 5, 6, 12 (the sinks), 14, 31
and 32 gave the expected result, and playback in several formats and capture on
`builtin-mic` ran on the speaker routes. The input devices could not be opened
there (the user was not in the `input` group), so every jack was reported as
not found and tests 7 to 11 and 23 were not run. Tests 15 and 16 need a fault
or a slow start in PAL, tests 17 and 18 were left out, `pactl` is not installed
on that board (tests 2 to 4 used `pw-dump` and `wpctl`), and the tests that
need the wired headset were not completed there. With the route priorities of
`pw-pal-card.conf` (speaker 200, headphones 150) every device started on
`speaker` or `builtin-mic` and the default sink and source were set. With the
earlier priorities (headphones and `headset-mic` above the speaker) the same
board started on the headset routes.
