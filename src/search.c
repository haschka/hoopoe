/* search.c - Gmail-style query language compiled to IMAP SEARCH keys */
#include "config.h"
#include "search.h"
#include "imap.h"
#include "cal.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

enum { T_END, T_LP, T_RP, T_OR, T_NOT, T_WORD };

typedef struct {
    int type;
    char *key;   /* for key:value terms, lowercase, else NULL */
    char *val;   /* word / value */
    int quoted;
} token;

typedef struct {
    token *t;
    size_t n, pos;
    search_query *q;
    int err;
} parser;

static void tok_push(parser *p, int type, char *key, char *val, int quoted)
{
    p->t = xrealloc(p->t, (p->n + 1) * sizeof(token));
    p->t[p->n].type = type;
    p->t[p->n].key = key;
    p->t[p->n].val = val;
    p->t[p->n].quoted = quoted;
    p->n++;
}

static char *read_value(const char **sp, int *quoted)
{
    const char *s = *sp;
    strbuf b;
    sb_init(&b);
    *quoted = 0;
    if (*s == '"') {
        *quoted = 1;
        s++;
        while (*s && *s != '"') {
            if (*s == '\\' && s[1]) s++;
            sb_addc(&b, *s++);
        }
        if (*s == '"') s++;
    } else {
        while (*s && !isspace((unsigned char)*s) && *s != '(' && *s != ')') sb_addc(&b, *s++);
    }
    *sp = s;
    return sb_steal(&b);
}

static void tokenize(parser *p, const char *s)
{
    while (*s) {
        if (isspace((unsigned char)*s)) { s++; continue; }
        if (*s == '(') { tok_push(p, T_LP, NULL, NULL, 0); s++; continue; }
        if (*s == ')') { tok_push(p, T_RP, NULL, NULL, 0); s++; continue; }
        if (*s == '-' && s[1] && !isspace((unsigned char)s[1])) {
            tok_push(p, T_NOT, NULL, NULL, 0);
            s++;
            continue;
        }
        /* key:value ? */
        const char *c = s;
        while (*c && (isalnum((unsigned char)*c) || *c == '_')) c++;
        if (*c == ':' && c > s && c[1] && !isspace((unsigned char)c[1])) {
            char *key = str_lower(xstrndup(s, (size_t)(c - s)));
            s = c + 1;
            int q;
            char *val = read_value(&s, &q);
            tok_push(p, T_WORD, key, val, q);
            continue;
        }
        int q;
        char *val = read_value(&s, &q);
        if (!q && strcmp(val, "OR") == 0) { free(val); tok_push(p, T_OR, NULL, NULL, 0); }
        else if (!q && strcmp(val, "AND") == 0) { free(val); }
        else if (!q && strcmp(val, "NOT") == 0) { free(val); tok_push(p, T_NOT, NULL, NULL, 0); }
        else tok_push(p, T_WORD, NULL, val, q);
    }
    tok_push(p, T_END, NULL, NULL, 0);
}

static const char *mon3[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                             "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

static char *imap_date(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    return xasprintf("%d-%s-%d", tm.tm_mday, mon3[tm.tm_mon], tm.tm_year + 1900);
}

static long parse_size(const char *v)
{
    char *end;
    double d = strtod(v, &end);
    if (end == v) return -1;
    switch (toupper((unsigned char)*end)) {
    case 'K': d *= 1024; break;
    case 'M': d *= 1024 * 1024; break;
    case 'G': d *= 1024.0 * 1024 * 1024; break;
    default: break;
    }
    return (long)d;
}

static time_t parse_relative(const char *v)
{
    char *end;
    long n = strtol(v, &end, 10);
    if (end == v || n < 0) return (time_t)-1;
    long days;
    switch (tolower((unsigned char)*end)) {
    case 0:
    case 'd': days = n; break;
    case 'w': days = n * 7; break;
    case 'm': days = n * 30; break;
    case 'y': days = n * 365; break;
    case 'h': return time(NULL) - n * 3600;
    default: return (time_t)-1;
    }
    return day_start(time(NULL)) - days * 86400;
}

static char *quoted(const char *s)
{
    return imap_quote(s);
}

static char *bin(const char *fmt, const char *v)
{
    char *q = quoted(v);
    char *r = xasprintf(fmt, q);
    free(q);
    return r;
}

static char *compile_term(parser *p, token *t)
{
    search_query *q = p->q;
    const char *k = t->key, *v = t->val;
    if (!k) {
        if (!str_empty(v)) sl_push(&q->terms, v);
        return bin("TEXT %s", v);
    }
    if (!strcmp(k, "from")) { sl_push(&q->terms, v); return bin("FROM %s", v); }
    if (!strcmp(k, "to")) return bin("TO %s", v);
    if (!strcmp(k, "cc")) return bin("CC %s", v);
    if (!strcmp(k, "bcc")) return bin("BCC %s", v);
    if (!strcmp(k, "subject")) { sl_push(&q->terms, v); return bin("SUBJECT %s", v); }
    if (!strcmp(k, "body")) { sl_push(&q->terms, v); return bin("BODY %s", v); }
    if (!strcmp(k, "text")) { sl_push(&q->terms, v); return bin("TEXT %s", v); }
    if (!strcmp(k, "list")) return bin("HEADER List-Id %s", v);
    if (!strcmp(k, "filename")) return bin("BODY %s", v);
    if (!strcmp(k, "deliveredto") || !strcmp(k, "delivered_to"))
        return bin("HEADER Delivered-To %s", v);
    if (!strcmp(k, "msgid") || !strcmp(k, "rfc822msgid"))
        return bin("HEADER Message-ID %s", v);
    if (!strcmp(k, "header")) {
        /* header:Name=value */
        const char *eq = strchr(v, '=');
        if (!eq) return bin("HEADER %s \"\"", v);
        char *name = xstrndup(v, (size_t)(eq - v));
        char *qn = quoted(name), *qv = quoted(eq + 1);
        char *r = xasprintf("HEADER %s %s", qn, qv);
        free(name); free(qn); free(qv);
        return r;
    }
    if (!strcmp(k, "is")) {
        static const struct { const char *n, *k; } m[] = {
            {"unread", "UNSEEN"}, {"read", "SEEN"}, {"seen", "SEEN"}, {"new", "UNSEEN"},
            {"starred", "FLAGGED"}, {"flagged", "FLAGGED"}, {"important", "FLAGGED"},
            {"answered", "ANSWERED"}, {"replied", "ANSWERED"}, {"draft", "DRAFT"},
            {"deleted", "DELETED"}, {"unstarred", "UNFLAGGED"}, {"unflagged", "UNFLAGGED"},
            {"unanswered", "UNANSWERED"}, {"recent", "RECENT"},
            {"forwarded", "KEYWORD $Forwarded"}};
        for (size_t i = 0; i < ARRAY_LEN(m); i++)
            if (str_ieq(v, m[i].n)) return xstrdup(m[i].k);
        q->error = xasprintf("unknown is:%s", v);
        p->err = 1;
        return NULL;
    }
    if (!strcmp(k, "has")) {
        if (str_ieq(v, "attachment") || str_ieq(v, "attachments"))
            return xstrdup("OR HEADER Content-Type \"multipart/mixed\" "
                           "HEADER Content-Type \"application/\"");
        if (str_ieq(v, "invite") || str_ieq(v, "calendar"))
            return xstrdup("OR HEADER Content-Type \"text/calendar\" BODY \"VCALENDAR\"");
        if (str_ieq(v, "pdf")) return xstrdup("BODY \"application/pdf\"");
        if (str_ieq(v, "image") || str_ieq(v, "images")) return xstrdup("BODY \"image/\"");
        if (str_ieq(v, "star") || str_ieq(v, "flag")) return xstrdup("FLAGGED");
        q->error = xasprintf("unknown has:%s", v);
        p->err = 1;
        return NULL;
    }
    if (!strcmp(k, "after") || !strcmp(k, "since") || !strcmp(k, "before") ||
        !strcmp(k, "until") || !strcmp(k, "on") || !strcmp(k, "date")) {
        time_t d = cal_parse_date(v, time(NULL));
        if (d == (time_t)-1) {
            /* Gmail also accepts YYYY/MM/DD */
            char *v2 = str_subst(v, "/", "-");
            d = cal_parse_date(v2, time(NULL));
            free(v2);
        }
        if (d == (time_t)-1) {
            q->error = xasprintf("bad date '%s'", v);
            p->err = 1;
            return NULL;
        }
        char *ds = imap_date(d);
        const char *op = (!strcmp(k, "after") || !strcmp(k, "since")) ? "SINCE"
                         : (!strcmp(k, "on") || !strcmp(k, "date")) ? "ON" : "BEFORE";
        char *r = xasprintf("%s %s", op, ds);
        free(ds);
        return r;
    }
    if (!strcmp(k, "newer_than") || !strcmp(k, "older_than") || !strcmp(k, "newer") ||
        !strcmp(k, "older")) {
        time_t d = parse_relative(v);
        if (d == (time_t)-1) {
            q->error = xasprintf("bad interval '%s' (use e.g. 3d, 2w, 1m, 1y)", v);
            p->err = 1;
            return NULL;
        }
        char *ds = imap_date(d);
        char *r = xasprintf("%s %s", k[0] == 'n' ? "SINCE" : "BEFORE", ds);
        free(ds);
        return r;
    }
    if (!strcmp(k, "larger") || !strcmp(k, "size") || !strcmp(k, "smaller")) {
        long n = parse_size(v);
        if (n < 0) {
            q->error = xasprintf("bad size '%s'", v);
            p->err = 1;
            return NULL;
        }
        return xasprintf("%s %ld", k[0] == 's' && k[1] == 'm' ? "SMALLER" : "LARGER", n);
    }
    if (!strcmp(k, "in") || !strcmp(k, "folder") || !strcmp(k, "label")) {
        if (str_ieq(v, "anywhere") || str_ieq(v, "all") || str_ieq(v, "*")) q->all_folders = 1;
        else str_replace(&q->folder, v);
        return xstrdup(""); /* scope only */
    }
    /* unknown key: treat "key:value" as text */
    char *full = xasprintf("%s:%s", k, v);
    char *r = bin("TEXT %s", full);
    free(full);
    return r;
}

static char *parse_expr(parser *p, int stop_at_rp);

/* wrap a multi-key conjunction in parentheses so it acts as one key */
static char *group(char *s)
{
    if (!s || !*s) return s;
    char *r = xasprintf("(%s)", s);
    free(s);
    return r;
}

static char *parse_unary(parser *p)
{
    token *t = &p->t[p->pos];
    if (t->type == T_NOT) {
        p->pos++;
        char *u = parse_unary(p);
        if (!u || !*u) return u;
        char *r = xasprintf("NOT %s", u);
        free(u);
        return r;
    }
    if (t->type == T_LP) {
        p->pos++;
        char *e = parse_expr(p, 1);
        if (p->t[p->pos].type == T_RP) p->pos++;
        return group(e);
    }
    if (t->type == T_WORD) {
        p->pos++;
        char *r = compile_term(p, t);
        /* some compiled terms are several keys (e.g. OR ...), keep atomic */
        return r;
    }
    p->pos++;
    return xstrdup("");
}

static char *parse_or(parser *p)
{
    char *l = parse_unary(p);
    while (!p->err && p->t[p->pos].type == T_OR) {
        p->pos++;
        char *r = parse_unary(p);
        if (!r || !*r) { free(r); continue; }
        if (!l || !*l) { free(l); l = r; continue; }
        char *n = xasprintf("OR %s %s", l, r);
        free(l);
        free(r);
        l = n;
    }
    return l;
}

static char *parse_expr(parser *p, int stop_at_rp)
{
    strbuf b;
    sb_init(&b);
    int count = 0;
    while (!p->err && p->t[p->pos].type != T_END &&
           !(stop_at_rp && p->t[p->pos].type == T_RP)) {
        if (p->t[p->pos].type == T_RP) { p->pos++; continue; }
        char *s = parse_or(p);
        if (s && *s) {
            if (b.len) sb_addc(&b, ' ');
            sb_add(&b, s);
            count++;
        }
        free(s);
    }
    (void)count;
    return sb_steal(&b);
}

int search_parse(const char *qs, search_query *q)
{
    memset(q, 0, sizeof(*q));
    parser p = {0};
    p.q = q;
    tokenize(&p, qs ? qs : "");
    char *crit = parse_expr(&p, 0);

    /* gmail raw query without in: scope terms */
    strbuf g;
    sb_init(&g);
    for (size_t i = 0; i < p.n; i++) {
        token *t = &p.t[i];
        if (t->type == T_END) break;
        if (g.len) sb_addc(&g, ' ');
        switch (t->type) {
        case T_LP: sb_addc(&g, '('); break;
        case T_RP: sb_addc(&g, ')'); break;
        case T_OR: sb_add(&g, "OR"); break;
        case T_NOT: sb_addc(&g, '-'); break;
        default:
            if (t->key && (!strcmp(t->key, "in") || !strcmp(t->key, "folder"))) break;
            if (t->key) sb_printf(&g, "%s:", t->key);
            if (t->quoted) sb_printf(&g, "\"%s\"", t->val);
            else sb_add(&g, t->val);
        }
    }
    q->gmail_raw = sb_steal(&g);
    str_trim(q->gmail_raw);

    for (size_t i = 0; i < p.n; i++) {
        free(p.t[i].key);
        free(p.t[i].val);
    }
    free(p.t);
    if (p.err) {
        free(crit);
        return -1;
    }
    str_trim(crit);
    if (!*crit) {
        free(crit);
        crit = xstrdup("ALL");
    }
    q->criteria = crit;
    return 0;
}

void search_query_free(search_query *q)
{
    free(q->criteria);
    free(q->gmail_raw);
    free(q->folder);
    free(q->error);
    sl_free(&q->terms);
    memset(q, 0, sizeof(*q));
}
