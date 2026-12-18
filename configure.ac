# Process this file with autoconf to produce a configure script

# Requires autoconf tool later than 2.61
AC_PREREQ(2.69)
# Initialize the smwrapper package version 1.0.0
AC_INIT([pw-pal],1.1.2)
# Does not strictly follow GNU Coding standards
AM_INIT_AUTOMAKE([foreign subdir-objects])

# Checks for programs.
AC_PROG_CC
AM_PROG_CC_C_O
AC_PROG_CXX
AC_PROG_LIBTOOL
AC_PROG_AWK
AC_PROG_CPP
AC_PROG_INSTALL
AC_PROG_LN_S
AC_PROG_MAKE_SET
PKG_PROG_PKG_CONFIG

AC_ARG_WITH([systemdsystemgeneratordir],
    [AS_HELP_STRING([--with-systemdsystemgeneratordir=DIR],
        [install the optional audio profile generator for system services])],
    [systemdsystemgeneratordir=$withval], [systemdsystemgeneratordir=no])
AS_CASE([$systemdsystemgeneratordir],
    [no|/*], [],
    [AC_MSG_ERROR([--with-systemdsystemgeneratordir requires an absolute path])])
AC_SUBST([systemdsystemgeneratordir])
AM_CONDITIONAL([SYSTEMD_GENERATOR], [test "x$systemdsystemgeneratordir" != xno])

PKG_CHECK_MODULES([AGM], [agm])
AC_SUBST([AGM_CFLAGS])
AC_SUBST([AGM_LIBS])

PKG_CHECK_MODULES([PIPEWIRE], [libpipewire-0.3])
AC_SUBST([PIPEWIRE_CFLAGS])

save_CPPFLAGS="$CPPFLAGS"
CPPFLAGS="$CPPFLAGS $PIPEWIRE_CFLAGS"
AAC_OBJECT_TYPE_CFLAGS=""
AC_CHECK_MEMBER([struct spa_audio_info_aac.audio_object_type],
    [AAC_OBJECT_TYPE_CFLAGS="-DHAVE_SPA_AUDIO_INFO_AAC_AUDIO_OBJECT_TYPE=1"],
    [],
    [[#include <spa/param/audio/aac.h>]])
CPPFLAGS="$save_CPPFLAGS"
AC_SUBST([AAC_OBJECT_TYPE_CFLAGS])

PKG_CHECK_MODULES([PAL], [pal])
dnl Older pal.pc files provide the library directory without the library.
AS_CASE([" $PAL_LIBS "],
    [*" -laudioreach-pal "*|*" -lpal "*], [],
    [PAL_LIBS="$PAL_LIBS -lpal"])

PKG_CHECK_MODULES([VUIINTFHEADER], [vui-intf-header])
AC_SUBST([VUIINTFHEADER_CFLAGS])

PKG_CHECK_MODULES([SPF], [spf])
AC_SUBST([SPF_CFLAGS])

AC_CONFIG_FILES([ Makefile pw-pal.pc ])
AC_OUTPUT
