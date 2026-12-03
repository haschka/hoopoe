# Copyright 2026 Thomas Haschka
# Distributed under the terms of the MIT License

EAPI=8

inherit autotools git-r3 optfeature

DESCRIPTION="Terminal mail and calendar client with Emacs keys (IMAP, SMTP, CalDAV)"
HOMEPAGE="https://github.com/haschka/hoopoe"
EGIT_REPO_URI="https://github.com/haschka/hoopoe.git"

LICENSE="MIT"
SLOT="0"
IUSE="gpg imagemagick"

DEPEND="
	dev-libs/libical:=
	dev-libs/libxml2:=
	dev-libs/openssl:=
	net-misc/curl
	sys-libs/ncurses:=
	virtual/libiconv
	gpg? ( app-crypt/gpgme:= )
	imagemagick? ( media-gfx/imagemagick:= )
"
RDEPEND="${DEPEND}"
BDEPEND="virtual/pkgconfig"

src_prepare() {
	default
	eautoreconf
}

src_configure() {
	local myeconfargs=(
		$(use_with gpg gpgme)
		$(use_with imagemagick magickwand)
	)
	econf "${myeconfargs[@]}"
}

pkg_postinst() {
	optfeature "copying to the X11 PRIMARY selection and clipboard" x11-misc/xclip x11-misc/xsel
	optfeature "copying on Wayland" gui-apps/wl-clipboard
	optfeature "editing mail in Emacs (the default editor is emacsclient)" app-editors/emacs
	optfeature "OpenPGP and S/MIME (with USE=gpg)" app-crypt/gnupg
	optfeature "sixel images without USE=imagemagick (magick command)" media-gfx/imagemagick
	optfeature "external HTML rendering (html_command = external)" www-client/w3m www-client/elinks www-client/lynx
}
