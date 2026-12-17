# AudioReach Pipewire Plugin

## Introduction:

This repository hosts pipewire-plugin which provide modules for pipewire to interact with PAL and below layers.

pipewire-plugin: This module integrates with the Pipewire core to load the PAL card onto the sound server, managing various audio use cases.

## Documentation:

[PAL card: logical sinks and sources with selectable ports](docs/pal-card.md) describes the card configuration that `make install` puts in place, manual and automatic port switching, and how to validate it.

[PAL stream format](docs/pal-audio-format.md) describes how `pal_stream_open` follows the client's sample rate, channel count and bit width, the two configuration files that enable it, and its limits.

[Supported devices per target](docs/pal-card.md#supported-devices-per-target) describes `configs/pw-pal-targets.conf`: which PAL devices a target has, chosen by the ALSA sound card name the way PAL chooses its own files, so the card publishes only the routes the target supports.

## License:

AudioReach Pipewire Plugin is licensed under the BSD-3-Clause. Check out the [LICENSE](LICENSE) for more details.
