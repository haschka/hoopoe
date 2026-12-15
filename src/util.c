/* util.c - shared helpers for hoopoe */
#include "config.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <iconv.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- memory ---------------------------------------------------------- */

static void oom(void)
{
    fputs("hoopoe: out of memory\n", stderr);
    abort();
}

void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) oom();
    return p;
}

void *xcalloc(size_t n, size_t m)
{
    void *p = calloc(n ? n : 1, m ? m : 1);
    if (!p) oom();
    return p;
}

void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p) oom();
    return p;
}

char *xstrdup(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

char *xstrndup(const char *s, size_t n)
{
    if (!s) return NULL;
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

char *xvasprintf(const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) n = 0;
    char *p = xmalloc((size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    return p;
}

char *xasprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *p = xvasprintf(fmt, ap);
    va_end(ap);
    return p;
}

void str_replace(char **p, const char *s)
{
    char *n = xstrdup(s);
    free(*p);
    *p = n;
}

/* ---- strbuf ---------------------------------------------------------- */

void sb_init(strbuf *b)
{
    b->s = xmalloc(64);
    b->s[0] = 0;
    b->len = 0;
    b->cap = 64;
}

void sb_free(strbuf *b)
{
    free(b->s);
    b->s = NULL;
    b->len = b->cap = 0;
}

void sb_clear(strbuf *b)
{
    if (!b->s) sb_init(b);
    b->len = 0;
    b->s[0] = 0;
}

static void sb_grow(strbuf *b, size_t extra)
{
    if (!b->s) sb_init(b);
    if (b->len + extra + 1 <= b->cap) return;
    size_t nc = b->cap * 2;
    while (nc < b->len + extra + 1) nc *= 2;
    b->s = xrealloc(b->s, nc);
    b->cap = nc;
}

void sb_addn(strbuf *b, const char *s, size_t n)
{
    sb_grow(b, n);
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

void sb_add(strbuf *b, const char *s)
{
    if (s) sb_addn(b, s, strlen(s));
}

void sb_addc(strbuf *b, char c)
{
    sb_grow(b, 1);
    b->s[b->len++] = c;
    b->s[b->len] = 0;
}

void sb_printf(strbuf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *p = xvasprintf(fmt, ap);
    va_end(ap);
    sb_add(b, p);
    free(p);
}

char *sb_steal(strbuf *b)
{
    if (!b->s) sb_init(b);
    char *s = b->s;
    b->s = NULL;
    b->len = b->cap = 0;
    return s;
}

/* ---- strlist --------------------------------------------------------- */

void sl_init(strlist *l)
{
    l->v = NULL;
    l->n = l->cap = 0;
}

void sl_push_own(strlist *l, char *s)
{
    if (l->n + 1 >= l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->v = xrealloc(l->v, l->cap * sizeof(char *));
    }
    l->v[l->n++] = s;
    l->v[l->n] = NULL;
}

void sl_push(strlist *l, const char *s)
{
    sl_push_own(l, xstrdup(s));
}

void sl_free(strlist *l)
{
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    sl_init(l);
}

int sl_contains_ci(const strlist *l, const char *s)
{
    for (size_t i = 0; i < l->n; i++)
        if (str_ieq(l->v[i], s)) return 1;
    return 0;
}

void sl_split(strlist *out, const char *s, char sep, int trim)
{
    if (!s) return;
    const char *p = s;
    for (;;) {
        const char *e = strchr(p, sep);
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *item = xstrndup(p, n);
        if (trim) str_trim(item);
        if (!trim || *item) sl_push_own(out, item);
        else free(item);
        if (!e) break;
        p = e + 1;
    }
}

/* ---- strings --------------------------------------------------------- */

char *str_trim(char *s)
{
    if (!s) return s;
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
    return s;
}

int str_ieq(const char *a, const char *b)
{
    if (!a || !b) return a == b;
    return strcasecmp(a, b) == 0;
}

int str_istarts(const char *s, const char *prefix)
{
    if (!s || !prefix) return 0;
    return strncasecmp(s, prefix, strlen(prefix)) == 0;
}

const char *str_istr(const char *hay, const char *needle)
{
    if (!hay || !needle) return NULL;
    size_t n = strlen(needle);
    if (!n) return hay;
    for (; *hay; hay++)
        if (strncasecmp(hay, needle, n) == 0) return hay;
    return NULL;
}

char *str_lower(char *s)
{
    for (char *p = s; p && *p; p++) *p = (char)tolower((unsigned char)*p);
    return s;
}

int str_is_ascii(const char *s)
{
    for (; s && *s; s++)
        if ((unsigned char)*s >= 0x80) return 0;
    return 1;
}

int str_empty(const char *s)
{
    return !s || !*s;
}

char *str_subst(const char *s, const char *from, const char *to)
{
    strbuf b;
    sb_init(&b);
    size_t fl = strlen(from);
    while (*s) {
        if (fl && strncmp(s, from, fl) == 0) {
            sb_add(&b, to);
            s += fl;
        } else {
            sb_addc(&b, *s++);
        }
    }
    return sb_steal(&b);
}

char *shell_quote(const char *s)
{
    strbuf b;
    sb_init(&b);
    sb_addc(&b, '\'');
    for (; *s; s++) {
        if (*s == '\'') sb_add(&b, "'\\''");
        else sb_addc(&b, *s);
    }
    sb_addc(&b, '\'');
    return sb_steal(&b);
}

/* ---- base64 ---------------------------------------------------------- */

static const char b64tab[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *base64_encode(const unsigned char *in, size_t len, int wrap76)
{
    strbuf b;
    sb_init(&b);
    int col = 0;
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        if (i + 1 < len) v |= (unsigned)in[i + 1] << 8;
        if (i + 2 < len) v |= in[i + 2];
        char q[4];
        q[0] = b64tab[(v >> 18) & 63];
        q[1] = b64tab[(v >> 12) & 63];
        q[2] = i + 1 < len ? b64tab[(v >> 6) & 63] : '=';
        q[3] = i + 2 < len ? b64tab[v & 63] : '=';
        sb_addn(&b, q, 4);
        col += 4;
        if (wrap76 && col >= 76 && i + 3 < len) {
            sb_add(&b, "\r\n");
            col = 0;
        }
    }
    if (wrap76 && len) sb_add(&b, "\r\n");
    return sb_steal(&b);
}

static int b64val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

unsigned char *base64_decode(const char *in, size_t len, size_t *outlen)
{
    unsigned char *out = xmalloc(len / 4 * 3 + 4);
    size_t o = 0;
    unsigned v = 0;
    int bits = 0;
    for (size_t i = 0; i < len; i++) {
        if (in[i] == '=') break;
        int d = b64val((unsigned char)in[i]);
        if (d < 0) continue;
        v = (v << 6) | (unsigned)d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (unsigned char)((v >> bits) & 0xff);
        }
    }
    out[o] = 0;
    if (outlen) *outlen = o;
    return out;
}

/* ---- quoted printable ------------------------------------------------ */

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

char *qp_decode(const char *in, size_t len, size_t *outlen, int header_mode)
{
    char *out = xmalloc(len + 1);
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        char c = in[i];
        if (c == '=') {
            if (i + 2 < len && hexval((unsigned char)in[i + 1]) >= 0 &&
                hexval((unsigned char)in[i + 2]) >= 0) {
                out[o++] = (char)(hexval((unsigned char)in[i + 1]) * 16 +
                                  hexval((unsigned char)in[i + 2]));
                i += 2;
                continue;
            }
            /* soft line break: "=" followed by optional whitespace + EOL */
            size_t j = i + 1;
            while (j < len && (in[j] == ' ' || in[j] == '\t')) j++;
            if (j < len && in[j] == '\r') j++;
            if (j < len && in[j] == '\n') {
                i = j;
                continue;
            }
            if (j >= len) break;
            out[o++] = c;
        } else if (header_mode && c == '_') {
            out[o++] = ' ';
        } else {
            out[o++] = c;
        }
    }
    out[o] = 0;
    if (outlen) *outlen = o;
    return out;
}

char *qp_encode(const char *in, size_t len)
{
    strbuf b;
    sb_init(&b);
    int col = 0;
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '\r') continue;
        if (c == '\n') {
            sb_add(&b, "\r\n");
            col = 0;
            continue;
        }
        char enc[4];
        int n;
        int next_is_eol = (i + 1 >= len || in[i + 1] == '\n' || in[i + 1] == '\r');
        if ((c >= 33 && c <= 126 && c != '=') ||
            ((c == ' ' || c == '\t') && !next_is_eol)) {
            enc[0] = (char)c;
            n = 1;
        } else {
            enc[0] = '=';
            enc[1] = hex[c >> 4];
            enc[2] = hex[c & 15];
            n = 3;
        }
        /* never split a UTF-8 sequence across a soft break if avoidable */
        if (col + n > 75) {
            sb_add(&b, "=\r\n");
            col = 0;
        }
        sb_addn(&b, enc, (size_t)n);
        col += n;
    }
    return sb_steal(&b);
}

/* ---- charset conversion ---------------------------------------------- */

static int utf8_valid(const char *s, size_t len)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0;
    while (i < len) {
        unsigned c = p[i];
        int n;
        if (c < 0x80) n = 0;
        else if ((c & 0xe0) == 0xc0 && c >= 0xc2) n = 1;
        else if ((c & 0xf0) == 0xe0) n = 2;
        else if ((c & 0xf8) == 0xf0 && c <= 0xf4) n = 3;
        else return 0;
        if (n && i + (size_t)n >= len) return 0;
        for (int k = 1; k <= n; k++)
            if ((p[i + (size_t)k] & 0xc0) != 0x80) return 0;
        i += (size_t)n + 1;
    }
    return 1;
}

/* copy UTF-8, replacing invalid sequences with U+FFFD */
static char *utf8_repair(const char *s, size_t len)
{
    strbuf b;
    sb_init(&b);
    size_t i = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (i < len) {
        unsigned c = p[i];
        int n = -1;
        if (c < 0x80) n = 0;
        else if ((c & 0xe0) == 0xc0 && c >= 0xc2) n = 1;
        else if ((c & 0xf0) == 0xe0) n = 2;
        else if ((c & 0xf8) == 0xf0 && c <= 0xf4) n = 3;
        int ok = n >= 0;
        if (ok && n > 0) {
            if (i + (size_t)n >= len) ok = 0;
            for (int k = 1; ok && k <= n; k++)
                if ((p[i + (size_t)k] & 0xc0) != 0x80) ok = 0;
        }
        if (ok) {
            sb_addn(&b, s + i, (size_t)n + 1);
            i += (size_t)n + 1;
        } else {
            sb_add(&b, "\xef\xbf\xbd");
            i++;
        }
    }
    return sb_steal(&b);
}

static char *iconv_convert(iconv_t cd, const char *in, size_t len)
{
    strbuf b;
    sb_init(&b);
    char outbuf[4096];
    char *ip = (char *)in;
    size_t il = len;
    while (il > 0) {
        char *op = outbuf;
        size_t ol = sizeof(outbuf);
        size_t r = iconv(cd, &ip, &il, &op, &ol);
        sb_addn(&b, outbuf, sizeof(outbuf) - ol);
        if (r == (size_t)-1) {
            if (errno == E2BIG) continue;
            /* EILSEQ or EINVAL: emit replacement and skip a byte */
            sb_add(&b, "\xef\xbf\xbd");
            ip++;
            il--;
            iconv(cd, NULL, NULL, NULL, NULL);
        }
    }
    char *op = outbuf;
    size_t ol = sizeof(outbuf);
    iconv(cd, NULL, NULL, &op, &ol);
    sb_addn(&b, outbuf, sizeof(outbuf) - ol);
    return sb_steal(&b);
}

/* does s contain at least one well-formed multi-byte UTF-8 sequence? */
static int has_utf8_multibyte(const char *s, size_t len)
{
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < len; i++) {
        int n = p[i] >= 0xf0 && p[i] < 0xf5 ? 3 : p[i] >= 0xe0 ? (p[i] < 0xf0 ? 2 : 0)
              : p[i] >= 0xc2 ? 1 : 0;
        if (!n || i + (size_t)n >= len) continue;
        int ok = 1;
        for (int k = 1; k <= n; k++)
            if ((p[i + k] & 0xc0) != 0x80) ok = 0;
        if (ok) return 1;
    }
    return 0;
}

char *charset_to_utf8(const char *in, size_t len, const char *charset)
{
    if (!in) return xstrdup("");
    /* labels that say nothing about the bytes */
    if (charset && (str_ieq(charset, "unknown-8bit") || str_ieq(charset, "x-unknown") ||
                    str_ieq(charset, "unknown") || str_ieq(charset, "x-user-defined") ||
                    str_ieq(charset, "default")))
        charset = NULL;
    if (str_empty(charset) || str_ieq(charset, "utf-8") || str_ieq(charset, "utf8") ||
        str_ieq(charset, "us-ascii") || str_ieq(charset, "ascii")) {
        if (utf8_valid(in, len)) return xstrndup(in, len);
        /* invalid as UTF-8: unlabelled or "ascii" 8-bit text is nearly
         * always windows-1252, and so is "utf-8" text without a single
         * real UTF-8 sequence (a mislabelled Latin-1 mail); otherwise it
         * is damaged UTF-8 */
        if (str_empty(charset) || str_ieq(charset, "us-ascii") || str_ieq(charset, "ascii") ||
            !has_utf8_multibyte(in, len))
            charset = "WINDOWS-1252";
        else
            return utf8_repair(in, len);
    }
    /* ISO-8859-1 is almost always really windows-1252 */
    const char *cs = charset;
    if (str_ieq(cs, "iso-8859-1") || str_ieq(cs, "latin1") || str_ieq(cs, "iso8859-1"))
        cs = "WINDOWS-1252";
    if (str_ieq(cs, "ks_c_5601-1987")) cs = "CP949";
    if (str_ieq(cs, "gb2312")) cs = "GB18030";
    if (str_ieq(cs, "iso-8859-8-i") || str_ieq(cs, "iso-8859-8-e")) cs = "ISO-8859-8";
    if (str_ieq(cs, "iso-8859-6-i") || str_ieq(cs, "iso-8859-6-e")) cs = "ISO-8859-6";
    if (str_ieq(cs, "x-mac-roman") || str_ieq(cs, "mac") || str_ieq(cs, "macintosh")) cs = "MACINTOSH";
    if (str_ieq(cs, "x-sjis") || str_ieq(cs, "shift-jis")) cs = "SHIFT_JIS";
    if (str_ieq(cs, "x-euc-jp")) cs = "EUC-JP";
    iconv_t cd = iconv_open("UTF-8", cs);
    if (cd == (iconv_t)-1) {
        /* a charset iconv does not know: keep UTF-8 as such, read
         * anything else as windows-1252 rather than lose every letter */
        if (utf8_valid(in, len)) return xstrndup(in, len);
        cd = iconv_open("UTF-8", "WINDOWS-1252");
        if (cd == (iconv_t)-1) return utf8_repair(in, len);
    }
    char *r = iconv_convert(cd, in, len);
    iconv_close(cd);
    return r;
}

char *utf8_sanitize(const char *s, size_t len)
{
    char *r = utf8_repair(s, len);
    char *w = r;
    for (char *p = r; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\r') continue;
        if (c < 32 && c != '\n' && c != '\t') continue;
        if (c == 0x7f) continue;
        *w++ = (char)c;
    }
    *w = 0;
    return r;
}

/* ---- RFC 2047 -------------------------------------------------------- */

char *rfc2047_decode(const char *in)
{
    if (!in) return xstrdup("");
    strbuf out, pend, rawrun;
    sb_init(&out);
    sb_init(&pend);
    sb_init(&rawrun); /* text outside encoded words: raw 8-bit, own charset guess */
    char pend_cs[64] = "";
    const char *p = in;
    const char *last_word_end = NULL;

    while (*p) {
        if (p[0] == '=' && p[1] == '?') {
            const char *cs = p + 2;
            const char *q1 = strchr(cs, '?');
            if (q1 && q1[1] && q1[2] == '?') {
                char enc = (char)toupper((unsigned char)q1[1]);
                const char *txt = q1 + 3;
                const char *end = strstr(txt, "?=");
                if (end && (enc == 'B' || enc == 'Q')) {
                    char csname[64];
                    size_t csl = (size_t)(q1 - cs);
                    if (csl >= sizeof(csname)) csl = sizeof(csname) - 1;
                    memcpy(csname, cs, csl);
                    csname[csl] = 0;
                    char *star = strchr(csname, '*'); /* RFC 2231 language */
                    if (star) *star = 0;
                    /* whitespace between adjacent encoded words is dropped,
                     * which out already handles by not having appended it */
                    if (rawrun.len) {
                        char *u = charset_to_utf8(rawrun.s, rawrun.len, NULL);
                        sb_add(&out, u);
                        free(u);
                        sb_clear(&rawrun);
                    }
                    if (pend.len && !str_ieq(pend_cs, csname)) {
                        char *u = charset_to_utf8(pend.s, pend.len, pend_cs);
                        sb_add(&out, u);
                        free(u);
                        sb_clear(&pend);
                    }
                    snprintf(pend_cs, sizeof(pend_cs), "%s", csname);
                    size_t dl;
                    char *dec;
                    if (enc == 'B')
                        dec = (char *)base64_decode(txt, (size_t)(end - txt), &dl);
                    else
                        dec = qp_decode(txt, (size_t)(end - txt), &dl, 1);
                    sb_addn(&pend, dec, dl);
                    free(dec);
                    p = end + 2;
                    last_word_end = p;
                    continue;
                }
            }
        }
        /* plain text. skip whitespace that only separates two encoded words */
        if (last_word_end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
            const char *q = p;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            if (q[0] == '=' && q[1] == '?') {
                p = q;
                continue;
            }
        }
        if (pend.len) {
            char *u = charset_to_utf8(pend.s, pend.len, pend_cs);
            sb_add(&out, u);
            free(u);
            sb_clear(&pend);
        }
        last_word_end = NULL;
        sb_addc(&rawrun, *p++);
    }
    if (pend.len) {
        char *u = charset_to_utf8(pend.s, pend.len, pend_cs);
        sb_add(&out, u);
        free(u);
    }
    if (rawrun.len) {
        char *u = charset_to_utf8(rawrun.s, rawrun.len, NULL);
        sb_add(&out, u);
        free(u);
    }
    sb_free(&pend);
    sb_free(&rawrun);
    /* raw 8-bit headers: make sure we return valid UTF-8 */
    char *raw = sb_steal(&out);
    char *r = charset_to_utf8(raw, strlen(raw), "utf-8");
    free(raw);
    return r;
}

char *rfc2047_encode(const char *s)
{
    if (!s) return xstrdup("");
    if (str_is_ascii(s)) return xstrdup(s);
    strbuf b;
    sb_init(&b);
    size_t len = strlen(s), i = 0;
    int first = 1;
    while (i < len) {
        /* 45 raw bytes -> 60 base64 chars, word length < 75 */
        size_t n = 0;
        while (i + n < len) {
            int cl = 1;
            unsigned char c = (unsigned char)s[i + n];
            if (c >= 0xf0) cl = 4;
            else if (c >= 0xe0) cl = 3;
            else if (c >= 0xc0) cl = 2;
            if (n + (size_t)cl > 45) break;
            n += (size_t)cl;
        }
        if (n == 0) n = len - i;
        char *e = base64_encode((const unsigned char *)s + i, n, 0);
        if (!first) sb_add(&b, "\r\n ");
        sb_printf(&b, "=?UTF-8?B?%s?=", e);
        free(e);
        first = 0;
        i += n;
    }
    return sb_steal(&b);
}

/* ---- dates ----------------------------------------------------------- */

static long days_from_civil(long y, unsigned m, unsigned d)
{
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long)doe - 719468;
}

time_t rfc2822_parse_date(const char *s)
{
    static const char *months[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                   "jul", "aug", "sep", "oct", "nov", "dec"};
    if (!s) return (time_t)-1;
    const char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    /* optional weekday */
    if (isalpha((unsigned char)*p)) {
        while (*p && *p != ',' && !isdigit((unsigned char)*p)) p++;
        if (*p == ',') p++;
    }
    while (*p && isspace((unsigned char)*p)) p++;
    if (!isdigit((unsigned char)*p)) return (time_t)-1;
    int day = (int)strtol(p, (char **)&p, 10);
    while (*p && (isspace((unsigned char)*p) || *p == '-')) p++;
    int mon = -1;
    for (int i = 0; i < 12; i++)
        if (strncasecmp(p, months[i], 3) == 0) mon = i;
    if (mon < 0) return (time_t)-1;
    while (*p && isalpha((unsigned char)*p)) p++;
    while (*p && (isspace((unsigned char)*p) || *p == '-')) p++;
    if (!isdigit((unsigned char)*p)) return (time_t)-1;
    const char *ys = p;
    long year = strtol(p, (char **)&p, 10);
    if (p - ys <= 2) year += year < 50 ? 2000 : 1900;
    else if (p - ys == 3) year += 1900;
    while (*p && isspace((unsigned char)*p)) p++;
    int hh = 0, mm = 0, ss = 0;
    if (isdigit((unsigned char)*p)) {
        hh = (int)strtol(p, (char **)&p, 10);
        if (*p == ':') mm = (int)strtol(p + 1, (char **)&p, 10);
        if (*p == ':') ss = (int)strtol(p + 1, (char **)&p, 10);
    }
    while (*p && isspace((unsigned char)*p)) p++;
    long off = 0;
    if (*p == '+' || *p == '-') {
        int sign = *p == '-' ? -1 : 1;
        p++;
        int v = 0, nd = 0;
        while (isdigit((unsigned char)*p) && nd < 4) {
            v = v * 10 + (*p - '0');
            p++;
            nd++;
        }
        off = sign * ((v / 100) * 3600L + (v % 100) * 60L);
    } else {
        static const struct { const char *n; int h; } zones[] = {
            {"UT", 0}, {"UTC", 0}, {"GMT", 0}, {"Z", 0}, {"EST", -5}, {"EDT", -4},
            {"CST", -6}, {"CDT", -5}, {"MST", -7}, {"MDT", -6}, {"PST", -8},
            {"PDT", -7}, {"CET", 1}, {"CEST", 2}};
        for (size_t i = 0; i < ARRAY_LEN(zones); i++) {
            size_t zl = strlen(zones[i].n);
            if (strncasecmp(p, zones[i].n, zl) == 0 && !isalpha((unsigned char)p[zl])) {
                off = zones[i].h * 3600L;
                break;
            }
        }
    }
    long days = days_from_civil(year, (unsigned)mon + 1, (unsigned)day);
    long long t = (long long)days * 86400 + hh * 3600 + mm * 60 + ss - off;
    return (time_t)t;
}

char *rfc2822_format_date(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    static const char *wd[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *mn[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                               "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    long off = tm.tm_gmtoff / 60;
    char sign = off < 0 ? '-' : '+';
    if (off < 0) off = -off;
    return xasprintf("%s, %d %s %d %02d:%02d:%02d %c%02ld%02ld", wd[tm.tm_wday], tm.tm_mday,
                     mn[tm.tm_mon], tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec, sign,
                     off / 60, off % 60);
}

void format_short_date(time_t t, char *buf, size_t n)
{
    if (t == (time_t)-1 || t == 0) {
        snprintf(buf, n, "%s", "");
        return;
    }
    time_t now = time(NULL);
    struct tm tm, tn;
    localtime_r(&t, &tm);
    localtime_r(&now, &tn);
    if (tm.tm_year == tn.tm_year && tm.tm_yday == tn.tm_yday)
        strftime(buf, n, "%H:%M", &tm);
    else if (tm.tm_year == tn.tm_year)
        strftime(buf, n, "%b %d", &tm);
    else
        strftime(buf, n, "%Y-%m-%d", &tm);
}

time_t day_start(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

/* ---- UTF-8 width ----------------------------------------------------- */

int u8_decode(const char *s, wchar_t *wc)
{
    const unsigned char *p = (const unsigned char *)s;
    unsigned c = p[0];
    if (c < 0x80) {
        *wc = (wchar_t)c;
        return 1;
    }
    int n;
    unsigned v;
    if ((c & 0xe0) == 0xc0) { n = 1; v = c & 0x1f; }
    else if ((c & 0xf0) == 0xe0) { n = 2; v = c & 0x0f; }
    else if ((c & 0xf8) == 0xf0) { n = 3; v = c & 0x07; }
    else { *wc = 0xfffd; return 1; }
    for (int i = 1; i <= n; i++) {
        if ((p[i] & 0xc0) != 0x80) {
            *wc = 0xfffd;
            return i;
        }
        v = (v << 6) | (p[i] & 0x3f);
    }
    *wc = (wchar_t)v;
    return n + 1;
}

static int cwidth(wchar_t wc)
{
    if (wc == '\t') return 1;
    int w = wcwidth(wc);
    return w < 0 ? 0 : w;
}

int u8_nwidth(const char *s, size_t n)
{
    int w = 0;
    size_t i = 0;
    while (i < n && s[i]) {
        wchar_t wc;
        i += (size_t)u8_decode(s + i, &wc);
        w += cwidth(wc);
    }
    return w;
}

int u8_width(const char *s)
{
    return s ? u8_nwidth(s, strlen(s)) : 0;
}

size_t u8_fit(const char *s, int cols, int *used)
{
    size_t i = 0;
    int w = 0;
    while (s[i]) {
        wchar_t wc;
        int l = u8_decode(s + i, &wc);
        int cw = cwidth(wc);
        if (w + cw > cols) break;
        w += cw;
        i += (size_t)l;
    }
    if (used) *used = w;
    return i;
}

/* ---- files & processes ----------------------------------------------- */

char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    strbuf b;
    sb_init(&b);
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) sb_addn(&b, buf, n);
    fclose(f);
    if (len) *len = b.len;
    return sb_steal(&b);
}

int write_file(const char *path, const char *data, size_t len)
{
    char *tmp = xasprintf("%s.tmp%d", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        free(tmp);
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            free(tmp);
            return -1;
        }
        off += (size_t)w;
    }
    if (close(fd) < 0 || rename(tmp, path) < 0) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

char *run_command_output(const char *cmd)
{
    size_t len;
    char *out = run_filter(cmd, NULL, 0, &len);
    if (!out) return NULL;
    while (len && (out[len - 1] == '\n' || out[len - 1] == '\r')) out[--len] = 0;
    return out;
}

char *run_filter(const char *cmd, const char *input, size_t inlen, size_t *outlen)
{
    int in[2], out[2];
    if (pipe(in) < 0) return NULL;
    if (pipe(out) < 0) {
        close(in[0]);
        close(in[1]);
        return NULL;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(in[0]); close(in[1]); close(out[0]); close(out[1]);
        return NULL;
    }
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, 2);
        close(in[0]); close(in[1]); close(out[0]); close(out[1]);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    void (*old)(int) = signal(SIGPIPE, SIG_IGN);
    strbuf b;
    sb_init(&b);
    size_t woff = 0;
    if (!input) {
        close(in[1]);
        in[1] = -1;
    }
    for (;;) {
        struct pollfd fds[2];
        int nf = 0;
        fds[nf].fd = out[0];
        fds[nf].events = POLLIN;
        nf++;
        if (in[1] >= 0) {
            fds[nf].fd = in[1];
            fds[nf].events = POLLOUT;
            nf++;
        }
        if (poll(fds, (nfds_t)nf, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (nf > 1 && (fds[1].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t w = (fds[1].revents & POLLOUT) ? write(in[1], input + woff, inlen - woff) : -1;
            if (w > 0) woff += (size_t)w;
            if (w < 0 || woff >= inlen) {
                close(in[1]);
                in[1] = -1;
            }
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char buf[8192];
            ssize_t r = read(out[0], buf, sizeof(buf));
            if (r > 0) sb_addn(&b, buf, (size_t)r);
            else if (r == 0 || errno != EINTR) break;
        }
    }
    if (in[1] >= 0) close(in[1]);
    close(out[0]);
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    signal(SIGPIPE, old);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        if (b.len == 0) {
            sb_free(&b);
            return NULL;
        }
    }
    if (outlen) *outlen = b.len;
    return sb_steal(&b);
}

char *expand_home(const char *path)
{
    if (!path) return NULL;
    if (path[0] == '~' && (path[1] == '/' || path[1] == 0)) {
        const char *h = getenv("HOME");
        return xasprintf("%s%s", h ? h : "", path + 1);
    }
    return xstrdup(path);
}

int mkdir_p(const char *path, int mode)
{
    char *p = xstrdup(path);
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') {
            *s = 0;
            if (mkdir(p, (mode_t)mode) < 0 && errno != EEXIST) {
                free(p);
                return -1;
            }
            *s = '/';
        }
    }
    int r = mkdir(p, (mode_t)mode);
    free(p);
    return (r < 0 && errno != EEXIST) ? -1 : 0;
}

char *make_tempfile(const char *suffix)
{
    const char *tmpdir = getenv("TMPDIR");
    if (str_empty(tmpdir)) tmpdir = "/tmp";
    char *path = xasprintf("%s/hoopoe-XXXXXX%s", tmpdir, suffix ? suffix : "");
    int fd = mkstemps(path, suffix ? (int)strlen(suffix) : 0);
    if (fd < 0) {
        free(path);
        return NULL;
    }
    close(fd);
    return path;
}

static char *xdg_dir(const char *env, const char *fallback)
{
    const char *x = getenv(env);
    char *d;
    if (!str_empty(x)) d = xasprintf("%s/hoopoe", x);
    else d = xasprintf("%s/%s/hoopoe", getenv("HOME") ? getenv("HOME") : "", fallback);
    return d;
}

char *config_dir(void) { return xdg_dir("XDG_CONFIG_HOME", ".config"); }
char *data_dir(void) { return xdg_dir("XDG_DATA_HOME", ".local/share"); }

static uint64_t rand64(void)
{
    uint64_t v = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, &v, sizeof(v)) != (ssize_t)sizeof(v)) v = 0;
        close(fd);
    }
    if (!v) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        v = ((uint64_t)tv.tv_sec << 20) ^ (uint64_t)tv.tv_usec ^ ((uint64_t)getpid() << 40);
    }
    return v;
}

char *gen_message_id(const char *from_addr)
{
    const char *dom = from_addr ? strrchr(from_addr, '@') : NULL;
    char host[256] = "localhost";
    if (dom) {
        snprintf(host, sizeof(host), "%s", dom + 1);
        char *gt = strchr(host, '>');
        if (gt) *gt = 0;
    } else {
        gethostname(host, sizeof(host) - 1);
    }
    return xasprintf("<%lx.%016llx.hoopoe@%s>", (long)time(NULL),
                     (unsigned long long)rand64(), host);
}

char *gen_uuid(void)
{
    uint64_t a = rand64(), b = rand64();
    a = (a & ~0xf000ULL) | 0x4000ULL;                       /* version 4 */
    b = (b & 0x3fffffffffffffffULL) | 0x8000000000000000ULL; /* variant */
    return xasprintf("%08x-%04x-%04x-%04x-%012llx", (unsigned)(a >> 32),
                     (unsigned)((a >> 16) & 0xffff), (unsigned)(a & 0xffff),
                     (unsigned)(b >> 48), (unsigned long long)(b & 0xffffffffffffULL));
}

char *mime_type_for_file(const char *path)
{
    static const struct { const char *ext, *type; } map[] = {
        {"pdf", "application/pdf"}, {"txt", "text/plain"}, {"html", "text/html"},
        {"htm", "text/html"}, {"png", "image/png"}, {"jpg", "image/jpeg"},
        {"jpeg", "image/jpeg"}, {"gif", "image/gif"}, {"svg", "image/svg+xml"},
        {"webp", "image/webp"}, {"zip", "application/zip"}, {"gz", "application/gzip"},
        {"tar", "application/x-tar"}, {"ics", "text/calendar"}, {"vcf", "text/vcard"},
        {"csv", "text/csv"}, {"json", "application/json"}, {"xml", "application/xml"},
        {"doc", "application/msword"}, {"odt", "application/vnd.oasis.opendocument.text"},
        {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
        {"c", "text/plain"}, {"h", "text/plain"}, {"tex", "text/x-tex"},
        {"md", "text/markdown"}, {"mp3", "audio/mpeg"}, {"mp4", "video/mp4"}};
    const char *dot = strrchr(path, '.');
    if (dot) {
        for (size_t i = 0; i < ARRAY_LEN(map); i++)
            if (str_ieq(dot + 1, map[i].ext)) return xstrdup(map[i].type);
    }
    char *q = shell_quote(path);
    char *cmd = xasprintf("file --mime-type -b %s", q);
    char *r = run_command_output(cmd);
    free(q);
    free(cmd);
    if (r && strchr(r, '/')) return r;
    free(r);
    return xstrdup("application/octet-stream");
}

/* ---- logging --------------------------------------------------------- */

static FILE *logfp;

void log_init(const char *path)
{
    if (path) logfp = fopen(path, "a");
}

void logmsg(const char *fmt, ...)
{
    if (!logfp) return;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char ts[32];
    strftime(ts, sizeof(ts), "%F %T", &tm);
    fprintf(logfp, "[%s] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logfp, fmt, ap);
    va_end(ap);
    fputc('\n', logfp);
    fflush(logfp);
}
