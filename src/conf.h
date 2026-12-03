/* conf.h - configuration file parsing and typed settings
 *
 * Format (INI style):
 *
 *   # comment
 *   [section]           or  [calendar work]  (section "calendar work")
 *   key = value         values may be "quoted"
 *
 * Later definitions override earlier ones, which is how a remote
 * configuration stored on the IMAP server overrides the local file.
 */
#ifndef HOOPOE_CONF_H
#define HOOPOE_CONF_H

#include "util.h"
#include "imap.h"
#include "smtp.h"

typedef struct {
    char *section, *key, *value;
} cfg_entry;

typedef struct {
    cfg_entry *e;
    size_t n, cap;
} config_t;

void cfg_init(config_t *c);
void cfg_free(config_t *c);
/* parse text, appending entries. origin is used in error messages */
int cfg_parse(config_t *c, const char *text, const char *origin, char **err);
int cfg_load_file(config_t *c, const char *path, char **err);
void cfg_merge(config_t *dst, const config_t *src);
void cfg_set(config_t *c, const char *section, const char *key, const char *value);

const char *cfg_get(const config_t *c, const char *section, const char *key);
const char *cfg_str(const config_t *c, const char *section, const char *key, const char *def);
int cfg_int(const config_t *c, const char *section, const char *key, int def);
int cfg_bool(const config_t *c, const char *section, const char *key, int def);
/* names of sections "prefix NAME" -> pushes NAME (unique, in order) */
void cfg_sections(const config_t *c, const char *prefix, strlist *out);
/* secret lookup: <what> or <what>_command (e.g. "password",
 * "oauth_token"); returns malloc'd value or NULL */
char *cfg_secret(const config_t *c, const char *section, const char *what);

tls_mode parse_tls_mode(const char *s, tls_mode def);
imap_auth parse_imap_auth(const char *s);

/* ---- typed settings -------------------------------------------------- */
typedef struct {
    /* identity */
    char *real_name;
    char *email;
    strlist aliases;      /* additional addresses that are "me" */
    char *signature;      /* text (from signature or signature_file) */
    /* servers (secrets filled in at connect time) */
    imap_params imap;
    smtp_params smtp;
    /* folders */
    char *sent_folder, *drafts_folder, *trash_folder;
    int save_sent;
    int delete_to_trash;
    /* behaviour */
    char *editor;
    char *open_command;   /* xdg-open */
    char *html_command;   /* auto (built in), external, builtin or a command */
    int html_width;       /* maximum width of rendered html, 0: pane */
    char *download_dir;
    int prefer_html;
    int images;           /* 0 off, 1 sixel, 2 auto */
    int check_interval;   /* seconds, 0 = off */
    int idle;             /* use IMAP IDLE for instant notifications */
    char *notify_command; /* run on new mail, %n = count, %f = folder, %s = summary */
    int max_messages;     /* newest N messages loaded per folder, 0 = all */
    int sort_newest_first;
    int confirm_quit;
    int mark_read;        /* mark messages read when displayed */
    /* layout */
    int sidebar;          /* 0 hidden, 1 shown, 2 auto (shown on demand) */
    int sidebar_width;
    int list_percent;     /* height share of the message list */
    int mouse;            /* mouse support */
    int week_start;       /* 0 sunday, 1 monday */
    int day_start_hour;   /* first hour shown in week grid */
    int cell_w, cell_h;   /* terminal cell size override for sixel */
    /* crypto */
    int crypto_proto;     /* CRYPTO_OPENPGP / CRYPTO_SMIME */
    int crypto_sign;      /* sign new messages by default */
    int crypto_encrypt;   /* encrypt new messages by default */
    int crypto_reply_encrypted; /* encrypt replies to encrypted mail */
    int crypto_loopback;  /* ask passphrases in hoopoe (else gpg-agent pinentry) */
    char *pgp_key, *smime_key;
    /* remote config */
    char *remote_folder;
} settings_t;

void settings_load(settings_t *s, const config_t *c);
void settings_free(settings_t *s);

/* commented template written on first start */
extern const char *config_template;

#endif
