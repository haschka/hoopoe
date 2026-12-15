/* compose.c - composing, replying, forwarding, sending; meeting invitations */
#include "config.h"
#include "app.h"
#include "ui.h"
#include "smtp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <curses.h>

#define SEPARATOR "--text follows this line--"

typedef struct {
    compose_t c;
    unsigned orig_uid;      /* for \Answered / $Forwarded */
    int orig_folder;
    int kind;
    int sign, encrypt, proto; /* OpenPGP / S/MIME protection */
} draft_t;

char *my_from(void)
{
    mail_addr a = {A->s.real_name, A->s.email};
    return addr_format(&a, 0);
}

int send_itip(const cal_event *ev, const char *ics, const char *method, const char *to,
              const char *subject, const char *body);

/* ======================================================================
 * template file
 * ====================================================================== */

/* a header line of the template: control characters (a decoded subject
 * may contain newlines) would otherwise start new lines such as "Attach:" */
static void template_line(strbuf *b, const char *key, const char *v)
{
    sb_printf(b, "%s: ", key);
    for (const char *p = v ? v : ""; *p; p++)
        sb_addc(b, ((unsigned char)*p < 32 || *p == 127) ? ' ' : *p);
    sb_addc(b, '\n');
}

static char *template_text(const compose_t *c)
{
    strbuf b;
    sb_init(&b);
    template_line(&b, "From", c->from);
    template_line(&b, "To", c->to);
    template_line(&b, "Cc", c->cc);
    template_line(&b, "Bcc", c->bcc);
    template_line(&b, "Subject", c->subject);
    for (size_t i = 0; i < c->natt; i++)
        if (c->att[i].path) template_line(&b, "Attach", c->att[i].path);
    sb_add(&b, SEPARATOR "\n");
    sb_add(&b, c->body ? c->body : "");
    return sb_steal(&b);
}

static void parse_template(compose_t *c, const char *text)
{
    /* keep in-memory attachments (forwarded parts), drop path ones */
    size_t w = 0;
    for (size_t i = 0; i < c->natt; i++) {
        if (c->att[i].path) {
            free(c->att[i].path);
            free(c->att[i].name);
            free(c->att[i].type);
            free(c->att[i].data);
        } else {
            c->att[w++] = c->att[i];
        }
    }
    c->natt = w;
    const char *p = text;
    char *last = NULL; /* last header name for continuation lines */
    char **lastv = NULL;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *line = xstrndup(p, n);
        p = e ? e + 1 : p + n;
        if (!strcmp(line, SEPARATOR) || !*line) {
            free(line);
            break;
        }
        if ((line[0] == ' ' || line[0] == '\t') && lastv) {
            char *nv = xasprintf("%s %s", *lastv ? *lastv : "", str_trim(line));
            free(*lastv);
            *lastv = nv;
            free(line);
            continue;
        }
        char *colon = strchr(line, ':');
        if (!colon) {
            free(line);
            continue;
        }
        *colon = 0;
        char *v = str_trim(colon + 1);
        free(last);
        last = xstrdup(line);
        lastv = NULL;
        if (str_ieq(line, "From")) { str_replace(&c->from, v); lastv = &c->from; }
        else if (str_ieq(line, "To")) { str_replace(&c->to, v); lastv = &c->to; }
        else if (str_ieq(line, "Cc")) { str_replace(&c->cc, v); lastv = &c->cc; }
        else if (str_ieq(line, "Bcc")) { str_replace(&c->bcc, v); lastv = &c->bcc; }
        else if (str_ieq(line, "Subject")) { str_replace(&c->subject, v); lastv = &c->subject; }
        else if (str_ieq(line, "Attach") && *v) {
            c->att = xrealloc(c->att, (c->natt + 1) * sizeof(attachment_t));
            attachment_t *a = &c->att[c->natt++];
            memset(a, 0, sizeof(*a));
            a->path = expand_home(v);
            const char *slash = strrchr(a->path, '/');
            a->name = xstrdup(slash ? slash + 1 : a->path);
        }
        free(line);
    }
    free(last);
    str_replace(&c->body, p);
}

/* ======================================================================
 * review screen
 * ====================================================================== */

static void draw_review(const draft_t *d)
{
    const compose_t *c = &d->c;
    ui_redraw();
    int bw = COLS, bh = LINES - 2;
    int bx = 0, by = 1;
    for (int i = 0; i < bh; i++) fill(by + i, bx, bw, sty(C_NORMAL));
    const char *title = d->kind == COMPOSE_REPLY || d->kind == COMPOSE_REPLY_ALL ? "Reply"
                        : d->kind == COMPOSE_FORWARD ? "Forward" : "New message";
    box_u(by, bx, bh, bw, sty(C_BORDER), title);
    edge_text_right(by, bx + bw - 2, bw / 2, sty(C_DIM), "review before sending");
    int y = by + 2, x = bx + 3, w = HP_MIN(bw - 6, 120);
    const int lw = 10;
    const char *names[] = {"From", "To", "Cc", "Bcc", "Subject"};
    const char *vals[] = {c->from, c->to, c->cc, c->bcc, c->subject};
    for (int i = 0; i < 5; i++) {
        if (i >= 2 && i <= 3 && str_empty(vals[i])) continue;
        put_str(y, x, lw, sty(C_HDR_NAME), names[i]);
        if (str_empty(vals[i]) && i == 1) put_str(y, x + lw, w - lw, sty(C_ERROR), "no recipients");
        else put_str_ell(y, x + lw, w - lw, i == 4 ? sty(C_HDR_SUBJECT) : sty(C_HDR_VALUE),
                         str_empty(vals[i]) ? "" : vals[i]);
        y++;
    }
    for (size_t i = 0; i < c->natt && y < by + bh - 6; i++) {
        int missing = c->att[i].path && access(c->att[i].path, R_OK) != 0;
        if (i == 0) put_str(y, x, lw, sty(C_HDR_NAME), "Attached");
        int u = put_str_ell(y, x + lw, w - lw - 10, sty(C_ATTACH), c->att[i].name ? c->att[i].name : "?");
        if (missing) put_str(y, x + lw + u + 2, 10, sty(C_ERROR), "missing");
        y++;
    }
    /* security and invitation */
    y++;
    put_str(y, x, lw, sty(C_HDR_NAME), "Security");
    int sx = x + lw;
    sx += put_pill(y, sx, w, d->sign ? C_PILL_OK : C_PILL_OFF, d->sign ? "SIGNED" : "not signed");
    sx += put_str(y, sx, 1, sty(C_NORMAL), " ");
    sx += put_pill(y, sx, w, d->encrypt ? C_PILL_INFO : C_PILL_OFF,
                   d->encrypt ? "ENCRYPTED" : "not encrypted");
    sx += put_str(y, sx, 2, sty(C_NORMAL), "  ");
    put_str(y, sx, w - (sx - x), sty(C_DIM), crypto_proto_name(d->proto));
    y++;
    if (c->calendar) {
        put_str(y, x, lw, sty(C_HDR_NAME), "Calendar");
        int ix = x + lw + put_pill(y, x + lw, w, C_PILL_ALT, "INVITATION");
        put_str(y, ix + 1, w, sty(C_DIM), "an iCalendar invitation is attached");
        y++;
    }
    y++;
    hline_u(y, bx + 1, bw - 2, sty(C_BORDER), G.h);
    put_str(y, bx, 1, sty(C_BORDER), G.lt);
    put_str(y, bx + bw - 1, 1, sty(C_BORDER), G.rt);
    y += 2;
    const char *p = c->body ? c->body : "";
    while (*p && y < by + bh - 1) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *ln = xstrndup(p, n);
        int a = ln[0] == '>' ? sty(C_QUOTE1) : !strcmp(ln, "-- ") ? sty(C_SIGNATURE) : sty(C_NORMAL);
        put_str(y++, x, w, a, ln);
        free(ln);
        if (!e) break;
        p = e + 1;
    }
    static const char *const keys[] = {"=y", "send", "=e", "edit", "=a", "attach", "=D", "detach",
                                       "=s", "sign", "=x", "encrypt", "=p", "protocol",
                                       "=P", "postpone", "=q", "abort", NULL};
    int hy = by + bh - 1, hx = bx + 2;
    hx += put_str(hy, hx, 1, sty(C_BORDER), " ");
    hx += put_hints(hy, hx, bw - 6, keys);
    put_str(hy, hx, 1, sty(C_BORDER), " ");
    refresh();
}

static int edit_draft(draft_t *d)
{
    char *tmp = make_tempfile(".eml");
    if (!tmp) {
        ui_error("Cannot create temporary file");
        return -1;
    }
    char *text = template_text(&d->c);
    if (write_file(tmp, text, strlen(text)) < 0) {
        ui_error("Cannot write %s", tmp);
        free(text);
        free(tmp);
        return -1;
    }
    ui_edit_file(tmp);
    char *res = read_file(tmp, NULL);
    unlink(tmp);
    free(tmp);
    int changed = res && strcmp(res, text) != 0;
    if (res) parse_template(&d->c, res);
    free(res);
    free(text);
    return changed;
}

/* an address header of a received message as an editable list: parsed
 * from the raw header (decoding first would turn an encoded "Doe, Jane"
 * into two addresses) and written back with names quoted as needed */
static char *header_addrs(const mime_msg *mm, const char *name)
{
    const char *raw = mime_header(mm, name);
    if (!raw) return NULL;
    mail_addr *a;
    size_t n = addr_parse(raw, &a);
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < n; i++) {
        char *f = addr_format(&a[i], 0);
        if (b.len) sb_add(&b, ", ");
        sb_add(&b, f);
        free(f);
    }
    addr_free(a, n);
    return sb_steal(&b);
}

/* the message text for quoting or forwarding: in text rendered from HTML
 * the link targets exist only as link data, so write each one after its
 * text ("click here <https://...>"), or the recipient could not follow it */
static char *text_with_urls(const msgbody *b)
{
    const char *t = b->text ? b->text : "";
    if (!b->from_html || !b->nlinks) return xstrdup(t);
    size_t tl = strlen(t), pos = 0;
    strbuf o;
    sb_init(&o);
    for (size_t i = 0; i < b->nlinks; i++) {
        const mime_link *l = &b->links[i];
        if (!l->label || !l->url || !*l->url || l->url[0] == '#' || !strcmp(l->label, l->url) ||
            str_istarts(l->url, "cid:") || str_istarts(l->url, "javascript:"))
            continue;
        /* only after the last piece of a link split by the layout */
        int later = 0;
        for (size_t j = i + 1; j < b->nlinks && !later; j++)
            later = l->occ >= 0 && b->links[j].occ == l->occ;
        if (later || l->end > tl || l->end < pos) continue;
        /* the url is already visible right there (e.g. "<url>" labels) */
        if (strstr(l->label, l->url)) continue;
        sb_addn(&o, t + pos, l->end - pos);
        sb_printf(&o, " <%s>", l->url);
        pos = l->end;
    }
    sb_add(&o, t + pos);
    return sb_steal(&o);
}

/* keep a message the server could not take as a file in the data
 * directory (subdir "drafts" or "unsaved-sent"); returns the path or NULL */
static char *save_local(const char *subdir, const char *msg, size_t len)
{
    char *dd = data_dir();
    char *dir = xasprintf("%s/%s", dd, subdir);
    free(dd);
    char *path = NULL;
    if (mkdir_p(dir, 0700) == 0) {
        char ts[32];
        time_t now = time(NULL);
        strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", localtime(&now));
        path = xasprintf("%s/%s-%d.eml", dir, ts, (int)getpid());
        if (write_file(path, msg, len) < 0) {
            free(path);
            path = NULL;
        }
    }
    free(dir);
    return path;
}

/* 0 if the draft is safe (on the server or in a local file) */
static int save_draft(draft_t *d)
{
    size_t len;
    char *err = NULL;
    char *msg = mime_build(&d->c, &len, NULL, &err);
    if (!msg) {
        ui_error("%s", err ? err : "Cannot build message");
        free(err);
        return -1;
    }
    int df = folder_special(FOLDER_DRAFTS);
    const char *why = df < 0 ? "no drafts folder" : !A->imap ? "not connected" : NULL;
    if (!why) {
        if (imap_append(A->imap, A->folders[df].name, msg, len, MF_DRAFT | MF_SEEN) == 0) {
            ui_message("Draft saved to %s", A->folders[df].display);
            free(msg);
            return 0;
        }
        why = imap_error(A->imap);
    }
    char *path = save_local("drafts", msg, len);
    free(msg);
    if (!path) {
        ui_error("Saving draft failed (%s), and so did saving it locally", why);
        return -1;
    }
    ui_error("Saving draft on the server failed (%s); kept in %s", why, path);
    free(path);
    return 0;
}

static void mark_original(draft_t *d)
{
    if (!d->orig_uid || !A->imap || d->orig_folder < 0) return;
    unsigned flag = d->kind == COMPOSE_FORWARD ? MF_FORWARDED : MF_ANSWERED;
    if (!imap_selected_rw(A->imap, A->folders[d->orig_folder].name)) {
        unsigned ex;
        if (imap_select(A->imap, A->folders[d->orig_folder].name, 0, &ex) < 0) return;
    }
    char set[32];
    snprintf(set, sizeof(set), "%u", d->orig_uid);
    if (imap_store_flags(A->imap, set, flag, 1) == 0)
        for (size_t i = 0; i < A->nmsgs; i++)
            if (A->msgs[i].uid == d->orig_uid &&
                (A->msg_folder ? A->msg_folder[i] : A->cur_folder) == d->orig_folder)
                A->msgs[i].flags |= flag;
    /* go back to the folder being shown */
    if (A->cur_folder >= 0 && A->cur_folder != d->orig_folder) {
        unsigned ex;
        imap_select(A->imap, A->folders[A->cur_folder].name, 0, &ex);
    }
}

static void review_loop_inner(draft_t *d);

static void review_loop(draft_t *d)
{
    static const char *const none[] = {NULL};
    ui_set_hints(none);
    review_loop_inner(d);
    ui_set_hints(NULL);
}

static void review_loop_inner(draft_t *d)
{
    for (;;) {
        draw_review(d);
        int k = ui_getkey(-1);
        if (k == CTRL('c')) {
            ui_message("C-c-");
            int k2 = ui_getkey(-1);
            if (k2 == CTRL('c')) k = 'y';
            else if (k2 == CTRL('k')) k = 'q';
            else if (k2 == CTRL('a')) k = 'a';
            else if (k2 == CTRL('d')) k = 'P';
            else if (k2 == CTRL('e')) k = 'e';
            else if (k2 == CTRL('m') || k2 == '\r') {
                /* mml style: C-c C-m s (sign), c (encrypt), n (none), p (protocol) */
                ui_message("C-c C-m- [s]ign [c]rypt [n]one [p]rotocol");
                int k3 = ui_getkey(-1);
                if (k3 == 's') k = 's';
                else if (k3 == 'c' || k3 == 'e') k = 'x';
                else if (k3 == 'p') k = 'p';
                else if (k3 == 'n') { d->sign = d->encrypt = 0; continue; }
                else continue;
            }
            else continue;
        }
        switch (k) {
        case 'y':
            if (str_empty(d->c.to) && str_empty(d->c.cc) && str_empty(d->c.bcc)) {
                ui_error("No recipients");
                break;
            }
            if (str_empty(d->c.subject) && !ui_yes_no("Send without a subject?")) break;
            {
                crypto_req rq;
                memset(&rq, 0, sizeof(rq));
                if (d->sign || d->encrypt) {
                    rq.sign = d->sign;
                    rq.encrypt = d->encrypt;
                    rq.proto = d->proto;
                    rq.self = A->s.email;
                    rq.signer = d->proto == CRYPTO_SMIME ? A->s.smime_key : A->s.pgp_key;
                    const char *lists[] = {d->c.to, d->c.cc, d->c.bcc};
                    for (int i = 0; i < 3; i++) {
                        mail_addr *ad;
                        size_t n = addr_parse(lists[i] ? lists[i] : "", &ad);
                        for (size_t j = 0; j < n; j++)
                            if (!str_empty(ad[j].email)) sl_push(&rq.rcpts, ad[j].email);
                        addr_free(ad, n);
                    }
                    d->c.body_filter = crypto_body_filter;
                    d->c.body_filter_ud = &rq;
                    ui_busy("%s%s%s…", d->sign ? "Signing" : "", d->sign && d->encrypt ? " and " : "",
                            d->encrypt ? "encrypting" : "");
                }
                int r = send_message(&d->c, 0);
                d->c.body_filter = NULL;
                d->c.body_filter_ud = NULL;
                sl_free(&rq.rcpts);
                if (r == 0) {
                    mark_original(d);
                    return;
                }
            }
            break;
        case 's':
            if (!crypto_available()) { ui_error("No GnuPG/GPGME support available"); break; }
            d->sign = !d->sign;
            break;
        case 'x':
            if (!crypto_available()) { ui_error("No GnuPG/GPGME support available"); break; }
            d->encrypt = !d->encrypt;
            if (d->encrypt) {
                strlist r;
                sl_init(&r);
                const char *lists[] = {d->c.to, d->c.cc, d->c.bcc};
                for (int i = 0; i < 3; i++) {
                    mail_addr *ad;
                    size_t n = addr_parse(lists[i] ? lists[i] : "", &ad);
                    for (size_t j = 0; j < n; j++)
                        if (!str_empty(ad[j].email)) sl_push(&r, ad[j].email);
                    addr_free(ad, n);
                }
                char *miss = crypto_missing_keys(&r, d->proto);
                if (miss) ui_error("No %s key for: %s", crypto_proto_name(d->proto), miss);
                free(miss);
                sl_free(&r);
            }
            break;
        case 'p':
            d->proto = d->proto == CRYPTO_OPENPGP ? CRYPTO_SMIME : CRYPTO_OPENPGP;
            break;
        case 'e':
        case CTRL('x'):
            edit_draft(d);
            break;
        case 'a': {
            char *f = ui_read("Attach file: ", "~/", complete_file, HIST_FILE);
            if (f && *f) {
                char *path = expand_home(f);
                if (access(path, R_OK) != 0) {
                    ui_error("Cannot read %s", path);
                    free(path);
                } else {
                    d->c.att = xrealloc(d->c.att, (d->c.natt + 1) * sizeof(attachment_t));
                    attachment_t *a = &d->c.att[d->c.natt++];
                    memset(a, 0, sizeof(*a));
                    a->path = path;
                    const char *slash = strrchr(path, '/');
                    a->name = xstrdup(slash ? slash + 1 : path);
                }
            }
            free(f);
            break;
        }
        case 'D': {
            if (!d->c.natt) break;
            char **items = xmalloc(d->c.natt * sizeof(char *));
            for (size_t i = 0; i < d->c.natt; i++) items[i] = d->c.att[i].name ? d->c.att[i].name : "?";
            long s = ui_menu("Remove attachment", items, d->c.natt, 0, NULL, NULL);
            free(items);
            if (s >= 0) {
                attachment_t *a = &d->c.att[s];
                free(a->path); free(a->name); free(a->type); free(a->data);
                memmove(a, a + 1, (d->c.natt - (size_t)s - 1) * sizeof(attachment_t));
                d->c.natt--;
            }
            break;
        }
        case 'P':
            if (save_draft(d) == 0) return;
            break; /* nowhere to keep it: stay here rather than lose it */
        case 'q':
        case CTRL('g'):
            if (ui_yes_no("Discard this message?")) {
                ui_message("Message discarded");
                return;
            }
            break;
        default:
            break;
        }
    }
}

/* ======================================================================
 * building replies / forwards
 * ====================================================================== */

static char *strip_prefixes(const char *subj)
{
    const char *s = subj ? subj : "";
    for (;;) {
        while (*s == ' ') s++;
        if (str_istarts(s, "re:")) s += 3;
        else if (str_istarts(s, "aw:")) s += 3;
        else if (str_istarts(s, "fwd:")) s += 4;
        else if (str_istarts(s, "fw:")) s += 3;
        else if (str_istarts(s, "wg:")) s += 3;
        else break;
    }
    return xstrdup(s);
}

static char *quote_text(const char *text)
{
    strbuf b;
    sb_init(&b);
    const char *p = text ? text : "";
    /* leave out the signature: the part after the last "-- " line, if it
     * is short and holds no quoted text (a signature placed above the
     * quoted history must not cut the history off) */
    const char *sig = NULL;
    for (const char *q = p; q && *q;) {
        if (!strncmp(q, "-- \n", 4) || !strcmp(q, "-- ")) sig = q;
        q = strchr(q, '\n');
        if (q) q++;
    }
    if (sig) {
        int lines = 0, quoted = 0;
        for (const char *q = strchr(sig, '\n'); q && q[1]; q = strchr(q + 1, '\n')) {
            lines++;
            if (q[1] == '>') quoted = 1;
        }
        if (lines > 15 || quoted) sig = NULL;
    }
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (p == sig) break; /* don't quote the signature */
        sb_add(&b, n ? (p[0] == '>' ? ">" : "> ") : ">");
        sb_addn(&b, p, n);
        sb_addc(&b, '\n');
        if (!e) break;
        p = e + 1;
    }
    return sb_steal(&b);
}

/* addresses of list a without those that are me or already in `exclude` */
static char *addr_filter(const char *a, const char *exclude)
{
    mail_addr *ad, *ex = NULL;
    size_t n = addr_parse(a ? a : "", &ad);
    size_t ne = exclude ? addr_parse(exclude, &ex) : 0;
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < n; i++) {
        if (str_empty(ad[i].email) || is_me(ad[i].email)) continue;
        int dup = 0;
        for (size_t j = 0; j < ne; j++)
            if (str_ieq(ad[i].email, ex[j].email)) dup = 1;
        for (size_t j = 0; j < i; j++)
            if (str_ieq(ad[i].email, ad[j].email)) dup = 1;
        if (dup) continue;
        char *f = addr_format(&ad[i], 0);
        if (b.len) sb_add(&b, ", ");
        sb_add(&b, f);
        free(f);
    }
    addr_free(ad, n);
    addr_free(ex, ne);
    return sb_steal(&b);
}

static void add_signature(strbuf *b)
{
    if (!str_empty(A->s.signature)) {
        sb_add(b, "\n-- \n");
        sb_add(b, A->s.signature);
        if (A->s.signature[strlen(A->s.signature) - 1] != '\n') sb_addc(b, '\n');
    }
}

void compose_start(int kind)
{
    draft_t d;
    memset(&d, 0, sizeof(d));
    d.kind = kind;
    d.orig_folder = -1;
    d.c.from = my_from();
    d.sign = A->s.crypto_sign;
    d.encrypt = A->s.crypto_encrypt;
    d.proto = A->s.crypto_proto;
    msgbody *b = NULL;
    imap_msg *m = NULL;
    if (kind != COMPOSE_NEW) {
        if (A->view != VIEW_MAIL) {
            ui_error("Select a message in the mail view first");
            compose_free(&d.c);
            return;
        }
        m = mail_current();
        b = mail_current_body();
        if (!m || !b) {
            ui_error("No message selected");
            compose_free(&d.c);
            return;
        }
        d.orig_uid = m->uid;
        d.orig_folder = b->folder;
        if (b->crypto.flags & (CR_ENCRYPTED | CR_SIGNED)) d.proto = b->crypto.proto;
        if ((kind == COMPOSE_REPLY || kind == COMPOSE_REPLY_ALL || kind == COMPOSE_FORWARD) &&
            (b->crypto.flags & CR_ENCRYPTED) && A->s.crypto_reply_encrypted)
            d.encrypt = 1;
    }
    strbuf body;
    sb_init(&body);
    if (kind == COMPOSE_REPLY || kind == COMPOSE_REPLY_ALL) {
        mime_msg *mm = b->mm;
        char *from = header_addrs(mm, "From");
        char *replyto = header_addrs(mm, "Reply-To");
        char *to = header_addrs(mm, "To");
        char *cc = header_addrs(mm, "Cc");
        /* replying to my own message: reply to its recipients */
        mail_addr *fa;
        size_t nf = addr_parse(from, &fa);
        int from_me = nf && is_me(fa[0].email);
        addr_free(fa, nf);
        if (from_me) d.c.to = xstrdup(to);
        else d.c.to = xstrdup(!str_empty(replyto) ? replyto : from);
        if (kind == COMPOSE_REPLY_ALL) {
            char *all = xasprintf("%s%s%s%s%s", from_me ? "" : to, from_me ? "" : ", ",
                                  cc ? cc : "", "", "");
            d.c.cc = addr_filter(all, d.c.to);
            free(all);
        }
        char *base = strip_prefixes(m->subject);
        d.c.subject = xasprintf("Re: %s", base);
        free(base);
        const char *mid = mime_header(mm, "Message-ID");
        const char *refs = mime_header(mm, "References");
        if (mid) {
            d.c.in_reply_to = xstrdup(mid);
            d.c.references = refs ? xasprintf("%s %s", refs, mid) : xstrdup(mid);
        }
        char date[96] = "";
        if (m->date > 0) {
            struct tm tm;
            localtime_r(&m->date, &tm);
            strftime(date, sizeof(date), "%a, %d %b %Y at %H:%M", &tm);
        }
        sb_printf(&body, "\nOn %s, %s wrote:\n", date, m->from_name ? m->from_name : from);
        char *full = text_with_urls(b);
        char *q = quote_text(full);
        free(full);
        sb_add(&body, q);
        free(q);
        sb_add(&body, "\n");
        add_signature(&body);
        free(from); free(replyto); free(to); free(cc);
    } else if (kind == COMPOSE_FORWARD) {
        mime_msg *mm = b->mm;
        char *base = strip_prefixes(m->subject);
        d.c.subject = xasprintf("Fwd: %s", base);
        free(base);
        char *from = mime_header_decoded(mm, "From");
        char *to = mime_header_decoded(mm, "To");
        char *cc = mime_header_decoded(mm, "Cc");
        char *date = mime_header_decoded(mm, "Date");
        char *subj = mime_header_decoded(mm, "Subject");
        sb_add(&body, "\n");
        add_signature(&body);
        sb_add(&body, "\n---------- Forwarded message ----------\n");
        sb_printf(&body, "From: %s\nDate: %s\nSubject: %s\nTo: %s\n", from, date, subj, to);
        if (!str_empty(cc)) sb_printf(&body, "Cc: %s\n", cc);
        sb_add(&body, "\n");
        char *full = text_with_urls(b);
        sb_add(&body, full);
        free(full);
        sb_add(&body, "\n");
        free(from); free(to); free(cc); free(date); free(subj);
        /* carry the original attachments */
        for (size_t i = 0; i < b->natt; i++) {
            d.c.att = xrealloc(d.c.att, (d.c.natt + 1) * sizeof(attachment_t));
            attachment_t *a = &d.c.att[d.c.natt++];
            memset(a, 0, sizeof(*a));
            a->name = xstrdup(mime_part_name(b->att[i]));
            a->type = xstrdup(b->att[i]->type);
            a->data = (char *)mime_part_decode(b->att[i], &a->len);
        }
    } else if (kind == COMPOSE_DRAFT) {
        mime_msg *mm = b->mm;
        d.c.to = header_addrs(mm, "To");
        d.c.cc = header_addrs(mm, "Cc");
        d.c.bcc = header_addrs(mm, "Bcc");
        d.c.subject = mime_header_decoded(mm, "Subject");
        sb_add(&body, b->text ? b->text : "");
        for (size_t i = 0; i < b->natt; i++) {
            d.c.att = xrealloc(d.c.att, (d.c.natt + 1) * sizeof(attachment_t));
            attachment_t *a = &d.c.att[d.c.natt++];
            memset(a, 0, sizeof(*a));
            a->name = xstrdup(mime_part_name(b->att[i]));
            a->type = xstrdup(b->att[i]->type);
            a->data = (char *)mime_part_decode(b->att[i], &a->len);
        }
        d.orig_uid = 0;
    } else {
        sb_add(&body, "\n");
        add_signature(&body);
    }
    d.c.body = sb_steal(&body);
    int changed = edit_draft(&d);
    if (changed < 0) {
        compose_free(&d.c);
        return;
    }
    if (!changed && kind == COMPOSE_NEW) {
        ui_message("Nothing written — message discarded");
        compose_free(&d.c);
        return;
    }
    review_loop(&d);
    compose_free(&d.c);
}

void compose_to(const char *to, const char *subject)
{
    draft_t d;
    memset(&d, 0, sizeof(d));
    d.orig_folder = -1;
    d.c.from = my_from();
    d.sign = A->s.crypto_sign;
    d.encrypt = A->s.crypto_encrypt;
    d.proto = A->s.crypto_proto;
    d.c.to = xstrdup(to);
    d.c.subject = xstrdup(subject);
    strbuf body;
    sb_init(&body);
    sb_add(&body, "\n");
    add_signature(&body);
    d.c.body = sb_steal(&body);
    if (edit_draft(&d) >= 0) review_loop(&d);
    compose_free(&d.c);
}

/* ======================================================================
 * sending
 * ====================================================================== */

static void ensure_smtp_secrets(void)
{
    if (!A->s.smtp.pass) {
        A->s.smtp.pass = cfg_secret(&A->cfg, "smtp", "password");
        if (!A->s.smtp.pass && A->s.imap.pass && str_ieq(A->s.smtp.user, A->s.imap.user))
            A->s.smtp.pass = xstrdup(A->s.imap.pass);
    }
    if (!A->s.smtp.oauth_token) {
        A->s.smtp.oauth_token = cfg_secret(&A->cfg, "smtp", "oauth_token");
        if (!A->s.smtp.oauth_token && A->s.imap.oauth_token)
            A->s.smtp.oauth_token = cfg_secret(&A->cfg, "imap", "oauth_token");
    }
    if (!A->s.smtp.pass && !A->s.smtp.oauth_token && !str_empty(A->s.smtp.user) &&
        !str_ieq(A->s.smtp.auth, "none") && !str_ieq(A->s.smtp.auth, "external")) {
        char *p = xasprintf("SMTP password for %s: ", A->s.smtp.user);
        A->s.smtp.pass = ui_read_password(p);
        free(p);
    }
}

int send_message(compose_t *c, int ask)
{
    if (ask && !ui_yes_no("Send message?")) return -1;
    if (str_empty(A->s.smtp.host)) {
        ui_error("No SMTP server configured ([smtp] host)");
        return -1;
    }
    size_t len;
    char *err = NULL, *msgid = NULL;
    char *msg = mime_build(c, &len, &msgid, &err);
    if (!msg) {
        ui_error("%s", err ? err : "Cannot build message");
        free(err);
        return -1;
    }
    strlist rcpts;
    sl_init(&rcpts);
    const char *lists[] = {c->to, c->cc, c->bcc};
    for (int i = 0; i < 3; i++) {
        mail_addr *ad;
        size_t n = addr_parse(lists[i] ? lists[i] : "", &ad);
        for (size_t j = 0; j < n; j++)
            if (!str_empty(ad[j].email)) {
                sl_push(&rcpts, ad[j].email);
                char *f = addr_format(&ad[j], 0);
                if (!sl_contains_ci(&A->addrbook, f)) sl_push_own(&A->addrbook, f);
                else free(f);
            }
        addr_free(ad, n);
    }
    if (!rcpts.n) {
        ui_error("No valid recipients");
        free(msg);
        free(msgid);
        sl_free(&rcpts);
        return -1;
    }
    ensure_smtp_secrets();
    mail_addr *fa;
    size_t nf = addr_parse(c->from ? c->from : A->s.email, &fa);
    char *env_from = xstrdup(nf ? fa[0].email : A->s.email);
    addr_free(fa, nf);
    ui_busy("Sending to %zu recipient%s via %s…", rcpts.n, rcpts.n == 1 ? "" : "s", A->s.smtp.host);
    int r = smtp_send(&A->s.smtp, env_from, &rcpts, msg, len, &err);
    free(env_from);
    sl_free(&rcpts);
    if (r < 0) {
        ui_error("Sending failed: %s", err ? err : "?");
        free(err);
        free(msg);
        free(msgid);
        return -1;
    }
    /* copy to Sent */
    if (A->s.save_sent) {
        int sf = folder_special(FOLDER_SENT);
        const char *why = NULL;
        if (sf < 0) why = "no Sent folder found";
        else if (!A->imap) why = "not connected";
        else if (imap_append(A->imap, A->folders[sf].name, msg, len, MF_SEEN) < 0)
            why = imap_error(A->imap);
        if (!why) {
            ui_message("Message sent and saved to %s", A->folders[sf].display);
        } else {
            char *path = save_local("unsaved-sent", msg, len);
            if (path) ui_error("Sent, but not saved to the Sent folder (%s); copy kept in %s", why, path);
            else ui_error("Sent, but not saved to the Sent folder (%s)", why);
            free(path);
        }
    } else {
        ui_message("Message sent");
    }
    free(msg);
    free(msgid);
    return 0;
}

/* ======================================================================
 * invitations
 * ====================================================================== */

/* which of my addresses is an attendee of the event */
static const char *my_attendee(const cal_event *e)
{
    for (size_t i = 0; e && i < e->natt; i++)
        if (is_me(e->att[i].email)) return e->att[i].email;
    return A->s.email;
}

int send_itip(const cal_event *ev, const char *ics, const char *method, const char *to,
              const char *subject, const char *body)
{
    compose_t c;
    memset(&c, 0, sizeof(c));
    c.from = my_from();
    /* a reply must come from the address that was invited, or the
     * organizer's calendar (Exchange, Google) cannot match it */
    if (method && str_ieq(method, "REPLY") && ev) {
        const char *me = my_attendee(ev);
        if (me && A->s.email && !str_ieq(me, A->s.email)) {
            mail_addr a = {A->s.real_name, (char *)me};
            free(c.from);
            c.from = addr_format(&a, 0);
        }
    }
    c.to = xstrdup(to);
    c.subject = xstrdup(subject);
    c.body = xstrdup(body);
    c.calendar = xstrdup(ics);
    c.cal_method = xstrdup(method);
    int r = send_message(&c, 0);
    compose_free(&c);
    return r;
}

int event_send_invites(const char *ics, const cal_event *ev, const char *method)
{
    strbuf to;
    sb_init(&to);
    for (size_t i = 0; i < ev->natt; i++) {
        if (is_me(ev->att[i].email)) continue;
        mail_addr a = {ev->att[i].name, ev->att[i].email};
        char *f = addr_format(&a, 0);
        if (to.len) sb_add(&to, ", ");
        sb_add(&to, f);
        free(f);
    }
    if (!to.len) {
        sb_free(&to);
        ui_message("No attendees to notify");
        return 0;
    }
    char when[64] = "";
    struct tm tm;
    localtime_r(&ev->start, &tm);
    strftime(when, sizeof(when), ev->allday ? "%a %d %b %Y" : "%a %d %b %Y %H:%M", &tm);
    const char *what = str_ieq(method, "CANCEL") ? "Cancelled"
                       : ev->sequence > 0 ? "Updated invitation" : "Invitation";
    char *subject = xasprintf("%s: %s @ %s", what, ev->summary ? ev->summary : "", when);
    char *desc = cal_event_describe(ev);
    char *body = xasprintf("%s\n\n%s\n", str_ieq(method, "CANCEL")
                                             ? "This event has been cancelled."
                                             : "You are invited to the following event.",
                           desc ? desc : "");
    int r = send_itip(ev, ics, method, to.s, subject, body);
    free(subject);
    free(desc);
    free(body);
    sb_free(&to);
    return r;
}

void invite_respond(msgbody *b, int ps)
{
    cal_event *e = b->cal_ev;
    if (!e) return;
    if (!A->cal.ncals) {
        ui_error("No calendar configured to store the event");
        return;
    }
    const char *me = my_attendee(e);
    cal_ensure_loaded(0);
    cal_event *existing = cal_lookup_uid(&A->cal, e->uid, e->start, e->end);
    long ci = existing ? existing->cal : -1;
    if (ci < 0) {
        calendar_t *def = cal_default(&A->cal);
        ci = def ? (long)(def - A->cal.cals) : -1;
    }
    char *err = NULL;
    cal_changed();
    if (ps == PS_DECLINED) {
        if (existing && cal_delete(&A->cal, existing, &err) < 0) {
            ui_error("Removing event failed: %s", err ? err : "?");
            free(err);
        }
    } else if (ci >= 0) {
        char *stored = itip_for_storage(b->cal_ics, me, ps);
        if (!stored || cal_put(&A->cal, (size_t)ci, stored, &err) < 0) {
            /* an Exchange gateway (DavMail) cannot create a meeting it does
             * not organize; the server copy of the invitation was not found */
            int gw = !existing && err && strstr(err, "HTTP 503");
            ui_error("Saving to calendar failed: %s%s", err ? err : "?",
                     gw ? " (the invitation is not in the server calendar; "
                          "the server only accepts responses to existing meetings)" : "");
            free(err);
            free(stored);
            return;
        }
        free(stored);
    }
    if (e->organizer && !is_me(e->organizer)) {
        if (ui_yes_no("Send response to the organizer?")) {
            char *reply = itip_reply(b->cal_ics, me, ps);
            char *subj = xasprintf("%s: %s", partstat_label(ps), e->summary ? e->summary : "");
            const char *verb = ps == PS_ACCEPTED ? "accepted" : ps == PS_DECLINED ? "declined"
                                                                                : "tentatively accepted";
            char *body = xasprintf("%s has %s this invitation.",
                                   A->s.real_name ? A->s.real_name : me, verb);
            if (reply && send_itip(e, reply, "REPLY", e->organizer, subj, body) == 0)
                ui_message("%s — response sent to %s", partstat_label(ps), e->organizer);
            free(reply);
            free(subj);
            free(body);
            return;
        }
    }
    ui_message("%s%s", partstat_label(ps), ps == PS_DECLINED ? "" : " — added to your calendar");
}

void invite_apply(msgbody *b)
{
    cal_event *e = b->cal_ev;
    if (!e) return;
    cal_ensure_loaded(0);
    cal_event *stored = cal_lookup_uid(&A->cal, e->uid, e->start, e->end);
    char *err = NULL;
    cal_changed();
    if (b->cal_method == ITIP_REPLY) {
        if (!stored) {
            ui_error("The event is not in your calendar");
            return;
        }
        char *upd = itip_apply_reply(stored->ics, b->cal_ics);
        if (!upd || cal_put(&A->cal, (size_t)stored->cal, upd, &err) < 0) {
            ui_error("Updating event failed: %s", err ? err : "?");
            free(err);
        } else {
            const char *who = e->natt ? e->att[0].email : "attendee";
            ui_message("%s: %s", who, partstat_label(e->natt ? e->att[0].partstat : PS_UNKNOWN));
        }
        free(upd);
    } else if (b->cal_method == ITIP_CANCEL) {
        if (!stored) {
            ui_message("The cancelled event is not in your calendar");
            return;
        }
        if (ui_yes_no("Remove the cancelled event from your calendar?")) {
            if (cal_delete(&A->cal, stored, &err) < 0) {
                ui_error("Delete failed: %s", err ? err : "?");
                free(err);
            } else {
                ui_message("Event removed");
            }
        }
    } else {
        ui_message("Nothing to do for this calendar message");
    }
}
