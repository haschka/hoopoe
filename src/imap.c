/* imap.c - IMAP4rev1 client (RFC 3501) with TLS, STARTTLS and SASL */
#include "config.h"
#include "imap.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

/* ======================================================================
 * parse tree
 * ==================================================================== */

enum { T_ATOM, T_STR, T_LIST, T_NIL };

typedef struct inode {
    int t;
    char *s;     /* atom / string data (NUL terminated), NULL for lists/NIL */
    size_t len;
    struct inode *kid;  /* first child (lists) */
    struct inode *next; /* next sibling */
} inode;

static void node_free(inode *n)
{
    while (n) {
        inode *nx = n->next;
        node_free(n->kid);
        free(n->s);
        free(n);
        n = nx;
    }
}

static int node_is(const inode *n, const char *atom)
{
    return n && (n->t == T_ATOM || n->t == T_STR) && strcasecmp(n->s, atom) == 0;
}

/* string value of an atom/string node, NULL for NIL or lists */
static const char *node_str(const inode *n)
{
    return n && (n->t == T_ATOM || n->t == T_STR) ? n->s : NULL;
}

static int node_num(const inode *n, unsigned long long *v)
{
    if (!n || n->t == T_LIST || n->t == T_NIL || !n->s || !isdigit((unsigned char)n->s[0]))
        return -1;
    char *e;
    errno = 0;
    *v = strtoull(n->s, &e, 10);
    return errno || *e ? -1 : 0;
}

#define MAX_DEPTH 100

typedef struct {
    const char *p, *end;
    int err;
} parser;

/* parse a literal marker at ps->p ("{n}" or "{n+}" followed by CRLF) */
static int parse_literal(parser *ps, inode *n)
{
    const char *q = ps->p + 1;
    unsigned long long v = 0;
    int digits = 0;
    while (q < ps->end && isdigit((unsigned char)*q)) {
        v = v * 10 + (unsigned)(*q - '0');
        if (v > ((unsigned long long)1 << 40)) return -1;
        q++;
        digits++;
    }
    if (!digits) return -1;
    if (q < ps->end && *q == '+') q++;
    if (q >= ps->end || *q != '}') return -1;
    q++;
    if (q < ps->end && *q == '\r') q++;
    if (q < ps->end && *q == '\n') q++;
    size_t avail = (size_t)(ps->end - q);
    size_t len = v > avail ? avail : (size_t)v;
    n->t = T_STR;
    n->s = xmalloc(len + 1);
    memcpy(n->s, q, len);
    n->s[len] = 0;
    n->len = len;
    ps->p = q + len;
    return 0;
}

static inode *parse_seq(parser *ps, int depth, int in_list);

static inode *parse_one(parser *ps, int depth)
{
    const char *p = ps->p;
    inode *n = xcalloc(1, sizeof(*n));
    if (*p == '(') {
        ps->p++;
        n->t = T_LIST;
        n->kid = parse_seq(ps, depth + 1, 1);
        if (ps->p < ps->end && *ps->p == ')') ps->p++;
        return n;
    }
    if (*p == '"') {
        strbuf b;
        sb_init(&b);
        p++;
        while (p < ps->end && *p != '"') {
            if (*p == '\\' && p + 1 < ps->end) p++;
            sb_addc(&b, *p++);
        }
        if (p < ps->end) p++;
        ps->p = p;
        n->t = T_STR;
        n->len = b.len;
        n->s = sb_steal(&b);
        return n;
    }
    if (*p == '{' || (*p == '~' && p + 1 < ps->end && p[1] == '{')) {
        parser save = *ps;
        if (*p == '~') ps->p++;
        if (parse_literal(ps, n) == 0) return n;
        *ps = save;
    }
    /* atom, possibly with [section] containing anything */
    const char *s = p;
    int br = 0;
    while (p < ps->end) {
        char c = *p;
        if (br) {
            if (c == '[') br++;
            else if (c == ']') br--;
            else if (c == '"') {
                p++;
                while (p < ps->end && *p != '"') {
                    if (*p == '\\' && p + 1 < ps->end) p++;
                    p++;
                }
                if (p >= ps->end) break;
            }
            p++;
            continue;
        }
        if (c == ' ' || c == '(' || c == ')' || c == '\r' || c == '\n' || c == '\t') break;
        if (c == '[') br++;
        p++;
    }
    if (p == s) p++; /* never get stuck */
    ps->p = p;
    n->len = (size_t)(p - s);
    n->s = xstrndup(s, n->len);
    n->t = strcasecmp(n->s, "NIL") == 0 ? T_NIL : T_ATOM;
    if (n->t == T_NIL) {
        free(n->s);
        n->s = NULL;
        n->len = 0;
    }
    return n;
}

static inode *parse_seq(parser *ps, int depth, int in_list)
{
    inode *head = NULL, **tail = &head;
    if (depth > MAX_DEPTH) {
        ps->err = 1;
        /* skip to the end of this list without building nodes */
        int lvl = 1;
        while (ps->p < ps->end && lvl) {
            if (*ps->p == '(') lvl++;
            else if (*ps->p == ')') lvl--;
            if (lvl) ps->p++;
        }
        return NULL;
    }
    for (;;) {
        while (ps->p < ps->end && (*ps->p == ' ' || *ps->p == '\r' || *ps->p == '\n' ||
                                   *ps->p == '\t'))
            ps->p++;
        if (ps->p >= ps->end) break;
        if (*ps->p == ')') {
            if (in_list) break;
            ps->p++; /* stray ')' */
            continue;
        }
        inode *n = parse_one(ps, depth);
        *tail = n;
        tail = &n->next;
    }
    return head;
}

static inode *parse_buf(const char *s, size_t len)
{
    parser ps = {s, s + len, 0};
    return parse_seq(&ps, 0, 0);
}

/* ======================================================================
 * connection state
 * ==================================================================== */

typedef struct {
    char *s;
    size_t len, cap;
} rbuf;

static void rb_reserve(rbuf *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap) return;
    size_t nc = b->cap ? b->cap : 1024;
    while (nc < b->len + extra + 1) nc *= 2;
    b->s = xrealloc(b->s, nc);
    b->cap = nc;
}

static void rb_add(rbuf *b, const char *s, size_t n)
{
    rb_reserve(b, n);
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

struct imap {
    imap_params p;
    char *ca_file, *cert_file, *key_file; /* owned copies for p.tlso */
    net_conn *conn;
    int dead;
    int reconnecting;
    unsigned tagno;
    strlist caps;
    int caps_valid;
    int authenticated;
    char *err;
    char *sel;
    int sel_ro;
    unsigned long exists;
    unsigned long uidnext; /* from [UIDNEXT n] of the current selection, 0: unknown */
    unsigned long uidvalidity; /* from [UIDVALIDITY n], 0: unknown */
    int changed;
    /* own command running: Q_FETCH hides the FETCH responses it produces,
     * Q_EXPUNGE also the EXPUNGEs. New messages (EXISTS growing) are always
     * reported: they can arrive piggybacked on any command's response. */
    int quiet;
    /* state of mailboxes selected earlier, so that coming back to one can
     * tell whether it changed while another one was selected */
    struct mbstate { char *name; unsigned long exists, uidnext, uidvalidity; int dirty; } *mbs;
    size_t nmbs;
    rbuf rb;
    int idling;        /* an IDLE command is in progress (RFC 2177) */
    char idle_tag[16];
    time_t idle_since;
    imap_progress_fn progress; /* header fetch progress, or NULL */
    void *progress_ud;
};

enum { Q_NONE, Q_FETCH, Q_EXPUNGE };
/* changed: 1 = something changed, 2 = UIDs were reset (UIDVALIDITY) */
#define MARK_CHANGED(im) do { if (!(im)->changed) (im)->changed = 1; } while (0)

/* response */
enum { R_UNTAGGED, R_TAGGED, R_CONT };
enum { S_NONE, S_OK, S_NO, S_BAD, S_BYE, S_PREAUTH };

typedef struct {
    int kind;
    int status;     /* S_* for status responses */
    char tag[32];
    const char *text; /* resp-text (status) or continuation text, into rb */
    inode *data;    /* parsed untagged data (non-status) */
} resp;

static void set_error(imap_t *im, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void set_error(imap_t *im, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *m = xvasprintf(fmt, ap);
    va_end(ap);
    free(im->err);
    im->err = m;
}

/* test hook: fixed SCRAM client nonce */
static const char *scram_test_nonce;
void imap_test_set_scram_nonce(const char *nonce);
void imap_test_set_scram_nonce(const char *nonce) { scram_test_nonce = nonce; }

static void conn_drop(imap_t *im)
{
    if (im->conn) net_close(im->conn);
    im->conn = NULL;
    im->dead = 1;
}

/* ======================================================================
 * reading responses
 * ==================================================================== */

/* if the line ends in a literal marker {n} / {n+}, return 1 and set *n */
static int line_literal(const char *s, size_t len, unsigned long long *n)
{
    if (len < 3 || s[len - 1] != '}') return 0;
    size_t i = len - 1;
    if (i > 0 && s[i - 1] == '+') i--;
    size_t e = i;
    while (i > 0 && isdigit((unsigned char)s[i - 1])) i--;
    if (i == e || i == 0 || s[i - 1] != '{') return 0;
    if (e - i > 12) return 0;
    unsigned long long v = 0;
    for (size_t k = i; k < e; k++) v = v * 10 + (unsigned)(s[k] - '0');
    *n = v;
    return 1;
}

#define MAX_LITERAL ((unsigned long long)1 << 31)

/* read a complete response (line + literals) into im->rb */
static int read_raw(imap_t *im)
{
    rbuf *b = &im->rb;
    if (b->cap > (4u << 20)) { /* do not keep huge buffers around */
        free(b->s);
        b->s = NULL;
        b->cap = 0;
    }
    b->len = 0;
    rb_reserve(b, 0);
    b->s[0] = 0;
    size_t nlit = 0, litbytes = 0;
    for (;;) {
        size_t ll;
        char *line = net_readline(im->conn, &ll);
        if (!line) return -1;
        rb_add(b, line, ll);
        unsigned long long n;
        int lit = line_literal(line, ll, &n);
        free(line);
        if (!lit) break;
        if (n > MAX_LITERAL) {
            logmsg("imap: literal too large (%llu bytes)", n);
            return -1;
        }
        rb_add(b, "\r\n", 2);
        rb_reserve(b, (size_t)n);
        if (net_read_exact(im->conn, b->s + b->len, (size_t)n) < 0) return -1;
        b->len += (size_t)n;
        b->s[b->len] = 0;
        nlit++;
        litbytes += (size_t)n;
    }
    /* log the first line only (never literal contents) */
    {
        const char *s = b->s;
        size_t l = strcspn(s, "\r\n");
        int show = (int)(l > 200 ? 200 : l);
        if (nlit)
            logmsg("imap< %.*s%s [+%zu literal(s), %zu bytes]", show, s, l > 200 ? "..." : "",
                   nlit, litbytes);
        else
            logmsg("imap< %.*s%s", show, s, l > 200 ? "..." : "");
    }
    return 0;
}

static int status_word(const char *s, size_t *wl)
{
    static const struct { const char *w; int st; } tab[] = {
        {"OK", S_OK}, {"NO", S_NO}, {"BAD", S_BAD}, {"BYE", S_BYE}, {"PREAUTH", S_PREAUTH}};
    size_t l = strcspn(s, " ");
    for (size_t i = 0; i < ARRAY_LEN(tab); i++)
        if (strlen(tab[i].w) == l && strncasecmp(s, tab[i].w, l) == 0) {
            *wl = l;
            return tab[i].st;
        }
    return S_NONE;
}

static void caps_set_from(imap_t *im, const char *s, size_t len)
{
    sl_free(&im->caps);
    sl_init(&im->caps);
    char *tmp = xstrndup(s, len);
    char *save = NULL;
    for (char *t = strtok_r(tmp, " ", &save); t; t = strtok_r(NULL, " ", &save))
        if (strcasecmp(t, "CAPABILITY") != 0) sl_push(&im->caps, t);
    free(tmp);
    im->caps_valid = 1;
}

/* handle a [CODE ...] response code at the start of resp-text */
static void handle_resp_code(imap_t *im, const char *text)
{
    if (!text || *text != '[') return;
    const char *end = strchr(text, ']');
    if (!end) return;
    if (strncasecmp(text + 1, "CAPABILITY ", 11) == 0)
        caps_set_from(im, text + 12, (size_t)(end - text - 12));
    else if (strncasecmp(text + 1, "UIDNEXT ", 8) == 0)
        im->uidnext = strtoul(text + 9, NULL, 10);
    else if (strncasecmp(text + 1, "UIDVALIDITY ", 12) == 0)
        im->uidvalidity = strtoul(text + 13, NULL, 10);
}

/* generic processing of untagged data */
static void handle_untagged_data(imap_t *im, inode *d)
{
    if (!d) return;
    if (node_is(d, "CAPABILITY")) {
        sl_free(&im->caps);
        sl_init(&im->caps);
        for (inode *n = d->next; n; n = n->next)
            if (node_str(n)) sl_push(&im->caps, n->s);
        im->caps_valid = 1;
        return;
    }
    unsigned long long num;
    if (node_num(d, &num) == 0 && d->next) {
        inode *w = d->next;
        if (node_is(w, "EXISTS")) {
            if (num > im->exists || (!im->quiet && num != im->exists)) MARK_CHANGED(im);
            im->exists = (unsigned long)num;
        } else if (node_is(w, "EXPUNGE")) {
            if (im->exists) im->exists--;
            if (im->quiet < Q_EXPUNGE) MARK_CHANGED(im);
        } else if (node_is(w, "RECENT")) {
            if (!im->quiet && num > 0) MARK_CHANGED(im);
        } else if (node_is(w, "FETCH")) {
            if (!im->quiet) MARK_CHANGED(im);
        }
    }
}

/* read one response and classify it; caller must node_free(r->data) */
static int read_resp(imap_t *im, resp *r)
{
    memset(r, 0, sizeof(*r));
    if (read_raw(im) < 0) return -1;
    char *s = im->rb.s;
    size_t len = im->rb.len;
    if (s[0] == '+') {
        r->kind = R_CONT;
        r->text = s[1] == ' ' ? s + 2 : s + 1;
        return 0;
    }
    if (s[0] == '*' && (s[1] == ' ' || s[1] == 0)) {
        r->kind = R_UNTAGGED;
        const char *p = s + (s[1] ? 2 : 1);
        while (*p == ' ') p++;
        size_t wl;
        int st = status_word(p, &wl);
        if (st != S_NONE) {
            r->status = st;
            p += wl;
            while (*p == ' ') p++;
            r->text = p;
            handle_resp_code(im, p);
            if (st == S_BYE) {
                im->dead = 1;
                logmsg("imap: server said BYE: %s", p);
            }
        } else {
            r->data = parse_buf(p, len - (size_t)(p - s));
            handle_untagged_data(im, r->data);
        }
        return 0;
    }
    r->kind = R_TAGGED;
    size_t tl = strcspn(s, " ");
    if (tl >= sizeof(r->tag)) tl = sizeof(r->tag) - 1;
    memcpy(r->tag, s, tl);
    r->tag[tl] = 0;
    const char *p = s + strcspn(s, " ");
    while (*p == ' ') p++;
    size_t wl;
    r->status = status_word(p, &wl);
    if (r->status != S_NONE) p += wl;
    while (*p == ' ') p++;
    r->text = p;
    handle_resp_code(im, p);
    return 0;
}

/* ======================================================================
 * sending commands
 * ==================================================================== */

typedef int (*resp_cb)(imap_t *im, inode *data, void *ud);
/* continuation handler: return malloc'd line to send (without CRLF),
 * or NULL to cancel ("*") */
typedef char *(*cont_cb)(imap_t *im, const char *text, void *ud);

enum { EX_RETRY = 1, EX_QUIET = 2, EX_SENSITIVE = 4, EX_QUIET_EXPUNGE = 8 };
enum { RC_OK = 0, RC_NO = -1, RC_CONN = -2 };

static int conn_write(imap_t *im, const char *s, size_t n)
{
    if (!im->conn) return -1;
    if (net_write(im->conn, s, n) < 0) return -1;
    return 0;
}

static void log_cmd(const char *tag, const char *cmd, size_t len, int sensitive)
{
    size_t l = 0;
    while (l < len && cmd[l] != '\r' && cmd[l] != '\n') l++;
    if (sensitive) {
        /* keep the verb (and SASL mechanism), mask the rest */
        size_t v = strcspn(cmd, " ");
        if (strncasecmp(cmd, "AUTHENTICATE ", 13) == 0) v = 13 + strcspn(cmd + 13, " ");
        if (v > l) v = l;
        logmsg("imap> %s %.*s%s", tag, (int)v, cmd, v < l ? " ****" : "");
        return;
    }
    int show = (int)(l > 300 ? 300 : l);
    logmsg("imap> %s %.*s%s", tag, show, cmd, l < len ? " {literal...}" : (l > 300 ? "..." : ""));
}

/* deliver a response to the command callback / generic handling.
 * Returns 1 if this is our tagged completion. */
static int dispatch(imap_t *im, resp *r, const char *tag, resp_cb cb, void *ud, int *rc)
{
    if (r->kind == R_UNTAGGED) {
        if (r->data && cb) cb(im, r->data, ud);
        return 0;
    }
    if (r->kind == R_TAGGED) {
        if (strcmp(r->tag, tag) != 0) {
            logmsg("imap: ignoring unexpected tagged response %s", r->tag);
            return 0;
        }
        if (r->status == S_OK) {
            *rc = RC_OK;
        } else {
            set_error(im, "%s", *r->text ? r->text : (r->status == S_NO ? "NO" : "BAD"));
            *rc = RC_NO;
        }
        return 1;
    }
    return 0;
}

/* send a command and wait for completion. The command text may contain
 * literals in the form "{n}\r\n<n bytes>". */
static int exec_once(imap_t *im, int flags, resp_cb cb, void *ud, cont_cb ccb, void *cud,
                     const char *cmd, size_t len)
{
    char tag[16];
    snprintf(tag, sizeof(tag), "A%04u", ++im->tagno);
    int rc = RC_CONN;
    int nonsync_all = imap_has_cap(im, "LITERAL+");
    int nonsync_small = nonsync_all || imap_has_cap(im, "LITERAL-");
    log_cmd(tag, cmd, len, flags & EX_SENSITIVE);

    rbuf out = {0};
    rb_add(&out, tag, strlen(tag));
    rb_add(&out, " ", 1);
    size_t i = 0, seg = 0;
    while (i < len) {
        if (cmd[i] != '{') {
            i++;
            continue;
        }
        size_t j = i + 1;
        unsigned long long n = 0;
        while (j < len && isdigit((unsigned char)cmd[j]) && j - i < 14)
            n = n * 10 + (unsigned)(cmd[j++] - '0');
        if (j == i + 1 || j + 2 >= len || cmd[j] != '}' || cmd[j + 1] != '\r' ||
            cmd[j + 2] != '\n' || n > len - (j + 3)) {
            i++;
            continue;
        }
        size_t data = j + 3;
        int nonsync = nonsync_all || (nonsync_small && n <= 4096);
        rb_add(&out, cmd + seg, i - seg);
        char mk[40];
        snprintf(mk, sizeof(mk), "{%llu%s}\r\n", n, nonsync ? "+" : "");
        rb_add(&out, mk, strlen(mk));
        if (!nonsync) {
            if (conn_write(im, out.s, out.len) < 0) goto conn_fail;
            out.len = 0;
            /* wait for continuation */
            for (;;) {
                resp r;
                if (read_resp(im, &r) < 0) goto conn_fail;
                if (r.kind == R_CONT) break;
                int done = dispatch(im, &r, tag, cb, ud, &rc);
                node_free(r.data);
                if (done) {
                    free(out.s);
                    return rc;
                }
            }
        }
        rb_add(&out, cmd + data, (size_t)n);
        i = seg = data + (size_t)n;
    }
    rb_add(&out, cmd + seg, len - seg);
    rb_add(&out, "\r\n", 2);
    if (conn_write(im, out.s, out.len) < 0) goto conn_fail;
    free(out.s);
    out.s = NULL;

    for (;;) {
        resp r;
        if (read_resp(im, &r) < 0) goto conn_fail;
        if (r.kind == R_CONT) {
            char *line = ccb ? ccb(im, r.text, cud) : NULL;
            int w;
            if (line) {
                w = conn_write(im, line, strlen(line));
                if (w == 0) w = conn_write(im, "\r\n", 2);
                OPENSSL_cleanse(line, strlen(line));
                free(line);
            } else {
                if (ccb) logmsg("imap: cancelling (continuation not handled)");
                w = conn_write(im, ccb ? "*\r\n" : "\r\n", ccb ? 3 : 2);
            }
            if (w < 0) goto conn_fail;
            continue;
        }
        int done = dispatch(im, &r, tag, cb, ud, &rc);
        node_free(r.data);
        if (done) return rc;
    }

conn_fail:
    free(out.s);
    conn_drop(im);
    set_error(im, "connection to server lost");
    return RC_CONN;
}

static int session_open(imap_t *im, char **err);

static int reconnect(imap_t *im)
{
    if (im->reconnecting) return -1;
    im->reconnecting = 1;
    logmsg("imap: reconnecting to %s", im->p.host);
    if (im->conn) net_close(im->conn);
    im->conn = NULL;
    char *err = NULL;
    int r = session_open(im, &err);
    if (r < 0) {
        set_error(im, "reconnect failed: %s", err ? err : "unknown error");
        free(err);
        conn_drop(im);
        im->reconnecting = 0;
        return -1;
    }
    if (im->sel) {
        char *q = imap_quote(im->sel);
        char *cmd = xasprintf("%s %s", im->sel_ro ? "EXAMINE" : "SELECT", q);
        free(q);
        unsigned long old_validity = im->uidvalidity;
        im->quiet = Q_FETCH;
        im->exists = 0;
        im->uidnext = 0;
        im->uidvalidity = 0;
        int rc = exec_once(im, 0, NULL, NULL, NULL, NULL, cmd, strlen(cmd));
        im->quiet = 0;
        free(cmd);
        if (rc == RC_OK && old_validity && im->uidvalidity && old_validity != im->uidvalidity) {
            logmsg("imap: UIDVALIDITY of %s changed", im->sel);
            im->changed = 2;
        }
        if (rc != RC_OK) {
            logmsg("imap: re-select of %s failed", im->sel);
            free(im->sel);
            im->sel = NULL;
            if (rc == RC_CONN) {
                im->reconnecting = 0;
                return -1;
            }
        }
    }
    MARK_CHANGED(im);
    im->reconnecting = 0;
    return 0;
}

/* process any responses the server sent unsolicited while we were idle */
static int drain_pending(imap_t *im)
{
    while (im->conn && !im->dead) {
        int w = net_line_ready(im->conn); /* never block on half a line */
        if (w == 0) return 0;
        resp r;
        if (w < 0 || read_resp(im, &r) < 0) {
            conn_drop(im);
            return -1;
        }
        node_free(r.data);
    }
    return im->dead ? -1 : 0;
}

/* run a command with reconnect handling. A reset call cb(im, NULL, ud) is
 * made before a retry so the callback can discard partial results. */
static int exec_ex(imap_t *im, int flags, resp_cb cb, void *ud, cont_cb ccb, void *cud,
                   const char *cmd, size_t len)
{
    int tried_reconnect = 0;
    /* any command ends a running IDLE first; a failure here just means the
     * connection is gone and the loop below reconnects */
    if (im->idling) imap_idle_done(im);
    for (;;) {
        if (!im->conn || im->dead) {
            if (tried_reconnect || reconnect(im) < 0) {
                if (!im->err) set_error(im, "not connected");
                return -1;
            }
            tried_reconnect = 1;
        }
        if (drain_pending(im) < 0) {
            if (tried_reconnect) return -1;
            continue; /* connection found dead before sending: reconnect */
        }
        if (flags & EX_QUIET_EXPUNGE) im->quiet = Q_EXPUNGE;
        else if (flags & EX_QUIET) im->quiet = Q_FETCH;
        int rc = exec_once(im, flags, cb, ud, ccb, cud, cmd, len);
        im->quiet = 0;
        if (rc == RC_OK) return 0;
        if (rc == RC_NO) return -1;
        /* connection failure */
        if (!(flags & EX_RETRY) || tried_reconnect || im->reconnecting) return -1;
        if (cb) cb(im, NULL, ud);
        if (reconnect(im) < 0) return -1;
        tried_reconnect = 1;
    }
}

static int exec_cmd(imap_t *im, int flags, resp_cb cb, void *ud, const char *cmd)
{
    return exec_ex(im, flags, cb, ud, NULL, NULL, cmd, strlen(cmd));
}

/* ======================================================================
 * IDLE (RFC 2177)
 * ==================================================================== */

int imap_idling(imap_t *im)
{
    return im && im->idling;
}

int imap_idle_start(imap_t *im)
{
    if (im->idling) return 0;
    if (!imap_has_cap(im, "IDLE")) {
        set_error(im, "server does not support IDLE");
        return -1;
    }
    if (!im->sel) {
        set_error(im, "no folder selected");
        return -1;
    }
    if ((!im->conn || im->dead) && reconnect(im) < 0) return -1;
    if (drain_pending(im) < 0) return -1;
    snprintf(im->idle_tag, sizeof(im->idle_tag), "A%04u", ++im->tagno);
    logmsg("imap> %s IDLE", im->idle_tag);
    char *cmd = xasprintf("%s IDLE\r\n", im->idle_tag);
    int w = conn_write(im, cmd, strlen(cmd));
    free(cmd);
    if (w < 0) {
        conn_drop(im);
        set_error(im, "connection to server lost");
        return -1;
    }
    for (;;) {
        resp r;
        if (read_resp(im, &r) < 0) {
            conn_drop(im);
            set_error(im, "connection to server lost");
            return -1;
        }
        int kind = r.kind;
        node_free(r.data);
        if (kind == R_CONT) break;
        if (kind == R_TAGGED && !strcmp(r.tag, im->idle_tag)) {
            set_error(im, "IDLE refused: %s", r.text ? r.text : "");
            return -1;
        }
        if (im->dead) return -1;
    }
    im->idling = 1;
    im->idle_since = time(NULL);
    return 0;
}

int imap_idle_poll(imap_t *im, int *changed)
{
    if (changed) *changed = 0;
    if (!im->conn || im->dead) {
        im->idling = 0;
        return -1;
    }
    for (;;) {
        int w = net_line_ready(im->conn); /* never block on half a line */
        if (w == 0) break;
        resp r;
        if (w < 0 || read_resp(im, &r) < 0) {
            im->idling = 0;
            conn_drop(im);
            set_error(im, "connection to server lost");
            return -1;
        }
        int kind = r.kind;
        node_free(r.data);
        /* the server may end IDLE on its own (timeout) */
        if (kind == R_TAGGED && im->idling && !strcmp(r.tag, im->idle_tag)) im->idling = 0;
        if (im->dead) {
            im->idling = 0;
            conn_drop(im);
            return -1;
        }
    }
    /* not cleared here: imap_noop() reports and clears it */
    if (changed) *changed = im->changed;
    return 0;
}

time_t imap_idle_since(imap_t *im)
{
    return im && im->idling ? im->idle_since : 0;
}

int imap_idle_done(imap_t *im)
{
    if (!im->idling) return 0;
    im->idling = 0;
    if (!im->conn || im->dead) return -1;
    logmsg("imap> DONE");
    if (conn_write(im, "DONE\r\n", 6) < 0) {
        conn_drop(im);
        return -1;
    }
    for (;;) {
        resp r;
        if (read_resp(im, &r) < 0) {
            conn_drop(im);
            set_error(im, "connection to server lost");
            return -1;
        }
        int done = r.kind == R_TAGGED && !strcmp(r.tag, im->idle_tag);
        node_free(r.data);
        if (done) return 0;
        if (im->dead) {
            conn_drop(im);
            return -1;
        }
    }
}

/* ======================================================================
 * quoting / encoding helpers
 * ==================================================================== */

char *imap_quote(const char *s)
{
    if (!s) s = "";
    size_t len = strlen(s);
    int literal = 0, esc = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p >= 0x80 || *p == '\r' || *p == '\n' || *p < 0x20 || *p == 0x7f) literal = 1;
        if (*p == '"' || *p == '\\') esc++;
    }
    if (literal || esc > 16) return xasprintf("{%zu}\r\n%s", len, s);
    char *r = xmalloc(len + esc + 3), *w = r;
    *w++ = '"';
    for (const char *p = s; *p; p++) {
        if (*p == '"' || *p == '\\') *w++ = '\\';
        *w++ = *p;
    }
    *w++ = '"';
    *w = 0;
    return r;
}

/* quote a mailbox name; non-ASCII input is taken as UTF-8 and encoded */
static char *quote_mbox(const char *name)
{
    if (!name) name = "";
    if (!str_is_ascii(name)) {
        char *e = imap_utf7_encode(name);
        char *q = imap_quote(e);
        free(e);
        return q;
    }
    return imap_quote(name);
}

static const char b64m[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+,";

static void put_utf8(strbuf *b, uint32_t c)
{
    char t[4];
    if (c < 0x80) {
        sb_addc(b, (char)c);
    } else if (c < 0x800) {
        t[0] = (char)(0xc0 | (c >> 6));
        t[1] = (char)(0x80 | (c & 0x3f));
        sb_addn(b, t, 2);
    } else if (c < 0x10000) {
        t[0] = (char)(0xe0 | (c >> 12));
        t[1] = (char)(0x80 | ((c >> 6) & 0x3f));
        t[2] = (char)(0x80 | (c & 0x3f));
        sb_addn(b, t, 3);
    } else {
        t[0] = (char)(0xf0 | (c >> 18));
        t[1] = (char)(0x80 | ((c >> 12) & 0x3f));
        t[2] = (char)(0x80 | ((c >> 6) & 0x3f));
        t[3] = (char)(0x80 | (c & 0x3f));
        sb_addn(b, t, 4);
    }
}

char *imap_utf7_decode(const char *s)
{
    if (!s) return xstrdup("");
    strbuf b;
    sb_init(&b);
    const char *p = s;
    while (*p) {
        if (*p != '&') {
            sb_addc(&b, *p++);
            continue;
        }
        if (p[1] == '-') {
            sb_addc(&b, '&');
            p += 2;
            continue;
        }
        /* decode base64 run */
        const char *q = p + 1;
        uint32_t acc = 0;
        int bits = 0, ok = 1;
        uint32_t hi = 0; /* pending high surrogate */
        strbuf tmp;
        sb_init(&tmp);
        while (*q && *q != '-') {
            const char *pos = strchr(b64m, *q);
            if (!pos || !*q) {
                ok = 0;
                break;
            }
            acc = (acc << 6) | (uint32_t)(pos - b64m);
            bits += 6;
            if (bits >= 16) {
                bits -= 16;
                uint32_t u = (acc >> bits) & 0xffff;
                if (u >= 0xd800 && u < 0xdc00) {
                    if (hi) put_utf8(&tmp, 0xfffd);
                    hi = u;
                } else if (u >= 0xdc00 && u < 0xe000) {
                    if (hi) put_utf8(&tmp, 0x10000 + ((hi - 0xd800) << 10) + (u - 0xdc00));
                    else put_utf8(&tmp, 0xfffd);
                    hi = 0;
                } else {
                    if (hi) put_utf8(&tmp, 0xfffd);
                    hi = 0;
                    put_utf8(&tmp, u);
                }
            }
            q++;
        }
        if (hi) put_utf8(&tmp, 0xfffd);
        if (ok && *q == '-' && tmp.len > 0) {
            sb_addn(&b, tmp.s, tmp.len);
            p = q + 1;
        } else {
            /* invalid: keep the raw text */
            sb_addc(&b, *p++);
        }
        sb_free(&tmp);
    }
    return sb_steal(&b);
}

char *imap_utf7_encode(const char *s)
{
    if (!s) return xstrdup("");
    strbuf b;
    sb_init(&b);
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p >= 0x20 && *p < 0x7f) {
            if (*p == '&') sb_add(&b, "&-");
            else sb_addc(&b, (char)*p);
            p++;
            continue;
        }
        sb_addc(&b, '&');
        uint32_t acc = 0;
        int bits = 0;
        while (*p && !(*p >= 0x20 && *p < 0x7f)) {
            wchar_t wc;
            int n = u8_decode((const char *)p, &wc);
            uint32_t c = (uint32_t)wc;
            if (n < 1) n = 1;
            p += n;
            uint16_t units[2];
            int nu = 1;
            if (c > 0x10ffff) c = 0xfffd;
            if (c >= 0x10000) {
                c -= 0x10000;
                units[0] = (uint16_t)(0xd800 + (c >> 10));
                units[1] = (uint16_t)(0xdc00 + (c & 0x3ff));
                nu = 2;
            } else {
                units[0] = (uint16_t)c;
            }
            for (int k = 0; k < nu; k++) {
                acc = (acc << 16) | units[k];
                bits += 16;
                while (bits >= 6) {
                    bits -= 6;
                    sb_addc(&b, b64m[(acc >> bits) & 0x3f]);
                }
                acc &= (1u << bits) - 1;
            }
        }
        if (bits > 0) sb_addc(&b, b64m[(acc << (6 - bits)) & 0x3f]);
        sb_addc(&b, '-');
    }
    return sb_steal(&b);
}

static int cmp_uint(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : x > y;
}

char *imap_uidset(const unsigned *uids, size_t n)
{
    if (!n) return xstrdup("");
    unsigned *v = xmalloc(n * sizeof(*v));
    memcpy(v, uids, n * sizeof(*v));
    qsort(v, n, sizeof(*v), cmp_uint);
    strbuf b;
    sb_init(&b);
    size_t i = 0;
    while (i < n) {
        size_t j = i;
        while (j + 1 < n && (v[j + 1] == v[j] || v[j + 1] == v[j] + 1)) j++;
        if (b.len) sb_addc(&b, ',');
        if (v[j] != v[i]) sb_printf(&b, "%u:%u", v[i], v[j]);
        else sb_printf(&b, "%u", v[i]);
        i = j + 1;
    }
    free(v);
    return sb_steal(&b);
}

/* ======================================================================
 * SASL
 * ==================================================================== */

typedef struct {
    imap_t *im;
    int mech; /* imap_auth */
    int step;
    char *ir; size_t irlen;   /* initial response */
    int ir_sent;
    /* SCRAM */
    const EVP_MD *md;
    char *cnonce;
    char *client_first_bare;
    unsigned char server_sig[EVP_MAX_MD_SIZE];
    unsigned mdlen;
    int server_verified;
    int failed;   /* protocol error detected client side */
    char *server_err; /* decoded error challenge (XOAUTH2/OAUTHBEARER) */
    char *client_err; /* client-side failure reason */
} sasl_state;

static char *b64(const void *d, size_t n) { return base64_encode(d, n, 0); }

static char *hex(const unsigned char *d, size_t n)
{
    char *r = xmalloc(n * 2 + 1);
    for (size_t i = 0; i < n; i++) snprintf(r + 2 * i, 3, "%02x", d[i]);
    return r;
}

static char *scram_escape(const char *u)
{
    strbuf b;
    sb_init(&b);
    for (; *u; u++) {
        if (*u == ',') sb_add(&b, "=2C");
        else if (*u == '=') sb_add(&b, "=3D");
        else sb_addc(&b, *u);
    }
    return sb_steal(&b);
}

/* find attribute "k=" in a SCRAM message; returns malloc'd value */
static char *scram_attr(const char *msg, char k)
{
    const char *p = msg;
    while (p && *p) {
        if (p[0] == k && p[1] == '=') {
            const char *e = strchr(p + 2, ',');
            return e ? xstrndup(p + 2, (size_t)(e - p - 2)) : xstrdup(p + 2);
        }
        p = strchr(p, ',');
        if (p) p++;
    }
    return NULL;
}

static int scram_final(sasl_state *st, const char *server_first, char **out)
{
    imap_t *im = st->im;
    char *r = scram_attr(server_first, 'r');
    char *s = scram_attr(server_first, 's');
    char *i = scram_attr(server_first, 'i');
    int ret = -1;
    unsigned char *salt = NULL;
    size_t saltlen = 0;
    char *mext = scram_attr(server_first, 'm');
    if (mext) {
        free(mext);
        set_error(im, "SCRAM: unsupported mandatory extension");
        goto out;
    }
    if (!r || !s || !i || strncmp(r, st->cnonce, strlen(st->cnonce)) != 0 ||
        strlen(r) <= strlen(st->cnonce)) {
        set_error(im, "SCRAM: invalid server-first message");
        goto out;
    }
    long iter = strtol(i, NULL, 10);
    if (iter < 1 || iter > 10000000) {
        set_error(im, "SCRAM: invalid iteration count");
        goto out;
    }
    salt = base64_decode(s, strlen(s), &saltlen);
    if (!salt || !saltlen) {
        set_error(im, "SCRAM: invalid salt");
        goto out;
    }
    unsigned mdlen = (unsigned)EVP_MD_get_size(st->md);
    unsigned char salted[EVP_MAX_MD_SIZE], ckey[EVP_MAX_MD_SIZE], skey[EVP_MAX_MD_SIZE];
    unsigned char stored[EVP_MAX_MD_SIZE], csig[EVP_MAX_MD_SIZE], proof[EVP_MAX_MD_SIZE];
    unsigned l;
    const char *pass = im->p.pass ? im->p.pass : "";
    if (PKCS5_PBKDF2_HMAC(pass, (int)strlen(pass), salt, (int)saltlen, (int)iter, st->md,
                          (int)mdlen, salted) != 1) {
        set_error(im, "SCRAM: PBKDF2 failed");
        goto out;
    }
    HMAC(st->md, salted, (int)mdlen, (const unsigned char *)"Client Key", 10, ckey, &l);
    HMAC(st->md, salted, (int)mdlen, (const unsigned char *)"Server Key", 10, skey, &l);
    EVP_Digest(ckey, mdlen, stored, &l, st->md, NULL);
    char *cfwp = xasprintf("c=biws,r=%s", r);
    char *authmsg = xasprintf("%s,%s,%s", st->client_first_bare, server_first, cfwp);
    HMAC(st->md, stored, (int)mdlen, (const unsigned char *)authmsg, strlen(authmsg), csig, &l);
    for (unsigned k = 0; k < mdlen; k++) proof[k] = ckey[k] ^ csig[k];
    HMAC(st->md, skey, (int)mdlen, (const unsigned char *)authmsg, strlen(authmsg),
         st->server_sig, &l);
    st->mdlen = mdlen;
    char *p64 = b64(proof, mdlen);
    *out = xasprintf("%s,p=%s", cfwp, p64);
    free(p64);
    free(cfwp);
    free(authmsg);
    OPENSSL_cleanse(salted, sizeof(salted));
    OPENSSL_cleanse(ckey, sizeof(ckey));
    OPENSSL_cleanse(skey, sizeof(skey));
    OPENSSL_cleanse(stored, sizeof(stored));
    ret = 0;
out:
    free(r);
    free(s);
    free(i);
    free(salt);
    return ret;
}

/* produce the next client response for a challenge (decoded). */
static int sasl_respond(sasl_state *st, const unsigned char *ch, size_t chlen, char **rsp,
                        size_t *rlen)
{
    imap_t *im = st->im;
    *rsp = NULL;
    *rlen = 0;
    /* initial response requested by an empty challenge */
    if (st->ir && !st->ir_sent) {
        st->ir_sent = 1;
        *rsp = xmalloc(st->irlen + 1);
        memcpy(*rsp, st->ir, st->irlen);
        *rlen = st->irlen;
        return 0;
    }
    switch (st->mech) {
    case IMAP_AUTH_CRAM_MD5: {
        if (st->step++ > 0) return -1;
        unsigned char mac[EVP_MAX_MD_SIZE];
        unsigned l = 0;
        const char *pass = im->p.pass ? im->p.pass : "";
        HMAC(EVP_md5(), pass, (int)strlen(pass), ch, chlen, mac, &l);
        char *h = hex(mac, l);
        *rsp = xasprintf("%s %s", im->p.user ? im->p.user : "", h);
        *rlen = strlen(*rsp);
        free(h);
        return 0;
    }
    case IMAP_AUTH_SCRAM_SHA1:
    case IMAP_AUTH_SCRAM_SHA256: {
        char *msg = xstrndup((const char *)ch, chlen);
        if (st->step == 0) {
            st->step = 1;
            int r = scram_final(st, msg, rsp);
            free(msg);
            if (r < 0) {
                st->failed = 1;
                return -1;
            }
            *rlen = strlen(*rsp);
            return 0;
        }
        /* server-final */
        st->step++;
        char *e = scram_attr(msg, 'e');
        char *v = scram_attr(msg, 'v');
        int ok = 0;
        if (e) {
            set_error(im, "SCRAM: server error: %s", e);
        } else if (v) {
            size_t sl = 0;
            unsigned char *sig = base64_decode(v, strlen(v), &sl);
            if (sig && sl == st->mdlen && CRYPTO_memcmp(sig, st->server_sig, sl) == 0) {
                ok = 1;
                st->server_verified = 1;
            } else {
                set_error(im, "SCRAM: server signature mismatch (possible impersonation)");
            }
            free(sig);
        } else {
            set_error(im, "SCRAM: invalid server-final message");
        }
        free(e);
        free(v);
        free(msg);
        if (!ok) {
            st->failed = 1;
            return -1;
        }
        *rsp = xstrdup("");
        return 0;
    }
    case IMAP_AUTH_XOAUTH2:
    case IMAP_AUTH_OAUTHBEARER: {
        /* error details (JSON); acknowledge so the server sends NO */
        free(st->server_err);
        st->server_err = utf8_sanitize((const char *)ch, chlen);
        if (st->mech == IMAP_AUTH_OAUTHBEARER) {
            *rsp = xstrdup("\x01");
            *rlen = 1;
        } else {
            *rsp = xstrdup("");
        }
        return 0;
    }
    default:
        /* PLAIN / EXTERNAL: nothing more to say */
        if (st->step++ > 0) return -1;
        *rsp = xstrdup("");
        return 0;
    }
}

static char *sasl_cont(imap_t *im, const char *text, void *ud)
{
    sasl_state *st = ud;
    size_t chlen = 0;
    unsigned char *ch = NULL;
    while (*text == ' ') text++;
    if (*text) ch = base64_decode(text, strlen(text), &chlen);
    char *rsp = NULL;
    size_t rlen = 0;
    int r = sasl_respond(st, ch ? ch : (const unsigned char *)"", ch ? chlen : 0, &rsp, &rlen);
    free(ch);
    if (r < 0) {
        free(rsp);
        if (st->failed && im->err && !st->client_err) st->client_err = xstrdup(im->err);
        return NULL; /* cancel */
    }
    char *enc = rlen ? b64(rsp, rlen) : xstrdup("");
    OPENSSL_cleanse(rsp, rlen);
    free(rsp);
    return enc;
}

static const char *mech_name(int m)
{
    switch (m) {
    case IMAP_AUTH_PLAIN: return "PLAIN";
    case IMAP_AUTH_LOGIN: return "LOGIN";
    case IMAP_AUTH_CRAM_MD5: return "CRAM-MD5";
    case IMAP_AUTH_SCRAM_SHA1: return "SCRAM-SHA-1";
    case IMAP_AUTH_SCRAM_SHA256: return "SCRAM-SHA-256";
    case IMAP_AUTH_XOAUTH2: return "XOAUTH2";
    case IMAP_AUTH_OAUTHBEARER: return "OAUTHBEARER";
    case IMAP_AUTH_EXTERNAL: return "EXTERNAL";
    default: return "?";
    }
}

static int auth_login_cmd(imap_t *im)
{
    if (!im->p.pass) {
        set_error(im, "no password configured");
        return RC_NO;
    }
    char *u = imap_quote(im->p.user ? im->p.user : "");
    char *p = imap_quote(im->p.pass);
    char *cmd = xasprintf("LOGIN %s %s", u, p);
    int rc = exec_once(im, EX_SENSITIVE, NULL, NULL, NULL, NULL, cmd, strlen(cmd));
    OPENSSL_cleanse(p, strlen(p));
    OPENSSL_cleanse(cmd, strlen(cmd));
    free(u);
    free(p);
    free(cmd);
    return rc;
}

static int auth_sasl(imap_t *im, int mech)
{
    sasl_state st;
    memset(&st, 0, sizeof(st));
    st.im = im;
    st.mech = mech;
    const char *user = im->p.user ? im->p.user : "";
    strbuf ir;
    sb_init(&ir);
    int have_ir = 1;
    switch (mech) {
    case IMAP_AUTH_PLAIN:
        if (!im->p.pass) {
            sb_free(&ir);
            set_error(im, "no password configured");
            return RC_NO;
        }
        sb_addc(&ir, 0);
        sb_add(&ir, user);
        sb_addc(&ir, 0);
        sb_add(&ir, im->p.pass);
        break;
    case IMAP_AUTH_CRAM_MD5:
        if (!im->p.pass) {
            sb_free(&ir);
            set_error(im, "no password configured");
            return RC_NO;
        }
        have_ir = 0;
        break;
    case IMAP_AUTH_SCRAM_SHA1:
    case IMAP_AUTH_SCRAM_SHA256: {
        if (!im->p.pass) {
            sb_free(&ir);
            set_error(im, "no password configured");
            return RC_NO;
        }
        st.md = mech == IMAP_AUTH_SCRAM_SHA1 ? EVP_sha1() : EVP_sha256();
        if (scram_test_nonce) {
            st.cnonce = xstrdup(scram_test_nonce);
        } else {
            unsigned char rnd[18];
            if (RAND_bytes(rnd, sizeof(rnd)) != 1) {
                sb_free(&ir);
                set_error(im, "cannot generate random nonce");
                return RC_NO;
            }
            st.cnonce = b64(rnd, sizeof(rnd));
        }
        char *eu = scram_escape(user);
        st.client_first_bare = xasprintf("n=%s,r=%s", eu, st.cnonce);
        free(eu);
        sb_add(&ir, "n,,");
        sb_add(&ir, st.client_first_bare);
        break;
    }
    case IMAP_AUTH_XOAUTH2:
        sb_printf(&ir, "user=%s\001auth=Bearer %s\001\001", user,
                  im->p.oauth_token ? im->p.oauth_token : "");
        break;
    case IMAP_AUTH_OAUTHBEARER: {
        char *eu = scram_escape(user);
        sb_printf(&ir, "n,a=%s,\001host=%s\001port=%d\001auth=Bearer %s\001\001", eu,
                  im->p.host, im->p.port, im->p.oauth_token ? im->p.oauth_token : "");
        free(eu);
        break;
    }
    case IMAP_AUTH_EXTERNAL:
        break; /* empty initial response */
    default:
        sb_free(&ir);
        set_error(im, "unsupported authentication mechanism");
        return RC_NO;
    }
    st.ir = ir.s;
    st.irlen = ir.len;
    if (!have_ir) st.ir = NULL;

    char *cmd;
    if (have_ir && imap_has_cap(im, "SASL-IR")) {
        char *enc = ir.len ? b64(ir.s, ir.len) : xstrdup("=");
        cmd = xasprintf("AUTHENTICATE %s %s", mech_name(mech), enc);
        OPENSSL_cleanse(enc, strlen(enc));
        free(enc);
        st.ir_sent = 1;
    } else {
        cmd = xasprintf("AUTHENTICATE %s", mech_name(mech));
    }
    int rc = exec_once(im, EX_SENSITIVE, NULL, NULL, sasl_cont, &st, cmd, strlen(cmd));
    OPENSSL_cleanse(cmd, strlen(cmd));
    free(cmd);
    if (rc == RC_OK && (mech == IMAP_AUTH_SCRAM_SHA1 || mech == IMAP_AUTH_SCRAM_SHA256) &&
        !st.server_verified) {
        /* some servers put the server-final in the OK; we cannot verify */
        logmsg("imap: warning: SCRAM server signature was not received");
    }
    if (rc == RC_NO && st.client_err) {
        free(im->err);
        im->err = st.client_err;
        st.client_err = NULL;
    } else if (rc == RC_NO && st.server_err && *st.server_err) {
        char *e = xasprintf("%s (%s)", im->err ? im->err : "authentication failed",
                            st.server_err);
        free(im->err);
        im->err = e;
    }
    OPENSSL_cleanse(ir.s, ir.len);
    sb_free(&ir);
    free(st.cnonce);
    free(st.client_first_bare);
    free(st.server_err);
    free(st.client_err);
    return rc;
}

static int has_auth(imap_t *im, int mech)
{
    char cap[32];
    snprintf(cap, sizeof(cap), "AUTH=%s", mech_name(mech));
    return imap_has_cap(im, cap);
}

static int do_auth(imap_t *im)
{
    int list[8], n = 0;
    imap_auth a = im->p.auth;
    if (a != IMAP_AUTH_AUTO) {
        list[n++] = a;
    } else if (!str_empty(im->p.oauth_token)) {
        if (has_auth(im, IMAP_AUTH_OAUTHBEARER)) list[n++] = IMAP_AUTH_OAUTHBEARER;
        else list[n++] = IMAP_AUTH_XOAUTH2;
    } else {
        if (has_auth(im, IMAP_AUTH_SCRAM_SHA256)) list[n++] = IMAP_AUTH_SCRAM_SHA256;
        else if (has_auth(im, IMAP_AUTH_SCRAM_SHA1)) list[n++] = IMAP_AUTH_SCRAM_SHA1;
        /* fallback after SCRAM (e.g. server cannot do SCRAM for this account) */
        if (has_auth(im, IMAP_AUTH_PLAIN)) list[n++] = IMAP_AUTH_PLAIN;
        else if (!imap_has_cap(im, "LOGINDISABLED")) list[n++] = IMAP_AUTH_LOGIN;
        else if (has_auth(im, IMAP_AUTH_CRAM_MD5) && n == 0) list[n++] = IMAP_AUTH_CRAM_MD5;
        if (n == 0) {
            set_error(im, "no supported authentication mechanism (LOGINDISABLED)%s",
                      im->p.tls == TLS_NONE ? "; try enabling TLS" : "");
            return -1;
        }
        if (n > 2) n = 2;
    }
    if (a == IMAP_AUTH_LOGIN && imap_has_cap(im, "LOGINDISABLED")) {
        set_error(im, "server has disabled LOGIN%s",
                  im->p.tls == TLS_NONE ? " (try enabling TLS)" : "");
        return -1;
    }
    for (int k = 0; k < n; k++) {
        logmsg("imap: authenticating as %s using %s", im->p.user ? im->p.user : "",
               mech_name(list[k]));
        int rc = list[k] == IMAP_AUTH_LOGIN ? auth_login_cmd(im) : auth_sasl(im, list[k]);
        if (rc == RC_OK) return 0;
        if (rc == RC_CONN) return -1;
        logmsg("imap: %s authentication failed: %s", mech_name(list[k]),
               im->err ? im->err : "");
    }
    char *e = xasprintf("authentication failed: %s", im->err ? im->err : "rejected");
    free(im->err);
    im->err = e;
    return -1;
}

/* ======================================================================
 * session setup
 * ==================================================================== */

static int fetch_caps(imap_t *im)
{
    im->caps_valid = 0;
    int rc = exec_once(im, 0, NULL, NULL, NULL, NULL, "CAPABILITY", 10);
    if (rc != RC_OK) return -1;
    return 0;
}

static int session_open(imap_t *im, char **err)
{
    im->dead = 0;
    im->authenticated = 0;
    sl_free(&im->caps);
    sl_init(&im->caps);
    im->caps_valid = 0;
    free(im->err);
    im->err = NULL;

    im->conn = net_connect(im->p.host, im->p.port, im->p.timeout, err);
    if (!im->conn) return -1;
    if (im->p.tls == TLS_IMPLICIT && net_start_tls(im->conn, im->p.host, &im->p.tlso, err) < 0)
        goto fail;

    resp r;
    if (read_resp(im, &r) < 0) {
        free(*err);
        *err = xasprintf("%s: connection closed before greeting", im->p.host);
        goto fail;
    }
    node_free(r.data);
    if (r.kind != R_UNTAGGED || (r.status != S_OK && r.status != S_PREAUTH)) {
        free(*err);
        *err = xasprintf("server rejected connection: %s", r.text ? r.text : "(no greeting)");
        goto fail;
    }
    int preauth = r.status == S_PREAUTH;

    if (im->p.tls == TLS_STARTTLS) {
        if (preauth) {
            free(*err);
            *err = xstrdup("server sent PREAUTH greeting; cannot STARTTLS (refusing plaintext)");
            goto fail;
        }
        if (!im->caps_valid && fetch_caps(im) < 0) goto cmd_fail;
        if (!imap_has_cap(im, "STARTTLS")) {
            free(*err);
            *err = xstrdup("server does not offer STARTTLS; refusing to continue in plaintext");
            goto fail;
        }
        if (exec_once(im, 0, NULL, NULL, NULL, NULL, "STARTTLS", 8) != RC_OK) goto cmd_fail;
        if (net_start_tls(im->conn, im->p.host, &im->p.tlso, err) < 0) goto fail;
        /* capabilities before TLS must be discarded */
        sl_free(&im->caps);
        sl_init(&im->caps);
        im->caps_valid = 0;
    }
    if (!im->caps_valid && fetch_caps(im) < 0) goto cmd_fail;

    if (!preauth) {
        if (!imap_has_cap(im, "IMAP4rev1") && !imap_has_cap(im, "IMAP4rev2"))
            logmsg("imap: warning: server does not advertise IMAP4rev1");
        im->caps_valid = 0;
        if (do_auth(im) < 0) goto cmd_fail;
        /* tagged OK may have carried [CAPABILITY ...] */
        if (!im->caps_valid && fetch_caps(im) < 0) goto cmd_fail;
    }
    im->authenticated = 1;
    logmsg("imap: logged in to %s%s", im->p.host, im->conn && net_is_tls(im->conn) ? " (TLS)" : "");
    return 0;

cmd_fail:
    free(*err);
    *err = xstrdup(im->err ? im->err : "IMAP protocol error");
fail:
    if (im->conn) net_close(im->conn);
    im->conn = NULL;
    im->dead = 1;
    return -1;
}

static char *dupw(char *s) { return s ? xstrdup(s) : NULL; }

imap_t *imap_open(const imap_params *p, char **err)
{
    if (err) *err = NULL;
    if (!p || str_empty(p->host)) {
        if (err) *err = xstrdup("no IMAP host configured");
        return NULL;
    }
    imap_t *im = xcalloc(1, sizeof(*im));
    im->p = *p;
    im->p.host = dupw(p->host);
    im->p.user = dupw(p->user);
    im->p.pass = dupw(p->pass);
    im->p.oauth_token = dupw(p->oauth_token);
    im->ca_file = xstrdup(p->tlso.ca_file);
    im->cert_file = xstrdup(p->tlso.cert_file);
    im->key_file = xstrdup(p->tlso.key_file);
    im->p.tlso.ca_file = im->ca_file;
    im->p.tlso.cert_file = im->cert_file;
    im->p.tlso.key_file = im->key_file;
    if (!im->p.port) im->p.port = im->p.tls == TLS_IMPLICIT ? 993 : 143;
    if (im->p.timeout <= 0) im->p.timeout = 60;
    sl_init(&im->caps);
    char *e = NULL;
    if (session_open(im, &e) < 0) {
        if (err) *err = e;
        else free(e);
        im->conn = NULL;
        imap_close(im);
        return NULL;
    }
    free(e);
    return im;
}

static void free_secret(char *s)
{
    if (s) {
        OPENSSL_cleanse(s, strlen(s));
        free(s);
    }
}

void imap_close(imap_t *im)
{
    if (!im) return;
    if (im->idling) imap_idle_done(im);
    if (im->conn && !im->dead) {
        char tag[16];
        snprintf(tag, sizeof(tag), "A%04u", ++im->tagno);
        char *cmd = xasprintf("%s LOGOUT\r\n", tag);
        logmsg("imap> %s LOGOUT", tag);
        if (net_write(im->conn, cmd, strlen(cmd)) == 0) {
            for (int i = 0; i < 4 && net_wait_readable(im->conn, 2000) == 1; i++) {
                resp r;
                if (read_resp(im, &r) < 0) break;
                node_free(r.data);
                if (r.kind == R_TAGGED && strcmp(r.tag, tag) == 0) break;
            }
        }
        free(cmd);
    }
    if (im->conn) net_close(im->conn);
    free(im->p.host);
    free(im->p.user);
    free_secret(im->p.pass);
    free_secret(im->p.oauth_token);
    free(im->ca_file);
    free(im->cert_file);
    free(im->key_file);
    sl_free(&im->caps);
    free(im->err);
    free(im->sel);
    for (size_t i = 0; i < im->nmbs; i++) free(im->mbs[i].name);
    free(im->mbs);
    free(im->rb.s);
    free(im);
}

const char *imap_error(imap_t *im)
{
    return im && im->err ? im->err : "unknown error";
}

int imap_has_cap(imap_t *im, const char *cap)
{
    return im && sl_contains_ci(&im->caps, cap);
}

const char *imap_tls_info(imap_t *im)
{
    return im && im->conn ? net_tls_info(im->conn) : NULL;
}

/* ======================================================================
 * LIST / STATUS
 * ==================================================================== */

typedef struct {
    imap_folder *v;
    size_t n, cap;
} folder_vec;

static int list_cb(imap_t *im, inode *d, void *ud)
{
    folder_vec *fv = ud;
    if (!d) { /* reset before retry */
        imap_folders_free(fv->v, fv->n);
        fv->v = NULL;
        fv->n = fv->cap = 0;
        return 0;
    }
    if (!node_is(d, "LIST") && !node_is(d, "XLIST")) return 0;
    inode *attrs = d->next;
    inode *delim = attrs ? attrs->next : NULL;
    inode *name = delim ? delim->next : NULL;
    if (!attrs || attrs->t != T_LIST || !delim || !name || !node_str(name)) return 0;
    imap_folder f;
    memset(&f, 0, sizeof(f));
    f.unseen = f.total = -1;
    f.delim = node_str(delim) && delim->s[0] ? delim->s[0] : 0;
    f.name = xstrndup(name->s, name->len);
    for (inode *a = attrs->kid; a; a = a->next) {
        const char *s = node_str(a);
        if (!s) continue;
        if (!strcasecmp(s, "\\Noselect") || !strcasecmp(s, "\\NonExistent")) f.noselect = 1;
        else if (!strcasecmp(s, "\\Sent")) f.special = FOLDER_SENT;
        else if (!strcasecmp(s, "\\Drafts")) f.special = FOLDER_DRAFTS;
        else if (!strcasecmp(s, "\\Trash")) f.special = FOLDER_TRASH;
        else if (!strcasecmp(s, "\\Junk") || !strcasecmp(s, "\\Spam")) f.special = FOLDER_JUNK;
        else if (!strcasecmp(s, "\\Archive")) f.special = FOLDER_ARCHIVE;
        else if (!strcasecmp(s, "\\All") && f.special == FOLDER_NORMAL)
            f.special = -FOLDER_ARCHIVE; /* weak archive, resolved later */
        else if (!strcasecmp(s, "\\Inbox")) f.special = FOLDER_INBOX;
    }
    if (!strcasecmp(f.name, "INBOX")) f.special = FOLDER_INBOX;
    f.display = imap_utf7_decode(f.name);
    /* skip duplicates */
    for (size_t i = 0; i < fv->n; i++)
        if (!strcmp(fv->v[i].name, f.name)) {
            free(f.name);
            free(f.display);
            return 0;
        }
    if (fv->n == fv->cap) {
        fv->cap = fv->cap ? fv->cap * 2 : 32;
        fv->v = xrealloc(fv->v, fv->cap * sizeof(*fv->v));
    }
    fv->v[fv->n++] = f;
    return 0;
}

static const char *leaf_name(const imap_folder *f)
{
    if (!f->delim) return f->display;
    const char *s = strrchr(f->display, f->delim);
    return s ? s + 1 : f->display;
}

static int depth_of(const imap_folder *f)
{
    int d = 0;
    if (f->delim)
        for (const char *p = f->display; *p; p++)
            if (*p == f->delim) d++;
    return d;
}

static int folder_cmp(const void *a, const void *b)
{
    const imap_folder *x = a, *y = b;
    int rx = x->special == FOLDER_INBOX ? 0 : x->special > 0 ? 1 : 2;
    int ry = y->special == FOLDER_INBOX ? 0 : y->special > 0 ? 1 : 2;
    if (rx != ry) return rx - ry;
    if (rx == 1 && x->special != y->special) return x->special - y->special;
    /* alphabetical, hierarchy delimiter sorts before everything */
    const unsigned char *p = (const unsigned char *)x->display;
    const unsigned char *q = (const unsigned char *)y->display;
    for (;; p++, q++) {
        int c1 = *p, c2 = *q;
        if (x->delim && c1 == (unsigned char)x->delim) c1 = 1;
        if (y->delim && c2 == (unsigned char)y->delim) c2 = 1;
        c1 = tolower(c1);
        c2 = tolower(c2);
        if (c1 != c2 || !c1) return c1 - c2;
    }
}

static void detect_special(folder_vec *fv)
{
    static const struct { int type; const char *names[8]; } heur[] = {
        {FOLDER_SENT, {"Sent", "Sent Items", "Sent Messages", "Sent Mail", "Gesendet",
                       "Gesendete Elemente", "Gesendete Objekte", NULL}},
        {FOLDER_DRAFTS, {"Drafts", "Draft", "Entwürfe", "Entw&APw-rfe", NULL}},
        {FOLDER_TRASH, {"Trash", "Deleted Items", "Deleted Messages", "Papierkorb",
                        "Gelöschte Elemente", NULL}},
        {FOLDER_JUNK, {"Junk", "Spam", "Junk E-mail", "Junk-E-Mail", "Bulk Mail", NULL}},
        {FOLDER_ARCHIVE, {"Archive", "Archives", "Archiv", NULL}},
    };
    int have[FOLDER_ARCHIVE + 1] = {0};
    for (size_t i = 0; i < fv->n; i++)
        if (fv->v[i].special > 0) have[fv->v[i].special] = 1;
    /* \All as archive only if no \Archive folder */
    for (size_t i = 0; i < fv->n; i++)
        if (fv->v[i].special < 0) {
            if (!have[FOLDER_ARCHIVE]) {
                fv->v[i].special = FOLDER_ARCHIVE;
                have[FOLDER_ARCHIVE] = 1;
            } else {
                fv->v[i].special = FOLDER_NORMAL;
            }
        }
    for (size_t h = 0; h < ARRAY_LEN(heur); h++) {
        int type = heur[h].type;
        if (have[type]) continue;
        long best = -1;
        int bestd = 1 << 30;
        for (size_t i = 0; i < fv->n; i++) {
            imap_folder *f = &fv->v[i];
            if (f->special != FOLDER_NORMAL || f->noselect) continue;
            const char *leaf = leaf_name(f);
            int d = depth_of(f);
            /* only top level or directly below INBOX */
            if (d > 1) continue;
            if (d == 1 && strncasecmp(f->display, "INBOX", 5) != 0) continue;
            for (int k = 0; heur[h].names[k]; k++)
                if (!strcasecmp(leaf, heur[h].names[k]) && d < bestd) {
                    best = (long)i;
                    bestd = d;
                }
        }
        if (best >= 0) fv->v[best].special = type;
    }
}

int imap_list(imap_t *im, imap_folder **out, size_t *n)
{
    folder_vec fv = {0};
    *out = NULL;
    *n = 0;
    if (exec_cmd(im, EX_RETRY, list_cb, &fv, "LIST \"\" \"*\"") < 0) {
        imap_folders_free(fv.v, fv.n);
        return -1;
    }
    /* make sure INBOX is present (some servers omit it from "*") */
    int inbox = 0;
    for (size_t i = 0; i < fv.n; i++)
        if (fv.v[i].special == FOLDER_INBOX) inbox = 1;
    if (!inbox) {
        folder_vec fv2 = {0};
        if (exec_cmd(im, EX_RETRY, list_cb, &fv2, "LIST \"\" INBOX") == 0) {
            for (size_t i = 0; i < fv2.n; i++) {
                if (fv.n == fv.cap) {
                    fv.cap = fv.cap ? fv.cap * 2 : 8;
                    fv.v = xrealloc(fv.v, fv.cap * sizeof(*fv.v));
                }
                fv.v[fv.n++] = fv2.v[i];
            }
            free(fv2.v);
        } else {
            imap_folders_free(fv2.v, fv2.n);
        }
    }
    detect_special(&fv);
    if (fv.n) qsort(fv.v, fv.n, sizeof(*fv.v), folder_cmp);
    *out = fv.v;
    *n = fv.n;
    return 0;
}

static int status_cb(imap_t *im, inode *d, void *ud)
{
    imap_folder *f = ud;
    if (!d || !node_is(d, "STATUS")) return 0;
    inode *lst = d->next ? d->next->next : NULL;
    if (!lst || lst->t != T_LIST) return 0;
    for (inode *k = lst->kid; k && k->next; k = k->next->next) {
        unsigned long long v;
        if (node_num(k->next, &v) < 0) continue;
        if (node_is(k, "MESSAGES")) f->total = (int)v;
        else if (node_is(k, "UNSEEN")) f->unseen = (int)v;
    }
    return 0;
}

int imap_status(imap_t *im, imap_folder *f)
{
    char *q = quote_mbox(f->name);
    char *cmd = xasprintf("STATUS %s (MESSAGES UNSEEN)", q);
    free(q);
    int r = exec_cmd(im, EX_RETRY, status_cb, f, cmd);
    free(cmd);
    return r;
}

void imap_folders_free(imap_folder *f, size_t n)
{
    if (!f) return;
    for (size_t i = 0; i < n; i++) {
        free(f[i].name);
        free(f[i].display);
    }
    free(f);
}

/* ======================================================================
 * SELECT
 * ==================================================================== */

static struct mbstate *mb_find(imap_t *im, const char *name)
{
    for (size_t i = 0; i < im->nmbs; i++)
        if (!strcmp(im->mbs[i].name, name)) return &im->mbs[i];
    return NULL;
}

/* save the state of the mailbox being left */
static void mb_remember(imap_t *im, const char *name)
{
    struct mbstate *b = mb_find(im, name);
    if (!b) {
        im->mbs = xrealloc(im->mbs, (im->nmbs + 1) * sizeof(*im->mbs));
        b = &im->mbs[im->nmbs++];
        b->name = xstrdup(name);
    }
    b->exists = im->exists;
    b->uidnext = im->uidnext;
    b->uidvalidity = im->uidvalidity;
    b->dirty = im->changed;
}

int imap_select(imap_t *im, const char *name, int readonly, unsigned *exists)
{
    char *q = quote_mbox(name);
    char *cmd = xasprintf("%s %s", readonly ? "EXAMINE" : "SELECT", q);
    free(q);
    if (im->sel) mb_remember(im, im->sel);
    free(im->sel);
    im->sel = NULL;
    im->exists = 0;
    im->uidnext = 0;
    im->uidvalidity = 0;
    int r = exec_cmd(im, EX_RETRY | EX_QUIET, NULL, NULL, cmd);
    free(cmd);
    if (r == 0) {
        im->sel = str_is_ascii(name) ? xstrdup(name) : imap_utf7_encode(name);
        im->sel_ro = readonly;
        /* report a change if the mailbox differs from when it was last
         * selected (or had unreported changes then); a mailbox never seen
         * before is loaded from scratch by the caller anyway */
        struct mbstate *b = mb_find(im, im->sel);
        im->changed = b && (b->dirty || b->exists != im->exists ||
                            (b->uidnext && im->uidnext && b->uidnext != im->uidnext));
        if (b && b->uidvalidity && im->uidvalidity && b->uidvalidity != im->uidvalidity)
            im->changed = 2;
        if (exists) *exists = (unsigned)im->exists;
    }
    return r;
}

int imap_take_changed(imap_t *im)
{
    int c = im->changed;
    im->changed = 0;
    return c;
}

const char *imap_selected(imap_t *im) { return im ? im->sel : NULL; }

int imap_selected_rw(imap_t *im, const char *name)
{
    return im && im->sel && !im->sel_ro && name && !strcmp(im->sel, name);
}

/* ======================================================================
 * FETCH
 * ==================================================================== */

static unsigned parse_flags(const inode *lst)
{
    unsigned f = 0;
    if (!lst || lst->t != T_LIST) return 0;
    for (const inode *n = lst->kid; n; n = n->next) {
        const char *s = node_str(n);
        if (!s) continue;
        if (!strcasecmp(s, "\\Seen")) f |= MF_SEEN;
        else if (!strcasecmp(s, "\\Answered")) f |= MF_ANSWERED;
        else if (!strcasecmp(s, "\\Flagged")) f |= MF_FLAGGED;
        else if (!strcasecmp(s, "\\Deleted")) f |= MF_DELETED;
        else if (!strcasecmp(s, "\\Draft")) f |= MF_DRAFT;
        else if (!strcasecmp(s, "$Forwarded")) f |= MF_FORWARDED;
    }
    return f;
}

/* "02-Dec-2026 14:22:01 +0100" */
static time_t parse_internaldate(const char *s)
{
    static const char *mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (!s) return (time_t)-1;
    while (*s == ' ') s++;
    int d, y, H, M, S;
    char m[4];
    char sign;
    int tz;
    if (sscanf(s, "%d-%3s-%d %d:%d:%d %c%d", &d, m, &y, &H, &M, &S, &sign, &tz) != 8)
        return (time_t)-1;
    int mi = -1;
    for (int i = 0; i < 12; i++)
        if (!strcasecmp(m, mon[i])) mi = i;
    if (mi < 0 || d < 1 || d > 31 || y < 1970) return (time_t)-1;
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = y - 1900;
    tm.tm_mon = mi;
    tm.tm_mday = d;
    tm.tm_hour = H;
    tm.tm_min = M;
    tm.tm_sec = S;
    time_t t = timegm(&tm);
    int off = (tz / 100) * 3600 + (tz % 100) * 60;
    if (sign == '-') t += off;
    else t -= off;
    return t;
}

/* extract display name from a raw From header value */
static char *addr_display_name(const char *raw)
{
    if (!raw) return xstrdup("");
    const char *lt = NULL;
    /* find '<' outside quotes */
    int inq = 0;
    for (const char *p = raw; *p; p++) {
        if (*p == '\\' && inq && p[1]) {
            p++;
            continue;
        }
        if (*p == '"') inq = !inq;
        else if (*p == '<' && !inq) {
            lt = p;
            break;
        }
        else if (*p == ',' && !inq) break; /* only the first address */
    }
    strbuf b;
    sb_init(&b);
    if (lt) {
        for (const char *p = raw; p < lt; p++) {
            if (*p == '"') continue;
            if (*p == '\\' && p + 1 < lt) p++;
            sb_addc(&b, *p);
        }
        str_trim(b.s);
        b.len = strlen(b.s);
        if (!b.len) {
            const char *gt = strchr(lt, '>');
            sb_addn(&b, lt + 1, gt ? (size_t)(gt - lt - 1) : strlen(lt + 1));
            str_trim(b.s);
            b.len = strlen(b.s);
            return sb_steal(&b);
        }
    } else {
        /* addr (Comment) form or bare address */
        const char *lp = strchr(raw, '(');
        const char *rp = lp ? strrchr(lp, ')') : NULL;
        if (lp && rp && rp > lp + 1) {
            sb_addn(&b, lp + 1, (size_t)(rp - lp - 1));
        } else {
            size_t l = strcspn(raw, ",");
            sb_addn(&b, raw, l);
            str_trim(b.s);
            return sb_steal(&b);
        }
    }
    char *dec = rfc2047_decode(b.s);
    sb_free(&b);
    str_trim(dec);
    return dec;
}

static void set_hdr(imap_msg *m, const char *name, size_t nlen, const char *val)
{
#define H(n) (nlen == sizeof(n) - 1 && strncasecmp(name, n, nlen) == 0)
    char **dst = NULL;
    int decode = 0;
    if (H("From")) {
        if (m->from) return;
        m->from_name = addr_display_name(val);
        dst = &m->from;
        decode = 1;
    } else if (H("To")) dst = &m->to, decode = 1;
    else if (H("Cc")) dst = &m->cc, decode = 1;
    else if (H("Subject")) dst = &m->subject, decode = 1;
    else if (H("Message-ID")) dst = &m->message_id;
    else if (H("In-Reply-To")) dst = &m->in_reply_to;
    else if (H("References")) dst = &m->references;
    else if (H("Content-Type")) {
        if (m->content_type) return;
        size_t l = strcspn(val, ";");
        char *ct = xstrndup(val, l);
        str_trim(ct);
        /* strip whitespace inside "type / subtype" */
        char *w = ct;
        for (char *p = ct; *p; p++)
            if (!isspace((unsigned char)*p)) *w++ = *p;
        *w = 0;
        str_lower(ct);
        m->content_type = ct;
        return;
    } else if (H("Date")) {
        if (m->date == 0 || m->date == (time_t)-1) {
            time_t t = rfc2822_parse_date(val);
            if (t != (time_t)-1) m->date = t;
        }
        return;
    }
#undef H
    if (!dst || *dst) return;
    *dst = decode ? rfc2047_decode(val) : utf8_sanitize(val, strlen(val));
    if (decode) str_trim(*dst);
}

static void parse_header_block(imap_msg *m, const char *s, size_t len)
{
    strbuf field;
    sb_init(&field);
    const char *end = s + len;
    const char *p = s;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        size_t ll = (size_t)(le - p);
        if (ll && p[ll - 1] == '\r') ll--;
        if (ll && (p[0] == ' ' || p[0] == '\t')) {
            if (field.len) sb_addn(&field, p, ll);
        } else {
            if (field.len) {
                const char *colon = memchr(field.s, ':', field.len);
                if (colon) {
                    char *v = str_trim(xstrdup(colon + 1));
                    size_t nlen = (size_t)(colon - field.s);
                    while (nlen && isspace((unsigned char)field.s[nlen - 1])) nlen--;
                    set_hdr(m, field.s, nlen, v);
                    free(v);
                }
            }
            sb_clear(&field);
            if (ll) sb_addn(&field, p, ll);
        }
        p = nl ? nl + 1 : end;
    }
    if (field.len) {
        const char *colon = memchr(field.s, ':', field.len);
        if (colon) {
            char *v = str_trim(xstrdup(colon + 1));
            size_t nlen = (size_t)(colon - field.s);
            while (nlen && isspace((unsigned char)field.s[nlen - 1])) nlen--;
            set_hdr(m, field.s, nlen, v);
            free(v);
        }
    }
    sb_free(&field);
}

/* what the MIME structure says: calendar data, real attachments
 * (signatures, embedded pictures and calendar data do not count) */
static void bs_scan(const inode *n, int *cal, int *att, int in_crypt, int depth)
{
    if (!n || n->t != T_LIST || depth > 20) return;
    const inode *k = n->kid;
    if (k && k->t == T_LIST) { /* multipart: bodies, then the subtype */
        const char *sub = NULL;
        for (const inode *c = k; c; c = c->next)
            if (c->t != T_LIST) { sub = c->s; break; }
        int crypt = in_crypt || (sub && (!strcasecmp(sub, "ENCRYPTED") || !strcasecmp(sub, "SIGNED")));
        for (const inode *c = k; c && c->t == T_LIST; c = c->next) bs_scan(c, cal, att, crypt, depth + 1);
        return;
    }
    const char *type = k ? k->s : NULL, *sub = k && k->next ? k->next->s : NULL;
    if (!type || !sub) return;
    if ((!strcasecmp(type, "TEXT") && !strcasecmp(sub, "CALENDAR")) ||
        (!strcasecmp(type, "APPLICATION") && !strcasecmp(sub, "ICS"))) {
        *cal = 1;
        return;
    }
    if (!strcasecmp(type, "APPLICATION") &&
        (!strcasecmp(sub, "PGP-SIGNATURE") || !strcasecmp(sub, "PKCS7-SIGNATURE") ||
         !strcasecmp(sub, "X-PKCS7-SIGNATURE") || !strcasecmp(sub, "PGP-ENCRYPTED") ||
         (in_crypt && !strcasecmp(sub, "OCTET-STREAM"))))
        return;
    int disp_att = 0;
    for (const inode *c = k; c; c = c->next)
        if (c->t == T_LIST && c->kid && c->kid->s && !strcasecmp(c->kid->s, "ATTACHMENT"))
            disp_att = 1;
    if (disp_att || !strcasecmp(type, "APPLICATION") || !strcasecmp(type, "AUDIO") ||
        !strcasecmp(type, "VIDEO") || (!strcasecmp(type, "MESSAGE") && !strcasecmp(sub, "RFC822")))
        *att = 1;
}

typedef struct {
    imap_msg **out;
    size_t *n;
    size_t cap;
    size_t start_n;
} hdr_ctx;

static int fetch_hdr_cb(imap_t *im, inode *d, void *ud)
{
    hdr_ctx *c = ud;
    if (!d) {
        for (size_t i = c->start_n; i < *c->n; i++) imap_msg_free(&(*c->out)[i]);
        *c->n = c->start_n;
        return 0;
    }
    unsigned long long seq;
    if (node_num(d, &seq) < 0 || !node_is(d->next, "FETCH")) return 0;
    inode *lst = d->next->next;
    if (!lst || lst->t != T_LIST) return 0;
    imap_msg m;
    memset(&m, 0, sizeof(m));
    int have_uid = 0, have_hdr = 0, have_bs = 0, bs_cal = 0, bs_att = 0;
    time_t idate = (time_t)-1;
    for (inode *k = lst->kid; k && k->next; k = k->next->next) {
        inode *v = k->next;
        const char *key = node_str(k);
        if (!key) continue;
        unsigned long long num;
        if (!strcasecmp(key, "UID")) {
            if (node_num(v, &num) == 0) {
                m.uid = (unsigned)num;
                have_uid = 1;
            }
        } else if (!strcasecmp(key, "FLAGS")) {
            m.flags = parse_flags(v);
        } else if (!strcasecmp(key, "RFC822.SIZE")) {
            if (node_num(v, &num) == 0) m.size = (size_t)num;
        } else if (!strcasecmp(key, "INTERNALDATE")) {
            idate = parse_internaldate(node_str(v));
        } else if (!strcasecmp(key, "BODYSTRUCTURE")) {
            have_bs = 1;
            bs_scan(v, &bs_cal, &bs_att, 0, 0);
        } else if (!strncasecmp(key, "BODY[", 5)) {
            have_hdr = 1;
            if (v->t == T_STR || v->t == T_ATOM) parse_header_block(&m, v->s, v->len);
        }
    }
    if (!have_uid || !have_hdr) {
        /* unsolicited FETCH (e.g. flag change of another message) */
        imap_msg_free(&m);
        MARK_CHANGED(im);
        return 0;
    }
    if (m.date == 0) m.date = idate != (time_t)-1 ? idate : 0;
    if (!m.from) m.from = xstrdup("");
    if (!m.from_name) m.from_name = xstrdup("");
    if (!m.to) m.to = xstrdup("");
    if (!m.cc) m.cc = xstrdup("");
    if (!m.subject) m.subject = xstrdup("");
    if (!m.content_type) m.content_type = xstrdup("text/plain");
    if (have_bs) {
        m.has_attach = bs_att;
        m.has_cal = bs_cal;
    } else {
        m.has_attach = !strcmp(m.content_type, "multipart/mixed") ||
                       !strcmp(m.content_type, "multipart/report") ||
                       !strncmp(m.content_type, "application/", 12);
        m.has_cal = strstr(m.content_type, "calendar") != NULL;
    }
    if (*c->n == c->cap) {
        c->cap = c->cap < 64 ? 64 : c->cap * 2;
        *c->out = xrealloc(*c->out, c->cap * sizeof(imap_msg));
    }
    (*c->out)[(*c->n)++] = m;
    if (im->progress) im->progress(im->progress_ud, *c->n - c->start_n);
    return 0;
}

void imap_set_progress(imap_t *im, imap_progress_fn fn, void *ud)
{
    im->progress = fn;
    im->progress_ud = ud;
}

int imap_fetch_headers(imap_t *im, const char *uidset, imap_msg **out, size_t *n)
{
    if (!im->sel) {
        set_error(im, "no folder selected");
        return -1;
    }
    hdr_ctx c = {out, n, 0, 0};
    if (!*out) *n = 0;
    c.start_n = *n;
    c.cap = *n; /* unknown capacity of the caller's array: realloc on first append */
    char *cmd = xasprintf("UID FETCH %s (UID FLAGS INTERNALDATE RFC822.SIZE BODYSTRUCTURE "
                          "BODY.PEEK[HEADER.FIELDS (DATE FROM TO CC SUBJECT MESSAGE-ID "
                          "IN-REPLY-TO REFERENCES CONTENT-TYPE)])",
                          uidset);
    int r = exec_cmd(im, EX_RETRY | EX_QUIET, fetch_hdr_cb, &c, cmd);
    free(cmd);
    return r;
}

typedef struct {
    unsigned uid;
    char *data;
    size_t len;
    int found;
} msg_ctx;

static int fetch_msg_cb(imap_t *im, inode *d, void *ud)
{
    msg_ctx *c = ud;
    if (!d) {
        free(c->data);
        c->data = NULL;
        c->found = 0;
        return 0;
    }
    unsigned long long seq;
    if (node_num(d, &seq) < 0 || !node_is(d->next, "FETCH")) return 0;
    inode *lst = d->next->next;
    if (!lst || lst->t != T_LIST) return 0;
    unsigned long long uid = 0;
    inode *body = NULL;
    for (inode *k = lst->kid; k && k->next; k = k->next->next) {
        const char *key = node_str(k);
        if (!key) continue;
        if (!strcasecmp(key, "UID")) node_num(k->next, &uid);
        else if (!strncasecmp(key, "BODY[]", 6)) body = k->next;
    }
    if (!body || (uid && uid != c->uid)) return 0;
    free(c->data);
    if (body->t == T_STR || body->t == T_ATOM) {
        c->data = body->s; /* steal */
        c->len = body->len;
        body->s = NULL;
        body->t = T_NIL;
    } else {
        c->data = xstrdup("");
        c->len = 0;
    }
    c->found = 1;
    return 0;
}

int imap_fetch_message(imap_t *im, unsigned uid, char **raw, size_t *len)
{
    *raw = NULL;
    if (len) *len = 0;
    if (!im->sel) {
        set_error(im, "no folder selected");
        return -1;
    }
    msg_ctx c = {uid, NULL, 0, 0};
    char *cmd = xasprintf("UID FETCH %u (UID BODY.PEEK[])", uid);
    int r = exec_cmd(im, EX_RETRY | EX_QUIET, fetch_msg_cb, &c, cmd);
    free(cmd);
    if (r < 0) {
        free(c.data);
        return -1;
    }
    if (!c.found) {
        set_error(im, "message %u not found on server", uid);
        return -1;
    }
    *raw = c.data;
    if (len) *len = c.len;
    return 0;
}

typedef struct {
    void (*cb)(unsigned uid, unsigned flags, void *ud);
    void *ud;
} flags_ctx;

static int fetch_flags_cb(imap_t *im, inode *d, void *ud)
{
    flags_ctx *c = ud;
    if (!d) return 0;
    unsigned long long seq;
    if (node_num(d, &seq) < 0 || !node_is(d->next, "FETCH")) return 0;
    inode *lst = d->next->next;
    if (!lst || lst->t != T_LIST) return 0;
    unsigned long long uid = 0;
    inode *fl = NULL;
    for (inode *k = lst->kid; k && k->next; k = k->next->next) {
        if (node_is(k, "UID")) node_num(k->next, &uid);
        else if (node_is(k, "FLAGS")) fl = k->next;
    }
    if (uid && fl && c->cb) c->cb((unsigned)uid, parse_flags(fl), c->ud);
    return 0;
}

int imap_fetch_flags(imap_t *im, const char *uidset,
                     void (*cb)(unsigned uid, unsigned flags, void *ud), void *ud)
{
    if (!im->sel) {
        set_error(im, "no folder selected");
        return -1;
    }
    flags_ctx c = {cb, ud};
    char *cmd = xasprintf("UID FETCH %s (UID FLAGS)", uidset);
    int r = exec_cmd(im, EX_RETRY | EX_QUIET, fetch_flags_cb, &c, cmd);
    free(cmd);
    return r;
}

void imap_msg_free(imap_msg *m)
{
    if (!m) return;
    free(m->from);
    free(m->from_name);
    free(m->to);
    free(m->cc);
    free(m->subject);
    free(m->message_id);
    free(m->in_reply_to);
    free(m->references);
    free(m->content_type);
    memset(m, 0, sizeof(*m));
}

void imap_msgs_free(imap_msg *m, size_t n)
{
    if (!m) return;
    for (size_t i = 0; i < n; i++) imap_msg_free(&m[i]);
    free(m);
}

/* ======================================================================
 * STORE / COPY / MOVE / EXPUNGE / APPEND / CREATE / SEARCH / NOOP
 * ==================================================================== */

static char *flag_list(unsigned flags)
{
    strbuf b;
    sb_init(&b);
    static const struct { unsigned f; const char *s; } tab[] = {
        {MF_SEEN, "\\Seen"},       {MF_ANSWERED, "\\Answered"}, {MF_FLAGGED, "\\Flagged"},
        {MF_DELETED, "\\Deleted"}, {MF_DRAFT, "\\Draft"},       {MF_FORWARDED, "$Forwarded"}};
    sb_addc(&b, '(');
    for (size_t i = 0; i < ARRAY_LEN(tab); i++)
        if (flags & tab[i].f) {
            if (b.len > 1) sb_addc(&b, ' ');
            sb_add(&b, tab[i].s);
        }
    sb_addc(&b, ')');
    return sb_steal(&b);
}

static int need_sel(imap_t *im)
{
    if (im->sel) return 0;
    set_error(im, "no folder selected");
    return -1;
}

int imap_store_flags(imap_t *im, const char *uidset, unsigned flags, int add)
{
    if (need_sel(im)) return -1;
    if (!flags || !uidset || !*uidset) return 0;
    char *fl = flag_list(flags);
    char *cmd = xasprintf("UID STORE %s %cFLAGS.SILENT %s", uidset, add ? '+' : '-', fl);
    free(fl);
    int r = exec_cmd(im, EX_RETRY | EX_QUIET, NULL, NULL, cmd);
    free(cmd);
    return r;
}

int imap_copy(imap_t *im, const char *uidset, const char *dest)
{
    if (need_sel(im)) return -1;
    char *q = quote_mbox(dest);
    char *cmd = xasprintf("UID COPY %s %s", uidset, q);
    free(q);
    /* no EX_RETRY: a replay after a lost OK would copy twice */
    int r = exec_cmd(im, 0, NULL, NULL, cmd);
    free(cmd);
    return r;
}

int imap_move(imap_t *im, const char *uidset, const char *dest)
{
    if (need_sel(im)) return -1;
    if (imap_has_cap(im, "MOVE")) {
        char *q = quote_mbox(dest);
        char *cmd = xasprintf("UID MOVE %s %s", uidset, q);
        free(q);
        int r = exec_cmd(im, EX_RETRY | EX_QUIET_EXPUNGE, NULL, NULL, cmd);
        free(cmd);
        return r;
    }
    if (imap_copy(im, uidset, dest) < 0) return -1;
    if (imap_store_flags(im, uidset, MF_DELETED, 1) < 0) return -1;
    /* a plain EXPUNGE would also erase every other message marked
     * \Deleted in this folder: without UIDPLUS leave the moved one marked
     * for the next explicit expunge */
    if (!imap_has_cap(im, "UIDPLUS")) return 0;
    char *cmd = xasprintf("UID EXPUNGE %s", uidset);
    int r = exec_cmd(im, EX_RETRY | EX_QUIET_EXPUNGE, NULL, NULL, cmd);
    free(cmd);
    return r;
}

int imap_expunge(imap_t *im)
{
    if (need_sel(im)) return -1;
    return exec_cmd(im, EX_RETRY | EX_QUIET_EXPUNGE, NULL, NULL, "EXPUNGE");
}

int imap_append(imap_t *im, const char *folder, const char *msg, size_t len, unsigned flags)
{
    char *q = quote_mbox(folder);
    strbuf b;
    sb_init(&b);
    sb_printf(&b, "APPEND %s ", q);
    free(q);
    if (flags) {
        char *fl = flag_list(flags);
        sb_add(&b, fl);
        sb_addc(&b, ' ');
        free(fl);
    }
    sb_printf(&b, "{%zu}\r\n", len);
    sb_addn(&b, msg, len);
    int r = exec_ex(im, 0, NULL, NULL, NULL, NULL, b.s, b.len);
    sb_free(&b);
    return r;
}

int imap_create(imap_t *im, const char *folder)
{
    char *q = quote_mbox(folder);
    char *cmd = xasprintf("CREATE %s", q);
    free(q);
    int r = exec_cmd(im, EX_RETRY, NULL, NULL, cmd);
    free(cmd);
    return r;
}

typedef struct {
    unsigned *v;
    size_t n, cap;
} uid_vec;

static int search_cb(imap_t *im, inode *d, void *ud)
{
    uid_vec *u = ud;
    if (!d) {
        u->n = 0;
        return 0;
    }
    if (!node_is(d, "SEARCH")) return 0;
    for (inode *k = d->next; k; k = k->next) {
        unsigned long long v;
        if (node_num(k, &v) < 0) continue; /* e.g. (MODSEQ n) */
        if (u->n == u->cap) {
            u->cap = u->cap ? u->cap * 2 : 64;
            u->v = xrealloc(u->v, u->cap * sizeof(*u->v));
        }
        u->v[u->n++] = (unsigned)v;
    }
    return 0;
}

int imap_search(imap_t *im, const char *criteria, unsigned **uids, size_t *n)
{
    *uids = NULL;
    *n = 0;
    if (need_sel(im)) return -1;
    int ascii = 1;
    for (const unsigned char *p = (const unsigned char *)criteria; *p; p++)
        if (*p >= 0x80) ascii = 0;
    char *cmd = ascii ? xasprintf("UID SEARCH %s", criteria)
                      : xasprintf("UID SEARCH CHARSET UTF-8 %s", criteria);
    uid_vec u = {0};
    int r = exec_cmd(im, EX_RETRY | EX_QUIET, search_cb, &u, cmd);
    free(cmd);
    if (r < 0) {
        free(u.v);
        return -1;
    }
    /* RFC 3501 does not promise ascending order; callers binary-search */
    if (u.n > 1) qsort(u.v, u.n, sizeof(*u.v), cmp_uint);
    *uids = u.v;
    *n = u.n;
    return 0;
}

int imap_noop(imap_t *im, int *changed)
{
    int r = exec_cmd(im, EX_RETRY, NULL, NULL, "NOOP");
    if (changed) *changed = im->changed;
    im->changed = 0;
    return r;
}
