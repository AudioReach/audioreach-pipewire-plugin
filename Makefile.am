pkgconfigdir = $(libdir)/pkgconfig
pkgconfig_DATA = pw-pal.pc
EXTRA_DIST = $(pkgconfig_DATA) configs/pw-pal-card.conf \
	     configs/wireplumber/50-pal-keep-route.conf configs/wireplumber/pal-keep-route.lua \
	     configs/wireplumber/51-pal-no-dsp.conf configs/pw-pal-rates.conf \
	     configs/pw-pal-targets.conf \
	     docs/pal-card.md docs/pal-audio-format.md

AM_CFLAGS = -Wno-unused-parameter -Wno-unused-result

lib_LTLIBRARIES      = libpipewire-module-pal.la
libpipewire_module_pal_la_SOURCES   = src/pw-pal-plugin.c src/pw-pal-card.c src/pw-pal-card.h \
				      src/pw-pal-target.c src/pw-pal-target.h
libpipewire_module_pal_la_CFLAGS = $(AM_CFLAGS) $(PALHEADERS_CFLAGS) $(VUIINTFHEADER_CFLAGS) $(SPF_CFLAGS) @PIPEWIRE_CFLAGS@ @AAC_OBJECT_TYPE_CFLAGS@
libpipewire_module_pal_la_LDFLAGS   = -shared -avoid-version
libpipewire_module_pal_la_LIBADD   = -ltinyalsa -ldl -lexpat -lpal -lagm

install-exec-hook:
	mkdir -p $(DESTDIR)/usr/lib/pipewire-0.3
	$(INSTALL_PROGRAM) .libs/libpipewire-module-pal.so $(DESTDIR)/usr/lib/pipewire-0.3/
	rm -f $(DESTDIR)/usr/lib/libpipewire-module-pal.so

# Where every file in configs/ belongs
#
# Installed by "make install" (install-data-hook below), these are the defaults:
#
#   configs/pw-pal-plugin.conf              /usr/share/pipewire/pipewire.conf.d/
#   configs/pal-compress-offload-sink.conf  /usr/share/pipewire/pipewire-pulse.conf.d/
#   configs/60-disable-alsa.conf            /usr/share/wireplumber/wireplumber.conf.d/
#   configs/90-device-detection.conf        /usr/share/wireplumber/wireplumber.conf.d/
#   configs/90-device-detection.lua         /usr/share/wireplumber/scripts/
#
# NOT installed by "make install" (they are only in EXTRA_DIST).  A distro
# package or a board image copies them where it wants them.  /etc is the
# place for a site or board choice, because it overrides /usr/share and
# survives a package update:
#
#   configs/pw-pal-card.conf     /etc/pipewire/pipewire.conf.d/pw-pal-card.conf
#       The PAL card (logical sinks and sources with selectable ports).  Use
#       it INSTEAD of pw-pal-plugin.conf: both create the same PAL nodes, so
#       install only one of the two.
#   configs/pw-pal-targets.conf  /etc/pipewire/pipewire.conf.d/pw-pal-targets.conf
#       Supported PAL devices per sound card.  It goes next to the card
#       configuration and is only read by the card module.
#   configs/pw-pal-rates.conf    /etc/pipewire/pipewire.conf.d/pw-pal-rates.conf
#       Optional.  Lets the graph run at the rate of the client instead of
#       always 48000 Hz, so PAL opens with that rate and PipeWire does not
#       resample.
#   configs/wireplumber/50-pal-keep-route.conf
#                                /etc/wireplumber/wireplumber.conf.d/50-pal-keep-route.conf
#   configs/wireplumber/pal-keep-route.lua
#                                /usr/share/wireplumber/scripts/device/pal-keep-route.lua
#       Optional pair: the .conf loads the .lua, which keeps the active route
#       of a PAL card device unless something that can serve that device
#       changed.  Install both or neither.
#   configs/wireplumber/51-pal-no-dsp.conf
#                                /etc/wireplumber/wireplumber.conf.d/51-pal-no-dsp.conf
#       Optional.  Lets a stream open PAL with the rate, channels and format
#       the client asked for.  It sets node.features.audio.no-dsp, a global
#       WirePlumber setting, so it applies to every audio device WirePlumber
#       manages and not only to PAL.
#
# configs/60-disable-alsa.lua is neither installed nor read by anything: only
# the 60-disable-alsa.conf next to it is installed.
#
# PipeWire and WirePlumber read the same fragment name from several
# directories (the user's, then /etc/<name>/, then /usr/share/<name>/) and the
# first one found wins.  A copy in /etc therefore replaces an installed
# default of the same name.
install-data-hook:
	mkdir -p $(DESTDIR)/usr/share/pipewire/pipewire.conf.d/
	mkdir -p $(DESTDIR)/usr/share/pipewire/pipewire-pulse.conf.d/
	mkdir -p $(DESTDIR)/usr/share/wireplumber/wireplumber.conf.d/
	mkdir -p $(DESTDIR)/usr/share/wireplumber/scripts/
	$(INSTALL_DATA) $(srcdir)/configs/pw-pal-plugin.conf $(DESTDIR)/usr/share/pipewire/pipewire.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/pal-compress-offload-sink.conf $(DESTDIR)/usr/share/pipewire/pipewire-pulse.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/60-disable-alsa.conf $(DESTDIR)/usr/share/wireplumber/wireplumber.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/90-device-detection.conf  $(DESTDIR)/usr/share/wireplumber/wireplumber.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/90-device-detection.lua  $(DESTDIR)/usr/share/wireplumber/scripts/
