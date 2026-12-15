/* main.c - hoopoe: a terminal mail and calendar client
 *
 * Startup, connection handling, remote configuration on the IMAP server
 * and calendar setup.
 */
#include "config.h"
#include "app.h"
#include "ui.h"
#include "sixel.h"

#include <curl/curl.h>
#include <curses.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static struct app app_state;
struct app *A = &app_state;

#define REMOTE_SUBJECT "Hoopoe configuration - do not delete"

/* ======================================================================
 * identity helpers
 * ====================================================================== */

int is_me(const char *email)
{
    if (str_empty(email)) return 0;
    return sl_contains_ci(&A->me, email);
}

void addrbook_add_list(const char *addrs)
{
    if (str_empty(addrs) || A->addrbook.n > 8000) return;
    mail_addr *ad;
    size_t n = addr_parse(addrs, &ad);
    for (size_t i = 0; i < n; i++) {
        if (str_empty(ad[i].email) || is_me(ad[i].email)) continue;
        if (str_istr(ad[i].email, "noreply") || str_istr(ad[i].email, "no-reply")) continue;
        char *f = addr_format(&ad[i], 0);
        if (!sl_contains_ci(&A->addrbook, f)) sl_push_own(&A->addrbook, f);
        else free(f);
    }
    addr_free(ad, n);
}

static void build_me(void)
{
    sl_free(&A->me);
    if (A->s.email) sl_push(&A->me, A->s.email);
    for (size_t i = 0; i < A->s.aliases.n; i++) sl_push(&A->me, A->s.aliases.v[i]);
}

/* ======================================================================
 * calendars
 * ====================================================================== */

void app_setup_calendars(void)
{
    cal_store_free(&A->cal);
    memset(&A->cal, 0, sizeof(A->cal));
    A->cal_loaded = 0;
    strlist names;
    sl_init(&names);
    cfg_sections(&A->cfg, "calendar", &names);
    static const int palette[] = {4, 2, 5, 6, 3, 1, 12, 10};
    if (!names.n) {
        /* a local calendar always exists */
        A->cal.cals = xcalloc(1, sizeof(calendar_t));
        A->cal.ncals = 1;
        calendar_t *c = &A->cal.cals[0];
        c->name = xstrdup("personal");
        c->type = CAL_LOCAL;
        char *dd = data_dir();
        c->path = xasprintf("%s/calendar", dd);
        free(dd);
        c->is_default = 1;
        c->color = palette[0];
        c->verify = 1;
    } else {
        A->cal.cals = xcalloc(names.n, sizeof(calendar_t));
        A->cal.ncals = names.n;
        int have_default = 0;
        for (size_t i = 0; i < names.n; i++) {
            char *sec = xasprintf("calendar %s", names.v[i]);
            calendar_t *c = &A->cal.cals[i];
            c->name = xstrdup(names.v[i]);
            const char *type = cfg_str(&A->cfg, sec, "type", cfg_get(&A->cfg, sec, "url") ? "caldav" : "local");
            const char *path = cfg_get(&A->cfg, sec, "path");
            size_t pl = path ? strlen(path) : 0;
            c->type = str_ieq(type, "caldav") ? CAL_CALDAV
                      : (str_ieq(type, "file") || str_ieq(type, "ics") ||
                         (pl > 4 && str_ieq(path + pl - 4, ".ics"))) ? CAL_FILE : CAL_LOCAL;
            if (path) c->path = expand_home(path);
            else if (c->type != CAL_CALDAV) {
                char *dd = data_dir();
                c->path = c->type == CAL_FILE ? xasprintf("%s/%s.ics", dd, c->name)
                                              : xasprintf("%s/calendar-%s", dd, c->name);
                free(dd);
            }
            c->url = xstrdup(cfg_get(&A->cfg, sec, "url"));
            c->user = xstrdup(cfg_get(&A->cfg, sec, "user"));
            if (c->type == CAL_CALDAV) {
                c->pass = cfg_secret(&A->cfg, sec, "password");
                c->oauth_token = cfg_secret(&A->cfg, sec, "oauth_token");
            }
            c->verify = cfg_bool(&A->cfg, sec, "tls_verify", 1);
            const char *ca = cfg_get(&A->cfg, sec, "ca_file");
            c->ca_file = ca ? expand_home(ca) : NULL;
            c->is_default = cfg_bool(&A->cfg, sec, "default", 0) && !have_default;
            if (c->is_default) have_default = 1;
            c->readonly = cfg_bool(&A->cfg, sec, "readonly", 0);
            const char *col = cfg_get(&A->cfg, sec, "color");
            int ci = col ? ui_color_from_name(col) : -2;
            c->color = ci >= -1 ? ci : palette[i % ARRAY_LEN(palette)];
            free(sec);
        }
    }
    sl_free(&names);
}

/* ======================================================================
 * connection
 * ====================================================================== */

int app_load_folders(void)
{
    if (!A->imap) return -1;
    imap_folder *f = NULL;
    size_t n = 0;
    if (imap_list(A->imap, &f, &n) < 0) {
        ui_error("Listing folders failed: %s", imap_error(A->imap));
        return -1;
    }
    char *cur = A->cur_folder >= 0 && (size_t)A->cur_folder < A->nfolders
                    ? xstrdup(A->folders[A->cur_folder].name) : NULL;
    /* keep counts we already know */
    for (size_t i = 0; i < n; i++) {
        f[i].unseen = f[i].total = -1;
        for (size_t j = 0; j < A->nfolders; j++)
            if (!strcmp(f[i].name, A->folders[j].name)) {
                f[i].unseen = A->folders[j].unseen;
                f[i].total = A->folders[j].total;
            }
    }
    /* the list is sorted, so indices of known folders can shift: translate
     * every stored folder index by name */
    int *remap = A->nfolders ? xmalloc(A->nfolders * sizeof(int)) : NULL;
    for (size_t j = 0; j < A->nfolders; j++) {
        remap[j] = -1;
        for (size_t i = 0; i < n; i++)
            if (!strcmp(f[i].name, A->folders[j].name)) { remap[j] = (int)i; break; }
    }
#define REMAP(v) ((v) >= 0 && (size_t)(v) < A->nfolders ? remap[(v)] : -1)
    if (A->msg_folder)
        for (size_t i = 0; i < A->nmsgs; i++) A->msg_folder[i] = REMAP(A->msg_folder[i]);
    for (size_t i = 0; i < A->ncache; i++) A->cache[i]->folder = REMAP(A->cache[i]->folder);
    A->search_return = REMAP(A->search_return);
    A->side_sel = REMAP(A->side_sel);
    if (A->side_sel < 0) A->side_sel = 0;
#undef REMAP
    free(remap);
    imap_folders_free(A->folders, A->nfolders);
    A->folders = f;
    A->nfolders = n;
    A->cur_folder = cur ? folder_find(cur) : A->cur_folder;
    if (A->cur_folder >= (int)n) A->cur_folder = -1;
    free(cur);
    /* unread counts for a manageable number of folders */
    size_t limit = n <= 40 ? n : 0;
    for (size_t i = 0; i < n; i++) {
        if (f[i].noselect) continue;
        if (i < limit || f[i].special == FOLDER_INBOX) imap_status(A->imap, &f[i]);
    }
    return 0;
}

int app_connect(void)
{
    if (A->imap) {
        imap_close(A->imap);
        A->imap = NULL;
    }
    if (str_empty(A->s.imap.host)) {
        ui_error("No IMAP server configured — edit %s", A->config_path);
        return -1;
    }
    if (!A->s.imap.pass) A->s.imap.pass = cfg_secret(&A->cfg, "imap", "password");
    if (!A->s.imap.oauth_token) A->s.imap.oauth_token = cfg_secret(&A->cfg, "imap", "oauth_token");
    if (!A->s.imap.pass && !A->s.imap.oauth_token && A->s.imap.auth != IMAP_AUTH_EXTERNAL) {
        char *p = xasprintf("Password for %s@%s: ", A->s.imap.user ? A->s.imap.user : "",
                            A->s.imap.host);
        A->s.imap.pass = ui_read_password(p);
        free(p);
        if (!A->s.imap.pass) return -1;
    }
    ui_busy("Connecting to %s…", A->s.imap.host);
    char *err = NULL;
    A->imap = imap_open(&A->s.imap, &err);
    if (!A->imap) {
        ui_error("IMAP: %s", err ? err : "connection failed");
        free(err);
        /* a wrong password should be asked again next time */
        if (!cfg_get(&A->cfg, "imap", "password") && !cfg_get(&A->cfg, "imap", "password_command")) {
            free(A->s.imap.pass);
            A->s.imap.pass = NULL;
        }
        return -1;
    }
    const char *tls = imap_tls_info(A->imap);
    logmsg("connected to %s (%s)", A->s.imap.host, tls ? tls : "no TLS");
    ui_message("Connected to %s%s%s", A->s.imap.host, tls ? " · " : "", tls ? tls : "");
    return 0;
}

static void load_remote_config(void);

/* after a successful connect: load what a startup without a server could
 * not (folder list, first folder), or bring the open folder up to date */
void app_initial_load(const char *start_folder)
{
    if (!A->nfolders) {
        load_remote_config();
        ui_busy("Loading folders…");
        app_load_folders();
        int f = start_folder ? folder_find(start_folder) : folder_special(FOLDER_INBOX);
        if (f < 0 && A->nfolders) f = 0;
        if (f >= 0) mail_open_folder(f);
    } else if (A->cur_folder >= 0) {
        mail_reload(1);
    }
}

/* whether app_connect() can run without asking the user anything */
int app_can_connect_silently(void)
{
    if (str_empty(A->s.imap.host)) return 0;
    return A->s.imap.pass || A->s.imap.oauth_token || A->s.imap.auth == IMAP_AUTH_EXTERNAL ||
           cfg_get(&A->cfg, "imap", "password") || cfg_get(&A->cfg, "imap", "oauth_token");
}

/* ======================================================================
 * remote configuration
 * ====================================================================== */

static void reselect_current(void)
{
    if (A->imap && A->cur_folder >= 0 && (size_t)A->cur_folder < A->nfolders) {
        unsigned ex;
        imap_select(A->imap, A->folders[A->cur_folder].name, 0, &ex);
    }
}

int remote_config_fetch(char **text)
{
    *text = NULL;
    if (!A->imap || str_empty(A->s.remote_folder)) return -1;
    unsigned exists = 0;
    if (imap_select(A->imap, A->s.remote_folder, 1, &exists) < 0) return 0; /* no folder yet */
    int r = 0;
    if (exists) {
        unsigned *uids = NULL;
        size_t n = 0;
        if (imap_search(A->imap, "ALL", &uids, &n) == 0 && n) {
            char *raw = NULL;
            size_t len = 0;
            if (imap_fetch_message(A->imap, uids[n - 1], &raw, &len) == 0) {
                mime_msg *mm = mime_parse(raw, len);
                mime_part *bp = mime_body_part(mm, 0);
                if (bp) *text = mime_part_text(bp);
                mime_free(mm);
                free(raw);
            } else {
                r = -1;
            }
        }
        free(uids);
    }
    reselect_current();
    return r;
}

int remote_config_store(const char *text)
{
    if (!A->imap || str_empty(A->s.remote_folder)) return -1;
    imap_create(A->imap, A->s.remote_folder); /* may already exist */
    compose_t c;
    memset(&c, 0, sizeof(c));
    c.from = my_from();
    c.to = xstrdup(A->s.email ? A->s.email : "hoopoe@localhost");
    c.subject = xstrdup(REMOTE_SUBJECT);
    c.body = xstrdup(text);
    c.extra_headers = xstrdup("X-Hoopoe-Config: 1\n");
    size_t len;
    char *err = NULL;
    char *msg = mime_build(&c, &len, NULL, &err);
    compose_free(&c);
    if (!msg) {
        ui_error("%s", err ? err : "cannot build config message");
        free(err);
        return -1;
    }
    int r = imap_append(A->imap, A->s.remote_folder, msg, len, MF_SEEN);
    free(msg);
    if (r < 0) {
        ui_error("Storing configuration failed: %s", imap_error(A->imap));
        return -1;
    }
    /* remove older versions */
    unsigned exists;
    if (imap_select(A->imap, A->s.remote_folder, 0, &exists) == 0 && exists > 1) {
        unsigned *uids = NULL;
        size_t n = 0;
        if (imap_search(A->imap, "ALL", &uids, &n) == 0 && n > 1) {
            char *set = imap_uidset(uids, n - 1);
            if (imap_store_flags(A->imap, set, MF_DELETED, 1) == 0) imap_expunge(A->imap);
            free(set);
        }
        free(uids);
    }
    reselect_current();
    free(A->remote_text);
    A->remote_text = xstrdup(text);
    return 0;
}

/* ======================================================================
 * configuration handling
 * ====================================================================== */

void app_apply_config(void)
{
    /* keep secrets resolved at connect time */
    char *ip = A->s.imap.pass, *it = A->s.imap.oauth_token;
    char *sp = A->s.smtp.pass, *st = A->s.smtp.oauth_token;
    A->s.imap.pass = A->s.imap.oauth_token = A->s.smtp.pass = A->s.smtp.oauth_token = NULL;
    settings_free(&A->s);
    settings_load(&A->s, &A->cfg);
    A->s.imap.pass = ip;
    A->s.imap.oauth_token = it;
    A->s.smtp.pass = sp;
    A->s.smtp.oauth_token = st;
    if (A->s.cell_w > 0) {
        A->cell_w = A->s.cell_w;
        A->cell_h = A->s.cell_h;
    }
    if (A->s.images == 0) A->sixel_ok = 0;
    A->sidebar = A->s.sidebar == 1;
    build_me();
    if (!isendwin()) {
        ui_colors_load();
        bindings_init();
        ui_mouse_reconfigure();
    }
}

/* rebuild A->cfg from local file + remote text */
static int rebuild_config(const char *remote, char **err)
{
    config_t c;
    cfg_init(&c);
    if (cfg_load_file(&c, A->config_path, err) < 0) {
        cfg_free(&c);
        return -1;
    }
    if (remote && cfg_parse(&c, remote, "remote config", err) < 0) {
        cfg_free(&c);
        return -1;
    }
    cfg_free(&A->cfg);
    A->cfg = c;
    return 0;
}

static void load_remote_config(void)
{
    if (str_empty(A->s.remote_folder) || !A->imap) return;
    ui_busy("Loading remote configuration from %s…", A->s.remote_folder);
    char *text = NULL;
    if (remote_config_fetch(&text) < 0) {
        ui_error("Could not read remote configuration");
        return;
    }
    if (!text) return;
    char *err = NULL;
    if (rebuild_config(text, &err) < 0) {
        ui_error("Remote configuration: %s", err ? err : "parse error");
        free(err);
        free(text);
        return;
    }
    free(A->remote_text);
    A->remote_text = text;
    app_apply_config();
    app_setup_calendars();
    logmsg("remote configuration applied (%zu bytes)", strlen(text));
}

void cmd_reload_config(void)
{
    char *err = NULL;
    config_t c;
    cfg_init(&c);
    if (cfg_load_file(&c, A->config_path, &err) < 0) {
        ui_error("%s", err ? err : "cannot load config");
        free(err);
        cfg_free(&c);
        return;
    }
    cfg_free(&A->cfg);
    A->cfg = c;
    app_apply_config();
    load_remote_config();
    app_setup_calendars();
    cal_changed();
    ui_force_full_redraw();
    ui_message("Configuration reloaded");
}

void cmd_edit_config(void)
{
    if (str_empty(A->s.remote_folder)) {
        ui_edit_file(A->config_path);
        cmd_reload_config();
        return;
    }
    if (!A->imap && app_connect() < 0) return;
    char *text = NULL;
    remote_config_fetch(&text);
    if (!text)
        text = xstrdup("# hoopoe remote configuration (stored on the IMAP server)\n"
                       "# Settings here override the local file. Example:\n"
                       "# [ui]\n# sidebar_width = 28\n");
    char *tmp = make_tempfile(".conf");
    if (!tmp || write_file(tmp, text, strlen(text)) < 0) {
        free(text);
        free(tmp);
        return;
    }
    for (;;) {
        ui_edit_file(tmp);
        char *edited = read_file(tmp, NULL);
        if (!edited || !strcmp(edited, text)) {
            ui_message("Remote configuration unchanged");
            free(edited);
            break;
        }
        config_t probe;
        cfg_init(&probe);
        char *err = NULL;
        int bad = cfg_parse(&probe, edited, "remote config", &err) < 0;
        cfg_free(&probe);
        if (bad) {
            char *q = xasprintf("%s — edit again?", err ? err : "parse error");
            free(err);
            int again = ui_yes_no(q);
            free(q);
            free(edited);
            if (again) continue;
            break;
        }
        if (remote_config_store(edited) == 0) {
            ui_message("Remote configuration saved to %s", A->s.remote_folder);
            char *e2 = NULL;
            if (rebuild_config(edited, &e2) == 0) {
                app_apply_config();
                app_setup_calendars();
                cal_changed();
            }
            free(e2);
        }
        free(edited);
        break;
    }
    unlink(tmp);
    free(tmp);
    free(text);
    ui_force_full_redraw();
}

void cmd_upload_config(void)
{
    if (str_empty(A->s.remote_folder)) {
        ui_error("Set [general] remote_config = FOLDER in %s first", A->config_path);
        return;
    }
    if (!A->imap && app_connect() < 0) return;
    char *text = read_file(A->config_path, NULL);
    if (!text) {
        ui_error("Cannot read %s", A->config_path);
        return;
    }
    int has_secret = strstr(text, "password =") || strstr(text, "password=");
    if (has_secret && !ui_yes_no("The local config contains a password. Upload anyway?")) {
        free(text);
        return;
    }
    if (ui_yes_no("Replace the remote configuration with the local file?") &&
        remote_config_store(text) == 0)
        ui_message("Uploaded %s to %s", A->config_path, A->s.remote_folder);
    free(text);
}

/* ======================================================================
 * main
 * ====================================================================== */

static void usage(void)
{
    printf("Usage: hoopoe [options]\n\n"
           "  -c, --config FILE   configuration file (default ~/.config/hoopoe/config)\n"
           "  -f, --folder NAME   open this folder instead of INBOX\n"
           "  -C, --calendar      start in the calendar view\n"
           "  -s, --search QUERY  start with a search\n"
           "  -l, --log FILE      log file (default ~/.local/share/hoopoe/hoopoe.log)\n"
           "  -v, --version       print the version\n"
           "  -h, --help          this help\n\n"
           "Inside hoopoe press C-h b for key bindings, M-x for commands.\n");
}

static char *passphrase_prompt(const char *hint, int bad)
{
    /* gpg hints look like "KEYID Name <mail>" */
    const char *sp = hint ? strchr(hint, ' ') : NULL;
    char *p = xasprintf("%sPassphrase for %s: ", bad ? "Wrong passphrase. " : "",
                        sp ? sp + 1 : (hint ? hint : "secret key"));
    char *pw = ui_read_password(p);
    free(p);
    return pw;
}

static void sigterm(int s)
{
    (void)s;
    A->quit = 1;
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        {"config", required_argument, 0, 'c'}, {"folder", required_argument, 0, 'f'},
        {"calendar", no_argument, 0, 'C'}, {"search", required_argument, 0, 's'},
        {"log", required_argument, 0, 'l'}, {"version", no_argument, 0, 'v'},
        {"help", no_argument, 0, 'h'}, {0, 0, 0, 0}};
    const char *cfgpath = NULL, *start_folder = NULL, *start_search = NULL, *logpath = NULL;
    int start_cal = 0;
    int o;
    while ((o = getopt_long(argc, argv, "c:f:Cs:l:vh", opts, NULL)) != -1) {
        switch (o) {
        case 'c': cfgpath = optarg; break;
        case 'f': start_folder = optarg; break;
        case 'C': start_cal = 1; break;
        case 's': start_search = optarg; break;
        case 'l': logpath = optarg; break;
        case 'v': printf("hoopoe %s\n", PACKAGE_VERSION); return 0;
        case 'h': usage(); return 0;
        default: usage(); return 2;
        }
    }

    memset(A, 0, sizeof(*A));
    A->cur_folder = -1;
    A->search_return = -1;
    A->show_html = -1;
    A->focus = FOCUS_LIST;

    char *cdir = config_dir();
    A->config_path = cfgpath ? xstrdup(cfgpath) : xasprintf("%s/config", cdir);
    struct stat st;
    if (stat(A->config_path, &st) < 0) {
        mkdir_p(cdir, 0700);
        if (write_file(A->config_path, config_template, strlen(config_template)) == 0) {
            printf("hoopoe: created %s\n"
                   "Edit it (IMAP/SMTP servers, identity, calendars) and start hoopoe again.\n",
                   A->config_path);
            return 0;
        }
        fprintf(stderr, "hoopoe: cannot create %s\n", A->config_path);
        return 1;
    }
    free(cdir);

    cfg_init(&A->cfg);
    char *err = NULL;
    if (cfg_load_file(&A->cfg, A->config_path, &err) < 0) {
        fprintf(stderr, "hoopoe: %s\n", err ? err : "cannot read configuration");
        return 1;
    }

    /* logging; stderr goes to the log so libraries cannot garble the screen */
    char *ddir = data_dir();
    mkdir_p(ddir, 0700);
    char *lp = logpath ? xstrdup(logpath) : xasprintf("%s/hoopoe.log", ddir);
    free(ddir);
    log_init(lp);
    logmsg("hoopoe %s starting", PACKAGE_VERSION);

    settings_load(&A->s, &A->cfg);
    build_me();
    A->sidebar = A->s.sidebar == 1;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, sigterm);
    curl_global_init(CURL_GLOBAL_DEFAULT);

    /* terminal graphics probe (before curses takes over the tty) */
    if (A->s.images) {
        int sup = 0;
        sixel_probe(&sup, &A->cell_w, &A->cell_h);
        A->sixel_ok = A->s.images == 1 ? 1 : sup;
    }
    if (A->s.cell_w > 0) {
        A->cell_w = A->s.cell_w;
        A->cell_h = A->s.cell_h;
    }
    if (A->cell_w <= 0) A->cell_w = 10;
    if (A->cell_h <= 0) A->cell_h = 20;

    if (!freopen(lp, "a", stderr)) { /* keep going without */ }
    free(lp);

    app_setup_calendars();
    if (A->s.crypto_loopback) crypto_set_passphrase_cb(passphrase_prompt);
    /* pinentry (S/MIME, or pinentry = agent) needs to know our terminal */
    if (isatty(0) && ttyname(0)) setenv("GPG_TTY", ttyname(0), 0);
    ui_init();
    A->cal_sel = day_start(time(NULL));
    if (start_cal) A->view = VIEW_CAL;
    ui_redraw();

    if (app_connect() == 0) {
        app_initial_load(start_folder);
        if (start_search) mail_search(start_search);
    }
    if (A->view == VIEW_CAL) cal_ensure_loaded(0);

    ui_main_loop();

    ui_end();
    if (A->imap) imap_close(A->imap);
    curl_global_cleanup();
    logmsg("hoopoe exiting");
    return 0;
}
