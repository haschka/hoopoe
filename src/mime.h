/* mime.h - MIME message parsing, rendering and composition */
#ifndef HOOPOE_MIME_H
#define HOOPOE_MIME_H

#include <stddef.h>
#include <time.h>
#include "util.h"

typedef struct {
    char *name;  /* as written */
    char *value; /* unfolded, raw (not RFC 2047 decoded) */
} mime_header_t;

typedef struct mime_part {
    mime_header_t *hdr;
    size_t nhdr;
    char *type;        /* lowercase "text/plain"; default text/plain */
    char *charset;     /* NULL if absent */
    char *boundary;    /* multipart only */
    char *encoding;    /* lowercase content-transfer-encoding, default "7bit" */
    char *disposition; /* lowercase "inline"/"attachment" or NULL */
    char *filename;    /* decoded (RFC 2231 / RFC 2047), NULL if none */
    char *content_id;  /* without <>, NULL if none */
    char *method;      /* text/calendar method parameter, NULL if none */
    const char *body;  /* points into the owning mime_msg raw buffer */
    size_t body_len;
    struct mime_part **child;
    size_t nchild;
    struct mime_part *parent;
    struct mime_msg *msg; /* nested message/rfc822 parsed lazily: NULL */
} mime_part;

typedef struct mime_msg {
    char *raw;  /* owned copy of the message */
    size_t len;
    mime_part *root; /* root->hdr are the message headers */
} mime_msg;

mime_msg *mime_parse(const char *raw, size_t len);
void mime_free(mime_msg *m);

/* header lookup in a part (case-insensitive), raw value or NULL */
const char *mime_part_header(const mime_part *p, const char *name);
const char *mime_header(const mime_msg *m, const char *name);
/* RFC 2047 decoded copy of a header ("" if absent) */
char *mime_header_decoded(const mime_msg *m, const char *name);
/* parse a header parameter, e.g. param(ctype, "charset"); RFC 2231 aware */
char *mime_param(const char *value, const char *param);

/* transfer-decoded body bytes (NUL terminated for convenience) */
unsigned char *mime_part_decode(const mime_part *p, size_t *len);
/* decoded and converted to UTF-8 */
char *mime_part_text(const mime_part *p);

typedef int (*mime_walk_cb)(mime_part *p, void *ud); /* return nonzero to stop */
void mime_walk(mime_part *p, mime_walk_cb cb, void *ud);

/* the best text part: text/plain (or text/html if prefer_html or no plain) */
mime_part *mime_body_part(mime_msg *m, int prefer_html);
/* text/calendar part (or application/ics) if any */
mime_part *mime_calendar_part(mime_msg *m);
/* leaf parts that are not the displayed body: attachments and inline images */
size_t mime_attachments(mime_msg *m, mime_part *body, mime_part ***out);
/* human readable name for a part ("noname.bin" fallback) */
const char *mime_part_name(const mime_part *p);

/* Render the message body as UTF-8 text with \n line endings.
 * HTML is converted with html_cmd (e.g. "w3m -dump -T text/html -cols %w"
 * where %w is replaced by width). Falls back to a simple tag stripper if
 * the command fails or is NULL. */
char *mime_render_body(mime_msg *m, int prefer_html, const char *html_cmd, int width);
/* a link in rendered text: [start, end) is the visible text in bytes */
typedef struct {
    char *url;
    char *label;  /* link text for html links, NULL for bare urls */
    size_t start, end;
    int occ;      /* pieces of one link (split by layout) share this */
} mime_link;

/* text styles of rendered html */
enum { HS_BOLD = 1, HS_ITALIC = 2, HS_UNDERLINE = 4, HS_CODE = 8, HS_HEADING = 16, HS_DIM = 32 };
typedef struct {
    size_t start, end;
    int flags;
} mime_style;
/* an image placed in rendered text: rows lines from offset off, at
 * column x; id is what the image callback returned */
typedef struct {
    int id;
    size_t off;
    int rows, cols, x;
} mime_image;

/* asked for every <img> of html: return an id >= 0 and its size in
 * character cells (at most maxcols wide), or -1 to show the alt text */
typedef int (*mime_image_cb)(void *ud, const char *src, int wattr, int hattr, int maxcols,
                             int *cols, int *rows);

typedef struct {
    /* in */
    mime_image_cb image_cb;
    void *image_ud;
    /* out */
    mime_link *links; /* sorted by position */
    size_t nlinks;
    mime_style *styles;
    size_t nstyles;
    mime_image *images;
    size_t nimages;
    strlist remote;   /* remote images (http) that were not shown */
    int is_html;      /* the text came from html */
} mime_render_info;

/* like mime_render_body, also returning links, styles and images */
char *mime_render_body_ex(mime_msg *m, int prefer_html, const char *html_cmd, int width,
                          mime_render_info *ri);
/* free the outputs of a mime_render_info */
void mime_render_info_free(mime_render_info *ri);
/* the inline text parts shown after the body part (e.g. the second text
 * part of a multipart/mixed, a mailing list footer), or NULL */
char *mime_render_extras(mime_msg *m, mime_part *body, int prefer_html);
/* add the bare urls of text that are not inside a known link; sorts */
void mime_text_links(const char *text, mime_link **links, size_t *nlinks);
void mime_links_free(mime_link *l, size_t n);
char *mime_expand_tabs(const char *s);
/* convert html to text with the built in stripper */
char *html_to_text(const char *html);

/* ---- addresses ------------------------------------------------------- */
typedef struct {
    char *name;  /* decoded display name or NULL */
    char *email; /* addr-spec */
} mail_addr;

/* parse an address list (decodes RFC 2047 names); returns count */
size_t addr_parse(const char *s, mail_addr **out);
void addr_free(mail_addr *a, size_t n);
/* format "Name <email>" with RFC 2047 encoded name where needed (wire)
 * or plain UTF-8 (display, encode=0) */
char *addr_format(const mail_addr *a, int encode);
/* format a whole list for a header line (wire form, comma separated) */
char *addr_list_format(const mail_addr *a, size_t n, int encode);

/* ---- composition ----------------------------------------------------- */
typedef struct {
    char *path;     /* file to attach, or NULL if data is set */
    char *name;     /* filename shown to the recipient */
    char *type;     /* mime type, NULL: guessed */
    char *data;     /* in-memory content, or NULL */
    size_t len;
} attachment_t;

typedef struct {
    char *from;      /* UTF-8, "Name <addr>" */
    char *to;        /* UTF-8 address lists */
    char *cc;
    char *bcc;       /* never written into the message */
    char *subject;   /* UTF-8 */
    char *in_reply_to;
    char *references;
    char *body;      /* UTF-8 text with \n line endings */
    attachment_t *att;
    size_t natt;
    char *calendar;      /* optional iCalendar text sent as text/calendar */
    char *cal_method;    /* "REQUEST", "REPLY", "CANCEL" ... */
    char *extra_headers; /* optional raw "Name: value\n" lines */
    /* optional transformation of the finished body entity (signing,
     * encryption). hdr/body are CRLF text exactly as they would be sent;
     * the filter returns a replacement entity or -1 with *err set. */
    int (*body_filter)(void *ud, const char *hdr, const char *body, char **nhdr,
                       char **nbody, char **err);
    void *body_filter_ud;
} compose_t;

/* build a complete RFC 5322 message with CRLF line endings. Returns
 * NULL and sets *err if an attachment cannot be read. *msgid receives
 * the generated Message-ID (malloc'd) if msgid != NULL. */
char *mime_build(const compose_t *c, size_t *len, char **msgid, char **err);
void compose_free(compose_t *c); /* frees members */

#endif
