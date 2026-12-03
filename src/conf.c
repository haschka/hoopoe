/* conf.c - configuration parsing and typed settings */
#include "config.h"
#include "conf.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cfg_init(config_t *c)
{
    c->e = NULL;
    c->n = c->cap = 0;
}

void cfg_free(config_t *c)
{
    for (size_t i = 0; i < c->n; i++) {
        free(c->e[i].section);
        free(c->e[i].key);
        free(c->e[i].value);
    }
    free(c->e);
    cfg_init(c);
}

void cfg_set(config_t *c, const char *section, const char *key, const char *value)
{
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 32;
        c->e = xrealloc(c->e, c->cap * sizeof(cfg_entry));
    }
    c->e[c->n].section = xstrdup(section ? section : "");
    c->e[c->n].key = xstrdup(key);
    c->e[c->n].value = xstrdup(value ? value : "");
    c->n++;
}

static char *unquote(char *v)
{
    str_trim(v);
    /* inline comment: whitespace followed by # or ; (not inside quotes) */
    if (v[0] != '"' && v[0] != '\'') {
        for (char *p = v; *p; p++)
            if ((*p == '#' || *p == ';') && p > v && (p[-1] == ' ' || p[-1] == '\t')) {
                *p = 0;
                break;
            }
        str_trim(v);
    }
    size_t n = strlen(v);
    if (n >= 2 && ((v[0] == '"' && v[n - 1] == '"') || (v[0] == '\'' && v[n - 1] == '\''))) {
        memmove(v, v + 1, n - 2);
        v[n - 2] = 0;
    }
    return v;
}

int cfg_parse(config_t *c, const char *text, const char *origin, char **err)
{
    char *section = xstrdup("general");
    const char *p = text;
    int lineno = 0;
    while (p && *p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *line = xstrndup(p, n);
        lineno++;
        p = e ? e + 1 : NULL;
        str_trim(line);
        if (!*line || line[0] == '#' || line[0] == ';') {
            free(line);
            continue;
        }
        if (line[0] == '[') {
            char *close = strchr(line, ']');
            if (!close) {
                if (err) *err = xasprintf("%s:%d: missing ']'", origin, lineno);
                free(line);
                free(section);
                return -1;
            }
            *close = 0;
            free(section);
            section = xstrdup(line + 1);
            str_trim(section);
            /* normalise inner whitespace: "calendar   work" -> "calendar work" */
            char *w = section;
            for (char *r = section; *r; r++) {
                if (isspace((unsigned char)*r)) {
                    if (w > section && w[-1] != ' ') *w++ = ' ';
                } else {
                    *w++ = *r;
                }
            }
            *w = 0;
            free(line);
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) {
            if (err) *err = xasprintf("%s:%d: expected 'key = value'", origin, lineno);
            free(line);
            free(section);
            return -1;
        }
        *eq = 0;
        char *key = str_trim(line);
        char *val = unquote(eq + 1);
        if (!str_ieq(section, "keys")) str_lower(key); /* key specs are case sensitive */
        cfg_set(c, section, key, val);
        free(line);
    }
    free(section);
    return 0;
}

int cfg_load_file(config_t *c, const char *path, char **err)
{
    char *text = read_file(path, NULL);
    if (!text) {
        if (err) *err = xasprintf("cannot read %s", path);
        return -1;
    }
    int r = cfg_parse(c, text, path, err);
    free(text);
    return r;
}

void cfg_merge(config_t *dst, const config_t *src)
{
    for (size_t i = 0; i < src->n; i++)
        cfg_set(dst, src->e[i].section, src->e[i].key, src->e[i].value);
}

const char *cfg_get(const config_t *c, const char *section, const char *key)
{
    for (size_t i = c->n; i-- > 0;)
        if (str_ieq(c->e[i].section, section) && str_ieq(c->e[i].key, key))
            return c->e[i].value;
    return NULL;
}

const char *cfg_str(const config_t *c, const char *section, const char *key, const char *def)
{
    const char *v = cfg_get(c, section, key);
    return v ? v : def;
}

int cfg_int(const config_t *c, const char *section, const char *key, int def)
{
    const char *v = cfg_get(c, section, key);
    if (str_empty(v)) return def;
    char *end;
    long l = strtol(v, &end, 10);
    return end == v ? def : (int)l;
}

int cfg_bool(const config_t *c, const char *section, const char *key, int def)
{
    const char *v = cfg_get(c, section, key);
    if (str_empty(v)) return def;
    if (str_ieq(v, "yes") || str_ieq(v, "true") || str_ieq(v, "on") || str_ieq(v, "1"))
        return 1;
    if (str_ieq(v, "no") || str_ieq(v, "false") || str_ieq(v, "off") || str_ieq(v, "0"))
        return 0;
    return def;
}

void cfg_sections(const config_t *c, const char *prefix, strlist *out)
{
    size_t pl = strlen(prefix);
    for (size_t i = 0; i < c->n; i++) {
        const char *s = c->e[i].section;
        if (strncasecmp(s, prefix, pl) == 0 && s[pl] == ' ' && s[pl + 1]) {
            if (!sl_contains_ci(out, s + pl + 1)) sl_push(out, s + pl + 1);
        }
    }
}

char *cfg_secret(const config_t *c, const char *section, const char *what)
{
    const char *v = cfg_get(c, section, what);
    if (!str_empty(v)) return xstrdup(v);
    char *k = xasprintf("%s_command", what);
    const char *cmd = cfg_get(c, section, k);
    free(k);
    if (!str_empty(cmd)) {
        char *out = run_command_output(cmd);
        if (out) {
            /* like `pass`, only the first line is the secret */
            char *nl = strchr(out, '\n');
            if (nl) *nl = 0;
        }
        return out;
    }
    return NULL;
}

tls_mode parse_tls_mode(const char *s, tls_mode def)
{
    if (str_empty(s)) return def;
    if (str_ieq(s, "starttls")) return TLS_STARTTLS;
    if (str_ieq(s, "none") || str_ieq(s, "no") || str_ieq(s, "off") || str_ieq(s, "plain"))
        return TLS_NONE;
    if (str_ieq(s, "implicit") || str_ieq(s, "tls") || str_ieq(s, "ssl") || str_ieq(s, "yes"))
        return TLS_IMPLICIT;
    return def;
}

imap_auth parse_imap_auth(const char *s)
{
    static const struct { const char *n; imap_auth a; } m[] = {
        {"plain", IMAP_AUTH_PLAIN}, {"login", IMAP_AUTH_LOGIN},
        {"cram-md5", IMAP_AUTH_CRAM_MD5}, {"scram-sha-1", IMAP_AUTH_SCRAM_SHA1},
        {"scram-sha-256", IMAP_AUTH_SCRAM_SHA256}, {"xoauth2", IMAP_AUTH_XOAUTH2},
        {"oauthbearer", IMAP_AUTH_OAUTHBEARER}, {"external", IMAP_AUTH_EXTERNAL}};
    for (size_t i = 0; i < ARRAY_LEN(m); i++)
        if (str_ieq(s, m[i].n)) return m[i].a;
    return IMAP_AUTH_AUTO;
}

static char *dupcfg(const config_t *c, const char *sec, const char *key, const char *def)
{
    const char *v = cfg_get(c, sec, key);
    return xstrdup(str_empty(v) ? def : v);
}

static char *dup_path(const config_t *c, const char *sec, const char *key)
{
    const char *v = cfg_get(c, sec, key);
    return str_empty(v) ? NULL : expand_home(v);
}

void settings_load(settings_t *s, const config_t *c)
{
    memset(s, 0, sizeof(*s));
    s->real_name = dupcfg(c, "identity", "name", NULL);
    s->email = dupcfg(c, "identity", "email", NULL);
    sl_split(&s->aliases, cfg_get(c, "identity", "aliases"), ',', 1);
    const char *sig = cfg_get(c, "identity", "signature");
    if (!str_empty(sig)) {
        s->signature = str_subst(sig, "\\n", "\n");
    } else {
        char *sf = dup_path(c, "identity", "signature_file");
        if (sf) s->signature = read_file(sf, NULL);
        free(sf);
    }

    /* IMAP */
    s->imap.host = dupcfg(c, "imap", "host", NULL);
    s->imap.tls = parse_tls_mode(cfg_get(c, "imap", "tls"), TLS_IMPLICIT);
    s->imap.port = cfg_int(c, "imap", "port", s->imap.tls == TLS_IMPLICIT ? 993 : 143);
    s->imap.user = dupcfg(c, "imap", "user", s->email);
    s->imap.auth = parse_imap_auth(cfg_get(c, "imap", "auth"));
    s->imap.tlso.verify = cfg_bool(c, "imap", "tls_verify", 1);
    s->imap.tlso.ca_file = dup_path(c, "imap", "ca_file");
    s->imap.tlso.cert_file = dup_path(c, "imap", "cert");
    s->imap.tlso.key_file = dup_path(c, "imap", "key");
    s->imap.timeout = cfg_int(c, "imap", "timeout", 60);

    /* SMTP */
    s->smtp.host = dupcfg(c, "smtp", "host", s->imap.host);
    s->smtp.tls = parse_tls_mode(cfg_get(c, "smtp", "tls"), TLS_STARTTLS);
    s->smtp.port = cfg_int(c, "smtp", "port", s->smtp.tls == TLS_IMPLICIT ? 465 : 587);
    s->smtp.user = dupcfg(c, "smtp", "user", s->imap.user);
    s->smtp.auth = dupcfg(c, "smtp", "auth", "auto");
    s->smtp.tlso.verify = cfg_bool(c, "smtp", "tls_verify", 1);
    s->smtp.tlso.ca_file = dup_path(c, "smtp", "ca_file");
    s->smtp.tlso.cert_file = dup_path(c, "smtp", "cert");
    s->smtp.tlso.key_file = dup_path(c, "smtp", "key");
    s->smtp.timeout = cfg_int(c, "smtp", "timeout", 60);

    s->sent_folder = dupcfg(c, "folders", "sent", NULL);
    s->drafts_folder = dupcfg(c, "folders", "drafts", NULL);
    s->trash_folder = dupcfg(c, "folders", "trash", NULL);
    s->save_sent = cfg_bool(c, "folders", "save_sent", 1);
    s->delete_to_trash = cfg_bool(c, "folders", "delete_to_trash", 1);

    const char *ed = getenv("VISUAL");
    if (str_empty(ed)) ed = getenv("EDITOR");
    if (str_empty(ed))
        ed = str_empty(getenv("DISPLAY")) && str_empty(getenv("WAYLAND_DISPLAY"))
                 ? "emacsclient -t -a ''"
                 : "emacsclient -c -a ''";
    s->editor = dupcfg(c, "ui", "editor", ed);
    s->open_command = dupcfg(c, "ui", "open_command", "xdg-open");
    s->html_command = dupcfg(c, "ui", "html_command", "auto");
    s->html_width = cfg_int(c, "ui", "html_width", 120);
    s->download_dir = dup_path(c, "ui", "download_dir");
    if (!s->download_dir) s->download_dir = expand_home("~/Downloads");
    s->prefer_html = cfg_bool(c, "ui", "prefer_html", 0);
    const char *im = cfg_str(c, "ui", "images", "auto");
    s->images = str_ieq(im, "auto") ? 2 : (str_ieq(im, "sixel") || str_ieq(im, "yes")) ? 1 : 0;
    s->check_interval = cfg_int(c, "ui", "check_interval", 120);
    s->idle = cfg_bool(c, "imap", "idle", 1);
    s->notify_command = dupcfg(c, "ui", "notify_command", NULL);
    s->max_messages = cfg_int(c, "ui", "max_messages", 3000);
    s->sort_newest_first = !str_ieq(cfg_str(c, "ui", "sort", "newest-first"), "oldest-first");
    s->confirm_quit = cfg_bool(c, "ui", "confirm_quit", 1);
    s->mark_read = cfg_bool(c, "ui", "mark_read", 1);
    s->sidebar = str_ieq(cfg_str(c, "ui", "sidebar", "yes"), "auto") ? 2
                 : cfg_bool(c, "ui", "sidebar", 1);
    s->sidebar_width = cfg_int(c, "ui", "sidebar_width", 24);
    s->list_percent = cfg_int(c, "ui", "list_percent", 40);
    if (s->list_percent < 10) s->list_percent = 10;
    if (s->list_percent > 90) s->list_percent = 90;
    s->mouse = cfg_bool(c, "ui", "mouse", 1);
    s->week_start = str_ieq(cfg_str(c, "ui", "week_start", "monday"), "sunday") ? 0 : 1;
    s->day_start_hour = cfg_int(c, "ui", "day_start_hour", 8);
    const char *cs = cfg_get(c, "ui", "cell_size");
    if (cs && sscanf(cs, "%dx%d", &s->cell_w, &s->cell_h) != 2) s->cell_w = s->cell_h = 0;

    s->crypto_proto = str_ieq(cfg_str(c, "crypto", "protocol", "openpgp"), "smime") ||
                      str_ieq(cfg_str(c, "crypto", "protocol", ""), "s/mime") ? 1 : 0;
    s->crypto_sign = cfg_bool(c, "crypto", "sign", 0);
    s->crypto_encrypt = cfg_bool(c, "crypto", "encrypt", 0);
    s->crypto_reply_encrypted = cfg_bool(c, "crypto", "reply_encrypted", 1);
    s->crypto_loopback = !str_ieq(cfg_str(c, "crypto", "pinentry", "loopback"), "agent");
    s->pgp_key = dupcfg(c, "crypto", "pgp_key", NULL);
    s->smime_key = dupcfg(c, "crypto", "smime_key", NULL);

    s->remote_folder = dupcfg(c, "general", "remote_config", NULL);
}

void settings_free(settings_t *s)
{
    free(s->real_name);
    free(s->email);
    sl_free(&s->aliases);
    free(s->signature);
    free(s->imap.host);
    free(s->imap.user);
    free(s->imap.pass);
    free(s->imap.oauth_token);
    free((char *)s->imap.tlso.ca_file);
    free((char *)s->imap.tlso.cert_file);
    free((char *)s->imap.tlso.key_file);
    free(s->smtp.host);
    free(s->smtp.user);
    free(s->smtp.pass);
    free(s->smtp.oauth_token);
    free(s->smtp.auth);
    free((char *)s->smtp.tlso.ca_file);
    free((char *)s->smtp.tlso.cert_file);
    free((char *)s->smtp.tlso.key_file);
    free(s->sent_folder);
    free(s->drafts_folder);
    free(s->trash_folder);
    free(s->editor);
    free(s->open_command);
    free(s->html_command);
    free(s->download_dir);
    free(s->notify_command);
    free(s->pgp_key);
    free(s->smime_key);
    free(s->remote_folder);
    memset(s, 0, sizeof(*s));
}

const char *config_template =
    "# hoopoe configuration\n"
    "#\n"
    "# Everything except [imap] (and [general] remote_config) may also live in\n"
    "# a remote configuration stored on the IMAP server: set remote_config\n"
    "# below and use M-x edit-config inside hoopoe.\n"
    "\n"
    "[general]\n"
    "# remote_config = Hoopoe-Config\n"
    "\n"
    "[identity]\n"
    "name  = Your Name\n"
    "email = you@example.org\n"
    "# aliases = you@other.example.org, y.name@example.org\n"
    "# signature_file = ~/.signature\n"
    "\n"
    "[imap]\n"
    "host = imap.example.org\n"
    "# tls: implicit (port 993), starttls (port 143) or none\n"
    "tls  = implicit\n"
    "# user = you@example.org\n"
    "# One of: password, password_command (first output line is used)\n"
    "password_command = pass show mail/example\n"
    "# auth: auto, plain, login, cram-md5, scram-sha-1, scram-sha-256,\n"
    "#       xoauth2, oauthbearer, external (client certificate)\n"
    "# auth = auto\n"
    "# oauth_token_command = oauth2-helper --token\n"
    "# tls_verify = yes\n"
    "# idle = yes               # IMAP IDLE: new mail appears instantly\n"
    "# ca_file = /etc/ssl/certs/ca-certificates.crt\n"
    "# cert = ~/.certs/me.pem\n"
    "# key  = ~/.certs/me.key\n"
    "\n"
    "[smtp]\n"
    "host = smtp.example.org\n"
    "# tls: starttls (port 587), implicit (port 465) or none\n"
    "tls  = starttls\n"
    "# user / password / password_command / auth default to the [imap] values\n"
    "# auth: auto, plain, login, cram-md5, xoauth2, oauthbearer, external\n"
    "\n"
    "[folders]\n"
    "# special folders are detected automatically (RFC 6154); override here\n"
    "# sent = Sent\n"
    "# drafts = Drafts\n"
    "# trash = Trash\n"
    "# save_sent = yes\n"
    "\n"
    "[ui]\n"
    "# editor = emacsclient -c -a ''  # default: $VISUAL, $EDITOR, else emacsclient\n"
    "#                               # (-c: own window under X, -t: in the terminal)\n"
    "# html_command = auto      # auto: hoopoe's renderer; external: w3m, elinks\n"
    "#                          # or lynx; or a command reading html on stdin\n"
    "# html_width = 120         # widest line of rendered html (0: pane width)\n"
    "# open_command = xdg-open  # opens links\n"
    "# browser_command = firefox %s   # view-in-browser (b); default open_command\n"
    "# images = auto            # auto, sixel, off\n"
    "# sidebar = yes            # yes, no, or auto (shown on demand: C-x d / F9)\n"
    "# sidebar_width = 24\n"
    "# list_percent = 40\n"
    "# mouse = yes              # click, wheel, drag to select (copies to PRIMARY)\n"
    "# glyphs = unicode         # or ascii for fonts without box drawing\n"
    "# check_interval = 120    # polling when IDLE is unavailable\n"
    "# notify_command = notify-send hoopoe '%s'\n"
    "# week_start = monday\n"
    "# day_start_hour = 8\n"
    "\n"

    "# Calendars: any number of [calendar NAME] sections.\n"
    "[calendar personal]\n"
    "type = local\n"
    "path = ~/.local/share/hoopoe/calendar\n"
    "default = yes\n"
    "\n"
    "# [calendar work]\n"
    "# type = caldav\n"
    "# url  = https://cloud.example.org/remote.php/dav/calendars/me/work/\n"
    "# user = me\n"
    "# password_command = pass show caldav\n"
    "# color = blue\n"
    "\n"
    "[colors]\n"
    "# theme = default          # dark palette; 'terminal' uses only your 16 terminal colours\n"
    "# depth = auto             # auto (24-bit on xterm), truecolor, 256, 16\n"
    "# Palette:  accent accent2 warm good bad muted subtle frame panel ink\n"
    "# accent = #66ccff\n"
    "# Elements: fg [bg] [bold underline italic reverse]; colours are names,\n"
    "# colorN, #rrggbb or $palette entries, e.g.\n"
    "# selected = default $panel\n"
    "# unread   = default default bold\n"
    "\n"
    "[crypto]\n"
    "# protocol = openpgp        # or smime (default for new messages)\n"
    "# sign = no                 # sign new messages by default\n"
    "# encrypt = no              # encrypt new messages by default\n"
    "# reply_encrypted = yes     # encrypt replies to encrypted messages\n"
    "# pinentry = loopback       # ask passphrases inside hoopoe; 'agent' = gpg-agent pinentry\n"
    "# pgp_key = 0xFINGERPRINT   # default: key matching your address\n"
    "# smime_key = ...\n"
    "\n"
    "[keys]\n"
    "# Rebind keys:  <view>.<key sequence> = <command>   (view: mail, calendar, global)\n"
    "# mail.C-c C-r = reply-all\n";
