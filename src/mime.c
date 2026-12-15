/* mime.c - MIME message parsing, rendering and composition
 *
 * Parsing never modifies the input and never trusts it: all scanning is
 * bounds-checked against the raw buffer length, multipart nesting is
 * limited to MAX_DEPTH and malformed structures degrade to leaf parts.
 *
 * message/rfc822 (and message/global) parts with an identity transfer
 * encoding are parsed eagerly: the embedded message becomes the single
 * child of the message/rfc822 part (child[0]->hdr are the inner message
 * headers), so mime_walk() descends into forwarded messages. The `msg`
 * field of mime_part is always NULL.
 */
#include "config.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "mime.h"
#include "html.h"
#include "util.h"

#define MAX_DEPTH 20
#define MAX_PARTS 10000   /* per message, protects against part bombs */

/* ======================================================================
 * small helpers
 * ==================================================================== */

static int is_ws(int c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* trimmed, lowercase copy of s[0..n) */
static char *dup_trim_lower(const char *s, size_t n)
{
    while (n && is_ws((unsigned char)*s)) { s++; n--; }
    while (n && is_ws((unsigned char)s[n - 1])) n--;
    char *r = xstrndup(s, n);
    return str_lower(r);
}

/* copy of s with RFC 822 comments removed (quotes respected) */
static char *strip_comments(const char *s)
{
    strbuf b;
    sb_init(&b);
    int depth = 0, inq = 0;
    for (const char *p = s; *p; p++) {
        if (inq) {
            sb_addc(&b, *p);
            if (*p == '\\' && p[1]) sb_addc(&b, *++p);
            else if (*p == '"') inq = 0;
        } else if (depth) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '(') depth++;
            else if (*p == ')') depth--;
        } else if (*p == '(') {
            depth = 1;
        } else {
            if (*p == '"') inq = 1;
            sb_addc(&b, *p);
        }
    }
    return sb_steal(&b);
}

static void u8_put(strbuf *b, unsigned long cp)
{
    if (cp == 0 || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
    char o[4];
    if (cp < 0x80) {
        sb_addc(b, (char)cp);
    } else if (cp < 0x800) {
        o[0] = (char)(0xc0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3f));
        sb_addn(b, o, 2);
    } else if (cp < 0x10000) {
        o[0] = (char)(0xe0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        o[2] = (char)(0x80 | (cp & 0x3f));
        sb_addn(b, o, 3);
    } else {
        o[0] = (char)(0xf0 | (cp >> 18));
        o[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
        o[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
        o[3] = (char)(0x80 | (cp & 0x3f));
        sb_addn(b, o, 4);
    }
}

static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* normalise CRLF and lone CR to LF, in place; returns new length */
static size_t norm_newlines(char *s, size_t len)
{
    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\r') {
            s[w++] = '\n';
            if (i + 1 < len && s[i + 1] == '\n') i++;
        } else {
            s[w++] = s[i];
        }
    }
    s[w] = 0;
    return w;
}

/* ======================================================================
 * header parameters (RFC 2045, RFC 2231, RFC 2047 in quoted values)
 * ==================================================================== */

#define MAX_SEGS 64

typedef struct {
    char *val[MAX_SEGS];
    int enc[MAX_SEGS];
    int nmax; /* highest index + 1 */
} param_segs;

static void pct_decode(strbuf *b, const char *s)
{
    for (const char *p = s; *p; p++) {
        if (*p == '%' && hexv((unsigned char)p[1]) >= 0 && hexv((unsigned char)p[2]) >= 0) {
            sb_addc(b, (char)(hexv((unsigned char)p[1]) * 16 + hexv((unsigned char)p[2])));
            p += 2;
        } else {
            sb_addc(b, *p);
        }
    }
}

/* split charset'lang'value; returns pointer to value part, fills cs */
static const char *ext_split(const char *v, char *cs, size_t csz)
{
    cs[0] = 0;
    const char *q1 = strchr(v, '\'');
    if (!q1) return v;
    const char *q2 = strchr(q1 + 1, '\'');
    if (!q2) return v;
    size_t n = (size_t)(q1 - v);
    if (n >= csz) n = csz - 1;
    memcpy(cs, v, n);
    cs[n] = 0;
    return q2 + 1;
}

static char *decode_plain_value(const char *v)
{
    if (strstr(v, "=?")) return rfc2047_decode(v);
    return charset_to_utf8(v, strlen(v), NULL);
}

char *mime_param(const char *value, const char *param)
{
    if (!value || !param || !*param) return NULL;
    size_t plen = strlen(param);
    const char *p = value;
    char *plain = NULL, *ext = NULL;
    param_segs segs;
    memset(&segs, 0, sizeof(segs));

    /* skip the leading value (e.g. "text/plain") unless it is a parameter */
    {
        const char *q = p;
        int inq = 0, has_eq = 0;
        while (*q && (inq || *q != ';')) {
            if (inq && *q == '\\' && q[1]) q++;
            else if (*q == '"') inq = !inq;
            else if (!inq && *q == '=') has_eq = 1;
            q++;
        }
        if (!has_eq) p = *q ? q + 1 : q;
    }

    while (*p) {
        /* skip whitespace, separators and comments */
        while (*p && (is_ws((unsigned char)*p) || *p == ';')) p++;
        if (*p == '(') {
            int d = 0;
            while (*p) {
                if (*p == '\\' && p[1]) p++;
                else if (*p == '(') d++;
                else if (*p == ')' && --d == 0) { p++; break; }
                p++;
            }
            continue;
        }
        if (!*p) break;
        const char *ns = p;
        while (*p && *p != '=' && *p != ';' && !is_ws((unsigned char)*p)) p++;
        size_t nl = (size_t)(p - ns);
        while (*p && is_ws((unsigned char)*p)) p++;
        if (*p != '=') {
            /* attribute without value: skip */
            while (*p && *p != ';') p++;
            continue;
        }
        p++;
        while (*p && is_ws((unsigned char)*p)) p++;
        char *val;
        if (*p == '"') {
            strbuf b;
            sb_init(&b);
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p++;
                sb_addc(&b, *p++);
            }
            if (*p == '"') p++;
            /* skip junk up to the next separator */
            while (*p && *p != ';') p++;
            val = sb_steal(&b);
        } else {
            const char *vs = p;
            while (*p && *p != ';') p++;
            size_t vl = (size_t)(p - vs);
            while (vl && is_ws((unsigned char)vs[vl - 1])) vl--;
            /* trailing comment: "us-ascii (Plain text)" */
            if (vl && vs[vl - 1] == ')') {
                for (size_t k = vl; k-- > 1;) {
                    if (vs[k] == '(' && is_ws((unsigned char)vs[k - 1])) {
                        vl = k;
                        while (vl && is_ws((unsigned char)vs[vl - 1])) vl--;
                        break;
                    }
                }
            }
            val = xstrndup(vs, vl);
        }

        /* classify the attribute name */
        if (nl == plen && strncasecmp(ns, param, plen) == 0) {
            if (!plain) plain = val;
            else free(val);
        } else if (nl > plen && strncasecmp(ns, param, plen) == 0 && ns[plen] == '*') {
            const char *r = ns + plen + 1;
            size_t rl = nl - plen - 1;
            if (rl == 0) {
                if (!ext) ext = val;
                else free(val);
            } else if (isdigit((unsigned char)*r)) {
                int idx = 0;
                size_t k = 0;
                while (k < rl && isdigit((unsigned char)r[k]) && idx < 1000) idx = idx * 10 + (r[k++] - '0');
                int enc = (k < rl && r[k] == '*');
                if (k + (size_t)enc == rl && idx < MAX_SEGS && !segs.val[idx]) {
                    segs.val[idx] = val;
                    segs.enc[idx] = enc;
                    if (idx + 1 > segs.nmax) segs.nmax = idx + 1;
                } else {
                    free(val);
                }
            } else {
                free(val);
            }
        } else {
            free(val);
        }
    }

    char *res = NULL;
    if (ext) {
        char cs[64];
        const char *v = ext_split(ext, cs, sizeof(cs));
        strbuf b;
        sb_init(&b);
        pct_decode(&b, v);
        res = charset_to_utf8(b.s ? b.s : "", b.len, cs[0] ? cs : NULL);
        sb_free(&b);
    } else if (segs.nmax > 0 && segs.val[0]) {
        char cs[64] = "";
        strbuf b;
        sb_init(&b);
        int any_enc = 0;
        for (int i = 0; i < segs.nmax; i++) {
            if (!segs.val[i]) break; /* gap: stop at missing segment */
            const char *v = segs.val[i];
            if (segs.enc[i]) {
                any_enc = 1;
                if (i == 0) v = ext_split(v, cs, sizeof(cs));
                pct_decode(&b, v);
            } else {
                sb_add(&b, v);
            }
        }
        if (any_enc) {
            res = charset_to_utf8(b.s ? b.s : "", b.len, cs[0] ? cs : NULL);
        } else {
            res = decode_plain_value(b.s ? b.s : "");
        }
        sb_free(&b);
    } else if (plain) {
        res = decode_plain_value(plain);
    }
    free(plain);
    free(ext);
    for (int i = 0; i < MAX_SEGS; i++) free(segs.val[i]);
    return res;
}

/* ======================================================================
 * parsing
 * ==================================================================== */

typedef struct {
    mime_msg *m;
    size_t nparts;
} parse_ctx;

static void hdr_add(mime_part *p, size_t *cap, const char *name, size_t nl, strbuf *val)
{
    if (p->nhdr == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        p->hdr = xrealloc(p->hdr, *cap * sizeof(*p->hdr));
    }
    p->hdr[p->nhdr].name = xstrndup(name, nl);
    /* trim value */
    char *v = sb_steal(val);
    char *s = v;
    while (*s == ' ' || *s == '\t') s++;
    size_t l = strlen(s);
    while (l && is_ws((unsigned char)s[l - 1])) l--;
    p->hdr[p->nhdr].value = xstrndup(s, l);
    free(v);
    p->nhdr++;
}

/* parse a header block at s[0..len). Returns the offset of the body. */
static size_t parse_headers(mime_part *p, const char *s, size_t len, int allow_from)
{
    size_t pos = 0, cap = 0;
    const char *cur_name = NULL;
    size_t cur_nl = 0;
    strbuf val;
    sb_init(&val);
    int first = 1;

    while (pos < len) {
        const char *line = s + pos;
        const char *nlp = memchr(line, '\n', len - pos);
        size_t ll = nlp ? (size_t)(nlp - line) : len - pos;
        size_t next = pos + ll + (nlp ? 1 : 0);
        size_t cl = ll;
        if (cl && line[cl - 1] == '\r') cl--;

        if (cl == 0) { /* blank line: end of headers */
            pos = next;
            break;
        }
        if (first && allow_from && cl >= 5 && memcmp(line, "From ", 5) == 0) {
            pos = next; /* mbox separator */
            first = 0;
            continue;
        }
        first = 0;
        if ((line[0] == ' ' || line[0] == '\t')) {
            if (cur_name) {
                sb_addn(&val, line, cl); /* unfold: drop the CRLF only */
                pos = next;
                continue;
            }
            /* leading continuation without a header: ignore the line */
            pos = next;
            continue;
        }
        /* header field name: printable ASCII except ':' (allow ws before ':') */
        size_t k = 0;
        while (k < cl && line[k] != ':' && (unsigned char)line[k] > 32 && (unsigned char)line[k] < 127) k++;
        size_t nl = k;
        while (k < cl && (line[k] == ' ' || line[k] == '\t')) k++;
        if (nl == 0 || k >= cl || line[k] != ':') {
            /* not a header: body starts here (missing blank line) */
            break;
        }
        if (cur_name) hdr_add(p, &cap, cur_name, cur_nl, &val);
        sb_clear(&val);
        cur_name = line;
        cur_nl = nl;
        sb_addn(&val, line + k + 1, cl - k - 1);
        pos = next;
    }
    if (cur_name) hdr_add(p, &cap, cur_name, cur_nl, &val);
    sb_free(&val);
    return pos;
}

const char *mime_part_header(const mime_part *p, const char *name)
{
    if (!p || !name) return NULL;
    for (size_t i = 0; i < p->nhdr; i++)
        if (strcasecmp(p->hdr[i].name, name) == 0) return p->hdr[i].value;
    return NULL;
}

const char *mime_header(const mime_msg *m, const char *name)
{
    return m ? mime_part_header(m->root, name) : NULL;
}

char *mime_header_decoded(const mime_msg *m, const char *name)
{
    const char *v = mime_header(m, name);
    if (!v) return xstrdup("");
    return rfc2047_decode(v);
}

/* the first token of a header value without comments, lowercased */
static char *header_token(const char *v)
{
    char *c = strip_comments(v);
    char *semi = strchr(c, ';');
    size_t n = semi ? (size_t)(semi - c) : strlen(c);
    char *r = dup_trim_lower(c, n);
    free(c);
    /* strip stray quotes */
    size_t l = strlen(r);
    if (l >= 2 && r[0] == '"' && r[l - 1] == '"') {
        memmove(r, r + 1, l - 2);
        r[l - 2] = 0;
    }
    return r;
}

static int valid_mime_type(const char *t)
{
    const char *sl = strchr(t, '/');
    if (!sl || sl == t || !sl[1]) return 0;
    for (const char *p = t; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 32 || c >= 127 || strchr("()<>@,;:\\\"[]?=", c)) return 0;
        if (c == '/' && p != sl) return 0;
    }
    return 1;
}

static int is_multipart(const mime_part *p) { return p->type && strncmp(p->type, "multipart/", 10) == 0; }
static int is_message(const mime_part *p)
{
    return p->type && (strcmp(p->type, "message/rfc822") == 0 || strcmp(p->type, "message/global") == 0);
}

static mime_part *parse_entity(parse_ctx *cx, const char *s, size_t len, mime_part *parent,
                               int depth, int digest_default);

static void add_child(mime_part *p, size_t *cap, mime_part *c)
{
    if (p->nchild == *cap) {
        *cap = *cap ? *cap * 2 : 4;
        p->child = xrealloc(p->child, *cap * sizeof(*p->child));
    }
    p->child[p->nchild++] = c;
}

/* does the line at s[0..ll) (no EOL) match "--boundary" (+ws) or "--boundary--"?
 * returns 0 no, 1 delimiter, 2 close delimiter */
static int boundary_line(const char *s, size_t ll, const char *b, size_t bl)
{
    if (ll < bl + 2 || s[0] != '-' || s[1] != '-' || memcmp(s + 2, b, bl) != 0) return 0;
    size_t k = bl + 2;
    int close = 0;
    if (k + 2 <= ll && s[k] == '-' && s[k + 1] == '-') {
        close = 1;
        k += 2;
    }
    for (; k < ll; k++)
        if (s[k] != ' ' && s[k] != '\t' && s[k] != '\r') return 0;
    return close ? 2 : 1;
}

static void parse_multipart(parse_ctx *cx, mime_part *p, int depth)
{
    const char *s = p->body;
    size_t len = p->body_len;
    const char *b = p->boundary;
    size_t bl = strlen(b);
    size_t cap = 0;
    int digest = strcmp(p->type, "multipart/digest") == 0;

    size_t pos = 0;
    ssize_t part_start = -1; /* offset of current part content */
    while (pos < len) {
        const char *line = s + pos;
        const char *nlp = memchr(line, '\n', len - pos);
        size_t ll = nlp ? (size_t)(nlp - line) : len - pos;
        size_t next = pos + ll + (nlp ? 1 : 0);
        int bt = 0;
        if (ll >= bl + 2 && line[0] == '-') bt = boundary_line(line, ll, b, bl);
        if (bt) {
            if (part_start >= 0) {
                /* the line break before the delimiter belongs to it */
                size_t end = pos;
                if (end > (size_t)part_start && s[end - 1] == '\n') end--;
                if (end > (size_t)part_start && s[end - 1] == '\r') end--;
                if (cx->nparts < MAX_PARTS)
                    add_child(p, &cap, parse_entity(cx, s + part_start, end - (size_t)part_start,
                                                    p, depth + 1, digest));
            }
            if (bt == 2) {
                part_start = -1;
                break; /* epilogue follows */
            }
            part_start = (ssize_t)next;
        }
        pos = next;
    }
    if (part_start >= 0 && (size_t)part_start < len && cx->nparts < MAX_PARTS) {
        /* missing close delimiter: last part runs to the end */
        add_child(p, &cap, parse_entity(cx, s + part_start, len - (size_t)part_start, p,
                                        depth + 1, digest));
    }
}

static mime_part *parse_entity(parse_ctx *cx, const char *s, size_t len, mime_part *parent,
                               int depth, int digest_default)
{
    mime_part *p = xcalloc(1, sizeof(*p));
    cx->nparts++;
    p->parent = parent;
    size_t boff = parse_headers(p, s, len, parent == NULL);
    p->body = s + boff;
    p->body_len = len - boff;

    const char *ct = mime_part_header(p, "Content-Type");
    if (ct) {
        char *t = header_token(ct);
        if (valid_mime_type(t)) {
            p->type = t;
        } else {
            free(t);
            /* "text" alone or garbage */
        }
        p->charset = mime_param(ct, "charset");
        if (p->charset) {
            str_trim(p->charset);
            if (!*p->charset) {
                free(p->charset);
                p->charset = NULL;
            }
        }
        p->method = mime_param(ct, "method");
        if (p->method) str_trim(p->method);
    }
    if (!p->type) p->type = xstrdup(digest_default ? "message/rfc822" : "text/plain");

    const char *cte = mime_part_header(p, "Content-Transfer-Encoding");
    p->encoding = cte ? header_token(cte) : xstrdup("7bit");
    if (!*p->encoding) str_replace(&p->encoding, "7bit");

    const char *cd = mime_part_header(p, "Content-Disposition");
    if (cd) {
        p->disposition = header_token(cd);
        if (!*p->disposition) {
            free(p->disposition);
            p->disposition = NULL;
        }
        p->filename = mime_param(cd, "filename");
    }
    if ((!p->filename || !*p->filename) && ct) {
        free(p->filename);
        p->filename = mime_param(ct, "name");
    }
    if (p->filename) {
        str_trim(p->filename);
        if (!*p->filename) {
            free(p->filename);
            p->filename = NULL;
        }
    }
    const char *cid = mime_part_header(p, "Content-ID");
    if (cid) {
        char *c = strip_comments(cid);
        char *q = str_trim(c);
        if (*q == '<') q++;
        size_t l = strlen(q);
        if (l && q[l - 1] == '>') q[--l] = 0;
        if (*q) p->content_id = xstrdup(q);
        free(c);
    }

    int identity = strcmp(p->encoding, "7bit") == 0 || strcmp(p->encoding, "8bit") == 0 ||
                   strcmp(p->encoding, "binary") == 0;
    if (is_multipart(p) && ct) {
        p->boundary = mime_param(ct, "boundary");
        if (p->boundary && *p->boundary && strlen(p->boundary) <= 200 && depth < MAX_DEPTH) {
            parse_multipart(cx, p, depth);
        }
        if (p->nchild == 0) {
            /* broken multipart: show it as text */
            str_replace(&p->type, "text/plain");
        }
    } else if (is_message(p) && identity && depth < MAX_DEPTH && p->body_len > 0 &&
               cx->nparts < MAX_PARTS) {
        size_t cap = 0;
        add_child(p, &cap, parse_entity(cx, p->body, p->body_len, p, depth + 1, 0));
    }
    return p;
}

mime_msg *mime_parse(const char *raw, size_t len)
{
    mime_msg *m = xcalloc(1, sizeof(*m));
    m->raw = xmalloc(len + 1);
    if (len) memcpy(m->raw, raw, len);
    m->raw[len] = 0;
    m->len = len;
    parse_ctx cx = {m, 0};
    m->root = parse_entity(&cx, m->raw, len, NULL, 0, 0);
    return m;
}

static void part_free(mime_part *p)
{
    if (!p) return;
    for (size_t i = 0; i < p->nhdr; i++) {
        free(p->hdr[i].name);
        free(p->hdr[i].value);
    }
    free(p->hdr);
    free(p->type);
    free(p->charset);
    free(p->boundary);
    free(p->encoding);
    free(p->disposition);
    free(p->filename);
    free(p->content_id);
    free(p->method);
    for (size_t i = 0; i < p->nchild; i++) part_free(p->child[i]);
    free(p->child);
    if (p->msg) mime_free(p->msg);
    free(p);
}

void mime_free(mime_msg *m)
{
    if (!m) return;
    part_free(m->root);
    free(m->raw);
    free(m);
}

/* ======================================================================
 * decoding
 * ==================================================================== */

unsigned char *mime_part_decode(const mime_part *p, size_t *len)
{
    size_t n = 0;
    unsigned char *r;
    if (!p || !p->body) {
        r = xmalloc(1);
        r[0] = 0;
    } else if (p->encoding && strcmp(p->encoding, "base64") == 0) {
        r = base64_decode(p->body, p->body_len, &n);
    } else if (p->encoding && strcmp(p->encoding, "quoted-printable") == 0) {
        r = (unsigned char *)qp_decode(p->body, p->body_len, &n, 0);
    } else {
        n = p->body_len;
        r = xmalloc(n + 1);
        memcpy(r, p->body, n);
        r[n] = 0;
    }
    if (len) *len = n;
    return r;
}

/* look for <meta charset=...> / http-equiv content charset in html */
static char *html_sniff_charset(const char *s, size_t len)
{
    size_t lim = len < 4096 ? len : 4096;
    char *head = xstrndup(s, lim);
    char *res = NULL;
    const char *p = head;
    while ((p = str_istr(p, "charset")) != NULL) {
        const char *q = p + 7;
        while (*q == ' ') q++;
        if (*q != '=') {
            p = q;
            continue;
        }
        q++;
        while (*q == ' ' || *q == '"' || *q == '\'') q++;
        const char *e = q;
        while (*e && (isalnum((unsigned char)*e) || *e == '-' || *e == '_' || *e == ':' || *e == '.')) e++;
        if (e > q && e - q < 40) res = xstrndup(q, (size_t)(e - q));
        break;
    }
    free(head);
    return res;
}

char *mime_part_text(const mime_part *p)
{
    size_t n;
    unsigned char *d = mime_part_decode(p, &n);
    char *sniff = NULL;
    const char *cs = p ? p->charset : NULL;
    if (!cs && p && p->type && strcmp(p->type, "text/html") == 0)
        cs = sniff = html_sniff_charset((const char *)d, n);
    char *u = charset_to_utf8((const char *)d, n, cs);
    free(d);
    free(sniff);
    norm_newlines(u, strlen(u));
    return u;
}

/* ======================================================================
 * structure helpers
 * ==================================================================== */

static int walk_rec(mime_part *p, mime_walk_cb cb, void *ud)
{
    if (!p) return 0;
    if (cb(p, ud)) return 1;
    for (size_t i = 0; i < p->nchild; i++)
        if (walk_rec(p->child[i], cb, ud)) return 1;
    return 0;
}

void mime_walk(mime_part *p, mime_walk_cb cb, void *ud)
{
    walk_rec(p, cb, ud);
}

static int is_attachment(const mime_part *p)
{
    return p->disposition && strcmp(p->disposition, "attachment") == 0;
}

static int is_text_body_type(const char *t)
{
    return strcmp(t, "text/plain") == 0 || strcmp(t, "text/html") == 0;
}

static mime_part *choose_body(mime_part *p, int prefer_html, int top, int depth)
{
    if (!p || depth > MAX_DEPTH + 2) return NULL;
    if (!top && is_attachment(p)) return NULL;
    if (p->nchild == 0) {
        if (is_multipart(p)) return NULL;
        return is_text_body_type(p->type) ? p : NULL;
    }
    if (is_message(p)) return choose_body(p->child[0], prefer_html, 0, depth + 1);
    if (strcmp(p->type, "multipart/alternative") == 0) {
        mime_part *plain = NULL, *html = NULL, *any = NULL;
        for (size_t i = 0; i < p->nchild; i++) {
            mime_part *c = choose_body(p->child[i], prefer_html, 0, depth + 1);
            if (!c) continue;
            if (!any) any = c;
            if (strcmp(c->type, "text/plain") == 0) {
                if (!plain) plain = c;
            } else if (strcmp(c->type, "text/html") == 0) {
                html = c; /* last (richest) html alternative */
            }
        }
        if (prefer_html) return html ? html : plain ? plain : any;
        return plain ? plain : html ? html : any;
    }
    if (strcmp(p->type, "multipart/related") == 0) {
        const char *ct = mime_part_header(p, "Content-Type");
        char *start = ct ? mime_param(ct, "start") : NULL;
        mime_part *root = NULL;
        if (start) {
            char *s = str_trim(start);
            if (*s == '<') s++;
            size_t l = strlen(s);
            if (l && s[l - 1] == '>') s[l - 1] = 0;
            for (size_t i = 0; i < p->nchild; i++)
                if (p->child[i]->content_id && strcmp(p->child[i]->content_id, s) == 0)
                    root = p->child[i];
            free(start);
        }
        if (root) {
            mime_part *c = choose_body(root, prefer_html, 0, depth + 1);
            if (c) return c;
        }
        for (size_t i = 0; i < p->nchild; i++) {
            mime_part *c = choose_body(p->child[i], prefer_html, 0, depth + 1);
            if (c) return c;
        }
        return NULL;
    }
    if (strcmp(p->type, "multipart/encrypted") == 0) return NULL;
    /* mixed, signed, report, digest, unknown multipart: first suitable */
    for (size_t i = 0; i < p->nchild; i++) {
        mime_part *c = choose_body(p->child[i], prefer_html, 0, depth + 1);
        if (c) return c;
    }
    return NULL;
}

mime_part *mime_body_part(mime_msg *m, int prefer_html)
{
    if (!m || !m->root) return NULL;
    return choose_body(m->root, prefer_html, 1, 0);
}

static int find_cal_cb(mime_part *p, void *ud)
{
    if (p->nchild == 0 &&
        (strcmp(p->type, "text/calendar") == 0 || strcmp(p->type, "application/ics") == 0 ||
         (strcmp(p->type, "application/octet-stream") == 0 && p->filename &&
          strlen(p->filename) > 4 && strcasecmp(p->filename + strlen(p->filename) - 4, ".ics") == 0))) {
        *(mime_part **)ud = p;
        return 1;
    }
    return 0;
}

mime_part *mime_calendar_part(mime_msg *m)
{
    mime_part *r = NULL;
    if (m && m->root) mime_walk(m->root, find_cal_cb, &r);
    return r;
}

static int is_ancestor(const mime_part *a, const mime_part *p)
{
    for (; p; p = p->parent)
        if (p == a) return 1;
    return 0;
}

/* Further inline text of the message after the displayed body: the later
 * siblings of the body (and of each of its ancestors) inside a
 * multipart/mixed, such as the second text part of an Apple Mail message
 * (text, image, text) or a mailing list footer. These are shown after the
 * body rather than listed as attachments. */
static int extra_candidate(const mime_part *p)
{
    return !is_attachment(p) && !p->filename;
}

static size_t extra_roots(const mime_part *body, const mime_part ***out)
{
    const mime_part **v = NULL;
    size_t n = 0;
    for (const mime_part *q = body; q && q->parent; q = q->parent) {
        const mime_part *par = q->parent;
        if (!par->type || strcmp(par->type, "multipart/mixed") != 0) continue;
        size_t k = 0;
        while (k < par->nchild && par->child[k] != q) k++;
        for (k++; k < par->nchild; k++) {
            if (!extra_candidate(par->child[k])) continue;
            v = xrealloc(v, (n + 1) * sizeof(*v));
            v[n++] = par->child[k];
        }
    }
    *out = v;
    return n;
}

/* the text parts to show for one extra root, in order */
static void extra_texts(mime_part *p, int prefer_html, int depth, mime_part ***v, size_t *n)
{
    if (!p || depth > MAX_DEPTH || !extra_candidate(p) || is_message(p)) return;
    if (p->nchild == 0) {
        if (!is_multipart(p) && is_text_body_type(p->type)) {
            *v = xrealloc(*v, (*n + 1) * sizeof(**v));
            (*v)[(*n)++] = p;
        }
        return;
    }
    if (strcmp(p->type, "multipart/alternative") == 0 || strcmp(p->type, "multipart/related") == 0) {
        mime_part *c = choose_body(p, prefer_html, 0, depth);
        if (c) {
            *v = xrealloc(*v, (*n + 1) * sizeof(**v));
            (*v)[(*n)++] = c;
        }
        return;
    }
    if (strcmp(p->type, "multipart/encrypted") == 0) return;
    for (size_t i = 0; i < p->nchild; i++) extra_texts(p->child[i], prefer_html, depth + 1, v, n);
}

/* is p inside one of the extra roots, as displayed text? */
static int in_extra(const mime_part *p, const mime_part **roots, size_t nroots)
{
    if (!is_text_body_type(p->type) || is_attachment(p) || p->filename) return 0;
    for (size_t i = 0; i < nroots; i++) {
        if (!is_ancestor(roots[i], p) && roots[i] != p) continue;
        /* not when an attached message lies in between */
        for (const mime_part *q = p->parent; q && q != roots[i]; q = q->parent)
            if (is_message(q)) return 0;
        return !is_message(roots[i]);
    }
    return 0;
}

typedef struct {
    mime_part *body;
    mime_part *alt; /* body's nearest multipart/alternative ancestor */
    const mime_part **extra; /* shown after the body (extra_roots) */
    size_t nextra;
    mime_part **v;
    size_t n, cap;
} att_ctx;

static void att_collect(mime_part *p, att_ctx *a)
{
    if (p == a->body) return;
    if (is_message(p) && p->nchild) {
        /* a forwarded message is one attachment, unless we display it */
        if (!(a->body && is_ancestor(p, a->body))) goto add;
    }
    if (p->nchild) {
        for (size_t i = 0; i < p->nchild; i++) att_collect(p->child[i], a);
        return;
    }
    if (is_multipart(p)) return;
    if (a->alt && is_ancestor(a->alt, p) && is_text_body_type(p->type) && !is_attachment(p))
        return; /* other alternative of the displayed body */
    if (in_extra(p, a->extra, a->nextra)) return; /* displayed after the body */
    if (p->body_len == 0 && !p->filename) return; /* empty filler part */
add:
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 8;
        a->v = xrealloc(a->v, a->cap * sizeof(*a->v));
    }
    a->v[a->n++] = p;
}

size_t mime_attachments(mime_msg *m, mime_part *body, mime_part ***out)
{
    att_ctx a;
    memset(&a, 0, sizeof(a));
    a.body = body;
    for (mime_part *q = body ? body->parent : NULL; q; q = q->parent) {
        if (q->type && strcmp(q->type, "multipart/alternative") == 0) {
            a.alt = q;
            break;
        }
    }
    if (body) a.nextra = extra_roots(body, &a.extra);
    if (m && m->root) att_collect(m->root, &a);
    free(a.extra);
    if (out) *out = a.v;
    else free(a.v);
    return a.n;
}

const char *mime_part_name(const mime_part *p)
{
    static const struct { const char *type, *name; } map[] = {
        {"text/plain", "part.txt"}, {"text/html", "part.html"},
        {"text/calendar", "invite.ics"}, {"application/ics", "invite.ics"},
        {"text/vcard", "contact.vcf"}, {"text/x-vcard", "contact.vcf"},
        {"text/csv", "part.csv"}, {"text/markdown", "part.md"},
        {"message/rfc822", "message.eml"}, {"message/global", "message.eml"},
        {"message/delivery-status", "delivery-status.txt"},
        {"message/disposition-notification", "disposition.txt"},
        {"text/rfc822-headers", "headers.txt"},
        {"image/png", "image.png"}, {"image/jpeg", "image.jpg"}, {"image/jpg", "image.jpg"},
        {"image/gif", "image.gif"}, {"image/webp", "image.webp"}, {"image/bmp", "image.bmp"},
        {"image/svg+xml", "image.svg"}, {"image/tiff", "image.tif"},
        {"application/pdf", "document.pdf"}, {"application/zip", "archive.zip"},
        {"application/gzip", "archive.gz"}, {"application/json", "part.json"},
        {"application/xml", "part.xml"}, {"text/xml", "part.xml"},
        {"application/pgp-signature", "signature.asc"},
        {"application/pkcs7-signature", "smime.p7s"},
        {"application/x-pkcs7-signature", "smime.p7s"},
        {"application/pgp-encrypted", "pgp-encrypted.asc"},
        {"audio/mpeg", "audio.mp3"}, {"video/mp4", "video.mp4"},
        {"application/msword", "document.doc"},
    };
    if (!p) return "noname.bin";
    if (p->filename && *p->filename) return p->filename;
    if (p->type) {
        for (size_t i = 0; i < ARRAY_LEN(map); i++)
            if (strcmp(p->type, map[i].type) == 0) return map[i].name;
        if (strncmp(p->type, "text/", 5) == 0) return "part.txt";
        if (strncmp(p->type, "image/", 6) == 0) return "image.bin";
    }
    return "noname.bin";
}

/* ======================================================================
 * HTML to text
 * ==================================================================== */

static const struct { const char *name; unsigned cp; } entities[] = {
    {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''},
    {"nbsp", 0xa0}, {"ensp", 0x2002}, {"emsp", 0x2003}, {"thinsp", 0x2009},
    {"copy", 0xa9}, {"reg", 0xae}, {"trade", 0x2122}, {"hellip", 0x2026},
    {"mdash", 0x2014}, {"ndash", 0x2013}, {"lsquo", 0x2018}, {"rsquo", 0x2019},
    {"sbquo", 0x201a}, {"ldquo", 0x201c}, {"rdquo", 0x201d}, {"bdquo", 0x201e},
    {"bull", 0x2022}, {"middot", 0xb7}, {"euro", 0x20ac}, {"pound", 0xa3},
    {"yen", 0xa5}, {"cent", 0xa2}, {"sect", 0xa7}, {"para", 0xb6}, {"deg", 0xb0},
    {"plusmn", 0xb1}, {"times", 0xd7}, {"divide", 0xf7}, {"laquo", 0xab},
    {"raquo", 0xbb}, {"lsaquo", 0x2039}, {"rsaquo", 0x203a}, {"iexcl", 0xa1},
    {"iquest", 0xbf}, {"shy", 0xad}, {"zwnj", 0x200c}, {"zwj", 0x200d},
    {"rarr", 0x2192}, {"larr", 0x2190}, {"uarr", 0x2191}, {"darr", 0x2193},
    {"hearts", 0x2665}, {"star", 0x2606}, {"check", 0x2713}, {"dagger", 0x2020},
    {"frac12", 0xbd}, {"frac14", 0xbc}, {"frac34", 0xbe}, {"sup2", 0xb2},
    {"sup3", 0xb3}, {"micro", 0xb5}, {"ordf", 0xaa}, {"ordm", 0xba},
    {"Agrave", 0xc0}, {"Aacute", 0xc1}, {"Acirc", 0xc2}, {"Atilde", 0xc3},
    {"Auml", 0xc4}, {"Aring", 0xc5}, {"AElig", 0xc6}, {"Ccedil", 0xc7},
    {"Egrave", 0xc8}, {"Eacute", 0xc9}, {"Ecirc", 0xca}, {"Euml", 0xcb},
    {"Igrave", 0xcc}, {"Iacute", 0xcd}, {"Icirc", 0xce}, {"Iuml", 0xcf},
    {"Ntilde", 0xd1}, {"Ograve", 0xd2}, {"Oacute", 0xd3}, {"Ocirc", 0xd4},
    {"Otilde", 0xd5}, {"Ouml", 0xd6}, {"Oslash", 0xd8}, {"Ugrave", 0xd9},
    {"Uacute", 0xda}, {"Ucirc", 0xdb}, {"Uuml", 0xdc}, {"Yacute", 0xdd},
    {"szlig", 0xdf}, {"agrave", 0xe0}, {"aacute", 0xe1}, {"acirc", 0xe2},
    {"atilde", 0xe3}, {"auml", 0xe4}, {"aring", 0xe5}, {"aelig", 0xe6},
    {"ccedil", 0xe7}, {"egrave", 0xe8}, {"eacute", 0xe9}, {"ecirc", 0xea},
    {"euml", 0xeb}, {"igrave", 0xec}, {"iacute", 0xed}, {"icirc", 0xee},
    {"iuml", 0xef}, {"ntilde", 0xf1}, {"ograve", 0xf2}, {"oacute", 0xf3},
    {"ocirc", 0xf4}, {"otilde", 0xf5}, {"ouml", 0xf6}, {"oslash", 0xf8},
    {"ugrave", 0xf9}, {"uacute", 0xfa}, {"ucirc", 0xfb}, {"uuml", 0xfc},
    {"yacute", 0xfd}, {"yuml", 0xff}, {"OElig", 0x152}, {"oelig", 0x153},
    {"Scaron", 0x160}, {"scaron", 0x161}, {"Zcaron", 0x17d}, {"zcaron", 0x17e},
};

/* decode one entity at s (s[0] == '&'); returns bytes consumed or 0 */
static size_t entity_decode(const char *s, size_t len, unsigned long *cp)
{
    if (len < 3) return 0;
    if (s[1] == '#') {
        size_t i = 2;
        unsigned long v = 0;
        int hex = 0, nd = 0;
        if (i < len && (s[i] == 'x' || s[i] == 'X')) {
            hex = 1;
            i++;
        }
        while (i < len && nd < 8) {
            int d = hex ? hexv((unsigned char)s[i]) : (isdigit((unsigned char)s[i]) ? s[i] - '0' : -1);
            if (d < 0) break;
            v = v * (hex ? 16 : 10) + (unsigned long)d;
            i++;
            nd++;
        }
        if (nd == 0) return 0;
        while (i < len && nd >= 8 && isxdigit((unsigned char)s[i])) i++; /* overlong */
        if (i < len && s[i] == ';') i++;
        /* windows-1252 range commonly used in numeric references */
        static const unsigned short w1252[32] = {
            0x20ac, 0, 0x201a, 0x192, 0x201e, 0x2026, 0x2020, 0x2021, 0x2c6, 0x2030, 0x160,
            0x2039, 0x152, 0, 0x17d, 0, 0, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013,
            0x2014, 0x2dc, 0x2122, 0x161, 0x203a, 0x153, 0, 0x17e, 0x178};
        if (v >= 0x80 && v < 0xa0 && w1252[v - 0x80]) v = w1252[v - 0x80];
        *cp = v;
        return i;
    }
    size_t i = 1;
    while (i < len && i < 12 && isalnum((unsigned char)s[i])) i++;
    size_t nl = i - 1;
    if (nl == 0) return 0;
    int semi = i < len && s[i] == ';';
    for (size_t k = 0; k < ARRAY_LEN(entities); k++) {
        if (strlen(entities[k].name) == nl && strncmp(entities[k].name, s + 1, nl) == 0) {
            if (!semi && !(entities[k].cp < 0x80 || entities[k].cp == 0xa0)) return 0;
            *cp = entities[k].cp;
            return i + (size_t)semi;
        }
    }
    /* case-insensitive retry for the basic ones (&AMP; &NBSP;) */
    static const char *basic[] = {"amp", "lt", "gt", "quot", "nbsp"};
    static const unsigned basic_cp[] = {'&', '<', '>', '"', 0xa0};
    for (size_t k = 0; k < ARRAY_LEN(basic); k++) {
        if (strlen(basic[k]) == nl && strncasecmp(basic[k], s + 1, nl) == 0) {
            *cp = basic_cp[k];
            return i + (size_t)semi;
        }
    }
    return 0;
}

static char *decode_entities(const char *s, size_t len)
{
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '&') {
            unsigned long cp;
            size_t n = entity_decode(s + i, len - i, &cp);
            if (n) {
                if (cp == 0xa0) sb_addc(&b, ' ');
                else u8_put(&b, cp);
                i += n - 1;
                continue;
            }
        }
        sb_addc(&b, s[i]);
    }
    if (!b.s) sb_add(&b, "");
    return sb_steal(&b);
}

typedef struct {
    strbuf out;
    int pending_nl; /* newlines wanted before next text */
    int pending_sp;
    int pre;
    int list_depth;
    int ol_count[16];
    int is_ol[16];
    char *href;      /* current link target */
    size_t link_start;
    int cell;        /* cells in current row */
} h2t;

static void h_trim_trailing_spaces(h2t *h)
{
    while (h->out.len && (h->out.s[h->out.len - 1] == ' ' || h->out.s[h->out.len - 1] == '\t'))
        h->out.s[--h->out.len] = 0;
}

static int h_trailing_nl(h2t *h)
{
    int n = 0;
    for (size_t i = h->out.len; i > 0 && h->out.s[i - 1] == '\n'; i--) n++;
    return n;
}

static void h_flush(h2t *h)
{
    if (h->pending_nl && h->out.len) {
        h_trim_trailing_spaces(h);
        int have = h_trailing_nl(h);
        for (int i = have; i < h->pending_nl; i++) sb_addc(&h->out, '\n');
        h->pending_sp = 0;
    } else if (h->pending_sp && h->out.len) {
        char last = h->out.s[h->out.len - 1];
        if (last != ' ' && last != '\n') sb_addc(&h->out, ' ');
    }
    h->pending_nl = 0;
    h->pending_sp = 0;
}

static void h_text(h2t *h, const char *s, size_t n)
{
    if (!n) return;
    h_flush(h);
    sb_addn(&h->out, s, n);
}

static void h_want_nl(h2t *h, int n)
{
    if (n > h->pending_nl) h->pending_nl = n;
}

static void h_br(h2t *h)
{
    h_flush(h);
    h_trim_trailing_spaces(h);
    sb_addc(&h->out, '\n');
}

/* text run between tags */
static void h_chars(h2t *h, const char *s, size_t n)
{
    char *d = decode_entities(s, n);
    if (h->pre) {
        size_t l = strlen(d);
        if (l) {
            h_flush(h);
            sb_addn(&h->out, d, l);
        }
        free(d);
        return;
    }
    const char *p = d;
    while (*p) {
        if (is_ws((unsigned char)*p) || *p == '\f' || *p == '\v') {
            h->pending_sp = 1;
            p++;
            continue;
        }
        const char *q = p;
        while (*q && !is_ws((unsigned char)*q) && *q != '\f' && *q != '\v') q++;
        h_text(h, p, (size_t)(q - p));
        p = q;
    }
    free(d);
}

/* get attribute value from a tag's attribute string */
static char *tag_attr(const char *a, size_t n, const char *name)
{
    size_t nl = strlen(name);
    size_t i = 0;
    while (i < n) {
        while (i < n && (is_ws((unsigned char)a[i]) || a[i] == '/')) i++;
        size_t ns = i;
        while (i < n && a[i] != '=' && !is_ws((unsigned char)a[i]) && a[i] != '>') i++;
        size_t anl = i - ns;
        while (i < n && is_ws((unsigned char)a[i])) i++;
        const char *vs = NULL;
        size_t vl = 0;
        if (i < n && a[i] == '=') {
            i++;
            while (i < n && is_ws((unsigned char)a[i])) i++;
            if (i < n && (a[i] == '"' || a[i] == '\'')) {
                char q = a[i++];
                vs = a + i;
                while (i < n && a[i] != q) i++;
                vl = (size_t)(a + i - vs);
                if (i < n) i++;
            } else {
                vs = a + i;
                while (i < n && !is_ws((unsigned char)a[i])) i++;
                vl = (size_t)(a + i - vs);
            }
        }
        if (anl == nl && strncasecmp(a + ns, name, nl) == 0) {
            if (!vs) return xstrdup("");
            char *v = decode_entities(vs, vl);
            str_trim(v);
            return v;
        }
        if (anl == 0 && i < n && !vs) i++;
    }
    return NULL;
}

static int tag_is(const char *t, const char *const *list)
{
    for (; *list; list++)
        if (strcmp(t, *list) == 0) return 1;
    return 0;
}

/* is the link text just the URL itself (modulo scheme, mailto:, slash)? */
static void url_norm(const char **s, size_t *n)
{
    const char *p = *s;
    size_t l = *n;
    if (l >= 7 && strncasecmp(p, "mailto:", 7) == 0) { p += 7; l -= 7; }
    for (size_t k = 0; k + 3 <= l && k < 12; k++) {
        if (memcmp(p + k, "://", 3) == 0) { p += k + 3; l -= k + 3; break; }
        if (!isalpha((unsigned char)p[k])) break;
    }
    if (l >= 4 && strncasecmp(p, "www.", 4) == 0) { p += 4; l -= 4; }
    while (l && p[l - 1] == '/') l--;
    *s = p;
    *n = l;
}

static int url_matches_text(const char *url, const char *txt, size_t tl)
{
    if (!tl) return 0;
    const char *u = url;
    size_t ul = strlen(url);
    url_norm(&u, &ul);
    url_norm(&txt, &tl);
    return ul == tl && strncasecmp(u, txt, tl) == 0;
}

/* set while converting html whose links were marked by html_mark_links:
 * the targets are kept in the link table instead of the text */
static int h2t_quiet_links;

static void h_link_end(h2t *h)
{
    if (!h->href) return;
    char *url = h->href;
    h->href = NULL;
    if (h->link_start > h->out.len) h->link_start = h->out.len;
    const char *txt = h->out.s ? h->out.s + h->link_start : "";
    while (*txt == ' ' || *txt == '\n') txt++;
    size_t tl = strlen(txt);
    while (tl && (txt[tl - 1] == ' ' || txt[tl - 1] == '\n')) tl--;
    int show = !h2t_quiet_links && *url && url[0] != '#' && !str_istarts(url, "javascript:") &&
               !url_matches_text(url, txt, tl);
    if (show) {
        if (tl) h->pending_sp = 1;
        h_flush(h);
        sb_printf(&h->out, "[%s]", url);
    }
    free(url);
}

char *html_to_text(const char *html)
{
    static const char *const skip_tags[] = {"script", "style", "head", "title", "noscript",
                                            "template", "svg", "object", "xml", NULL};
    static const char *const para_tags[] = {"p", "h1", "h2", "h3", "h4", "h5", "h6", "table",
                                            "ul", "ol", "blockquote", "pre", "dl", "form",
                                            "address", "figure", NULL};
    static const char *const line_tags[] = {"div", "tr", "section", "article", "header",
                                            "footer", "nav", "aside", "center", "main", "dd",
                                            "dt", "caption", "fieldset", "legend", "tbody",
                                            "thead", "tfoot", "body", "html", "option", NULL};
    if (!html) return xstrdup("");
    h2t h;
    memset(&h, 0, sizeof(h));
    sb_init(&h.out);
    size_t len = strlen(html);
    size_t i = 0;
    while (i < len) {
        if (html[i] != '<') {
            size_t j = i;
            while (j < len && html[j] != '<') j++;
            h_chars(&h, html + i, j - i);
            i = j;
            continue;
        }
        /* comment / doctype / processing instruction / CDATA */
        if (i + 3 < len && strncmp(html + i, "<!--", 4) == 0) {
            const char *e = strstr(html + i + 4, "-->");
            i = e ? (size_t)(e - html) + 3 : len;
            continue;
        }
        if (i + 1 < len && (html[i + 1] == '!' || html[i + 1] == '?')) {
            const char *e = strchr(html + i, '>');
            i = e ? (size_t)(e - html) + 1 : len;
            continue;
        }
        size_t j = i + 1;
        int closing = 0;
        if (j < len && html[j] == '/') {
            closing = 1;
            j++;
        }
        if (j >= len || !isalpha((unsigned char)html[j])) {
            h_chars(&h, "<", 1); /* literal '<' */
            i++;
            continue;
        }
        size_t ts = j;
        while (j < len && (isalnum((unsigned char)html[j]) || html[j] == ':' || html[j] == '-')) j++;
        char tag[32];
        size_t tl = j - ts;
        if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
        for (size_t k = 0; k < tl; k++) tag[k] = (char)tolower((unsigned char)html[ts + k]);
        tag[tl] = 0;
        /* find end of tag respecting quotes */
        size_t as = j;
        char q = 0;
        while (j < len) {
            if (q) {
                if (html[j] == q) q = 0;
            } else if (html[j] == '"' || html[j] == '\'') {
                /* only treat as quote when it starts an attribute value */
                if (j > as && (html[j - 1] == '=' || is_ws((unsigned char)html[j - 1]))) q = html[j];
            } else if (html[j] == '>') {
                break;
            }
            j++;
        }
        size_t alen = j - as;
        const char *attrs = html + as;
        i = j < len ? j + 1 : len;

        if (!closing && tag_is(tag, skip_tags)) {
            /* skip to the matching close tag */
            char close[40];
            snprintf(close, sizeof(close), "</%s", tag);
            const char *e = str_istr(html + i, close);
            if (!e) {
                if (strcmp(tag, "head") == 0 || strcmp(tag, "title") == 0) continue; /* ignore */
                break;
            }
            const char *g = strchr(e, '>');
            i = g ? (size_t)(g - html) + 1 : len;
            continue;
        }
        if (strcmp(tag, "br") == 0) {
            h_br(&h);
        } else if (strcmp(tag, "hr") == 0) {
            h_want_nl(&h, 1);
            h_flush(&h);
            if (h.out.len) {
                sb_add(&h.out, "\n");
            }
            sb_add(&h.out, "--------------------");
            h_want_nl(&h, 1);
        } else if (strcmp(tag, "li") == 0) {
            if (!closing) {
                h_want_nl(&h, 1);
                h_flush(&h);
                if (h.out.len && h.out.s[h.out.len - 1] != '\n') sb_addc(&h.out, '\n');
                int d = h.list_depth > 0 ? h.list_depth : 1;
                for (int k = 1; k < d && k < 16; k++) sb_add(&h.out, "  ");
                int idx = d - 1 < 16 ? d - 1 : 15;
                if (h.list_depth > 0 && h.is_ol[idx])
                    sb_printf(&h.out, "%d. ", ++h.ol_count[idx]);
                else
                    sb_add(&h.out, "\xe2\x80\xa2 ");
                h.pending_sp = 0;
            } else {
                h_want_nl(&h, 1);
            }
        } else if (strcmp(tag, "ul") == 0 || strcmp(tag, "ol") == 0) {
            if (!closing) {
                h.list_depth++;
                if (h.list_depth <= 16) {
                    h.is_ol[h.list_depth - 1] = tag[0] == 'o';
                    h.ol_count[h.list_depth - 1] = 0;
                }
                h_want_nl(&h, h.list_depth > 1 ? 1 : 2);
            } else {
                if (h.list_depth > 0) h.list_depth--;
                h_want_nl(&h, h.list_depth > 0 ? 1 : 2);
            }
        } else if (strcmp(tag, "td") == 0 || strcmp(tag, "th") == 0) {
            if (!closing) {
                if (h.cell++ > 0) h.pending_sp = 1;
            } else {
                h.pending_sp = 1;
            }
        } else if (strcmp(tag, "a") == 0) {
            if (!closing) {
                h_link_end(&h);
                char *href = tag_attr(attrs, alen, "href");
                if (href) {
                    h_flush(&h);
                    h.href = href;
                    h.link_start = h.out.len;
                }
            } else {
                h_link_end(&h);
            }
        } else if (strcmp(tag, "img") == 0) {
            char *alt = tag_attr(attrs, alen, "alt");
            if (alt && *alt) {
                h_chars(&h, " ", 1);
                h_text(&h, alt, strlen(alt));
                h.pending_sp = 1;
            }
            free(alt);
        } else if (strcmp(tag, "pre") == 0) {
            h_want_nl(&h, 2);
            h.pre = !closing;
        } else if (tag_is(tag, para_tags)) {
            h_want_nl(&h, 2);
        } else if (tag_is(tag, line_tags)) {
            h_want_nl(&h, 1);
            if (strcmp(tag, "tr") == 0) h.cell = 0;
        }
    }
    h_link_end(&h);
    h_trim_trailing_spaces(&h);
    char *r = sb_steal(&h.out);
    if (!r) r = xstrdup("");
    /* collapse 3+ newlines, strip leading blank lines and trailing spaces */
    strbuf b;
    sb_init(&b);
    const char *p = r;
    while (*p == '\n' || *p == ' ') p++;
    int nl = 0;
    for (; *p; p++) {
        if (*p == '\n') {
            while (b.len && b.s[b.len - 1] == ' ') b.s[--b.len] = 0;
            if (++nl > 2) continue;
        } else {
            nl = 0;
        }
        sb_addc(&b, *p);
    }
    free(r);
    char *res = sb_steal(&b);
    return res ? res : xstrdup("");
}

/* ======================================================================
 * rendering
 * ==================================================================== */

/* RFC 3676 format=flowed to plain text */
static char *unflow(const char *s, int delsp)
{
    strbuf out;
    sb_init(&out);
    int cur_depth = -1; /* depth of the paragraph being joined, -1: none */
    const char *p = s;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t ll = e ? (size_t)(e - p) : strlen(p);
        int depth = 0;
        size_t k = 0;
        while (k < ll && p[k] == '>') {
            depth++;
            k++;
        }
        if (k < ll && p[k] == ' ') k++; /* space stuffing */
        const char *c = p + k;
        size_t cl = ll - k;
        int sig = (cl == 3 && memcmp(c, "-- ", 3) == 0);
        int flowed = cl > 0 && c[cl - 1] == ' ' && !sig;

        if (cur_depth >= 0 && depth != cur_depth) {
            sb_addc(&out, '\n'); /* quote depth changed: end paragraph */
            cur_depth = -1;
        }
        if (cur_depth < 0) {
            for (int d = 0; d < depth; d++) sb_addc(&out, '>');
            if (depth) sb_addc(&out, ' ');
        }
        size_t add = cl;
        if (flowed && delsp) add--;
        sb_addn(&out, c, add);
        if (flowed) {
            cur_depth = depth;
        } else {
            sb_addc(&out, '\n');
            cur_depth = -1;
        }
        if (!e) break;
        p = e + 1;
    }
    if (cur_depth >= 0) sb_addc(&out, '\n');
    char *r = sb_steal(&out);
    return r ? r : xstrdup("");
}

/* trim trailing blank lines, trailing whitespace (and leading blank lines) */
/* ======================================================================
 * links
 *
 * Before html is converted, every <a href> gets invisible markers from
 * the Unicode private use area around its text: U+E000, the link index as
 * U+E010..U+E019 digits, U+E002, the link text, U+E001.  The converter
 * (w3m or the built in one) passes them through untouched; afterwards
 * they are removed and their positions give the exact span of every link
 * in the rendered text.
 * ==================================================================== */

#define LM_START 0xE000
#define LM_END 0xE001
#define LM_SEP 0xE002
#define LM_DIGIT 0xE010

static void sb_add_cp(strbuf *b, unsigned cp)
{
    char u[4];
    u[0] = (char)(0xE0 | (cp >> 12));
    u[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    u[2] = (char)(0x80 | (cp & 0x3F));
    sb_addn(b, u, 3);
}

/* code point of a 3 byte sequence at p in the marker range, else 0 */
static unsigned lm_at(const char *p)
{
    const unsigned char *u = (const unsigned char *)p;
    if (u[0] != 0xEE || (u[1] & 0xC0) != 0x80 || (u[2] & 0xC0) != 0x80) return 0;
    unsigned cp = ((u[0] & 0x0Fu) << 12) | ((u[1] & 0x3Fu) << 6) | (u[2] & 0x3Fu);
    return cp >= LM_START && cp <= LM_DIGIT + 9 ? cp : 0;
}

/* style / attributes of a start tag (without '<') hide the element:
 * preheaders and other text that mail clients never show */
static int tag_hidden(const char *t, size_t n)
{
    size_t k = 0;
    while (k < n && (isalnum((unsigned char)t[k]) || t[k] == ':' || t[k] == '-')) k++;
    const char *a = t + k;
    size_t an = n - k;
    char *hid = tag_attr(a, an, "hidden");
    int hidden = hid != NULL;
    free(hid);
    char *st = tag_attr(a, an, "style");
    if (st) {
        /* squeeze out white space and lower case */
        char *w = st;
        for (char *r = st; *r; r++)
            if (!isspace((unsigned char)*r)) *w++ = (char)tolower((unsigned char)*r);
        *w = 0;
        if (strstr(st, "display:none") || strstr(st, "mso-hide:all") ||
            strstr(st, "visibility:hidden") ||
            ((strstr(st, "max-height:0") || strstr(st, "height:0;") ||
              strstr(st, "font-size:0") || strstr(st, "line-height:0")) &&
             strstr(st, "overflow:hidden")))
            hidden = 1;
        free(st);
    }
    return hidden;
}

static int is_void_tag(const char *t, size_t n)
{
    static const char *const v[] = {"area", "base", "br", "col", "embed", "hr", "img", "input",
                                    "link", "meta", "source", "track", "wbr", NULL};
    for (int i = 0; v[i]; i++)
        if (strlen(v[i]) == n && !strncasecmp(t, v[i], n)) return 1;
    return 0;
}

/* skip the element whose start tag spans [i, te); returns the index after
 * its end tag (nested elements of the same name are counted) */
static size_t skip_element(const char *html, size_t len, size_t i, size_t te)
{
    const char *name = html + i + 1;
    size_t nl = 0;
    while (isalnum((unsigned char)name[nl]) || name[nl] == ':' || name[nl] == '-') nl++;
    if (!nl || is_void_tag(name, nl) || html[te - 2] == '/') return te;
    int depth = 1;
    size_t p = te;
    while (p < len) {
        const char *lt = memchr(html + p, '<', len - p);
        if (!lt) return len;
        p = (size_t)(lt - html);
        int close = html[p + 1] == '/';
        const char *n2 = html + p + 1 + close;
        if (!strncasecmp(n2, name, nl) && !isalnum((unsigned char)n2[nl]) && n2[nl] != '-') {
            const char *g = strchr(n2, '>');
            if (!g) return len;
            if (close) {
                if (--depth == 0) return (size_t)(g - html) + 1;
            } else if (g[-1] != '/') {
                depth++;
            }
            p = (size_t)(g - html) + 1;
            continue;
        }
        p++;
    }
    return len;
}

static void mark_begin(strbuf *b, strlist *urls, char *url)
{
    char num[16];
    snprintf(num, sizeof(num), "%zu", urls->n);
    sl_push_own(urls, url);
    sb_add_cp(b, LM_START);
    for (const char *d = num; *d; d++) sb_add_cp(b, LM_DIGIT + (unsigned)(*d - '0'));
    sb_add_cp(b, LM_SEP);
}

/* copy a text run of html, marking bare urls as links: the converter may
 * break a long url across lines, which would hide it from detection
 * in the rendered text */
static void mark_text_urls(strbuf *b, const char *s, size_t n, strlist *urls)
{
    size_t i = 0, last = 0;
    while (i < n) {
        int www = 0;
        if ((n - i >= 8 && !strncasecmp(s + i, "https://", 8)) ||
            (n - i >= 7 && !strncasecmp(s + i, "http://", 7)) ||
            (www = n - i >= 4 && !strncasecmp(s + i, "www.", 4))) {
            if (i > 0 && (isalnum((unsigned char)s[i - 1]) || s[i - 1] == '/' || s[i - 1] == '"')) {
                i++;
                continue;
            }
            size_t e = i;
            while (e < n && !is_ws((unsigned char)s[e]) && s[e] != '"' && s[e] != '<' &&
                   s[e] != '>')
                e++;
            while (e > i && strchr(".,;:!?)'", s[e - 1])) e--;
            if (e - i >= 10) {
                sb_addn(b, s + last, i - last);
                char *raw = decode_entities(s + i, e - i);
                sb_add(b, "<nobr>");
                mark_begin(b, urls, www ? xasprintf("https://%s", raw) : xstrdup(raw));
                free(raw);
                sb_addn(b, s + i, e - i);
                sb_add_cp(b, LM_END);
                sb_add(b, "</nobr>");
                last = i = e;
                continue;
            }
        }
        i++;
    }
    sb_addn(b, s + last, n - last);
}

static char *html_mark_links(const char *html, strlist *urls)
{
    strbuf b;
    sb_init(&b);
    size_t len = strlen(html);
    size_t i = 0;
    int open = 0;
    while (i < len) {
        if (html[i] != '<') {
            const char *lt = memchr(html + i, '<', len - i);
            size_t j = lt ? (size_t)(lt - html) : len;
            if (open) sb_addn(&b, html + i, j - i);
            else mark_text_urls(&b, html + i, j - i, urls);
            i = j;
            continue;
        }
        if (strncmp(html + i, "<!--", 4) == 0) {
            const char *e = strstr(html + i + 4, "-->");
            size_t j = e ? (size_t)(e - html) + 3 : len;
            sb_addn(&b, html + i, j - i);
            i = j;
            continue;
        }
        /* raw text elements are copied untouched */
        if (strncasecmp(html + i, "<script", 7) == 0 || strncasecmp(html + i, "<style", 6) == 0) {
            const char *close = html[i + 2] == 'c' || html[i + 2] == 'C' ? "</script" : "</style";
            const char *e = str_istr(html + i + 1, close);
            const char *g = e ? strchr(e, '>') : NULL;
            size_t j = g ? (size_t)(g - html) + 1 : len;
            sb_addn(&b, html + i, j - i);
            i = j;
            continue;
        }
        /* find the end of the tag, respecting quoted attribute values */
        size_t j = i + 1;
        char q = 0;
        while (j < len) {
            if (q) {
                if (html[j] == q) q = 0;
            } else if (html[j] == '"' || html[j] == '\'') {
                if (html[j - 1] == '=' || is_ws((unsigned char)html[j - 1])) q = html[j];
            } else if (html[j] == '>') {
                break;
            }
            j++;
        }
        size_t te = j < len ? j + 1 : len;
        if (html[i + 1] != '/' && tag_hidden(html + i + 1, j - i - 1)) {
            i = skip_element(html, len, i, te);
            continue;
        }
        /* images without alternative text (spacers, logos, tracking
         * pixels) would show up as file names */
        if (!strncasecmp(html + i, "<img", 4) && !isalnum((unsigned char)html[i + 4])) {
            char *alt = tag_attr(html + i + 4, j - i - 4, "alt");
            int keep = alt && *alt;
            free(alt);
            if (!keep) {
                i = te;
                continue;
            }
        }
        int is_a = (html[i + 1] == 'a' || html[i + 1] == 'A') &&
                   (i + 2 >= len || is_ws((unsigned char)html[i + 2]) || html[i + 2] == '>');
        int is_close_a = html[i + 1] == '/' && (html[i + 2] == 'a' || html[i + 2] == 'A') &&
                         (i + 3 >= len || html[i + 3] == '>' || is_ws((unsigned char)html[i + 3]));
        if (is_close_a && open) {
            sb_add_cp(&b, LM_END);
            open = 0;
        }
        sb_addn(&b, html + i, te - i);
        if (is_a) {
            if (open) {
                sb_add_cp(&b, LM_END);
                open = 0;
            }
            char *href = tag_attr(html + i + 2, j - i - 2, "href");
            if (href && *href && href[0] != '#' && !str_istarts(href, "javascript:")) {
                char num[16];
                snprintf(num, sizeof(num), "%zu", urls->n);
                sl_push_own(urls, href);
                href = NULL;
                sb_add_cp(&b, LM_START);
                for (const char *d = num; *d; d++) sb_add_cp(&b, LM_DIGIT + (unsigned)(*d - '0'));
                sb_add_cp(&b, LM_SEP);
                open = 1;
            }
            free(href);
        }
        i = te;
    }
    if (open) sb_add_cp(&b, LM_END);
    if (!b.s) sb_add(&b, "");
    return sb_steal(&b);
}

static void link_push(mime_link **v, size_t *n, const char *url, const char *label, size_t s,
                      size_t e)
{
    *v = xrealloc(*v, (*n + 1) * sizeof(mime_link));
    mime_link *l = &(*v)[(*n)++];
    l->url = xstrdup(url);
    l->label = label ? xstrdup(label) : NULL;
    l->start = s;
    l->end = e;
    l->occ = -1;
}

/* remove the markers from rendered text, recording the link spans */
static char *strip_link_marks(const char *t, const strlist *urls, mime_link **links,
                              size_t *nlinks)
{
    strbuf b;
    sb_init(&b);
    long cur = -1;
    size_t cur_start = 0;
    for (const char *p = t; *p;) {
        unsigned cp = lm_at(p);
        if (!cp) {
            sb_addc(&b, *p++);
            continue;
        }
        p += 3;
        if (cp == LM_START) {
            long idx = 0;
            unsigned d;
            while ((d = lm_at(p)) >= LM_DIGIT && d <= LM_DIGIT + 9) {
                idx = idx * 10 + (long)(d - LM_DIGIT);
                p += 3;
            }
            if (lm_at(p) == LM_SEP) p += 3;
            cur = idx < (long)urls->n ? idx : -1;
            cur_start = b.len;
        } else if (cp == LM_END && cur >= 0) {
            size_t s = cur_start, e = b.len;
            /* the span covers the visible text only */
            while (s < e && (b.s[s] == ' ' || b.s[s] == '\n')) s++;
            while (e > s && (b.s[e - 1] == ' ' || b.s[e - 1] == '\n')) e--;
            char *label = NULL;
            if (e > s) {
                label = xstrndup(b.s + s, e - s);
                char *w = label;
                int sp = 0;
                for (char *r = label; *r; r++) {
                    if (*r == '\n' || *r == ' ' || *r == '\t') {
                        sp = w != label;
                        continue;
                    }
                    if (sp) *w++ = ' ';
                    sp = 0;
                    *w++ = *r;
                }
                *w = 0;
            }
            /* a url broken across lines is no label */
            if (label) {
                char *sq = xstrdup(label);
                char *w = sq;
                for (char *r = sq; *r; r++)
                    if (*r != ' ') *w++ = *r;
                *w = 0;
                const char *u = urls->v[cur];
                if (!strcmp(sq, u) || (!strncasecmp(u, "https://", 8) && !strcmp(sq, u + 8)) ||
                    (!strncasecmp(u, "mailto:", 7) && !strcmp(sq, u + 7))) {
                    free(label);
                    label = NULL;
                }
                free(sq);
            }
            /* an image-only link gets its url as visible text */
            if (e == s) {
                if (b.len && b.s[b.len - 1] != ' ' && b.s[b.len - 1] != '\n') sb_addc(&b, ' ');
                s = b.len;
                sb_add(&b, urls->v[cur]);
                e = b.len;
            }
            link_push(links, nlinks, urls->v[cur], label, s, e);
            (*links)[*nlinks - 1].occ = (int)cur;
            free(label);
            cur = -1;
        }
    }
    if (!b.s) sb_add(&b, "");
    return sb_steal(&b);
}

static int link_cmp(const void *a, const void *b)
{
    const mime_link *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

void mime_text_links(const char *text, mime_link **links, size_t *nlinks)
{
    size_t have = *nlinks;
    for (const char *p = text; *p; p++) {
        int scheme = 0;
        if (!strncasecmp(p, "https://", 8) || !strncasecmp(p, "http://", 7)) scheme = 1;
        else if (!strncasecmp(p, "www.", 4) && (p == text || !isalnum((unsigned char)p[-1])))
            scheme = 2;
        else if (!strncasecmp(p, "mailto:", 7)) scheme = 3;
        if (!scheme || (p > text && (isalnum((unsigned char)p[-1]) || p[-1] == '/'))) continue;
        const char *e = p;
        int paren = 0;
        while (*e && !isspace((unsigned char)*e) && *e != '<' && *e != '>' && *e != '"' &&
               *e != '`' && (unsigned char)*e >= 0x21) {
            if (*e == '(') paren++;
            else if (*e == ')' && --paren < 0) break;
            e++;
        }
        /* trailing punctuation belongs to the sentence */
        while (e > p && strchr(".,;:!?'*]", e[-1])) e--;
        size_t s0 = (size_t)(p - text), s1 = (size_t)(e - text);
        if (s1 - s0 < (size_t)(scheme == 2 ? 6 : 10)) {
            p = e > p ? e - 1 : p;
            continue;
        }
        int inside = 0;
        for (size_t k = 0; k < have; k++)
            if (s0 < (*links)[k].end && s1 > (*links)[k].start) { inside = 1; break; }
        if (!inside) {
            char *u = xstrndup(p, s1 - s0);
            char *url = scheme == 2 ? xasprintf("https://%s", u) : xstrdup(u);
            link_push(links, nlinks, url, NULL, s0, s1);
            free(url);
            free(u);
        }
        p = e - 1;
    }
    int occ = 0;
    for (size_t k = 0; k < *nlinks; k++)
        if ((*links)[k].occ >= occ) occ = (*links)[k].occ + 1;
    for (size_t k = 0; k < *nlinks; k++)
        if ((*links)[k].occ < 0) (*links)[k].occ = occ++;
    if (*nlinks > 1) qsort(*links, *nlinks, sizeof(mime_link), link_cmp);
}

void mime_links_free(mime_link *l, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        free(l[i].url);
        free(l[i].label);
    }
    free(l);
}

char *mime_expand_tabs(const char *s)
{
    strbuf b;
    sb_init(&b);
    int col = 0;
    for (const char *p = s; *p;) {
        if (*p == '\t') {
            int n = 8 - col % 8;
            for (int i = 0; i < n; i++) sb_addc(&b, ' ');
            col += n;
            p++;
        } else if (*p == '\n') {
            sb_addc(&b, *p++);
            col = 0;
        } else {
            wchar_t wc;
            int l = u8_decode(p, &wc);
            if (l <= 0) l = 1;
            sb_addn(&b, p, (size_t)l);
            col += u8_nwidth(p, (size_t)l);
            p += l;
        }
    }
    if (!b.s) sb_add(&b, "");
    return sb_steal(&b);
}

static char *finish_text(char *s, int strip_leading)
{
    char *san = utf8_sanitize(s, strlen(s));
    free(s);
    size_t l = strlen(san);
    while (l && (san[l - 1] == '\n' || san[l - 1] == ' ' || san[l - 1] == '\t')) l--;
    /* keep trailing spaces of the last line? no: removed above */
    san[l] = 0;
    if (strip_leading) {
        size_t st = 0, k = 0;
        while (k < l && (san[k] == ' ' || san[k] == '\t' || san[k] == '\n')) {
            if (san[k] == '\n') st = k + 1;
            k++;
        }
        if (st) memmove(san, san + st, l - st + 1);
    }
    return san;
}

static int in_path(const char *prog)
{
    const char *path = getenv("PATH");
    if (!path) return 0;
    char *dup = xstrdup(path);
    int found = 0;
    for (char *save = NULL, *d = strtok_r(dup, ":", &save); d && !found;
         d = strtok_r(NULL, ":", &save)) {
        char *f = xasprintf("%s/%s", *d ? d : ".", prog);
        found = access(f, X_OK) == 0;
        free(f);
    }
    free(dup);
    return found;
}

/* the first installed html to text converter; NULL: the built in one.
 * All of them read the (already UTF-8) html on stdin. */
static const char *html_auto_command(void)
{
    static const char *const cands[][2] = {
        {"w3m", "w3m -dump -T text/html -O UTF-8 -I UTF-8 -cols %w -o display_link_number=0"},
        {"elinks", "elinks -dump -dump-width %w -no-references -no-numbering -dump-charset UTF-8"
                   " -force-html -eval 'set document.codepage.assume = \"utf-8\"'"
                   " -eval 'set document.codepage.force_assumed = 1'"},
        {"lynx", "lynx -dump -stdin -nolist -force_html -width=%w -assume_charset=utf-8"
                 " -display_charset=utf-8"},
    };
    static int chosen = -2;
    if (chosen == -2) {
        chosen = -1;
        for (int i = 0; i < (int)ARRAY_LEN(cands); i++)
            if (in_path(cands[i][0])) { chosen = i; break; }
    }
    return chosen >= 0 ? cands[chosen][1] : NULL;
}

static int find_html_part(mime_part *p, void *ud)
{
    if (p->type && !strcmp(p->type, "text/html")) {
        *(mime_part **)ud = p;
        return 1;
    }
    return 0;
}

/* links of an html alternative that the plain text lacks; they have no
 * place in the text (start = end = SIZE_MAX) but can be chosen from a menu */
static void html_alt_links(mime_msg *m, mime_link **lv, size_t *ln)
{
    mime_part *hp = NULL;
    if (!m || !m->root) return;
    mime_walk(m->root, find_html_part, &hp);
    if (!hp) return;
    char *html = mime_part_text(hp);
    mime_render_info hri;
    memset(&hri, 0, sizeof(hri));
    free(html_render(html, strlen(html), 80, &hri));
    free(html);
    mime_link *hl = hri.links;
    size_t hn = hri.nlinks;
    hri.links = NULL;
    hri.nlinks = 0;
    mime_render_info_free(&hri);
    for (size_t i = 0; i < hn; i++) {
        int have = 0;
        for (size_t k = 0; k < *ln && !have; k++) have = !strcmp((*lv)[k].url, hl[i].url);
        if (!have) link_push(lv, ln, hl[i].url, hl[i].label, SIZE_MAX, SIZE_MAX);
    }
    mime_links_free(hl, hn);
}

void mime_render_info_free(mime_render_info *ri)
{
    if (!ri) return;
    mime_links_free(ri->links, ri->nlinks);
    free(ri->styles);
    free(ri->images);
    sl_free(&ri->remote);
    ri->links = NULL;
    ri->nlinks = 0;
    ri->styles = NULL;
    ri->nstyles = 0;
    ri->images = NULL;
    ri->nimages = 0;
}

/* display text of a text/plain part (text: its decoded content, consumed) */
static char *plain_part_render(const mime_part *b, char *text)
{
    const char *ct = mime_part_header(b, "Content-Type");
    char *fmt = ct ? mime_param(ct, "format") : NULL;
    if (fmt && strcasecmp(str_trim(fmt), "flowed") == 0) {
        char *ds = mime_param(ct, "delsp");
        int delsp = ds && strcasecmp(str_trim(ds), "yes") == 0;
        free(ds);
        char *u = unflow(text, delsp);
        free(text);
        text = u;
    }
    free(fmt);
    char *fin = finish_text(text, 0);
    char *out = mime_expand_tabs(fin);
    free(fin);
    return out;
}

/* the further inline text parts after body (see extra_roots), rendered
 * and joined; NULL if there are none. HTML ones are rendered as plain
 * text with their link targets written out. */
char *mime_render_extras(mime_msg *m, mime_part *body, int prefer_html)
{
    (void)m;
    if (!body) return NULL;
    const mime_part **roots;
    size_t nr = extra_roots(body, &roots);
    mime_part **v = NULL;
    size_t n = 0;
    for (size_t i = 0; i < nr; i++) extra_texts((mime_part *)roots[i], prefer_html, 0, &v, &n);
    free(roots);
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < n; i++) {
        char *text = mime_part_text(v[i]);
        char *r;
        if (strcmp(v[i]->type, "text/html") == 0) {
            char *t = html_to_text(text);
            free(text);
            char *fin = finish_text(t, 1);
            r = mime_expand_tabs(fin);
            free(fin);
        } else {
            r = plain_part_render(v[i], text);
        }
        if (r && *r) {
            if (b.len) sb_add(&b, "\n\n");
            sb_add(&b, r);
        }
        free(r);
    }
    free(v);
    if (!b.len) {
        sb_free(&b);
        return NULL;
    }
    return sb_steal(&b);
}

/* append the further inline text parts to out: after everything the body
 * produced, so the body's link and style offsets stay valid */
static char *append_extra_parts(mime_msg *m, mime_part *body, int prefer_html, char *out)
{
    char *extra = mime_render_extras(m, body, prefer_html);
    if (!extra) return out;
    size_t l = strlen(out);
    while (l && out[l - 1] == '\n') l--;
    char *r = xasprintf("%.*s\n\n%s", (int)l, out, extra);
    free(out);
    free(extra);
    return r;
}

char *mime_render_body_ex(mime_msg *m, int prefer_html, const char *html_cmd, int width,
                          mime_render_info *ri)
{
    mime_render_info dummy;
    memset(&dummy, 0, sizeof(dummy));
    int want = ri != NULL;
    if (!ri) ri = &dummy;
    ri->links = NULL;
    ri->nlinks = 0;
    ri->styles = NULL;
    ri->nstyles = 0;
    ri->images = NULL;
    ri->nimages = 0;
    sl_init(&ri->remote);
    ri->is_html = 0;
    mime_link *lv = NULL;
    size_t ln = 0;
    mime_part *b = mime_body_part(m, prefer_html);
    if (!b) {
        mime_part **v = NULL;
        size_t n = mime_attachments(m, NULL, &v);
        free(v);
        if (m && m->root && strcmp(m->root->type, "multipart/encrypted") == 0)
            return xstrdup("[encrypted message]");
        return xasprintf("[no text part: %zu attachment%s]", n, n == 1 ? "" : "s");
    }
    char *text = mime_part_text(b);
    char *out;
    if (strcmp(b->type, "text/html") == 0) {
        ri->is_html = 1;
        int internal = str_empty(html_cmd) || str_ieq(html_cmd, "auto") ||
                       str_ieq(html_cmd, "internal");
        if (internal) {
            out = html_render(text, strlen(text), width, ri);
            if (out) {
                free(text);
                lv = ri->links;
                ln = ri->nlinks;
                ri->links = NULL;
                ri->nlinks = 0;
                goto done;
            }
            html_cmd = "builtin";
        }
        if (str_ieq(html_cmd, "external")) html_cmd = html_auto_command();
        strlist urls;
        sl_init(&urls);
        char *marked = html_mark_links(text, &urls);
        free(text);
        char *r = NULL;
        if (!str_empty(html_cmd) && !str_ieq(html_cmd, "builtin")) {
            char wbuf[16];
            snprintf(wbuf, sizeof(wbuf), "%d", width > 0 ? width : 80);
            char *cmd = str_subst(html_cmd, "%w", wbuf);
            size_t ol = 0;
            char *o = run_filter(cmd, marked, strlen(marked), &ol);
            free(cmd);
            if (o) {
                int blank = 1;
                for (size_t k = 0; k < ol; k++)
                    if (!is_ws((unsigned char)o[k])) { blank = 0; break; }
                if (!blank) {
                    r = charset_to_utf8(o, ol, "utf-8");
                    norm_newlines(r, strlen(r));
                }
                free(o);
            }
            /* an engine that lost the link markers cannot show links */
            if (r && urls.n && !strstr(r, "\xee\x80\x80")) {
                free(r);
                r = NULL;
            }
        }
        if (!r) {
            h2t_quiet_links = 1;
            r = html_to_text(marked);
            h2t_quiet_links = 0;
        }
        free(marked);
        char *fin = finish_text(r, 1);
        char *tabs = mime_expand_tabs(fin);
        free(fin);
        out = strip_link_marks(tabs, &urls, &lv, &ln);
        free(tabs);
        sl_free(&urls);
    } else {
        out = plain_part_render(b, text);
    }
done:
    out = append_extra_parts(m, b, prefer_html, out);
    mime_text_links(out, &lv, &ln);
    if (!ri->is_html) html_alt_links(m, &lv, &ln);
    ri->links = lv;
    ri->nlinks = ln;
    if (!want) mime_render_info_free(&dummy);
    return out;
}

char *mime_render_body(mime_msg *m, int prefer_html, const char *html_cmd, int width)
{
    return mime_render_body_ex(m, prefer_html, html_cmd, width, NULL);
}

/* ======================================================================
 * addresses
 * ==================================================================== */

/* unquote a phrase: remove quotes, process backslash escapes, drop
 * comments (unless keep_comments), collapse whitespace */
static char *unquote_phrase(const char *s, size_t n)
{
    strbuf b;
    sb_init(&b);
    int inq = 0, sp = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (inq) {
            if (c == '\\' && i + 1 < n) {
                sb_addc(&b, s[++i]);
            } else if (c == '"') {
                inq = 0;
            } else {
                sb_addc(&b, c == '\r' || c == '\n' ? ' ' : c);
            }
            continue;
        }
        if (c == '"') {
            if (sp && b.len) sb_addc(&b, ' ');
            sp = 0;
            inq = 1;
            continue;
        }
        if (is_ws((unsigned char)c)) {
            sp = 1;
            continue;
        }
        if (sp && b.len) sb_addc(&b, ' ');
        sp = 0;
        if (c == '\\' && i + 1 < n) c = s[++i];
        sb_addc(&b, c);
    }
    char *r = sb_steal(&b);
    if (!r) r = xstrdup("");
    char *d = rfc2047_decode(r);
    free(r);
    str_trim(d);
    /* 'Name' -> Name (Outlook style single quotes) */
    size_t l = strlen(d);
    if (l >= 2 && ((d[0] == '\'' && d[l - 1] == '\'') || (d[0] == '"' && d[l - 1] == '"'))) {
        memmove(d, d + 1, l - 2);
        d[l - 2] = 0;
        str_trim(d);
    }
    return d;
}

/* strip whitespace outside quotes from an addr-spec, drop comments */
static char *clean_addr_spec(const char *s, size_t n, char **comment)
{
    strbuf b, cm;
    sb_init(&b);
    sb_init(&cm);
    int inq = 0, depth = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (inq) {
            sb_addc(&b, c);
            if (c == '\\' && i + 1 < n) sb_addc(&b, s[++i]);
            else if (c == '"') inq = 0;
        } else if (depth) {
            if (c == '\\' && i + 1 < n) {
                sb_addc(&cm, s[++i]);
                continue;
            }
            if (c == '(') depth++;
            else if (c == ')' && --depth == 0) continue;
            sb_addc(&cm, c);
        } else if (c == '(') {
            depth = 1;
            if (cm.len) sb_addc(&cm, ' ');
        } else if (c == '"') {
            inq = 1;
            sb_addc(&b, c);
        } else if (!is_ws((unsigned char)c) && c != '<' && c != '>') {
            sb_addc(&b, c);
        }
    }
    char *r = sb_steal(&b);
    if (!r) r = xstrdup("");
    if (comment) {
        char *c = sb_steal(&cm);
        if (c) {
            *comment = rfc2047_decode(c);
            str_trim(*comment);
            free(c);
        } else {
            *comment = NULL;
        }
    } else {
        sb_free(&cm);
    }
    return r;
}

static void addr_push(mail_addr **v, size_t *n, size_t *cap, char *name, char *email)
{
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 4;
        *v = xrealloc(*v, *cap * sizeof(**v));
    }
    if (name && !*name) {
        free(name);
        name = NULL;
    }
    (*v)[*n].name = name;
    (*v)[*n].email = email;
    (*n)++;
}

static void parse_one_addr(const char *s, size_t n, mail_addr **v, size_t *cnt, size_t *cap)
{
    /* locate a top-level '<' */
    int inq = 0, depth = 0;
    ssize_t lt = -1, gt = -1;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (inq) {
            if (c == '\\' && i + 1 < n) i++;
            else if (c == '"') inq = 0;
        } else if (depth) {
            if (c == '\\' && i + 1 < n) i++;
            else if (c == '(') depth++;
            else if (c == ')') depth--;
        } else if (c == '"') {
            inq = 1;
        } else if (c == '(') {
            depth = 1;
        } else if (c == '<' && lt < 0) {
            lt = (ssize_t)i;
        } else if (c == '>' && lt >= 0 && gt < 0) {
            gt = (ssize_t)i;
        }
    }
    if (lt >= 0) {
        size_t ae = gt > lt ? (size_t)gt : n;
        const char *as = s + lt + 1;
        size_t al = ae - (size_t)lt - 1;
        /* obsolete source route "@a,@b:user@host" */
        const char *colon = memchr(as, ':', al);
        if (colon && al && as[0] == '@') {
            al -= (size_t)(colon + 1 - as);
            as = colon + 1;
        }
        char *email = clean_addr_spec(as, al, NULL);
        /* name: before '<' plus any text after '>' (rare) */
        char *name = unquote_phrase(s, (size_t)lt);
        if (!*name) {
            /* "<a@b> (Name)" */
            if (gt >= 0 && (size_t)gt + 1 < n) {
                char *cm = NULL;
                char *junk = clean_addr_spec(s + gt + 1, n - (size_t)gt - 1, &cm);
                free(junk);
                if (cm) {
                    free(name);
                    name = cm;
                }
            }
        }
        if (!*email && !*name) {
            free(email);
            free(name);
            return;
        }
        addr_push(v, cnt, cap, name, email);
        return;
    }
    char *cm = NULL;
    char *email = clean_addr_spec(s, n, &cm);
    if (!*email) {
        free(email);
        free(cm);
        return;
    }
    addr_push(v, cnt, cap, cm, email);
}

size_t addr_parse(const char *s, mail_addr **out)
{
    mail_addr *v = NULL;
    size_t n = 0, cap = 0;
    if (out) *out = NULL;
    if (!s) return 0;
    size_t len = strlen(s);
    size_t start = 0;
    int inq = 0, depth = 0, angle = 0;
    for (size_t i = 0; i <= len; i++) {
        char c = i < len ? s[i] : 0;
        if (i < len) {
            if (inq) {
                if (c == '\\' && i + 1 < len) i++;
                else if (c == '"') inq = 0;
                continue;
            }
            if (depth) {
                if (c == '\\' && i + 1 < len) i++;
                else if (c == '(') depth++;
                else if (c == ')') depth--;
                continue;
            }
            if (c == '"') { inq = 1; continue; }
            if (c == '(') { depth = 1; continue; }
            if (c == '<') { angle = 1; continue; }
            if (c == '>') { angle = 0; continue; }
            if (angle) continue;
            if (c == ':') {
                /* group name: discard what came before */
                start = i + 1;
                continue;
            }
            if (c != ',' && c != ';') continue;
        }
        if (i > start) parse_one_addr(s + start, i - start, &v, &n, &cap);
        start = i + 1;
        /* unbalanced: reset state at end of element (robustness) */
        angle = 0;
    }
    if (out) *out = v;
    else addr_free(v, n);
    return n;
}

void addr_free(mail_addr *a, size_t n)
{
    if (!a) return;
    for (size_t i = 0; i < n; i++) {
        free(a[i].name);
        free(a[i].email);
    }
    free(a);
}

char *addr_format(const mail_addr *a, int encode)
{
    if (!a) return xstrdup("");
    const char *email = a->email ? a->email : "";
    if (str_empty(a->name)) return xstrdup(email);
    if (!encode) {
        if (!*email) return xstrdup(a->name);
        /* a name with specials ("Doe, Jane") must be quoted, or it reads
         * back as several addresses */
        if (!strpbrk(a->name, "()<>[]:;@\\,.\"")) return xasprintf("%s <%s>", a->name, email);
        strbuf q;
        sb_init(&q);
        sb_addc(&q, '"');
        for (const char *p = a->name; *p; p++) {
            if (*p == '"' || *p == '\\') sb_addc(&q, '\\');
            sb_addc(&q, *p);
        }
        sb_printf(&q, "\" <%s>", email);
        return sb_steal(&q);
    }
    /* strip control characters (header injection) */
    char *nm = xstrdup(a->name);
    for (char *p = nm; *p; p++)
        if ((unsigned char)*p < 32 || *p == 127) *p = ' ';
    str_trim(nm);
    char *r;
    if (!*nm) {
        r = xstrdup(email);
    } else if (!str_is_ascii(nm)) {
        char *e = rfc2047_encode(nm);
        r = xasprintf("%s <%s>", e, email);
        free(e);
    } else if (strpbrk(nm, "()<>[]:;@\\,.\"")) {
        strbuf b;
        sb_init(&b);
        sb_addc(&b, '"');
        for (const char *p = nm; *p; p++) {
            if (*p == '"' || *p == '\\') sb_addc(&b, '\\');
            sb_addc(&b, *p);
        }
        sb_printf(&b, "\" <%s>", email);
        r = sb_steal(&b);
    } else {
        r = xasprintf("%s <%s>", nm, email);
    }
    free(nm);
    return r;
}

char *addr_list_format(const mail_addr *a, size_t n, int encode)
{
    strbuf b;
    sb_init(&b);
    size_t col = 4; /* approximate header name width */
    for (size_t i = 0; i < n; i++) {
        char *f = addr_format(&a[i], encode);
        size_t fl = strlen(f);
        const char *lastnl = strrchr(f, '\n');
        if (i) {
            if (encode && col + fl + 2 > 76) {
                sb_add(&b, ",\r\n ");
                col = 1;
            } else {
                sb_add(&b, ", ");
                col += 2;
            }
        }
        sb_add(&b, f);
        col = lastnl ? strlen(lastnl + 1) : col + fl;
        free(f);
    }
    char *r = sb_steal(&b);
    return r ? r : xstrdup("");
}

/* ======================================================================
 * composition
 * ==================================================================== */

typedef struct {
    char *hdr;  /* header lines, CRLF terminated */
    char *body; /* body, CRLF line endings */
} entity;

static void ent_free(entity *e)
{
    free(e->hdr);
    free(e->body);
    e->hdr = e->body = NULL;
}

static char *gen_boundary(void)
{
    char *u = gen_uuid();
    char *u2 = gen_uuid();
    strbuf b;
    sb_init(&b);
    sb_add(&b, "=_hoopoe_");
    for (const char *p = u; *p; p++)
        if (*p != '-') sb_addc(&b, *p);
    for (const char *p = u2; *p && b.len < 9 + 40; p++)
        if (*p != '-') sb_addc(&b, *p);
    free(u);
    free(u2);
    return sb_steal(&b);
}

/* single-line copy: CR/LF and other controls replaced by spaces */
static char *one_line(const char *s)
{
    char *r = xstrdup(s ? s : "");
    for (char *p = r; *p; p++)
        if ((unsigned char)*p < 32 && *p != '\t') *p = ' ';
    str_trim(r);
    return r;
}

/* fold an ASCII header at whitespace; name is included in the length */
static void add_folded(strbuf *out, const char *name, const char *value)
{
    size_t col = strlen(name) + 2;
    sb_printf(out, "%s: ", name);
    const char *p = value;
    int first = 1;
    while (*p) {
        const char *ws = p;
        while (*p == ' ' || *p == '\t') p++;
        const char *w = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        if (*p == '\r' || *p == '\n') {
            /* pre-folded (rfc2047_encode output): copy the fold */
            sb_addn(out, ws, (size_t)(p - ws));
            while (*p == '\r' || *p == '\n' || *p == ' ' || *p == '\t') p++;
            sb_add(out, "\r\n ");
            col = 1;
            first = 1;
            continue;
        }
        size_t wl = (size_t)(p - w);
        if (wl == 0) break;
        if (!first && col + 1 + wl > 76) {
            sb_add(out, "\r\n ");
            col = 1;
        } else if (!first) {
            sb_addn(out, ws, (size_t)(w - ws) ? (size_t)(w - ws) : 1);
            col += (size_t)(w - ws) ? (size_t)(w - ws) : 1;
        } else if (w > ws && col > 0 && out->len && out->s[out->len - 1] != ' ') {
            sb_addn(out, ws, (size_t)(w - ws));
            col += (size_t)(w - ws);
        }
        sb_addn(out, w, wl);
        col += wl;
        first = 0;
    }
    sb_add(out, "\r\n");
}

static int needs_qp(const char *s, size_t len)
{
    size_t col = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x80 || (c < 32 && c != '\n' && c != '\t' && c != '\r')) return 1;
        if (c == '\n') col = 0;
        else if (++col > 998) return 1;
    }
    return 0;
}

/* LF (or CRLF) -> CRLF */
static char *to_crlf(const char *s, size_t len)
{
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\r') continue;
        if (s[i] == '\n') sb_add(&b, "\r\n");
        else sb_addc(&b, s[i]);
    }
    char *r = sb_steal(&b);
    return r ? r : xstrdup("");
}

static int ends_crlf(const char *s)
{
    size_t l = strlen(s);
    return l >= 2 && s[l - 2] == '\r' && s[l - 1] == '\n';
}

static entity make_text_entity(const char *type_params, const char *text)
{
    entity e;
    const char *t = text ? text : "";
    size_t l = strlen(t);
    if (needs_qp(t, l)) {
        /* drop CRs first; qp_encode turns \n into CRLF */
        char *lf = xstrdup(t);
        size_t nl = norm_newlines(lf, l);
        e.body = qp_encode(lf, nl);
        free(lf);
        e.hdr = xasprintf("Content-Type: %s\r\nContent-Transfer-Encoding: quoted-printable\r\n",
                          type_params);
    } else {
        e.body = to_crlf(t, l);
        e.hdr = xasprintf("Content-Type: %s\r\nContent-Transfer-Encoding: 7bit\r\n", type_params);
    }
    if (*e.body && !ends_crlf(e.body)) {
        char *b = xasprintf("%s\r\n", e.body);
        free(e.body);
        e.body = b;
    }
    return e;
}

static entity make_multipart(const char *subtype, entity *parts, size_t n)
{
    entity e;
    char *bd = gen_boundary();
    e.hdr = xasprintf("Content-Type: multipart/%s;\r\n boundary=\"%s\"\r\n", subtype, bd);
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < n; i++) {
        sb_printf(&b, "--%s\r\n", bd);
        sb_add(&b, parts[i].hdr);
        sb_add(&b, "\r\n");
        sb_add(&b, parts[i].body);
        if (*parts[i].body && !ends_crlf(parts[i].body)) sb_add(&b, "\r\n");
        /* the CRLF before the next delimiter belongs to the delimiter, so
         * an extra one keeps the part's own final line break */
        sb_add(&b, "\r\n");
    }
    sb_printf(&b, "--%s--\r\n", bd);
    e.body = sb_steal(&b);
    free(bd);
    return e;
}

static char *sanitize_token(const char *s)
{
    strbuf b;
    sb_init(&b);
    for (const char *p = s; p && *p; p++)
        if (isalnum((unsigned char)*p) || *p == '-') sb_addc(&b, (char)toupper((unsigned char)*p));
    return sb_steal(&b);
}

static char *ics_method_upper(const char *ics)
{
    const char *p = ics;
    while (p && *p) {
        if (strncasecmp(p, "METHOD:", 7) == 0) {
            const char *v = p + 7;
            size_t n = 0;
            while (v[n] && (isalnum((unsigned char)v[n]) || v[n] == '-')) n++;
            if (n) {
                char *t = xstrndup(v, n);
                char *u = sanitize_token(t);
                free(t);
                return u;
            }
        }
        p = strchr(p, '\n');
        if (p) p++;
    }
    return NULL;
}

static entity make_ics_attachment(const char *ics)
{
    entity e;
    char *crlf = to_crlf(ics, strlen(ics));
    e.body = base64_encode((const unsigned char *)crlf, strlen(crlf), 1);
    free(crlf);
    e.hdr = xstrdup("Content-Type: application/ics; name=\"invite.ics\"\r\n"
                    "Content-Disposition: attachment; filename=\"invite.ics\"\r\n"
                    "Content-Transfer-Encoding: base64\r\n");
    return e;
}

static entity make_calendar_entity(const char *ics, const char *method_in)
{
    entity e;
    char *method = ics_method_upper(ics);
    if (!method || !*method) {
        free(method);
        method = sanitize_token(method_in);
    }
    if (!method || !*method) str_replace(&method, "PUBLISH");
    char *crlf = to_crlf(ics, strlen(ics));
    if (*crlf && !ends_crlf(crlf)) {
        char *t = xasprintf("%s\r\n", crlf);
        free(crlf);
        crlf = t;
    }
    if (needs_qp(crlf, strlen(crlf))) {
        e.body = base64_encode((const unsigned char *)crlf, strlen(crlf), 1);
        e.hdr = xasprintf("Content-Type: text/calendar; charset=utf-8; method=%s\r\n"
                          "Content-Transfer-Encoding: base64\r\n", method);
        free(crlf);
    } else {
        e.body = crlf;
        e.hdr = xasprintf("Content-Type: text/calendar; charset=utf-8; method=%s\r\n"
                          "Content-Transfer-Encoding: 7bit\r\n", method);
    }
    free(method);
    return e;
}

/* RFC 2231 parameter value(s), split into continuations when long */
static void add_2231_param(strbuf *b, const char *pname, const char *utf8)
{
    static const char hex[] = "0123456789ABCDEF";
    strbuf enc;
    sb_init(&enc);
    for (const unsigned char *p = (const unsigned char *)utf8; *p; p++) {
        if (isalnum(*p) || strchr("!#$&+-.^_`|~", *p)) {
            sb_addc(&enc, (char)*p);
        } else {
            sb_addc(&enc, '%');
            sb_addc(&enc, hex[*p >> 4]);
            sb_addc(&enc, hex[*p & 15]);
        }
    }
    const char *s = enc.s ? enc.s : "";
    size_t len = enc.len;
    if (len + 8 <= 60) {
        sb_printf(b, ";\r\n %s*=UTF-8''%s", pname, s);
    } else {
        size_t pos = 0;
        int idx = 0;
        while (pos < len) {
            size_t n = len - pos > 60 ? 60 : len - pos;
            /* don't split a %XX escape */
            if (pos + n < len) {
                if (n >= 1 && s[pos + n - 1] == '%') n -= 1;
                else if (n >= 2 && s[pos + n - 2] == '%') n -= 2;
            }
            sb_printf(b, ";\r\n %s*%d*=%s", pname, idx, idx == 0 ? "UTF-8''" : "");
            sb_addn(b, s + pos, n);
            pos += n;
            idx++;
        }
    }
    sb_free(&enc);
}

static char *quote_param(const char *s)
{
    strbuf b;
    sb_init(&b);
    sb_addc(&b, '"');
    for (const char *p = s; *p; p++) {
        if (*p == '"' || *p == '\\') sb_addc(&b, '\\');
        sb_addc(&b, *p);
    }
    sb_addc(&b, '"');
    return sb_steal(&b);
}

static entity make_attachment_entity(const char *type, const char *name, const char *data,
                                     size_t len)
{
    entity e;
    char *clean = one_line(name);
    for (char *p = clean; *p; p++)
        if (*p == '/' || *p == '\\') *p = '_';
    if (!*clean) str_replace(&clean, "attachment");
    strbuf h;
    sb_init(&h);
    char *fallback;
    if (str_is_ascii(clean)) {
        fallback = quote_param(clean);
    } else {
        /* encoded words inside quotes (Gmail/Outlook style); folding
         * between the words is legal FWS inside a quoted-string */
        char *ew = rfc2047_encode(clean);
        fallback = xasprintf("\"%s\"", ew);
        free(ew);
    }
    sb_printf(&h, "Content-Type: %s;\r\n name=%s\r\n", type, fallback);
    sb_add(&h, "Content-Disposition: attachment");
    if (str_is_ascii(clean) && strlen(clean) < 60) {
        sb_printf(&h, ";\r\n filename=%s", fallback);
    } else {
        sb_printf(&h, ";\r\n filename=%s", fallback);
        add_2231_param(&h, "filename", clean);
    }
    sb_add(&h, "\r\nContent-Transfer-Encoding: base64\r\n");
    e.hdr = sb_steal(&h);
    e.body = base64_encode((const unsigned char *)data, len, 1);
    if (!*e.body) str_replace(&e.body, "\r\n");
    free(fallback);
    free(clean);
    return e;
}

static int valid_type_string(const char *t)
{
    if (!t || !valid_mime_type(t)) return 0;
    return 1;
}

char *mime_build(const compose_t *c, size_t *len, char **msgid, char **err)
{
    if (err) *err = NULL;
    if (msgid) *msgid = NULL;
    if (len) *len = 0;
    if (!c) {
        if (err) *err = xstrdup("nothing to build");
        return NULL;
    }

    /* attachments first: they can fail */
    size_t natt = c->natt;
    entity *atts = natt ? xcalloc(natt, sizeof(entity)) : NULL;
    for (size_t i = 0; i < natt; i++) {
        const attachment_t *a = &c->att[i];
        char *data = NULL;
        size_t dl = 0;
        int own = 0;
        if (a->data) {
            data = a->data;
            dl = a->len;
        } else if (a->path) {
            data = read_file(a->path, &dl);
            own = 1;
            if (!data) {
                if (err) *err = xasprintf("cannot read attachment %s", a->path);
                for (size_t k = 0; k < i; k++) ent_free(&atts[k]);
                free(atts);
                return NULL;
            }
        } else {
            data = "";
            dl = 0;
        }
        const char *name = a->name;
        if (str_empty(name) && a->path) {
            const char *sl = strrchr(a->path, '/');
            name = sl ? sl + 1 : a->path;
        }
        if (str_empty(name)) name = "attachment";
        char *type = NULL;
        if (!str_empty(a->type)) {
            type = str_lower(one_line(a->type));
        } else if (a->path) {
            type = mime_type_for_file(a->path);
        } else if (strchr(name, '.')) {
            type = mime_type_for_file(name);
        }
        if (type) {
            /* keep only "type/subtype" (drop parameters from `file`) */
            char *semi = strchr(type, ';');
            if (semi) *semi = 0;
            str_trim(type);
        }
        if (!valid_type_string(type)) str_replace(&type, "application/octet-stream");
        atts[i] = make_attachment_entity(type, name, data, dl);
        free(type);
        if (own) free(data);
    }

    strbuf h;
    sb_init(&h);
    char *date = rfc2822_format_date(time(NULL));
    sb_printf(&h, "Date: %s\r\n", date);
    free(date);

    mail_addr *fa = NULL;
    size_t nf = addr_parse(c->from, &fa);
    char *from_addr = nf ? xstrdup(fa[0].email) : one_line(c->from);
    if (nf) {
        char *f = addr_list_format(fa, nf, 1);
        sb_printf(&h, "From: %s\r\n", f);
        free(f);
    } else if (c->from) {
        char *f = one_line(c->from);
        sb_printf(&h, "From: %s\r\n", f);
        free(f);
    }
    addr_free(fa, nf);

    const char *lists[2][2] = {{"To", c->to}, {"Cc", c->cc}};
    for (int k = 0; k < 2; k++) {
        mail_addr *v = NULL;
        size_t n = addr_parse(lists[k][1], &v);
        if (n) {
            char *f = addr_list_format(v, n, 1);
            sb_printf(&h, "%s: %s\r\n", lists[k][0], f);
            free(f);
        }
        addr_free(v, n);
    }
    {
        char *s = one_line(c->subject);
        char *e = rfc2047_encode(s);
        add_folded(&h, "Subject", e);
        free(e);
        free(s);
    }
    char *mid = gen_message_id(from_addr);
    free(from_addr);
    sb_printf(&h, "Message-ID: %s\r\n", mid);
    if (!str_empty(c->in_reply_to)) {
        char *s = one_line(c->in_reply_to);
        if (*s) sb_printf(&h, "In-Reply-To: %s\r\n", s);
        free(s);
    }
    if (!str_empty(c->references)) {
        char *s = one_line(c->references);
        if (*s) add_folded(&h, "References", s);
        free(s);
    }
    sb_add(&h, "MIME-Version: 1.0\r\n");
    sb_add(&h, "User-Agent: hoopoe/" PACKAGE_VERSION "\r\n");
    if (!str_empty(c->extra_headers)) {
        const char *p = c->extra_headers;
        while (*p) {
            const char *e = strchr(p, '\n');
            size_t l = e ? (size_t)(e - p) : strlen(p);
            size_t cl = l;
            if (cl && p[cl - 1] == '\r') cl--;
            if (cl && !str_istarts(p, "bcc:")) {
                int ok = 1;
                if (p[0] != ' ' && p[0] != '\t') {
                    const char *col = memchr(p, ':', cl);
                    ok = col && col > p;
                    for (const char *q = p; ok && q < col; q++)
                        if ((unsigned char)*q <= 32 || (unsigned char)*q >= 127) ok = 0;
                }
                if (ok) {
                    sb_addn(&h, p, cl);
                    sb_add(&h, "\r\n");
                }
            }
            if (!e) break;
            p = e + 1;
        }
    }

    /* body structure */
    entity text = make_text_entity("text/plain; charset=utf-8", c->body);
    entity top;
    if (!str_empty(c->calendar)) {
        entity alt[2];
        alt[0] = text;
        alt[1] = make_calendar_entity(c->calendar, c->cal_method);
        entity a = make_multipart("alternative", alt, 2);
        ent_free(&alt[0]);
        ent_free(&alt[1]);
        /* like Gmail and Thunderbird: the calendar data also as an
         * invite.ics attachment, for programs that ignore the inline part */
        entity ics = make_ics_attachment(c->calendar);
        entity *parts = xcalloc(natt + 2, sizeof(entity));
        parts[0] = a;
        parts[1] = ics;
        for (size_t i = 0; i < natt; i++) parts[i + 2] = atts[i];
        top = make_multipart("mixed", parts, natt + 2);
        free(parts);
        ent_free(&a);
        ent_free(&ics);
    } else if (natt) {
        entity *parts = xcalloc(natt + 1, sizeof(entity));
        parts[0] = text;
        for (size_t i = 0; i < natt; i++) parts[i + 1] = atts[i];
        top = make_multipart("mixed", parts, natt + 1);
        free(parts);
        ent_free(&text);
    } else {
        top = text;
    }
    for (size_t i = 0; i < natt; i++) ent_free(&atts[i]);
    free(atts);

    if (c->body_filter) {
        char *nh = NULL, *nb = NULL, *ferr = NULL;
        if (c->body_filter(c->body_filter_ud, top.hdr, top.body, &nh, &nb, &ferr) < 0) {
            if (err) *err = ferr ? ferr : xstrdup("signing/encryption failed");
            else free(ferr);
            ent_free(&top);
            sb_free(&h);
            free(mid);
            return NULL;
        }
        ent_free(&top);
        top.hdr = nh;
        top.body = nb;
    }

    sb_add(&h, top.hdr);
    sb_add(&h, "\r\n");
    if (strncmp(top.hdr, "Content-Type: multipart/", 24) == 0)
        sb_add(&h, "This is a multi-part message in MIME format.\r\n\r\n");
    sb_add(&h, top.body);
    ent_free(&top);

    if (msgid) *msgid = mid;
    else free(mid);
    if (len) *len = h.len;
    return sb_steal(&h);
}

void compose_free(compose_t *c)
{
    if (!c) return;
    free(c->from);
    free(c->to);
    free(c->cc);
    free(c->bcc);
    free(c->subject);
    free(c->in_reply_to);
    free(c->references);
    free(c->body);
    for (size_t i = 0; i < c->natt; i++) {
        free(c->att[i].path);
        free(c->att[i].name);
        free(c->att[i].type);
        free(c->att[i].data);
    }
    free(c->att);
    free(c->calendar);
    free(c->cal_method);
    free(c->extra_headers);
    memset(c, 0, sizeof(*c));
}
