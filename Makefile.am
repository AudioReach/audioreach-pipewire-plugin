pkgconfigdir = $(libdir)/pkgconfig
pkgconfig_DATA = pw-pal.pc
EXTRA_DIST = $(pkgconfig_DATA) \
	     configs/pw-pal-card.conf configs/pw-pal-targets.conf configs/pw-pal-rates.conf \
	     configs/pal-compress-offload-sink.conf configs/60-disable-alsa.conf \
	     configs/wireplumber/50-pal-keep-route.conf configs/wireplumber/pal-keep-route.lua \
	     configs/wireplumber/51-pal-no-dsp.conf \
	     docs/pal-card.md docs/pal-audio-format.md docs/pal-kpi.md \
	     tools/pal-kpi-report.py tools/pal-kpi-run.sh

AM_CFLAGS = -Wno-unused-parameter -Wno-unused-result

lib_LTLIBRARIES      = libpipewire-module-pal.la
libpipewire_module_pal_la_SOURCES   = src/pw-pal-plugin.c src/pw-pal-card.c src/pw-pal-card.h \
				      src/pw-pal-target.c src/pw-pal-target.h \
				      src/pw-pal-kpi.c src/pw-pal-kpi.h
libpipewire_module_pal_la_CFLAGS = $(AM_CFLAGS) $(PALHEADERS_CFLAGS) $(VUIINTFHEADER_CFLAGS) $(SPF_CFLAGS) @PIPEWIRE_CFLAGS@ @AAC_OBJECT_TYPE_CFLAGS@
libpipewire_module_pal_la_LDFLAGS   = -shared -avoid-version
libpipewire_module_pal_la_LIBADD   = -ltinyalsa -ldl -lexpat -lpal -lagm

install-exec-hook:
	mkdir -p $(DESTDIR)/usr/lib/pipewire-0.3
	$(INSTALL_PROGRAM) .libs/libpipewire-module-pal.so $(DESTDIR)/usr/lib/pipewire-0.3/
	rm -f $(DESTDIR)/usr/lib/libpipewire-module-pal.so

install-data-hook:
	mkdir -p $(DESTDIR)/usr/share/pipewire/pipewire.conf.d/
	mkdir -p $(DESTDIR)/usr/share/pipewire/pipewire-pulse.conf.d/
	mkdir -p $(DESTDIR)/usr/share/wireplumber/wireplumber.conf.d/
	mkdir -p $(DESTDIR)/usr/share/wireplumber/scripts/device/
	$(INSTALL_DATA) $(srcdir)/configs/pw-pal-card.conf $(DESTDIR)/usr/share/pipewire/pipewire.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/pw-pal-targets.conf $(DESTDIR)/usr/share/pipewire/pipewire.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/pw-pal-rates.conf $(DESTDIR)/usr/share/pipewire/pipewire.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/pal-compress-offload-sink.conf $(DESTDIR)/usr/share/pipewire/pipewire-pulse.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/60-disable-alsa.conf $(DESTDIR)/usr/share/wireplumber/wireplumber.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/wireplumber/50-pal-keep-route.conf $(DESTDIR)/usr/share/wireplumber/wireplumber.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/wireplumber/51-pal-no-dsp.conf $(DESTDIR)/usr/share/wireplumber/wireplumber.conf.d/
	$(INSTALL_DATA) $(srcdir)/configs/wireplumber/pal-keep-route.lua $(DESTDIR)/usr/share/wireplumber/scripts/device/
