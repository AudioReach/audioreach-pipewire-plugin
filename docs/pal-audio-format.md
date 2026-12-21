# PAL stream format: open PAL with the client's rate, channels and bit width

When a client such as `pw-play` or `pw-cat` plays or records with a given
sample rate, channel count and sample format, `pal_stream_open()` is called with
exactly those values, and PipeWire does not resample or convert in between.
This applies to every PCM node of the plugin, with or without the PAL card.

It needs two small configuration files (see "Enabling it"), which `make
install` puts in place. Without them the plugin still follows what PipeWire
gives it, and PipeWire's default is to convert everything to 32-bit float at
one graph rate.

## Why PipeWire converts by default

Every audio client stream in PipeWire has an adapter node in front of the
graph. By default WirePlumber runs devices in "dsp" mode: the device side is
split into one mono port per channel as 32-bit float planar (F32P) at the
graph rate, and every client is converted to that. The stream flag
`PW_STREAM_FLAG_NO_CONVERT`, which the plugin sets, is not implemented in
PipeWire 1.6.12, so it cannot stop this. What the PAL node sees is decided by
the mode, not by the plugin.

| | default (dsp) | `no-dsp` |
|---|---|---|
| Rate | follows the client if `default.clock.allowed-rates` lists it, else the graph rate (48000) | follows the client (same condition) |
| Channels | 2 | follow the client, up to 8 |
| Sample format | 32 bit | follows the client: 16, 24 or 32 bit |
| Who converts | the client's adapter, to F32P | nobody, except float to 32-bit integer in the client's adapter |

In both modes the plugin opens PAL with whatever format was negotiated and
logs it (see "Log lines"). PAL accepts S16, packed S24 (3 bytes), S24 in 32
bits and S32. It has no float format, so a float client is converted to S32 by
its own adapter.

## Enabling it

1. `configs/pw-pal-rates.conf`, installed in
   `/usr/share/pipewire/pipewire.conf.d/`: lets the graph run at the client's
   rate (the rates the PAL nodes offer).
2. `configs/wireplumber/51-pal-no-dsp.conf`, installed in
   `/usr/share/wireplumber/wireplumber.conf.d/`: runs devices in passthrough
   mode and streams in convert mode, so channels and sample format follow too.

Both are installed by `make install`. With 1 alone (delete 2) only the rate
follows. Both together follow rate, channels and bit width. Delete both to get
the PipeWire defaults.

Nodes that do not follow the client: the compressed offload sink and the Voice
UI source (they have their own fixed formats), and any node that fixes all of
`audio.rate`, `audio.channels` and `audio.format` in its `stream.props`. A node
that fixes only some of them follows the client for the rest. For example
`audio.format = S16LE` keeps PAL at 16 bit and still follows rate and channels.

## Limits

* `no-dsp` is a global WirePlumber setting. It applies to every audio device on
  the system, and WirePlumber's own documentation says it breaks JACK
  applications and some patchbay tools. Enable it only on a system where that is
  acceptable. Without a PAL card `pal-prefer-card.lua` turns it off again at
  run time, because the ALSA sink of an AudioReach board is never activated in
  passthrough (see docs/pal-card.md, "PAL or ALSA").
* In passthrough mode the PAL nodes have no convert node to hold a volume, so
  the plugin publishes the volume, mute and channel volumes of every sink and
  source node itself and `wpctl set-volume` works as in the default mode. The
  Voice UI node has none: `wpctl status` shows `vol: 0.00` for it (see
  docs/pal-card.md, "Volume and mute").
* A node carries one format at a time. A second client that starts while
  another is playing on the same node is converted to the format already in
  use. If the graph has to change its rate for the second client, PipeWire
  renegotiates and the PAL stream is reopened.
* The PAL stream is reopened once when a client's rate differs from the graph
  rate: PipeWire renegotiates the link when the graph switches rate. The plugin
  before this change shows the same open, close, open sequence.
* In the default mode the PAL stream is now opened at 32 bit instead of 16 bit,
  because that is what PipeWire delivers. Fix `audio.format = S16LE` in the
  node's `stream.props` to keep 16 bit.
* Packed S24 (`S24LE`, 3 bytes) is offered but was not tested: `pw-cat` cannot
  produce it.

## Log lines

| Line | Meaning |
|---|---|
| `node 'X': the PAL stream opens with the format PipeWire negotiates (fixed by the configuration: rate no, channels no, sample format no)` | at load: which of rate, channels and sample format the configuration fixes |
| `X: negotiated format S16LE, 48000 Hz, 2 channel(s), PAL stream opens with it` | PipeWire fixed the format of the node |
| `X: pal_stream_open: stream type T, N device(s), first PAL device id P, R Hz, C channel(s), B bit (PAL format 0x..)` | **what PAL is opened with** |
| `negotiated format not supported by PAL: ...` | the client's format cannot be opened (the stream is not started) |

Use `PIPEWIRE_DEBUG=3`. The plugin's log topic is `log:pw-pal-plugin`, so debug
lines appear with `PIPEWIRE_DEBUG='3,*pal*:4'`.

## Test cases

Tests 1 to 6 need `pw-pal-rates.conf` and `51-pal-no-dsp.conf` in place, as `make install` leaves them.

| # | Case | Commands | Expected |
|---|---|---|---|
| 1 | Playback follows the client | `pw-cat -p --raw --rate 44100 --channels 1 --format s32 --target pal_sink_ll /dev/zero` | `pal_stream_open ... 44100 Hz, 1 channel(s), 32 bit`; `pw-link -l` and `pw-dump` show the link `active` |
| 2 | Other rates and widths | the same with `--rate 8000 --channels 1 --format s16`, `--rate 96000 --channels 2 --format s32`, `--rate 48000 --channels 6 --format s16` | the open line matches the client every time |
| 3 | Capture follows the client | `pw-cat -r --raw --rate 16000 --channels 2 --format s32 --target pal_source_db /dev/null` | open line `16000 Hz, 2 channel(s), 32 bit`; link `active` |
| 4 | Float client | `pw-cat -p --raw --rate 48000 --channels 2 --format f32 --target pal_sink_ll /dev/zero` | open line `32 bit` (converted in the client) |
| 5 | Fixed node | `audio.format = S16LE` and a client at s32 | open line `16 bit`, rate and channels still follow |
| 6 | All three fixed | `audio.rate`, `audio.channels`, `audio.format` in `stream.props` | PAL opens with the fixed values whatever the client plays; same behaviour as before this change |
| 7 | Default mode, rate only | only `pw-pal-rates.conf`; `pw-cat -p --raw --rate 44100 --channels 1 --format s32 --target pal_sink_ll /dev/zero` | open line `44100 Hz, 2 channel(s), 32 bit` |
| 8 | Route switch while following | start a stream as in 1, then switch the route (card test 4) | only `pal_stream_set_device`; no new `pal_stream_open` |
| 9 | No config | neither fragment, client at 44100 | open line at 48000 Hz, 2 channels, 32 bit: PipeWire converted before PAL |

`no-dsp` was not run on WirePlumber 0.5.8 or 0.5.14 (the setting exists in
both). Channel counts 1, 2, 4 and 6 were tested; the plugin accepts up to 8.
