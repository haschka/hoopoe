/* html.c - render HTML mail as text, in the spirit of Emacs' shr.
 *
 * The document is parsed with libxml2's forgiving HTML parser and the
 * tree is laid out for a given width:
 *
 *  - paragraphs are filled to the width, white space collapsed;
 *  - bold, italic, underline, code and headings become style spans,
 *    links become link spans (an <a> keeps its text, the target is
 *    looked up by the viewer);
 *  - lists get hanging indents, blockquotes a "> " prefix (so that the
 *    viewer colours them and replies quote them like plain text);
 *  - tables are either linearised (layout tables: one column, nested
 *    tables, or too wide) or laid out as aligned columns (data tables),
 *    with empty spacer rows and columns dropped;
 *  - what mail clients do not show is dropped: display:none (inline or
 *    from simple <style> rules), hidden, collapsed preheaders, tracking
 *    pixels, zero-width padding characters.
 */
#include "config.h"
#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wchar.h>
#include <libxml/HTMLparser.h>
#include <libxml/tree.h>
#include "html.h"
#include "util.h"

#define MEASURE_W 4096 /* "unlimited" width used to measure table cells */
#define MINW_CAP 24    /* longer words may be broken inside table cells */

enum { AL_LEFT = 0, AL_CENTER, AL_RIGHT };

static int ascii_glyphs;

void html_set_ascii(int on) { ascii_glyphs = on; }

/* ---- output lines ----------------------------------------------------- */

typedef struct {
    int b0, b1; /* bytes of the line text */
    int style;  /* HS_* */
    int link;   /* link id or -1 */
} span_t;

typedef struct {
    char *s;
    int w; /* display width */
    span_t *sp;
    int nsp;
    int img, img_row, img_x, img_cols; /* image line: id, row, column, width */
} line_t;

#define LINE_INIT(text, width) ((line_t){(text), (width), NULL, 0, -1, 0, 0, 0})

typedef struct {
    line_t *v;
    int n;
} lines_t;

static void line_free(line_t *l)
{
    free(l->s);
    free(l->sp);
}

static void lines_free(lines_t *ls)
{
    for (int i = 0; i < ls->n; i++) line_free(&ls->v[i]);
    free(ls->v);
    ls->v = NULL;
    ls->n = 0;
}

static void lines_push(lines_t *ls, line_t l)
{
    ls->v = xrealloc(ls->v, (size_t)(ls->n + 1) * sizeof(line_t));
    ls->v[ls->n++] = l;
}

static void span_add(line_t *l, int b0, int b1, int style, int link)
{
    if (b1 <= b0 || (!style && link < 0)) return;
    /* extend the previous span when it continues */
    if (l->nsp) {
        span_t *p = &l->sp[l->nsp - 1];
        if (p->b1 == b0 && p->style == style && p->link == link) {
            p->b1 = b1;
            return;
        }
    }
    l->sp = xrealloc(l->sp, (size_t)(l->nsp + 1) * sizeof(span_t));
    l->sp[l->nsp++] = (span_t){b0, b1, style, link};
}

/* ---- render state ----------------------------------------------------- */

typedef struct {
    char *url;
    int visible; /* some text of it was shown */
} link_t;

typedef struct {
    int kind; /* 0 tag, 1 .class, 2 #id, 3 tag.class */
    char *tag, *name;
    int hidden, bold, italic;
} css_rule;

typedef struct {
    link_t *links;
    int nlinks;
    css_rule *rules;
    int nrules;
    int list_depth;
    int in_grid;          /* inside a table laid out as columns */
    mime_render_info *ri; /* images callback, remote image list */
} rctx;

typedef struct {
    lines_t out;
    int width;
    int align;
    int pre;
    /* the paragraph being collected, with style and link per byte */
    strbuf pt;
    int *pst, *plk;
    size_t pcap;
    int pend_space;
    int blank_req; /* blank lines wanted before the next content */
    int minw, maxw;
    long visible; /* characters shown so far (links without text) */
} box;

static void box_init(box *b, int width, int align)
{
    memset(b, 0, sizeof(*b));
    sb_init(&b->pt);
    b->width = width < 1 ? 1 : width;
    b->align = align;
}

static void box_free(box *b)
{
    lines_free(&b->out);
    sb_free(&b->pt);
    free(b->pst);
    free(b->plk);
}

static void para_put(box *b, const char *s, size_t n, int style, int link)
{
    if (b->pt.len + n + 1 > b->pcap) {
        b->pcap = (b->pt.len + n + 1) * 2;
        b->pst = xrealloc(b->pst, b->pcap * sizeof(int));
        b->plk = xrealloc(b->plk, b->pcap * sizeof(int));
    }
    for (size_t i = 0; i < n; i++) {
        b->pst[b->pt.len + i] = style;
        b->plk[b->pt.len + i] = link;
    }
    sb_addn(&b->pt, s, n);
}

/* characters used as invisible padding (preheaders) or formatting hints */
static int is_invisible_cp(unsigned long cp)
{
    return cp == 0x00AD || cp == 0x034F || cp == 0x200B || cp == 0x200C || cp == 0x200D ||
           cp == 0x200E || cp == 0x200F || cp == 0x2060 || cp == 0xFEFF || cp == 0x061C ||
           (cp >= 0x2061 && cp <= 0x2064) || (cp >= 0xFE00 && cp <= 0xFE0F);
}

static int is_nbsp_cp(unsigned long cp)
{
    return cp == 0x00A0 || cp == 0x2007 || cp == 0x202F;
}

static unsigned long cp_at(const char *s, int *len)
{
    const unsigned char *u = (const unsigned char *)s;
    if (u[0] < 0x80) { *len = 1; return u[0]; }
    if ((u[0] & 0xE0) == 0xC0 && (u[1] & 0xC0) == 0x80) {
        *len = 2;
        return ((u[0] & 0x1Fu) << 6) | (u[1] & 0x3Fu);
    }
    if ((u[0] & 0xF0) == 0xE0 && (u[1] & 0xC0) == 0x80 && (u[2] & 0xC0) == 0x80) {
        *len = 3;
        return ((u[0] & 0x0Fu) << 12) | ((u[1] & 0x3Fu) << 6) | (u[2] & 0x3Fu);
    }
    if ((u[0] & 0xF8) == 0xF0 && (u[1] & 0xC0) == 0x80 && (u[2] & 0xC0) == 0x80 &&
        (u[3] & 0xC0) == 0x80) {
        *len = 4;
        return ((u[0] & 0x07u) << 18) | ((u[1] & 0x3Fu) << 12) | ((u[2] & 0x3Fu) << 6) |
               (u[3] & 0x3Fu);
    }
    *len = 1;
    return 0xFFFD;
}

/* add text to the paragraph, collapsing white space unless in <pre> */
static void para_text(box *b, const char *s, int style, int link)
{
    for (const char *p = s; *p;) {
        int l;
        unsigned long cp = cp_at(p, &l);
        if (is_invisible_cp(cp) || (cp < 0x20 && cp != '\t' && cp != '\n' && cp != '\r' &&
                                    cp != '\f' && cp != '\v') ||
            (cp >= 0x7F && cp < 0xA0)) {
            p += l;
            continue;
        }
        if (b->pre) {
            if (cp == '\r') { p++; continue; }
            if (cp == '\t') {
                para_put(b, "        ", 8, style, link);
                p++;
                continue;
            }
            para_put(b, p, (size_t)l, style, link);
            if (cp != '\n' && cp != ' ') b->visible++;
            p += l;
            continue;
        }
        if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f' || cp == '\v') {
            b->pend_space = 1;
            p += l;
            continue;
        }
        if (b->pend_space && b->pt.len && b->pt.s[b->pt.len - 1] != ' ' &&
            b->pt.s[b->pt.len - 1] != '\n') {
            /* a space between two parts of one link belongs to the link */
            int lk = b->plk[b->pt.len - 1] == link ? link : -1;
            int st = b->pst[b->pt.len - 1] == style ? style : 0;
            para_put(b, " ", 1, st, lk);
        }
        b->pend_space = 0;
        para_put(b, p, (size_t)l, style, link);
        if (!is_nbsp_cp(cp)) b->visible++;
        p += l;
    }
}

static void para_break(box *b)
{
    while (b->pt.len && b->pt.s[b->pt.len - 1] == ' ') b->pt.s[--b->pt.len] = 0;
    para_put(b, "\n", 1, 0, -1);
    b->pend_space = 0;
}

/* display width of para bytes [a, e) */
static int para_width(const box *b, size_t a, size_t e)
{
    int w = 0;
    for (size_t i = a; i < e;) {
        int l;
        unsigned long cp = cp_at(b->pt.s + i, &l);
        if (i + (size_t)l > e) break;
        if (is_nbsp_cp(cp)) w++;
        else {
            int cw = wcwidth((wchar_t)cp);
            w += cw < 0 ? 1 : cw;
        }
        i += (size_t)l;
    }
    return w;
}

/* bytes of para from a that fit in cols (at least one character) */
static size_t para_fit(const box *b, size_t a, size_t e, int cols)
{
    int w = 0;
    size_t i = a;
    while (i < e) {
        int l;
        unsigned long cp = cp_at(b->pt.s + i, &l);
        int cw = is_nbsp_cp(cp) ? 1 : wcwidth((wchar_t)cp);
        if (cw < 0) cw = 1;
        if (w + cw > cols && i > a) break;
        w += cw;
        i += (size_t)l;
    }
    return i;
}

static void emit_blank_req(box *b)
{
    if (b->blank_req && b->out.n) {
        line_t l = LINE_INIT(xstrdup(""), 0);
        lines_push(&b->out, l);
    }
    b->blank_req = 0;
}

/* push a finished line (takes ownership) */
static void emit_line(box *b, line_t l)
{
    emit_blank_req(b);
    if (l.w > b->maxw) b->maxw = l.w;
    lines_push(&b->out, l);
}

/* make a line from para bytes [a, e), padded by pad columns */
static void emit_range(box *b, size_t a, size_t e, int pad)
{
    line_t l = LINE_INIT(NULL, 0);
    strbuf t;
    sb_init(&t);
    for (int i = 0; i < pad; i++) sb_addc(&t, ' ');
    size_t i = a;
    while (i < e) {
        int n;
        unsigned long cp = cp_at(b->pt.s + i, &n);
        int b0 = (int)t.len;
        if (is_nbsp_cp(cp)) sb_addc(&t, ' ');
        else sb_addn(&t, b->pt.s + i, (size_t)n);
        span_add(&l, b0, (int)t.len, b->pst[i], b->plk[i]);
        i += (size_t)n;
    }
    if (!t.s) sb_add(&t, "");
    l.s = sb_steal(&t);
    l.w = pad + para_width(b, a, e);
    emit_line(b, l);
}

/* lay out one segment (no forced breaks) of the paragraph */
static void wrap_segment(box *b, size_t s, size_t e)
{
    while (s < e && b->pt.s[s] == ' ') s++;
    while (e > s && b->pt.s[e - 1] == ' ') e--;
    if (s >= e) return;
    int W = b->width;
    if (b->pre) {
        while (s < e) {
            size_t f = para_fit(b, s, e, W);
            emit_range(b, s, f, 0);
            s = f;
        }
        return;
    }
    /* collect the line ranges first: alignment depends on their number */
    size_t *ra = NULL;
    int nr = 0;
    size_t ls = s, i = s;
    int lw = 0;
    while (i < e) {
        size_t we = i;
        while (we < e && b->pt.s[we] != ' ') we++;
        int ww = para_width(b, i, we);
        int mw = ww < MINW_CAP ? ww : MINW_CAP;
        if (mw > b->minw) b->minw = mw;
        if (lw == 0) {
            ls = i;
            while (ww > W) { /* a word longer than the line */
                size_t f = para_fit(b, i, we, W);
                ra = xrealloc(ra, (size_t)(nr + 1) * 2 * sizeof(size_t));
                ra[2 * nr] = i;
                ra[2 * nr + 1] = f;
                nr++;
                i = f;
                ww = para_width(b, i, we);
                ls = i;
            }
            lw = ww;
        } else if (lw + 1 + ww <= W) {
            lw += 1 + ww;
        } else {
            ra = xrealloc(ra, (size_t)(nr + 1) * 2 * sizeof(size_t));
            ra[2 * nr] = ls;
            ra[2 * nr + 1] = i - 1;
            nr++;
            lw = 0;
            continue; /* this word starts the next line */
        }
        i = we;
        if (i < e) i++; /* the space */
    }
    if (lw) {
        ra = xrealloc(ra, (size_t)(nr + 1) * 2 * sizeof(size_t));
        ra[2 * nr] = ls;
        ra[2 * nr + 1] = e;
        nr++;
    }
    for (int k = 0; k < nr; k++) {
        size_t a = ra[2 * k], z = ra[2 * k + 1];
        while (z > a && b->pt.s[z - 1] == ' ') z--;
        int pad = 0;
        /* centred text reads well only for short lines (headings,
         * buttons): longer paragraphs stay left aligned */
        if (nr == 1 && b->align != AL_LEFT && b->width < MEASURE_W / 2) {
            int w = para_width(b, a, z);
            pad = b->align == AL_CENTER ? (W - w) / 2 : W - w;
            if (pad < 0) pad = 0;
        }
        emit_range(b, a, z, pad);
    }
    free(ra);
}

static void flush(box *b)
{
    int blank = 1;
    for (size_t i = 0; i < b->pt.len;) {
        int l;
        unsigned long cp = cp_at(b->pt.s + i, &l);
        if (cp != ' ' && cp != '\n' && !is_nbsp_cp(cp)) { blank = 0; break; }
        i += (size_t)l;
    }
    if (!blank) {
        size_t s = 0;
        for (size_t i = 0; i <= b->pt.len; i++) {
            if (i == b->pt.len || b->pt.s[i] == '\n') {
                if (i > s || b->pre) {
                    if (i == s && b->pre && i < b->pt.len) {
                        line_t l = LINE_INIT(xstrdup(""), 0);
                        emit_line(b, l);
                    } else {
                        wrap_segment(b, s, i);
                    }
                }
                s = i + 1;
            }
        }
    }
    b->pt.len = 0;
    if (b->pt.s) b->pt.s[0] = 0;
    b->pend_space = 0;
}

static void block_edge(box *b, int margin)
{
    flush(b);
    if (margin > b->blank_req) b->blank_req = margin;
}

/* append the lines of a sub box with prefixes (the first line may get a
 * different one, e.g. a list marker) */
static void append_box(box *b, box *c, const char *first, const char *rest, int pstyle)
{
    flush(c);
    int fw = u8_width(first), rw = u8_width(rest);
    for (int i = 0; i < c->out.n; i++) {
        line_t *src = &c->out.v[i];
        const char *pre = i == 0 ? first : rest;
        int pw = i == 0 ? fw : rw;
        line_t l = LINE_INIT(NULL, 0);
        int empty = !src->s[0];
        char *txt;
        if (empty) {
            /* no trailing blanks on empty lines of a quote */
            char *p = xstrdup(pre);
            size_t pl = strlen(p);
            while (pl && p[pl - 1] == ' ') p[--pl] = 0;
            txt = p;
        } else {
            txt = xasprintf("%s%s", pre, src->s);
        }
        int off = (int)strlen(pre);
        if (src->img >= 0) {
            l.img = src->img;
            l.img_row = src->img_row;
            l.img_x = src->img_x + pw;
            l.img_cols = src->img_cols;
        }
        l.s = txt;
        l.w = empty ? u8_width(txt) : pw + src->w;
        if (pstyle && strlen(txt)) span_add(&l, 0, empty ? (int)strlen(txt) : off, pstyle, -1);
        for (int k = 0; k < src->nsp; k++)
            span_add(&l, src->sp[k].b0 + off, src->sp[k].b1 + off, src->sp[k].style,
                     src->sp[k].link);
        emit_line(b, l);
    }
    b->visible += c->visible;
    if (c->blank_req > b->blank_req) b->blank_req = c->blank_req;
    if (c->minw + rw > b->minw) b->minw = c->minw + rw;
}

/* ---- css and attributes ----------------------------------------------- */

static char *prop(xmlNode *n, const char *name)
{
    xmlChar *v = xmlGetProp(n, (const xmlChar *)name);
    if (!v) return NULL;
    char *r = xstrdup((const char *)v);
    xmlFree(v);
    return r;
}

/* lower case, white space removed */
static char *squeeze(const char *s)
{
    char *r = xstrdup(s ? s : "");
    char *w = r;
    for (char *p = r; *p; p++)
        if (!isspace((unsigned char)*p)) *w++ = (char)tolower((unsigned char)*p);
    *w = 0;
    return r;
}

typedef struct {
    int hidden, bold, italic, underline, block, align; /* align: -1 none */
} estyle;

static int decl_hidden(const char *sq)
{
    if (strstr(sq, "display:none") || strstr(sq, "mso-hide:all") ||
        strstr(sq, "visibility:hidden") || strstr(sq, "opacity:0;") ||
        (strlen(sq) >= 9 && !strcmp(sq + strlen(sq) - 9, "opacity:0")))
        return 1;
    int collapsed = strstr(sq, "max-height:0") || strstr(sq, "height:0;") ||
                    strstr(sq, "height:0px") || strstr(sq, "max-width:0") ||
                    strstr(sq, "font-size:0") || strstr(sq, "font-size:1px") ||
                    strstr(sq, "line-height:0");
    return collapsed && strstr(sq, "overflow:hidden");
}

static void decl_apply(const char *sq, estyle *e)
{
    if (decl_hidden(sq)) e->hidden = 1;
    const char *fw = strstr(sq, "font-weight:");
    if (fw) {
        fw += 12;
        if (!strncmp(fw, "bold", 4) || !strncmp(fw, "bolder", 6) ||
            (isdigit((unsigned char)fw[0]) && atoi(fw) >= 600))
            e->bold = 1;
        else if (!strncmp(fw, "normal", 6) || (isdigit((unsigned char)fw[0]) && atoi(fw) < 600))
            e->bold = -1;
    }
    if (strstr(sq, "font-style:italic")) e->italic = 1;
    if (strstr(sq, "text-decoration:underline") || strstr(sq, "text-decoration-line:underline"))
        e->underline = 1;
    if (strstr(sq, "display:block") || strstr(sq, "display:table") ||
        strstr(sq, "display:list-item"))
        e->block = 1;
    const char *ta = strstr(sq, "text-align:");
    if (ta) {
        ta += 11;
        e->align = !strncmp(ta, "center", 6) ? AL_CENTER : !strncmp(ta, "right", 5) ? AL_RIGHT
                                                                                    : AL_LEFT;
    }
}

static void css_add(rctx *r, const char *sel, const char *decl)
{
    char *sq = squeeze(decl);
    estyle e = {0, 0, 0, 0, 0, -1};
    decl_apply(sq, &e);
    free(sq);
    if (!e.hidden && e.bold != 1 && !e.italic) return;
    char *s = xstrdup(sel);
    for (char *save = NULL, *one = strtok_r(s, ",", &save); one; one = strtok_r(NULL, ",", &save)) {
        char *t = str_trim(one);
        if (!*t || strpbrk(t, " >+~:[*")) continue; /* only simple selectors */
        css_rule cr = {0};
        char *dot = strchr(t, '.');
        if (t[0] == '#') {
            cr.kind = 2;
            cr.name = xstrdup(t + 1);
        } else if (t[0] == '.') {
            if (strchr(t + 1, '.')) continue;
            cr.kind = 1;
            cr.name = xstrdup(t + 1);
        } else if (dot) {
            if (strchr(dot + 1, '.')) continue;
            cr.kind = 3;
            cr.tag = xstrndup(t, (size_t)(dot - t));
            cr.name = xstrdup(dot + 1);
        } else {
            cr.kind = 0;
            cr.tag = xstrdup(t);
        }
        if (cr.tag)
            for (char *p = cr.tag; *p; p++) *p = (char)tolower((unsigned char)*p);
        cr.hidden = e.hidden;
        cr.bold = e.bold == 1;
        cr.italic = e.italic;
        r->rules = xrealloc(r->rules, (size_t)(r->nrules + 1) * sizeof(css_rule));
        r->rules[r->nrules++] = cr;
    }
    free(s);
}

/* the simple rules of a style sheet; @media and similar blocks are
 * skipped (they mostly switch layouts for small screens) */
static void css_parse(rctx *r, const char *css)
{
    char *c = xstrdup(css);
    /* strip comments */
    for (char *p = c; (p = strstr(p, "/*")) != NULL;) {
        char *e = strstr(p + 2, "*/");
        if (!e) { *p = 0; break; }
        memmove(p, e + 2, strlen(e + 2) + 1);
    }
    char *p = c;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (*p == '@') {
            char *semi = strchr(p, ';'), *br = strchr(p, '{');
            if (semi && (!br || semi < br)) { p = semi + 1; continue; }
            if (!br) break;
            int depth = 0;
            for (p = br; *p; p++) {
                if (*p == '{') depth++;
                else if (*p == '}' && --depth == 0) { p++; break; }
            }
            continue;
        }
        char *br = strchr(p, '{');
        if (!br) break;
        char *end = strchr(br, '}');
        if (!end) break;
        *br = 0;
        *end = 0;
        css_add(r, p, br + 1);
        p = end + 1;
    }
    free(c);
}

static void collect_css(rctx *r, xmlNode *n)
{
    for (; n; n = n->next) {
        if (n->type != XML_ELEMENT_NODE) continue;
        if (!strcasecmp((const char *)n->name, "style")) {
            xmlChar *t = xmlNodeGetContent(n);
            if (t) css_parse(r, (const char *)t);
            xmlFree(t);
            continue;
        }
        collect_css(r, n->children);
    }
}

static int has_class(const char *classes, const char *name)
{
    size_t nl = strlen(name);
    for (const char *p = classes; p && *p;) {
        while (*p && isspace((unsigned char)*p)) p++;
        const char *e = p;
        while (*e && !isspace((unsigned char)*e)) e++;
        if ((size_t)(e - p) == nl && !strncasecmp(p, name, nl)) return 1;
        p = e;
    }
    return 0;
}

static estyle elem_style(rctx *r, xmlNode *n, const char *tag)
{
    estyle e = {0, 0, 0, 0, 0, -1};
    if (xmlHasProp(n, (const xmlChar *)"hidden")) e.hidden = 1;
    char *al = prop(n, "align");
    if (al) {
        if (!strcasecmp(al, "center") || !strcasecmp(al, "middle")) e.align = AL_CENTER;
        else if (!strcasecmp(al, "right")) e.align = AL_RIGHT;
        else if (!strcasecmp(al, "left")) e.align = AL_LEFT;
        free(al);
    }
    if (r->nrules) {
        char *cls = prop(n, "class"), *id = prop(n, "id");
        for (int i = 0; i < r->nrules; i++) {
            css_rule *cr = &r->rules[i];
            int m = 0;
            switch (cr->kind) {
            case 0: m = !strcmp(cr->tag, tag); break;
            case 1: m = cls && has_class(cls, cr->name); break;
            case 2: m = id && !strcmp(id, cr->name); break;
            case 3: m = !strcmp(cr->tag, tag) && cls && has_class(cls, cr->name); break;
            }
            if (!m) continue;
            if (cr->hidden) e.hidden = 1;
            if (cr->bold) e.bold = 1;
            if (cr->italic) e.italic = 1;
        }
        free(cls);
        free(id);
    }
    char *st = prop(n, "style");
    if (st) {
        char *sq = squeeze(st);
        decl_apply(sq, &e);
        free(sq);
        free(st);
    }
    return e;
}

/* ---- the tree walk ---------------------------------------------------- */

static int tag_in(const char *t, const char *const *list)
{
    for (; *list; list++)
        if (!strcmp(t, *list)) return 1;
    return 0;
}

static const char *const skip_tags[] = {
    "head", "script", "style", "title", "template", "svg", "math", "iframe", "object",
    "embed", "canvas", "video", "audio", "input", "select", "textarea", "map", "meta",
    "link", "base", "noscript", "frame", "frameset", "applet", NULL};
static const char *const para_tags[] = {"p", "dl", "form", "address", "figure", NULL};
static const char *const line_tags[] = {
    "div", "section", "article", "header", "footer", "main", "nav", "aside", "center",
    "figcaption", "fieldset", "legend", "details", "summary", "caption", "body", "html",
    "hgroup", "option", "tr", "td", "th", "tbody", "thead", "tfoot", NULL};

static void walk(rctx *r, box *b, xmlNode *n, int style, int link);
static void element(rctx *r, box *b, xmlNode *n, int style, int link);

static int link_new(rctx *r, const char *url)
{
    r->links = xrealloc(r->links, (size_t)(r->nlinks + 1) * sizeof(link_t));
    r->links[r->nlinks].url = xstrdup(url);
    r->links[r->nlinks].visible = 0;
    return r->nlinks++;
}

/* text outside links: bare urls become links (a long one may be broken
 * across lines, after which it could not be recognised any more) */
static void text_urls(rctx *r, box *b, const char *s, int style)
{
    const char *last = s;
    for (const char *p = s; *p; p++) {
        int www = 0;
        if (strncasecmp(p, "https://", 8) && strncasecmp(p, "http://", 7) &&
            !(www = !strncasecmp(p, "www.", 4)))
            continue;
        if (p > s && (isalnum((unsigned char)p[-1]) || p[-1] == '/' || p[-1] == '@')) continue;
        const char *e = p;
        int paren = 0;
        while (*e && !isspace((unsigned char)*e) && *e != '<' && *e != '>' && *e != '"') {
            if (*e == '(') paren++;
            else if (*e == ')' && --paren < 0) break;
            e++;
        }
        while (e > p && strchr(".,;:!?'*]", e[-1])) e--;
        if (e - p < 10) continue;
        if (p > last) {
            char *pre = xstrndup(last, (size_t)(p - last));
            para_text(b, pre, style, -1);
            free(pre);
        }
        char *u = xstrndup(p, (size_t)(e - p));
        char *url = www ? xasprintf("https://%s", u) : xstrdup(u);
        int id = link_new(r, url);
        r->links[id].visible = 1;
        para_text(b, u, style, id);
        free(url);
        free(u);
        last = p = e;
        if (!*p) break;
    }
    para_text(b, last, style, -1);
}

static void walk(rctx *r, box *b, xmlNode *n, int style, int link)
{
    for (; n; n = n->next) {
        if (n->type == XML_TEXT_NODE || n->type == XML_CDATA_SECTION_NODE) {
            if (!n->content) continue;
            if (link < 0 && !b->pre) text_urls(r, b, (const char *)n->content, style);
            else para_text(b, (const char *)n->content, style, link);
        } else if (n->type == XML_ELEMENT_NODE) {
            element(r, b, n, style, link);
        }
    }
}

static void rule_line(box *b, int width)
{
    int w = width < 1 ? 1 : width;
    strbuf t;
    sb_init(&t);
    for (int i = 0; i < w; i++) sb_add(&t, ascii_glyphs ? "-" : "\xe2\x94\x80");
    line_t l = LINE_INIT(sb_steal(&t), w);
    span_add(&l, 0, (int)strlen(l.s), HS_DIM, -1);
    emit_line(b, l);
}

/* ---- tables ----------------------------------------------------------- */

typedef struct {
    xmlNode *n;
    int col, span;
    int th;
    int align;
    int minw, maxw;
    int empty;
} cell_t;

typedef struct {
    cell_t *c;
    int n;
    int align;
} row_t;

static int contains_table(xmlNode *n)
{
    for (; n; n = n->next) {
        if (n->type != XML_ELEMENT_NODE) continue;
        if (!strcasecmp((const char *)n->name, "table")) return 1;
        if (contains_table(n->children)) return 1;
    }
    return 0;
}

static void collect_rows(rctx *r, xmlNode *n, row_t **rows, int *nrows, xmlNode **caption)
{
    for (; n; n = n->next) {
        if (n->type != XML_ELEMENT_NODE) continue;
        const char *t = (const char *)n->name;
        estyle es = elem_style(r, n, t);
        if (es.hidden) continue;
        if (!strcasecmp(t, "thead") || !strcasecmp(t, "tbody") || !strcasecmp(t, "tfoot")) {
            collect_rows(r, n->children, rows, nrows, caption);
        } else if (!strcasecmp(t, "caption")) {
            *caption = n;
        } else if (!strcasecmp(t, "tr")) {
            row_t row = {NULL, 0, es.align};
            int col = 0;
            for (xmlNode *c = n->children; c; c = c->next) {
                if (c->type != XML_ELEMENT_NODE) continue;
                const char *ct = (const char *)c->name;
                if (strcasecmp(ct, "td") && strcasecmp(ct, "th")) continue;
                estyle cs = elem_style(r, c, ct);
                if (cs.hidden) continue;
                char *sp = prop(c, "colspan");
                int span = sp ? atoi(sp) : 1;
                free(sp);
                if (span < 1) span = 1;
                if (span > 50) span = 50;
                row.c = xrealloc(row.c, (size_t)(row.n + 1) * sizeof(cell_t));
                cell_t *cell = &row.c[row.n++];
                memset(cell, 0, sizeof(*cell));
                cell->n = c;
                cell->col = col;
                cell->span = span;
                cell->th = !strcasecmp(ct, "th");
                cell->align = cs.align >= 0 ? cs.align : es.align;
                col += span;
            }
            *rows = xrealloc(*rows, (size_t)(*nrows + 1) * sizeof(row_t));
            (*rows)[(*nrows)++] = row;
        }
    }
}

/* render a cell's content into a fresh box */
static void cell_render(rctx *r, cell_t *c, int width, int style, int link, box *cb)
{
    box_init(cb, width, c->align >= 0 ? c->align : AL_LEFT);
    r->in_grid++;
    walk(r, cb, c->n->children, style | (c->th ? HS_BOLD : 0), link);
    r->in_grid--;
    flush(cb);
}

static void table(rctx *r, box *b, xmlNode *tn, int style, int link)
{
    row_t *rows = NULL;
    int nrows = 0;
    xmlNode *caption = NULL;
    collect_rows(r, tn->children, &rows, &nrows, &caption);
    block_edge(b, 0);
    if (caption) {
        int sa = b->align;
        b->align = AL_CENTER;
        walk(r, b, caption->children, style | HS_BOLD, link);
        flush(b);
        b->align = sa;
    }
    int ncols = 0;
    for (int i = 0; i < nrows; i++)
        for (int k = 0; k < rows[i].n; k++)
            if (rows[i].c[k].col + rows[i].c[k].span > ncols)
                ncols = rows[i].c[k].col + rows[i].c[k].span;
    int grid = ncols >= 2 && !contains_table(tn->children) && ncols <= 30;
    int *minw = NULL, *maxw = NULL, *used = NULL, *cw = NULL;
    const int gap = 2;
    if (grid) {
        /* measure the cells, drop empty columns */
        minw = xcalloc((size_t)ncols, sizeof(int));
        maxw = xcalloc((size_t)ncols, sizeof(int));
        used = xcalloc((size_t)ncols, sizeof(int));
        for (int i = 0; i < nrows; i++)
            for (int k = 0; k < rows[i].n; k++) {
                cell_t *c = &rows[i].c[k];
                box cb;
                cell_render(r, c, MEASURE_W, style, link, &cb);
                c->empty = cb.out.n == 0;
                c->minw = cb.minw;
                c->maxw = cb.maxw;
                box_free(&cb);
                if (c->empty) continue;
                if (c->span == 1) {
                    if (c->minw > minw[c->col]) minw[c->col] = c->minw;
                    if (c->maxw > maxw[c->col]) maxw[c->col] = c->maxw;
                }
                for (int s = 0; s < c->span; s++) used[c->col + s] = 1;
            }
        /* spanning cells: widen their columns if they do not fit */
        for (int i = 0; i < nrows; i++)
            for (int k = 0; k < rows[i].n; k++) {
                cell_t *c = &rows[i].c[k];
                if (c->empty || c->span == 1) continue;
                int have = 0, cols = 0;
                for (int s = 0; s < c->span; s++)
                    if (used[c->col + s]) { have += maxw[c->col + s]; cols++; }
                if (!cols) continue;
                have += (cols - 1) * gap;
                if (c->maxw > have) {
                    int extra = (c->maxw - have + cols - 1) / cols;
                    for (int s = 0; s < c->span; s++)
                        if (used[c->col + s]) maxw[c->col + s] += extra;
                }
            }
        int nused = 0, smin = 0, smax = 0;
        for (int c = 0; c < ncols; c++)
            if (used[c]) {
                nused++;
                if (minw[c] < 1) minw[c] = 1;
                if (maxw[c] < minw[c]) maxw[c] = minw[c];
                smin += minw[c];
                smax += maxw[c];
            }
        int avail = b->width - gap * (nused - 1);
        if (nused < 2 || smin > avail) {
            grid = 0;
        } else {
            cw = xcalloc((size_t)ncols, sizeof(int));
            for (int c = 0; c < ncols; c++) {
                if (!used[c]) continue;
                if (smax <= avail) cw[c] = maxw[c];
                else cw[c] = minw[c] + (int)((long)(maxw[c] - minw[c]) * (avail - smin) /
                                            (smax - smin > 0 ? smax - smin : 1));
            }
        }
    }
    if (!grid) {
        /* linearise: every cell is a block of its own */
        for (int i = 0; i < nrows; i++)
            for (int k = 0; k < rows[i].n; k++) {
                cell_t *c = &rows[i].c[k];
                block_edge(b, 0);
                int sa = b->align;
                /* like browsers (in quirks mode, which mail is), alignment
                 * does not inherit into tables; the table's own align
                 * places the table, not its text */
                b->align = c->align >= 0 ? c->align : AL_LEFT;
                walk(r, b, c->n->children, style | (c->th ? HS_BOLD : 0), link);
                flush(b);
                b->align = sa;
            }
    } else {
        /* x position of every column */
        int *cx = xcalloc((size_t)ncols + 1, sizeof(int));
        int x = 0;
        for (int c = 0; c < ncols; c++) {
            cx[c] = x;
            if (used[c]) x += cw[c] + gap;
        }
        cx[ncols] = x;
        int multi = 0;
        box *rb = xcalloc((size_t)nrows, sizeof(box));
        int *rbn = xcalloc((size_t)nrows, sizeof(int));
        /* render all rows first: blank lines between rows only if some
         * row has more than one line */
        box **cells = xcalloc((size_t)nrows, sizeof(box *));
        for (int i = 0; i < nrows; i++) {
            cells[i] = xcalloc((size_t)(rows[i].n ? rows[i].n : 1), sizeof(box));
            int h = 0;
            for (int k = 0; k < rows[i].n; k++) {
                cell_t *c = &rows[i].c[k];
                if (c->empty) {
                    box_init(&cells[i][k], 1, AL_LEFT);
                    continue;
                }
                int w = 0, cols = 0;
                for (int s = 0; s < c->span; s++)
                    if (used[c->col + s]) { w += cw[c->col + s]; cols++; }
                w += (cols > 0 ? cols - 1 : 0) * gap;
                cell_render(r, c, w > 0 ? w : 1, style, link, &cells[i][k]);
                if (cells[i][k].out.n > h) h = cells[i][k].out.n;
            }
            rbn[i] = h;
            if (h > 1) multi = 1;
        }
        int header_rule = nrows > 1 && rows[0].n > 0;
        for (int k = 0; k < (nrows ? rows[0].n : 0); k++)
            if (!rows[0].c[k].th) header_rule = 0;
        int first = 1;
        for (int i = 0; i < nrows; i++) {
            if (!rbn[i]) continue;
            if (!first && multi) b->blank_req = 1;
            first = 0;
            for (int ln = 0; ln < rbn[i]; ln++) {
                line_t l = LINE_INIT(NULL, 0);
                strbuf t;
                sb_init(&t);
                int w = 0;
                for (int k = 0; k < rows[i].n; k++) {
                    box *cb = &cells[i][k];
                    if (ln >= cb->out.n) continue;
                    line_t *src = &cb->out.v[ln];
                    if (!src->s[0]) continue;
                    int x0 = cx[rows[i].c[k].col];
                    while (w < x0) { sb_addc(&t, ' '); w++; }
                    int off = (int)t.len;
                    sb_add(&t, src->s);
                    w += src->w;
                    for (int s = 0; s < src->nsp; s++)
                        span_add(&l, src->sp[s].b0 + off, src->sp[s].b1 + off, src->sp[s].style,
                                 src->sp[s].link);
                }
                if (!t.s) sb_add(&t, "");
                l.s = sb_steal(&t);
                l.w = w;
                if (!l.s[0]) {
                    line_free(&l);
                    continue;
                }
                emit_line(b, l);
            }
            for (int k = 0; k < rows[i].n; k++) {
                b->visible += cells[i][k].visible;
                box_free(&cells[i][k]);
            }
            if (i == 0 && header_rule) rule_line(b, cx[ncols] - gap);
        }
        for (int i = 0; i < nrows; i++) free(cells[i]);
        free(cells);
        free(rb);
        free(rbn);
        free(cx);
        int tw = x - gap;
        if (tw > b->maxw) b->maxw = tw;
        int tmin = 0;
        for (int c = 0; c < ncols; c++)
            if (used[c]) tmin += minw[c] + gap;
        if (tmin - gap > b->minw) b->minw = tmin - gap;
    }
    block_edge(b, 1);
    for (int i = 0; i < nrows; i++) free(rows[i].c);
    free(rows);
    free(minw);
    free(maxw);
    free(used);
    free(cw);
}

/* ---- elements --------------------------------------------------------- */

static int img_hidden(xmlNode *n)
{
    char *w = prop(n, "width"), *h = prop(n, "height");
    int tiny = (w && atoi(w) <= 2 && isdigit((unsigned char)w[0])) ||
               (h && atoi(h) <= 2 && isdigit((unsigned char)h[0]));
    free(w);
    free(h);
    return tiny;
}

/* size attribute in pixels, 0 if absent or relative */
static int px_attr(xmlNode *n, const char *name)
{
    char *v = prop(n, name);
    int px = v && isdigit((unsigned char)v[0]) && !strchr(v, '%') ? atoi(v) : 0;
    free(v);
    return px;
}

/* show an image as a block of its own in the flow of text; 0 if it
 * cannot be shown (the alt text is used then) */
static int image_block(rctx *r, box *b, xmlNode *n)
{
    char *src = prop(n, "src");
    if (!src) return 0;
    char *s = str_trim(src);
    int remote = !strncasecmp(s, "http://", 7) || !strncasecmp(s, "https://", 8);
    int wattr = px_attr(n, "width"), hattr = px_attr(n, "height");
    /* small pictures are icons in running text: keep the alt text */
    int icon = (wattr && wattr <= 32) || (hattr && hattr <= 32);
    int shown = 0;
    if (r->ri && r->ri->image_cb && !r->in_grid && !icon && b->width < MEASURE_W / 2 && *s) {
        int cols = 0, rows = 0;
        int id = r->ri->image_cb(r->ri->image_ud, s, wattr, hattr, b->width, &cols, &rows);
        if (id >= 0 && rows > 0 && cols > 0 && !(rows <= 1 && cols <= 4)) {
            block_edge(b, 0);
            int x = 0;
            if (b->align == AL_CENTER) x = (b->width - cols) / 2;
            else if (b->align == AL_RIGHT) x = b->width - cols;
            if (x < 0) x = 0;
            for (int k = 0; k < rows; k++) {
                line_t l = LINE_INIT(xstrdup(""), cols + x);
                l.img = id;
                l.img_row = k;
                l.img_x = x;
                l.img_cols = cols;
                emit_line(b, l);
            }
            block_edge(b, 0);
            shown = 1;
        }
    }
    /* remote pictures are only fetched on request: remember them */
    if (!shown && remote && r->ri && !icon && !sl_contains_ci(&r->ri->remote, s))
        sl_push(&r->ri->remote, s);
    free(src);
    return shown;
}

static void list_items(rctx *r, box *b, xmlNode *ln, int ordered, int style, int link)
{
    int num = 1;
    char *st = prop(ln, "start");
    if (st) {
        num = atoi(st);
        free(st);
    }
    r->list_depth++;
    for (xmlNode *n = ln->children; n; n = n->next) {
        if (n->type == XML_TEXT_NODE) {
            if (n->content) para_text(b, (const char *)n->content, style, link);
            continue;
        }
        if (n->type != XML_ELEMENT_NODE) continue;
        if (strcasecmp((const char *)n->name, "li")) {
            element(r, b, n, style, link);
            continue;
        }
        estyle es = elem_style(r, n, "li");
        if (es.hidden) continue;
        char marker[32];
        if (ordered) snprintf(marker, sizeof(marker), "%d. ", num++);
        else snprintf(marker, sizeof(marker), "%s ",
                      ascii_glyphs ? (r->list_depth % 2 ? "*" : "-")
                                   : (r->list_depth % 2 ? "\xe2\x80\xa2" : "-"));
        int mw = u8_width(marker);
        if (ordered && mw < 4) {
            char tmp[32];
            snprintf(tmp, sizeof(tmp), "%*s", 4 - mw + (int)strlen(marker), marker);
            snprintf(marker, sizeof(marker), "%s", tmp);
            mw = 4;
        }
        block_edge(b, 0);
        box cb;
        box_init(&cb, b->width - mw, AL_LEFT);
        walk(r, &cb, n->children, style, link);
        char *rest = xasprintf("%*s", mw, "");
        append_box(b, &cb, marker, rest, 0);
        free(rest);
        box_free(&cb);
    }
    r->list_depth--;
}

static void element(rctx *r, box *b, xmlNode *n, int style, int link)
{
    char tag[24];
    snprintf(tag, sizeof(tag), "%s", (const char *)n->name);
    for (char *p = tag; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (tag_in(tag, skip_tags)) return;
    estyle es = elem_style(r, n, tag);
    if (es.hidden) return;
    if (es.bold == 1) style |= HS_BOLD;
    else if (es.bold == -1) style &= ~HS_BOLD;
    if (es.italic) style |= HS_ITALIC;
    if (es.underline && link < 0) style |= HS_UNDERLINE;

    if (!strcmp(tag, "br")) {
        para_break(b);
        return;
    }
    if (!strcmp(tag, "hr")) {
        block_edge(b, 1);
        rule_line(b, b->width < MEASURE_W / 2 ? b->width : 20);
        block_edge(b, 1);
        return;
    }
    if (!strcmp(tag, "img")) {
        if (img_hidden(n)) return;
        if (image_block(r, b, n)) return;
        char *alt = prop(n, "alt");
        if (alt) {
            char *t = str_trim(alt);
            if (*t) {
                para_text(b, " ", style, link);
                para_text(b, t, style | (link < 0 ? HS_DIM : 0), link);
                para_text(b, " ", style, link);
            }
        }
        free(alt);
        return;
    }
    if (!strcmp(tag, "a")) {
        char *href = prop(n, "href");
        int id = link;
        if (href) {
            char *h = str_trim(href);
            if (*h && h[0] != '#' && strncasecmp(h, "javascript:", 11)) id = link_new(r, h);
        }
        free(href);
        long before = b->visible;
        if (es.block) block_edge(b, 0);
        walk(r, b, n->children, style, id);
        if (es.block) block_edge(b, 0);
        if (id != link && b->visible > before) r->links[id].visible = 1;
        return;
    }
    if (!strcmp(tag, "table")) {
        int sa = b->align;
        table(r, b, n, style, link);
        b->align = sa;
        return;
    }
    if (!strcmp(tag, "ul") || !strcmp(tag, "ol") || !strcmp(tag, "menu") || !strcmp(tag, "dir")) {
        block_edge(b, r->list_depth ? 0 : 1);
        list_items(r, b, n, tag[0] == 'o', style, link);
        block_edge(b, r->list_depth ? 0 : 1);
        return;
    }
    if (!strcmp(tag, "blockquote") || !strcmp(tag, "dd")) {
        int q = tag[0] == 'b';
        block_edge(b, q ? 1 : 0);
        box cb;
        box_init(&cb, b->width - (q ? 2 : 4), AL_LEFT);
        walk(r, &cb, n->children, style, link);
        append_box(b, &cb, q ? "> " : "    ", q ? "> " : "    ", 0);
        box_free(&cb);
        block_edge(b, q ? 1 : 0);
        return;
    }
    if (!strcmp(tag, "pre") || !strcmp(tag, "listing") || !strcmp(tag, "xmp") ||
        !strcmp(tag, "plaintext")) {
        block_edge(b, 1);
        b->pre++;
        walk(r, b, n->children, style | HS_CODE, link);
        flush(b);
        b->pre--;
        block_edge(b, 1);
        return;
    }
    if (tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6' && !tag[2]) {
        int lvl = tag[1] - '0';
        block_edge(b, 1);
        int sa = b->align;
        if (es.align >= 0) b->align = es.align;
        walk(r, b, n->children, style | HS_BOLD | (lvl <= 2 ? HS_HEADING : 0), link);
        flush(b);
        b->align = sa;
        block_edge(b, 1);
        return;
    }
    if (!strcmp(tag, "li")) { /* outside a list */
        block_edge(b, 0);
        walk(r, b, n->children, style, link);
        block_edge(b, 0);
        return;
    }
    if (!strcmp(tag, "dt")) {
        block_edge(b, 0);
        walk(r, b, n->children, style | HS_BOLD, link);
        block_edge(b, 0);
        return;
    }
    int is_para = tag_in(tag, para_tags);
    int is_line = tag_in(tag, line_tags) || es.block;
    if (is_para || is_line) {
        block_edge(b, is_para ? 1 : 0);
        int sa = b->align;
        if (!strcmp(tag, "center")) b->align = AL_CENTER;
        if (es.align >= 0) b->align = es.align;
        walk(r, b, n->children, style, link);
        flush(b);
        b->align = sa;
        block_edge(b, is_para ? 1 : 0);
        return;
    }
    /* inline elements */
    if (!strcmp(tag, "b") || !strcmp(tag, "strong")) style |= HS_BOLD;
    else if (!strcmp(tag, "i") || !strcmp(tag, "em") || !strcmp(tag, "cite") ||
             !strcmp(tag, "var") || !strcmp(tag, "dfn"))
        style |= HS_ITALIC;
    else if (!strcmp(tag, "u") || !strcmp(tag, "ins"))
        style |= HS_UNDERLINE;
    else if (!strcmp(tag, "code") || !strcmp(tag, "tt") || !strcmp(tag, "kbd") ||
             !strcmp(tag, "samp"))
        style |= HS_CODE;
    else if (!strcmp(tag, "s") || !strcmp(tag, "strike") || !strcmp(tag, "del"))
        style |= HS_DIM;
    else if (!strcmp(tag, "mark"))
        style |= HS_BOLD;
    if (!strcmp(tag, "q")) para_text(b, "\"", style, link);
    walk(r, b, n->children, style, link);
    if (!strcmp(tag, "q")) para_text(b, "\"", style, link);
}

/* ---- entry point ------------------------------------------------------ */

static char *squeeze_spaces(const char *s)
{
    char *r = xstrdup(s);
    char *w = r;
    int sp = 0;
    for (const char *p = s; *p; p++) {
        if (*p == ' ' || *p == '\n' || *p == '\t') {
            sp = w != r;
            continue;
        }
        if (sp) *w++ = ' ';
        sp = 0;
        *w++ = *p;
    }
    *w = 0;
    return r;
}

static void silent_error(void *ctx, const char *msg, ...)
{
    (void)ctx;
    (void)msg;
}

char *html_render(const char *html, size_t len, int width, mime_render_info *ri)
{
    mime_link **links = ri ? &ri->links : NULL;
    size_t *nlinks = ri ? &ri->nlinks : NULL;
    mime_style **styles = ri ? &ri->styles : NULL;
    size_t *nstyles = ri ? &ri->nstyles : NULL;
    if (links) { *links = NULL; *nlinks = 0; }
    if (styles) { *styles = NULL; *nstyles = 0; }
    if (ri) {
        ri->images = NULL;
        ri->nimages = 0;
    }
    if (width < 10) width = 10;
    xmlSetGenericErrorFunc(NULL, silent_error);
    htmlDocPtr doc = htmlReadMemory(html, (int)len, NULL, "UTF-8",
                                    HTML_PARSE_RECOVER | HTML_PARSE_NOERROR |
                                        HTML_PARSE_NOWARNING | HTML_PARSE_NONET);
    xmlSetGenericErrorFunc(NULL, NULL);
    if (!doc) return NULL;
    rctx r;
    memset(&r, 0, sizeof(r));
    r.ri = ri;
    xmlNode *root = xmlDocGetRootElement(doc);
    collect_css(&r, root);
    box b;
    box_init(&b, width, AL_LEFT);
    walk(&r, &b, root, 0, -1);
    flush(&b);

    /* join the lines; spans become offsets into the text */
    strbuf t;
    sb_init(&t);
    int last = b.out.n;
    while (last > 0 && !b.out.v[last - 1].s[0] && b.out.v[last - 1].img < 0) last--;
    mime_style *sv = NULL;
    size_t sn = 0;
    mime_link *lv = NULL;
    size_t ln = 0;
    strbuf *labels = xcalloc((size_t)(r.nlinks ? r.nlinks : 1), sizeof(strbuf));
    for (int i = 0; i < r.nlinks; i++) sb_init(&labels[i]);
    for (int i = 0; i < last; i++) {
        line_t *l = &b.out.v[i];
        /* trailing blanks are of no use */
        int sl = (int)strlen(l->s);
        while (sl > 0 && l->s[sl - 1] == ' ') sl--;
        size_t base = t.len;
        sb_addn(&t, l->s, (size_t)sl);
        if (l->img >= 0 && l->img_row == 0 && ri) {
            int rows = 1;
            while (i + rows < last && b.out.v[i + rows].img == l->img &&
                   b.out.v[i + rows].img_row == rows)
                rows++;
            ri->images = xrealloc(ri->images, (ri->nimages + 1) * sizeof(mime_image));
            ri->images[ri->nimages++] = (mime_image){l->img, base, rows, l->img_cols, l->img_x};
        }
        for (int k = 0; k < l->nsp; k++) {
            span_t *sp = &l->sp[k];
            int b1 = sp->b1 > sl ? sl : sp->b1;
            if (b1 <= sp->b0) continue;
            if (sp->style && styles) {
                sv = xrealloc(sv, (sn + 1) * sizeof(mime_style));
                sv[sn++] = (mime_style){base + (size_t)sp->b0, base + (size_t)b1, sp->style};
            }
            if (sp->link >= 0 && links) {
                /* one link may be split by line breaks: continue the
                 * previous piece when only white space is between */
                size_t s0 = base + (size_t)sp->b0, s1 = base + (size_t)b1;
                int merged = 0;
                if (ln && lv[ln - 1].occ == sp->link) {
                    size_t pe = lv[ln - 1].end;
                    int ws = 1;
                    for (size_t q = pe; q < s0 && ws; q++)
                        if (t.s[q] != ' ' && t.s[q] != '\n' && t.s[q] != '>') ws = 0;
                    if (ws) {
                        lv[ln - 1].end = s1;
                        merged = 1;
                    }
                }
                if (!merged) {
                    lv = xrealloc(lv, (ln + 1) * sizeof(mime_link));
                    lv[ln].url = xstrdup(r.links[sp->link].url);
                    lv[ln].label = NULL;
                    lv[ln].start = s0;
                    lv[ln].end = s1;
                    lv[ln].occ = sp->link;
                    ln++;
                }
                strbuf *lb = &labels[sp->link];
                if (lb->len) sb_addc(lb, ' ');
                sb_addn(lb, l->s + sp->b0, (size_t)(b1 - sp->b0));
            }
        }
        if (i + 1 < last) sb_addc(&t, '\n');
    }
    if (links) {
        for (size_t i = 0; i < ln; i++) {
            strbuf *lb = &labels[lv[i].occ];
            if (lb->len) {
                char *lab = squeeze_spaces(lb->s);
                /* a url broken across lines is no label */
                char *nosp = xstrdup(lab);
                char *w = nosp;
                for (char *q = nosp; *q; q++)
                    if (*q != ' ') *w++ = *q;
                *w = 0;
                const char *u = lv[i].url;
                if (strcmp(nosp, u) && strcmp(lab, u) &&
                    !(!strncasecmp(u, "mailto:", 7) && !strcmp(nosp, u + 7)) &&
                    !(!strncasecmp(u, "https://", 8) && !strcmp(nosp, u + 8)))
                    lv[i].label = lab;
                else
                    free(lab);
                free(nosp);
            }
        }
        /* links without visible text (image buttons): menu only */
        for (int i = 0; i < r.nlinks; i++) {
            int shown = 0;
            for (size_t k = 0; k < ln && !shown; k++) shown = lv[k].occ == i;
            if (shown) continue;
            int dup = 0;
            for (size_t k = 0; k < ln && !dup; k++) dup = !strcmp(lv[k].url, r.links[i].url);
            if (dup) continue;
            lv = xrealloc(lv, (ln + 1) * sizeof(mime_link));
            lv[ln].url = xstrdup(r.links[i].url);
            lv[ln].label = NULL;
            lv[ln].start = lv[ln].end = SIZE_MAX;
            lv[ln].occ = i;
            ln++;
        }
        *links = lv;
        *nlinks = ln;
    }
    if (styles) {
        *styles = sv;
        *nstyles = sn;
    }
    for (int i = 0; i < r.nlinks; i++) {
        sb_free(&labels[i]);
        free(r.links[i].url);
    }
    free(labels);
    free(r.links);
    for (int i = 0; i < r.nrules; i++) {
        free(r.rules[i].tag);
        free(r.rules[i].name);
    }
    free(r.rules);
    box_free(&b);
    xmlFreeDoc(doc);
    if (!t.s) sb_add(&t, "");
    return sb_steal(&t);
}
