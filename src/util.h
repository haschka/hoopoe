/* util.h - shared helpers for hoopoe
 *
 * Memory helpers abort on OOM, string buffers, string lists, encodings
 * (base64, quoted-printable, RFC 2047, charset conversion), dates,
 * UTF-8 display width helpers, files and processes.
 */
#ifndef HOOPOE_UTIL_H
#define HOOPOE_UTIL_H

#include <stddef.h>
#include <stdarg.h>
#include <time.h>
#include <wchar.h>

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define HP_MIN(a, b) ((a) < (b) ? (a) : (b))
#define HP_MAX(a, b) ((a) > (b) ? (a) : (b))

/* ---- memory ---------------------------------------------------------- */
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t m);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);            /* xstrdup(NULL) == NULL */
char *xstrndup(const char *s, size_t n);
char *xasprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
char *xvasprintf(const char *fmt, va_list ap);
/* free *p and set it to a copy of s */
void str_replace(char **p, const char *s);

/* ---- growable string buffer (always NUL terminated) ------------------ */
typedef struct {
    char *s;
    size_t len, cap;
} strbuf;

void sb_init(strbuf *b);
void sb_free(strbuf *b);
void sb_clear(strbuf *b);
void sb_add(strbuf *b, const char *s);
void sb_addn(strbuf *b, const char *s, size_t n);
void sb_addc(strbuf *b, char c);
void sb_printf(strbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
char *sb_steal(strbuf *b);               /* returns buffer, reinitialises b */

/* ---- string list ----------------------------------------------------- */
typedef struct {
    char **v;
    size_t n, cap;
} strlist;

void sl_init(strlist *l);
void sl_push(strlist *l, const char *s);     /* copies */
void sl_push_own(strlist *l, char *s);       /* takes ownership */
void sl_free(strlist *l);
int sl_contains_ci(const strlist *l, const char *s);
/* split on sep, optionally trimming whitespace and dropping empty items */
void sl_split(strlist *out, const char *s, char sep, int trim);

/* ---- strings --------------------------------------------------------- */
char *str_trim(char *s);                     /* in place, returns s */
int str_ieq(const char *a, const char *b);   /* NULL-safe, case-insensitive */
int str_istarts(const char *s, const char *prefix);
const char *str_istr(const char *hay, const char *needle);
char *str_lower(char *s);                    /* in place */
int str_is_ascii(const char *s);
int str_empty(const char *s);                /* NULL or "" */
/* replace all occurrences of `from` with `to`; returns new string */
char *str_subst(const char *s, const char *from, const char *to);
/* shell-quote a string with single quotes */
char *shell_quote(const char *s);

/* ---- encodings ------------------------------------------------------- */
char *base64_encode(const unsigned char *in, size_t len, int wrap76);
unsigned char *base64_decode(const char *in, size_t len, size_t *outlen);
/* header_mode: '_' means space (RFC 2047 Q encoding) */
char *qp_decode(const char *in, size_t len, size_t *outlen, int header_mode);
char *qp_encode(const char *in, size_t len);  /* body QP, CRLF line ends */
/* convert to UTF-8, always succeeds (invalid bytes replaced) */
char *charset_to_utf8(const char *in, size_t len, const char *charset);
char *rfc2047_decode(const char *in);
/* encode a header value as RFC 2047 if it has non-ASCII characters */
char *rfc2047_encode(const char *utf8);
/* sanitise UTF-8 for display: drops control characters except \n and \t */
char *utf8_sanitize(const char *s, size_t len);

/* ---- dates ----------------------------------------------------------- */
time_t rfc2822_parse_date(const char *s);    /* (time_t)-1 on error */
char *rfc2822_format_date(time_t t);
/* "14:22" for today, "Dec 02" this year, "2024-12-02" otherwise */
void format_short_date(time_t t, char *buf, size_t n);
time_t day_start(time_t t);                  /* local midnight */

/* ---- UTF-8 / display width ------------------------------------------- */
int u8_decode(const char *s, wchar_t *wc);   /* returns bytes consumed (>=1) */
int u8_width(const char *s);                 /* display columns */
int u8_nwidth(const char *s, size_t n);
/* bytes of s that fit into cols columns; *used receives columns used */
size_t u8_fit(const char *s, int cols, int *used);

/* ---- files & processes ----------------------------------------------- */
char *read_file(const char *path, size_t *len);
int write_file(const char *path, const char *data, size_t len);
/* runs a shell command and returns its stdout (trailing newlines
 * stripped), NULL on failure */
char *run_command_output(const char *cmd);
/* run with input on stdin, capture stdout */
char *run_filter(const char *cmd, const char *input, size_t inlen, size_t *outlen);
char *expand_home(const char *path);
int mkdir_p(const char *path, int mode);
char *make_tempfile(const char *suffix);     /* created, mode 0600 */
char *config_dir(void);                      /* ~/.config/hoopoe */
char *data_dir(void);                        /* ~/.local/share/hoopoe */
char *gen_message_id(const char *from_addr);
char *gen_uuid(void);
char *mime_type_for_file(const char *path);

/* ---- logging --------------------------------------------------------- */
void log_init(const char *path);
void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
