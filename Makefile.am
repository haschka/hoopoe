## Makefile.am - hoopoe
ACLOCAL_AMFLAGS = -I m4

bin_PROGRAMS = hoopoe

hoopoe_SOURCES = \
	src/main.c src/app.h \
	src/util.c src/util.h \
	src/conf.c src/conf.h \
	src/net.c src/net.h \
	src/imap.c src/imap.h \
	src/mime.c src/mime.h \
	src/html.c src/html.h \
	src/smtp.c src/smtp.h \
	src/cal.c src/cal.h \
	src/caldav.c src/caldav.h \
	src/search.c src/search.h \
	src/crypto.c src/crypto.h \
	src/sixel.c src/sixel.h \
	src/ui.c src/ui.h \
	src/ui_mail.c \
	src/ui_cal.c \
	src/compose.c

hoopoe_CPPFLAGS = -DSYSCONFDIR='"$(sysconfdir)"' \
	$(NCURSES_CFLAGS) $(OPENSSL_CFLAGS) $(CURL_CFLAGS) \
	$(ICAL_CFLAGS) $(XML_CFLAGS) $(MAGICK_CFLAGS) $(GPGME_CFLAGS)
hoopoe_CFLAGS = $(WARN_CFLAGS)
hoopoe_LDADD = $(NCURSES_LIBS) $(OPENSSL_LIBS) $(CURL_LIBS) \
	$(ICAL_LIBS) $(XML_LIBS) $(MAGICK_LIBS) $(GPGME_LIBS)

dist_man_MANS = doc/hoopoe.1 doc/hoopoerc.5
dist_doc_DATA = README.md LICENSE doc/hoopoerc.example
EXTRA_DIST = doc/hoopoe.1.in doc/gen-man-tables.py \
	gentoo/mail-client/hoopoe/hoopoe-9999.ebuild \
	gentoo/mail-client/hoopoe/metadata.xml \
	doc/screenshots/mail.png doc/screenshots/invitation.png \
	doc/screenshots/calendar.png

# regenerate the key binding tables of hoopoe(1) from the sources
# (maintainer target; the generated page is distributed)
man: $(srcdir)/doc/hoopoe.1.in $(srcdir)/src/ui.c $(srcdir)/src/ui_mail.c $(srcdir)/src/ui_cal.c
	$(PYTHON3) $(srcdir)/doc/gen-man-tables.py
.PHONY: man
