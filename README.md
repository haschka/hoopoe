# hoopoe

*A terminal mail and calendar client for people who live in Emacs.*

Named after the hoopoe (*hudhud*), which in the Quran brings King Solomon
news of the kingdom of Sheba and carries his letter to its queen
(Surah An-Naml, 27:20–28). This one carries your mail and your meetings.

![hoopoe in xterm: folder pane, message list and an HTML message with an inline sixel image](doc/screenshots/mail.png)

| Meeting invitation | Calendar, week view |
|---|---|
| ![An invitation card with Accept, Tentative and Decline](doc/screenshots/invitation.png) | ![The week view with the month overview and today's agenda](doc/screenshots/calendar.png) |

*Screenshots: hoopoe in xterm (`-ti vt340` for sixel graphics) with a demo mailbox.*

## Features

* **Two-pane mail view**: the message list on top and the message below,
  plus a folder pane with unread counts that can be hidden and shown on
  demand (`C-x d` / `F9`, or `sidebar = auto`). `RET` / `C-x 1` maximises the message.
* **Mouse support**: click to select (or to follow a link), double-click to
  open, wheel to scroll the content under the pointer, drag the dividers to resize, and drag in a message
  to select text. The selection goes to the PRIMARY selection, so the middle
  button pastes it anywhere; middle-click pastes into hoopoe's prompts and
  `M-w` copies to the clipboard.
* **Emacs key bindings**: mu4e-style keys for mail and Emacs
  `calendar-mode` keys for the calendar. Every action is a named command,
  so it can be run with `M-x` and rebound in the config.
* **Minibuffer** with Emacs line editing, a live candidate list (vertico-style),
  per-prompt history (`M-p`/`M-n`) and completion of folders, addresses, files and commands.
* **External editor** for writing mail, `emacsclient` by default; under X it
  opens an Emacs window while hoopoe waits, with `-t` it runs in the terminal. The draft
  uses `message-mode`'s `--text follows this line--` separator, so Emacs
  can open it in `message-mode` (see below).
* **Gmail-style search**, run on the server over the full message body:
  `from:ada has:attachment newer_than:2w -is:read "exact phrase" (a OR b) in:anywhere`.
  On Gmail the query is passed through natively (`X-GM-RAW`). Results can span
  all folders, and matches are highlighted in the message. `C-s` gives
  an instant filter over the loaded message list, and Emacs-style isearch
  (`C-s`/`C-r`, match count, wrap) inside the message pane.
* **Calendar** with **month, week, day and agenda** views. Calendars can be
  a single `.ics` file, a vdir directory (compatible with vdirsyncer/khal) or **CalDAV** (Nextcloud,
  Radicale, Fastmail, Google, …, with automatic discovery).
* **Meeting invitations (iTIP, RFC 5546)**: invitations from Outlook /
  Microsoft 365, Google Calendar, Apple Calendar or Thunderbird appear as a
  card with the time in your zone, the Teams/Meet/Zoom link and Accept /
  Tentative / Decline buttons; updates say what changed. Replies go to the
  organiser from the invited address. Your own invitations, updates and
  cancellations use the same format as Google Calendar and Thunderbird (with
  a VTIMEZONE, so recurring meetings survive daylight saving changes), and
  attendees' replies (with their comments) update your events.
* **An event form** that shows how dates and times may be written and what it
  understood as you type (`fri`, `4.12.`, `+3`, `2pm`, `90m`), with repetition,
  invitees, notes, and a list of what else happens that day.
* **Encrypted and signed mail (OpenPGP and S/MIME)** through GnuPG/GPGME:
  * Reading: PGP/MIME, inline PGP and S/MIME messages are decrypted and verified
    automatically. A status line shows the result (good, bad, or
    unknown-key signature), and the message list marks encrypted (`◆`) and
    signed (`✓`) mail.
  * Writing: in the review screen `s` toggles signing, `x` encryption and
    `p` the protocol. The mml keys `C-c C-m s` / `c` / `n` work as well.
    Replies to encrypted mail are encrypted automatically, and the copy in
    Sent is also encrypted to your own key.
* **Remote configuration stored in an IMAP folder**, like Alpine's remote
  pinerc: `M-x edit-config`.
* **Secure protocols everywhere**:
  * IMAP over implicit TLS or STARTTLS, with certificate and hostname
    checks. Login methods: PLAIN, LOGIN, CRAM-MD5, SCRAM-SHA-1, SCRAM-SHA-256,
    XOAUTH2, OAUTHBEARER, and EXTERNAL (client certificates).
  * **IMAP IDLE**: new mail, deletions and flag changes appear within about a
    second (the status shows `push`), with an optional desktop
    notification via `notify_command`. Servers without IDLE are polled.
  * SMTP via libcurl with the same TLS modes, plus the OAuth methods.
  * CalDAV over HTTPS with Basic, Digest, NTLM, Negotiate or Bearer login.
  * Passwords can come from a command, e.g. `pass` or `secret-tool`.
* **Images as sixels** in terminals that support them (xterm -ti vt340, foot,
  WezTerm, mlterm, Konsole, …): pictures embedded in HTML mail appear where
  they belong, other image attachments below the text. Remote images are only
  fetched when you press `I`. Decoding is sandboxed: PNG/JPEG/GIF/WebP only,
  in a child process without network and with a read-only file system.
* **A calm, consistent interface**: one rounded frame per view with titles
  in its edges, a status pill for the connection (`IMAP`, `SYNC`,
  `OFFLINE`, plus `push`/`poll` and `tls`/`plain`), and key hints in the
  echo area. The default theme is a dark palette with one accent colour,
  in 24-bit colour where the terminal supports it; `theme = terminal`
  uses your terminal's 16 colours instead. Only box-drawing characters
  and a dot are used, no emoji or symbol fonts (`glyphs = ascii` avoids
  even those). Every colour can be changed in the config.
* **HTML mail** is rendered by hoopoe itself, like Emacs' eww/shr: libxml2
  parses it, paragraphs are filled to the pane width, bold/italic/headings and
  links are kept, layout tables become running text while real tables keep
  their columns, and hidden preheaders, tracking pixels and invisible padding
  disappear. Links: `TAB` / `S-TAB` move between them, `RET` opens, `y`
  copies, `L` lists them all. `b` opens the HTML part in a web browser, on
  request only. `w3m`, `elinks` or `lynx` can be used instead.
  Also: format=flowed, RFC 2047/2231, charset conversion, attachments
  (open/save), opening links, piping messages to commands, and checking for
  new mail in the background.

## Building

Requirements: a C compiler, autotools, pkg-config, and
**ncursesw, OpenSSL ≥ 1.1.1, libcurl, libical ≥ 3, libxml2**. Optional:
**GPGME** (with gpg / gpgsm) for OpenPGP and S/MIME, and
**MagickWand** (ImageMagick 6/7) for sixel images. Without it hoopoe falls
back to the `magick` / `convert` command. No HTML converter is needed.

```sh
autoreconf -fi        # only needed for a git checkout
./configure           # --without-gpgme, --without-magickwand, --prefix=...
make
sudo make install
```

### Gentoo

A live ebuild is in `gentoo/mail-client/hoopoe/`. Copy it into a local
overlay and install it:

```sh
mkdir -p /var/db/repos/local/mail-client
cp -r gentoo/mail-client/hoopoe /var/db/repos/local/mail-client/
cd /var/db/repos/local/mail-client/hoopoe && ebuild hoopoe-9999.ebuild manifest
echo 'mail-client/hoopoe **' >> /etc/portage/package.accept_keywords/hoopoe
emerge -av mail-client/hoopoe     # USE flags: gpg imagemagick
```

## Getting started

Run `hoopoe` once. It writes a commented template to
`~/.config/hoopoe/config`. Fill in your identity and your servers, then
start it again. See `doc/hoopoerc.example` for every option.

```ini
[identity]
name  = Thomas Example
email = thomas@example.org

[imap]
host = mail.example.org
tls  = implicit
password_command = pass show mail/example

[smtp]
host = mail.example.org
tls  = starttls

[ui]
editor = emacsclient -c -a ''   # own X window; -t edits inside the terminal

[calendar work]
type = caldav
url  = https://cloud.example.org/remote.php/dav/
user = thomas
password_command = pass show cloud
default = yes
```

### Emacs integration

Put this into your Emacs init so hoopoe drafts open in a `message-mode`
variant in which `C-c C-c` saves the draft and returns to hoopoe (instead
of Emacs trying to send the mail itself):

```elisp
(define-derived-mode hoopoe-draft-mode message-mode "hoopoe"
  "message-mode for hoopoe drafts; C-c C-c hands the draft back to hoopoe."
  (local-set-key (kbd "C-c C-c")
                 (lambda () (interactive) (save-buffer) (server-edit)))
  (local-set-key (kbd "C-c C-k")
                 (lambda () (interactive) (set-buffer-modified-p nil) (server-edit))))
(add-to-list 'auto-mode-alist '("/hoopoe-[^/]*\\.eml\\'" . hoopoe-draft-mode))
```

`message-mode` already uses `--text follows this line--` as its header
separator, so header highlighting, filling, `C-c C-f` header navigation,
address completion and signature handling all work. Back in hoopoe the
review screen asks for the final `y` / `C-c C-c` to send.

### Encryption

hoopoe uses your normal GnuPG keyrings: `gpg` for OpenPGP and `gpgsm` for
S/MIME. Import an S/MIME certificate (e.g. one issued by your university)
with `gpgsm --import cert.p12`. Options go in the `[crypto]` section:

```ini
[crypto]
protocol = smime          # default protocol for new messages
sign = yes                # sign everything by default
pinentry = loopback       # OpenPGP passphrases are asked inside hoopoe
```

S/MIME passphrases are always asked by gpg-agent's pinentry; set
`pinentry-program` in `~/.gnupg/gpg-agent.conf` to a graphical pinentry
if you use hoopoe in a terminal. Encryption trusts every key in your
keyring (`always-trust`), so keep that keyring tidy.

### Calendar files

```ini
[calendar personal]
type = file               # one .ics file
path = ~/calendar.ics
default = yes
```

`type = local` with a directory path uses the vdir format (one file per
event), and `type = caldav` uses a server.

### Remote configuration

Add

```ini
[general]
remote_config = Hoopoe-Config
```

to the local config. Inside hoopoe, `M-x edit-config` edits the remote
part in your editor and stores it as a message in that IMAP folder.
`M-x upload-config` copies your whole local file there. On every start the
remote settings are loaded and override the local ones. You can then keep
only the `[imap]` section locally on each machine.

### TU Wien (Exchange)

TU Wien's mail and calendar (upTUdate) run on Microsoft Exchange. hoopoe
talks IMAP and SMTP to the Exchange server directly. Exchange has no
CalDAV, so the calendar goes through
[DavMail](https://davmail.sourceforge.net/), which runs locally and
translates CalDAV to Exchange Web Services. The examples below use the
placeholder user `jdoe` and the address `jane.doe@tuwien.ac.at`. Put in
your own.

`~/.config/hoopoe/config`:

```ini
[identity]
name  = Jane Doe
email = jane.doe@tuwien.ac.at

[imap]
host = mail.intern.tuwien.ac.at
port = 993
tls  = implicit
user = jdoe@intern.tuwien.ac.at
auth = plain
idle = yes

[smtp]
host = mail.intern.tuwien.ac.at
port = 587
tls  = starttls
user = jdoe@intern.tuwien.ac.at
auth = login

[calendar tuwien]
type = caldav
url  = http://127.0.0.1:1080/users/jane.doe@tuwien.ac.at/calendar/
user = jdoe@intern.tuwien.ac.at
default = yes
```

`~/.config/davmail.conf` (only needed for the calendar):

```properties
davmail.mode=ExchangeEWS
davmail.url=https://mail.intern.tuwien.ac.at/owa
davmail.server=true

# listen on localhost only: the local side is not encrypted
davmail.bindAddress=127.0.0.1
davmail.caldavPort=1080
# empty ports switch DavMail's IMAP and SMTP off: hoopoe does not need them
davmail.imapPort=
davmail.smtpPort=

davmail.logFilePath=/tmp/davmail.log
davmail.logFileSize=1MB
# DavMail logs at DEBUG by default
log4j.rootLogger=WARN
log4j.logger.davmail=WARN
log4j.logger.httpclient.wire=WARN
log4j.logger.org.apache.http=WARN
```

Start it with `davmail ~/.config/davmail.conf` and leave it running.

Notes:

* Log in as `<user>@intern.tuwien.ac.at` everywhere, including the
  calendar. The `INTERN\<user>` form gets `401 Unauthorized` from CalDAV.
* The calendar URL contains your email address, not the login name.
* When no password is configured, hoopoe asks for the IMAP password once
  per session. SMTP and CalDAV reuse it when their `user` is the same as
  the IMAP user. A calendar with a different user gets its own prompt.
  To avoid the prompt, use `password_command`, e.g.
  `password_command = pass show tuwien`.
* Use IMAP directly rather than DavMail's IMAP: DavMail fetches every
  message from Exchange one by one (about 20 headers a second), so
  opening a large folder through it takes minutes.
* If the login fails, check `~/.local/share/hoopoe/hoopoe.log` and, for
  the calendar, `/tmp/davmail.log`.

## Key bindings (selection)

`C-h b` shows every binding for the current view. `C-h k` describes a key.

| Mail | | Calendar | |
|---|---|---|---|
| `n` `p` / `C-n` `C-p` | next/previous | `C-f` `C-b` | day |
| `SPC` / `DEL` | page through message | `C-n` `C-p` | week |
| `RET`, `C-x 1`, `C-x 2` | zoom / split | `M-}` `M-{` | month |
| `C-x o` | other pane | `C-x ]` `C-x [` | year |
| `j`, `C-x b` | jump to folder | `.` `t` / `o` | today / go to date |
| `s`, `/` | search (Gmail syntax) | `M` `W` `D` `A` `v` | month/week/day/agenda/cycle |
| `M-s` | search all folders | `n` `p` | next/previous event |
| `C-s` | filter list / isearch in message | `RET` | event details |
| `C`, `C-x m` | compose | `+`, `c` | new event / invitation |
| `r` `R` / `W` / `F` | reply / reply all / forward | `e` / `E` | edit event (form / editor) |
| `d` / `D` / `u` / `x` | trash / delete / undelete / expunge | `k`, `C-d` | delete (sends cancellation) |
| `m` / `c` / `a` | move / copy / archive | `i` | accept/decline |
| `*` `+` `-` `!` `?` | flag, read, unread | `g` | reload calendars |
| `A`, `o` | attachments | | |
| `i` | respond to invitation | **Global** | |
| `w` / `H` / `.` | HTML / all headers / source | `TAB`, `F1` `F2` | mail ↔ calendar |
| `TAB` `S-TAB` | next / previous link (message pane) | `M-x` | run command |
| `L` / `y` / `b` | links / copy link / open in browser | `C-x C-c` | quit |
| `I` | load remote images | | |
| `\|` | pipe | | |
| `g` | **check for new mail now** | | |
| `G` | update folders + counts | | |

In the compose review screen: `y` or `C-c C-c` sends, `e` edits again,
`a` / `C-c C-a` attaches a file, `D` removes an attachment,
`s` / `x` / `p` toggle signing / encryption / protocol,
`P` / `C-c C-d` saves a draft, `q` / `C-c C-k` discards.

Rebind keys in the config:

```ini
[keys]
mail.C-c r = reply-all
calendar.C-c n = new-event
global.<f5> = refresh
```

## Search syntax

| Query | Meaning |
|---|---|
| `word`, `"exact phrase"` | full text (headers and body) |
| `from:` `to:` `cc:` `bcc:` `subject:` `body:` `list:` | fields |
| `is:unread` `is:read` `is:starred` `is:answered` `is:draft` | flags |
| `has:attachment` `has:invite` `has:pdf` | content |
| `after:2026-01-01` `before:` `on:` `newer_than:7d` `older_than:1y` | dates (d/w/m/y) |
| `larger:5M` `smaller:100k` | size |
| `in:Projects` `in:anywhere` | scope |
| `-term`, `a OR b`, `( … )` | logic (AND is implicit) |

## Documentation

`man hoopoe` covers usage and every key binding and command; the binding
tables are generated from the sources with `make man`.
`man hoopoerc` covers every configuration option.

## Files

* `~/.config/hoopoe/config`: configuration
* `~/.local/share/hoopoe/hoopoe.log`: log (protocol traces, passwords masked)
* `~/.local/share/hoopoe/calendar/`: default local calendar (vdir)

## License

MIT, see [LICENSE](LICENSE).
