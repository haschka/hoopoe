dnl configure.ac - hoopoe terminal mail & calendar client
AC_PREREQ([2.69])
AC_INIT([hoopoe], [0.1.0], [], [hoopoe])
AC_CONFIG_SRCDIR([src/util.c])
AC_CONFIG_HEADERS([config.h])
AC_CONFIG_AUX_DIR([build-aux])
AC_CONFIG_MACRO_DIR([m4])
AM_INIT_AUTOMAKE([foreign -Wall subdir-objects])
AM_SILENT_RULES([yes])

AC_PROG_CC
AC_USE_SYSTEM_EXTENSIONS
PKG_PROG_PKG_CONFIG

dnl ---- required libraries -------------------------------------------
PKG_CHECK_MODULES([NCURSES], [ncursesw], [],
  [AC_MSG_ERROR([ncursesw (wide character ncurses) is required])])
PKG_CHECK_MODULES([OPENSSL], [openssl >= 1.1.1])
PKG_CHECK_MODULES([CURL], [libcurl >= 7.66])
PKG_CHECK_MODULES([ICAL], [libical >= 3.0])
PKG_CHECK_MODULES([XML], [libxml-2.0])
AC_SEARCH_LIBS([iconv_open], [iconv], [],
  [AC_MSG_ERROR([iconv is required])])

dnl ---- optional: MagickWand for sixel images --------------------------
AC_ARG_WITH([magickwand],
  [AS_HELP_STRING([--without-magickwand],
    [disable built-in sixel image rendering via ImageMagick])],
  [], [with_magickwand=check])
have_magick=no
AS_IF([test "x$with_magickwand" != xno], [
  PKG_CHECK_MODULES([MAGICK], [MagickWand >= 7],
    [have_magick=yes
     AC_DEFINE([HAVE_MAGICKWAND], [1], [Have MagickWand])
     AC_DEFINE([HAVE_MAGICKWAND7], [1], [MagickWand 7 header layout])],
    [PKG_CHECK_MODULES([MAGICK], [MagickWand >= 6],
      [have_magick=yes
       AC_DEFINE([HAVE_MAGICKWAND], [1], [Have MagickWand])],
      [AS_IF([test "x$with_magickwand" = xyes],
         [AC_MSG_ERROR([MagickWand requested but not found])])])])
])

dnl ---- optional: GPGME for OpenPGP and S/MIME --------------------------
AC_ARG_WITH([gpgme],
  [AS_HELP_STRING([--without-gpgme], [disable OpenPGP / S/MIME support])],
  [], [with_gpgme=check])
have_gpgme=no
AS_IF([test "x$with_gpgme" != xno], [
  PKG_CHECK_MODULES([GPGME], [gpgme >= 1.13],
    [have_gpgme=yes
     AC_DEFINE([HAVE_GPGME], [1], [Have GPGME for OpenPGP/S-MIME])],
    [AS_IF([test "x$with_gpgme" = xyes],
       [AC_MSG_ERROR([GPGME requested but not found])])])
])

AC_CHECK_FUNCS([mkstemps])
AC_PATH_PROG([PYTHON3], [python3], [python3])

AC_ARG_ENABLE([warnings],
  [AS_HELP_STRING([--disable-warnings], [do not enable compiler warnings])],
  [], [enable_warnings=yes])
AS_IF([test "x$enable_warnings" = xyes],
  [WARN_CFLAGS="-Wall -Wextra -Wno-unused-parameter -Wno-sign-compare"])
AC_SUBST([WARN_CFLAGS])

AC_CONFIG_FILES([Makefile])
AC_OUTPUT

echo
echo "  hoopoe $PACKAGE_VERSION configured"
echo "    prefix ............ $prefix"
echo "    sixel via MagickWand  $have_magick"
echo "    OpenPGP/S-MIME (GPGME) $have_gpgme"
echo
