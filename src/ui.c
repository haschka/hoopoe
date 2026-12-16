/* ui.c - curses UI core: colours, drawing, keys, bindings, minibuffer,
 * overlays, main loop */
#include "config.h"
#include "ui.h"
#include "html.h"
#include "app.h"
#include "sixel.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <curses.h>
#include <time.h>

int ui_prefix_arg = 1;
int ui_prefix_given = 0;

/* ======================================================================
 * colours
 *
 * Styles are written against a small palette of named tokens ($accent,
 * $warm, $panel ...). The default theme is a dark one with a single cool
 * accent (#66ccff) for everything interactive and its warm complement
 * for things that want attention; the rest is grey. It renders in 24-bit
 * colour where the terminal has it (via the terminfo "-direct" entry),
 * in the 256 colour palette otherwise, and falls back to the sixteen
 * ANSI colours. theme = terminal uses only the terminal's own colours.
 * ====================================================================== */

enum { DEPTH_16 = 0, DEPTH_256, DEPTH_DIRECT };
static int depth = DEPTH_16;
static int theme_terminal;

typedef struct {
    const char *name;
    int rgb, c256, ansi;
    int over; /* user override (ui_color_from_name encoding), -3 none */
} token_t;

static token_t tokens[] = {
    {"accent", 0x66ccff, 81, 6, -3},
    {"accent2", 0xbea0ff, 147, 5, -3},
    {"warm", 0xffcc66, 221, 3, -3},
    {"good", 0x77dd99, 114, 2, -3},
    {"bad", 0xff6e6e, 203, 1, -3},
    {"muted", 0x7a8590, 245, 8, -3},
    {"subtle", 0x96a0aa, 248, 7, -3},
    {"frame", 0x56687a, 240, 8, -3},
    {"grid", 0x2c3a46, 237, 8, -3},
    {"panel", 0x22303a, 236, 8, -3},
    {"ink", 0x0a1824, 16, 0, -3},
    {"sel", 0x2b5470, 24, 4, -3},
    {"alert", 0xbe3c3c, 160, 1, -3},
    {"light", 0xfff0f0, 231, 15, -3},
    {"quote1", 0x86b8d8, 110, 6, -3},
    {"quote2", 0xb4a6dc, 146, 3, -3},
    {"quote3", 0x8cc8a0, 108, 2, -3},
};

/* the eight named colours (and bright variants) in the default theme */
static const int named_rgb[16] = {
    0x1b2630, 0xff6e6e, 0x77dd99, 0xffcc66, 0x6ea8ff, 0xe08ad6, 0x5fd7d7, 0xc8d0d8,
    0x7a8590, 0xff9a9a, 0x9eeebb, 0xffdd8c, 0x92bcff, 0xf0aaea, 0x8ceeee, 0xffffff,
};

typedef struct {
    const char *name;
    int slot;
    const char *def; /* fg bg attrs */
} color_def;

static const color_def color_defs[] = {
    {"normal", C_NORMAL, "default default"},
    {"highlight", C_ACCENT, "$accent default bold"},
    {"highlight2", C_ACCENT2, "$accent2 default"},
    {"dim", C_DIM, "$muted default"},
    {"label", C_LABEL, "$subtle default"},
    {"border", C_BORDER, "$frame default"},
    {"title", C_TITLE, "$subtle default"},
    {"title_focus", C_TITLE_FOCUS, "$accent default bold"},
    {"badge", C_BADGE, "$ink $accent bold"},
    {"tab_active", C_TAB_ACTIVE, "$accent default bold"},
    {"tab", C_TAB, "$muted default"},
    {"pill_ok", C_PILL_OK, "$ink $good"},
    {"pill_warn", C_PILL_WARN, "$ink $warm"},
    {"pill_bad", C_PILL_BAD, "$light $alert bold"},
    {"pill_info", C_PILL_INFO, "$ink $accent"},
    {"pill_alt", C_PILL_ALT, "$ink $accent2"},
    {"pill_off", C_PILL_OFF, "$subtle $panel"},
    {"hint_key", C_HINT_KEY, "$accent default"},
    {"hint", C_HINT, "$muted default"},
    {"selected", C_SELECTED, "default $panel"},
    {"selected_inactive", C_SELECTED_DIM, "$subtle $panel"},
    {"cursorbar", C_CURSORBAR, "$accent $panel"},
    {"selection", C_SELECTION, "default $sel"},
    {"unread", C_UNREAD, "default default bold"},
    {"unread_mark", C_UNREAD_MARK, "$accent default"},
    {"flagged", C_FLAGGED, "$warm default"},
    {"deleted", C_DELETED, "$muted default"},
    {"date", C_DATE, "$subtle default"},
    {"from", C_FROM, "default default"},
    {"subject", C_SUBJECT, "default default"},
    {"tag", C_TAG, "$muted default"},
    {"attachment", C_ATTACH, "$warm default"},
    {"folder", C_FOLDER, "default default"},
    {"folder_count", C_FOLDER_COUNT, "$accent default"},
    {"header_name", C_HDR_NAME, "$muted default"},
    {"header_value", C_HDR_VALUE, "default default"},
    {"header_subject", C_HDR_SUBJECT, "default default bold"},
    {"quote1", C_QUOTE1, "$quote1 default"},
    {"quote2", C_QUOTE2, "$quote2 default"},
    {"quote3", C_QUOTE3, "$quote3 default"},
    {"signature", C_SIGNATURE, "$muted default"},
    {"url", C_URL, "$accent default underline"},
    {"match", C_MATCH, "$ink $warm"},
    {"error", C_ERROR, "$bad default bold"},
    {"ok", C_OK, "$good default"},
    {"warning", C_WARN, "$warm default"},
    {"invite", C_INVITE, "$accent2 default bold"},
    {"prompt", C_PROMPT, "$accent default bold"},
    {"completion", C_COMPLETION, "default default"},
    {"completion_selected", C_COMPLETION_SEL, "default $panel bold"},
    {"calendar_header", C_CAL_HEADER, "$subtle default bold"},
    {"calendar_today", C_CAL_TODAY, "$ink $accent bold"},
    {"calendar_selected", C_CAL_SEL, "default $panel bold"},
    {"calendar_weekend", C_CAL_WEEKEND, "$muted default"},
    {"calendar_other_month", C_CAL_OTHERMONTH, "$frame default"},
    {"calendar_event", C_CAL_EVENT, "default $panel"},
    {"calendar_hour", C_CAL_HOUR, "$muted default"},
    {"calendar_now", C_CAL_NOW, "$bad default bold"},
    {"grid", C_GRID, "$grid default"},
};

/* resolved style: curses colour numbers and attributes */
static int slot_fg[C__COUNT], slot_bg[C__COUNT], slot_at[C__COUNT], slot_attr[C__COUNT];

/* colour pairs are allocated on demand and cached */
#define MAX_PAIRS 255
static int pair_fg[MAX_PAIRS + 1], pair_bg[MAX_PAIRS + 1];
static int npairs;

int ui_truecolor(void) { return depth == DEPTH_DIRECT; }

int ui_color_from_name(const char *n)
{
    static const char *names[] = {"black", "red", "green", "yellow",
                                  "blue", "magenta", "cyan", "white"};
    if (str_empty(n) || str_ieq(n, "default") || str_ieq(n, "none")) return -1;
    if (n[0] == '#') {
        char *end;
        long v = strtol(n + 1, &end, 16);
        if (end - n == 7 && !*end) return UI_RGB | (int)v;
        if (end - n == 4 && !*end) { /* #rgb */
            int r = (int)(v >> 8) & 15, g = (int)(v >> 4) & 15, b = (int)v & 15;
            return UI_RGB | (r * 17) << 16 | (g * 17) << 8 | b * 17;
        }
        return -2;
    }
    int bright = 0;
    if (str_istarts(n, "bright-") || str_istarts(n, "bright")) {
        bright = 8;
        n += str_istarts(n, "bright-") ? 7 : 6;
    }
    for (int i = 0; i < 8; i++)
        if (str_ieq(n, names[i])) return i + bright;
    if (str_ieq(n, "gray") || str_ieq(n, "grey")) return 8;
    if (str_istarts(n, "color")) {
        char *end;
        long v = strtol(n + 5, &end, 10);
        if (end != n + 5 && !*end && v >= 0 && v < 256) return (int)v;
    }
    return -2;
}

/* the standard xterm palette */
static int index_rgb(int i)
{
    static const int base[16] = {0x000000, 0xcd0000, 0x00cd00, 0xcdcd00, 0x0000ee, 0xcd00cd,
                                 0x00cdcd, 0xe5e5e5, 0x7f7f7f, 0xff0000, 0x00ff00, 0xffff00,
                                 0x5c5cff, 0xff00ff, 0x00ffff, 0xffffff};
    if (i < 16) return base[i];
    if (i < 232) {
        static const int lv[6] = {0, 95, 135, 175, 215, 255};
        i -= 16;
        return lv[i / 36] << 16 | lv[(i / 6) % 6] << 8 | lv[i % 6];
    }
    int g = 8 + (i - 232) * 10;
    return g << 16 | g << 8 | g;
}

static int rgb_dist(int a, int b)
{
    int dr = ((a >> 16) & 255) - ((b >> 16) & 255);
    int dg = ((a >> 8) & 255) - ((b >> 8) & 255);
    int db = (a & 255) - (b & 255);
    return 2 * dr * dr + 4 * dg * dg + 3 * db * db;
}

static int nearest_index(int rgb, int from, int to)
{
    int best = from, bd = -1;
    for (int i = from; i < to; i++) {
        int d = rgb_dist(rgb, index_rgb(i));
        if (bd < 0 || d < bd) { bd = d; best = i; }
    }
    return best;
}

/* blend a over b; t in 0..100 is the share of a */
static int rgb_mix(int a, int b, int t)
{
    int r = (((a >> 16) & 255) * t + ((b >> 16) & 255) * (100 - t)) / 100;
    int g = (((a >> 8) & 255) * t + ((b >> 8) & 255) * (100 - t)) / 100;
    int c = ((a & 255) * t + (b & 255) * (100 - t)) / 100;
    return r << 16 | g << 8 | c;
}

/* colour (ui_color_from_name encoding) -> curses colour number */
static int resolve(int c, int is_bg, int *attr)
{
    if (c < 0) return -1;
    int rgb = c & UI_RGB ? c & 0xffffff : -1;
    switch (depth) {
    case DEPTH_DIRECT:
        if (rgb < 0) {
            if (c < 8) return c;
            rgb = index_rgb(c);
        }
        return rgb < 8 ? 8 : rgb; /* values below 8 select the ANSI colours */
    case DEPTH_256:
        if (rgb < 0) return c;
        return nearest_index(rgb, 16, 256);
    default: {
        int i = rgb >= 0 ? nearest_index(rgb, 0, 16) : c;
        if (i >= 16) i = nearest_index(index_rgb(i), 0, 16);
        if (i >= COLORS) {
            if (!is_bg && attr) *attr |= A_BOLD;
            i = i == 8 ? (is_bg ? -1 : 0) : i - 8;
            if (i == -1 && is_bg && attr) *attr |= A_REVERSE;
        }
        return i;
    }
    }
}

static int token_value(const token_t *t)
{
    if (t->over != -3) return t->over;
    if (theme_terminal || depth == DEPTH_16) return t->ansi;
    if (depth == DEPTH_256) return t->c256;
    return UI_RGB | t->rgb;
}

static int token_named(const char *n)
{
    for (size_t i = 0; i < ARRAY_LEN(tokens); i++)
        if (!strcmp(tokens[i].name, n)) return token_value(&tokens[i]);
    return -1;
}

/* a colour word of a style spec -> ui_color_from_name encoding (-2 invalid) */
static int spec_color(const char *w)
{
    if (w[0] == '$') {
        for (size_t i = 0; i < ARRAY_LEN(tokens); i++)
            if (str_ieq(w + 1, tokens[i].name)) return token_value(&tokens[i]);
        return -2;
    }
    int c = ui_color_from_name(w);
    if (c >= 0 && c < 16 && !theme_terminal && depth != DEPTH_16) return UI_RGB | named_rgb[c];
    return c;
}

static int pair_for(int fg, int bg)
{
    for (int i = 1; i <= npairs; i++)
        if (pair_fg[i] == fg && pair_bg[i] == bg) return i;
    if (npairs >= MAX_PAIRS || npairs + 1 >= COLOR_PAIRS) return 0;
    int p = ++npairs;
    pair_fg[p] = fg;
    pair_bg[p] = bg;
#if defined(NCURSES_EXT_COLORS) && NCURSES_EXT_COLORS
    init_extended_pair(p, fg, bg);
#else
    init_pair((short)p, (short)fg, (short)bg);
#endif
    return p;
}

static void parse_style(int slot, const char *spec)
{
    strlist w;
    sl_init(&w);
    sl_split(&w, spec, ' ', 1);
    int fg = -1, bg = -1, attr = 0, ncol = 0;
    for (size_t i = 0; i < w.n; i++) {
        const char *x = w.v[i];
        if (str_ieq(x, "bold")) attr |= A_BOLD;
        else if (str_ieq(x, "underline")) attr |= A_UNDERLINE;
        else if (str_ieq(x, "reverse")) attr |= A_REVERSE;
        else if (str_ieq(x, "dim")) attr |= A_DIM;
        else if (str_ieq(x, "italic")) attr |= A_ITALIC;
        else if (str_ieq(x, "blink")) attr |= A_BLINK;
        else if (str_ieq(x, "standout")) attr |= A_STANDOUT;
        else {
            int c = spec_color(x);
            if (c == -2) continue;
            if (ncol == 0) fg = c;
            else if (ncol == 1) bg = c;
            ncol++;
        }
    }
    sl_free(&w);
    if (has_colors()) {
        int f = resolve(fg, 0, &attr), b = resolve(bg, 1, &attr);
        slot_fg[slot] = f;
        slot_bg[slot] = b;
        slot_at[slot] = attr;
        slot_attr[slot] = (int)COLOR_PAIR(pair_for(f, b)) | attr;
    } else {
        slot_fg[slot] = slot_bg[slot] = -1;
        if (bg >= 0) attr |= A_REVERSE;
        slot_at[slot] = attr;
        slot_attr[slot] = attr;
    }
}

static void glyphs_init(void);

void ui_colors_load(void)
{
    glyphs_init();
    theme_terminal = str_ieq(cfg_str(&A->cfg, "colors", "theme", "default"), "terminal");
    if (has_colors()) {
        start_color();
        use_default_colors();
    }
    npairs = 0;
    for (size_t i = 0; i < ARRAY_LEN(tokens); i++) {
        const char *v = cfg_get(&A->cfg, "colors", tokens[i].name);
        int c = v ? ui_color_from_name(v) : -2;
        tokens[i].over = c == -2 ? -3 : c;
    }
    for (size_t i = 0; i < ARRAY_LEN(color_defs); i++) {
        const char *user = cfg_get(&A->cfg, "colors", color_defs[i].name);
        parse_style(color_defs[i].slot, user ? user : color_defs[i].def);
    }
}

int sty(int slot)
{
    return slot_attr[slot];
}

int sty_on(int slot, int bgslot)
{
    if (!has_colors()) return slot_at[slot] | A_REVERSE;
    int at = slot_at[slot] & ~A_REVERSE;
    return (int)COLOR_PAIR(pair_for(slot_fg[slot], slot_bg[bgslot])) | at |
           (slot_at[bgslot] & A_REVERSE);
}

int cal_color_attr(int color, int mode)
{
    if (!has_colors() || color < 0) {
        switch (mode) {
        case CA_CHIP: case CA_BLOCK: return sty(C_CAL_EVENT);
        case CA_ON_SEL: return sty(C_SELECTED);
        default: return sty(C_NORMAL);
        }
    }
    int c = color;
    if (c < 16 && !theme_terminal && depth != DEPTH_16) c = UI_RGB | named_rgb[c];
    int at = 0;
    int col = resolve(c, 0, &at);
    switch (mode) {
    case CA_CHIP:
        return (int)COLOR_PAIR(pair_for(resolve(token_named("ink"), 0, NULL), col));
    case CA_BLOCK:
    case CA_BAR:
        if (depth == DEPTH_16)
            return (int)COLOR_PAIR(pair_for(col, -1)) | at | (mode == CA_BLOCK ? A_REVERSE : 0);
        {
            int rgb = c & UI_RGB ? c & 0xffffff : index_rgb(c);
            int tint = rgb_mix(rgb, 0x141c24, 28);
            int light = rgb_mix(rgb, 0xffffff, 45);
            int bgc = depth == DEPTH_DIRECT ? tint : nearest_index(tint, 16, 256);
            int fgc = mode == CA_BAR ? col
                      : depth == DEPTH_DIRECT ? light : nearest_index(light, 16, 256);
            return (int)COLOR_PAIR(pair_for(fgc, bgc));
        }
    case CA_ON_SEL:
        return (int)COLOR_PAIR(pair_for(col, slot_bg[C_SELECTED])) | at;
    default:
        return (int)COLOR_PAIR(pair_for(col, -1)) | at;
    }
}

/* ======================================================================
 * glyphs and drawing helpers
 * ====================================================================== */

glyphs_t G;

static const glyphs_t glyphs_unicode = {
    "─", "│", "╭", "╮", "╰", "╯", "├", "┤", "┬", "┴", "┼", "▌", "●", "○", "·", "┃", "…"};
static const glyphs_t glyphs_ascii = {
    "-", "|", "+", "+", "+", "+", "+", "+", "+", "+", "+", ">", "*", "o", "-", "#", ".."};

static void glyphs_init(void)
{
    const char *g = cfg_str(&A->cfg, "ui", "glyphs", "unicode");
    G = (str_ieq(g, "ascii") || MB_CUR_MAX == 1) ? glyphs_ascii : glyphs_unicode;
    html_set_ascii(G.h[0] == '-');
}

int put_str(int y, int x, int w, int attr, const char *s)
{
    if (w <= 0 || !s || y < 0 || y >= LINES) return 0;
    attrset(attr);
    move(y, x);
    int used = 0;
    const char *p = s;
    while (*p && used < w) {
        if (*p == '\t' || *p == '\n' || *p == '\r') {
            addch(' ');
            used++;
            p++;
            continue;
        }
        /* copy a run without tabs */
        const char *q = p;
        while (*q && *q != '\t' && *q != '\n' && *q != '\r') q++;
        char *run = xstrndup(p, (size_t)(q - p));
        int u;
        size_t nb = u8_fit(run, w - used, &u);
        if (nb) addnstr(run, (int)nb);
        free(run);
        used += u;
        if (p + nb < q) break; /* clipped */
        p = q;
    }
    attrset(A_NORMAL);
    return used;
}

int put_str_ell(int y, int x, int w, int attr, const char *s)
{
    if (w <= 0 || !s) return 0;
    if (u8_width(s) <= w) return put_str(y, x, w, attr, s);
    int ew = u8_width(G.ell);
    int used = put_str(y, x, w - ew, attr, s);
    return used + put_str(y, x + used, ew, attr, G.ell);
}

void put_str_right(int y, int x, int w, int attr, const char *s)
{
    int sw = u8_width(s);
    if (sw > w) sw = w;
    put_str(y, x + w - sw, sw, attr, s);
}

void fill(int y, int x, int w, int attr)
{
    if (w <= 0 || y < 0 || y >= LINES) return;
    attrset(attr);
    mvhline(y, x, ' ', w);
    attrset(A_NORMAL);
}

void hline_u(int y, int x, int w, int attr, const char *g)
{
    if (w <= 0 || y < 0 || y >= LINES) return;
    attrset(attr);
    move(y, x);
    for (int i = 0; i < w; i++) addstr(g);
    attrset(A_NORMAL);
}

void vline_u(int y, int x, int h, int attr, const char *g)
{
    attrset(attr);
    for (int i = 0; i < h; i++) mvaddstr(y + i, x, g);
    attrset(A_NORMAL);
}

int edge_text(int y, int x, int w, int attr, const char *s)
{
    if (str_empty(s) || w < 3) return 0;
    int used = put_str(y, x, 1, sty(C_BORDER), " ");
    used += put_str_ell(y, x + used, w - 2, attr, s);
    used += put_str(y, x + used, 1, sty(C_BORDER), " ");
    return used;
}

int edge_text_right(int y, int xend, int w, int attr, const char *s)
{
    if (str_empty(s)) return 0;
    int tw = HP_MIN(u8_width(s) + 2, w);
    return edge_text(y, xend - tw, tw, attr, s);
}

void box_u(int y, int x, int h, int w, int attr, const char *title)
{
    if (w < 2 || h < 2) return;
    attrset(attr);
    mvaddstr(y, x, G.tl);
    for (int i = 1; i < w - 1; i++) addstr(G.h);
    addstr(G.tr);
    for (int i = 1; i < h - 1; i++) {
        mvaddstr(y + i, x, G.v);
        mvaddstr(y + i, x + w - 1, G.v);
    }
    mvaddstr(y + h - 1, x, G.bl);
    for (int i = 1; i < w - 1; i++) addstr(G.h);
    addstr(G.br);
    attrset(A_NORMAL);
    if (title) edge_text(y, x + 2, w - 4, sty(C_TITLE_FOCUS), title);
}

int put_pill(int y, int x, int w, int slot, const char *label)
{
    char *t = xasprintf(" %s ", label);
    int used = put_str(y, x, w, sty(slot), t);
    free(t);
    return used;
}

int put_hints(int y, int x, int w, const char *const *kv)
{
    int used = 0;
    for (int i = 0; kv[i] && kv[i + 1]; i += 2) {
        const char *k = kv[i][0] == '=' ? kv[i] + 1 : ui_key_for(kv[i]);
        if (!k || !*k) continue;
        int need = u8_width(k) + 1 + u8_width(kv[i + 1]) + (used ? 3 : 0);
        if (used + need > w) break;
        if (used) used += put_str(y, x + used, 3, sty(C_HINT), "   ");
        int kx = x + used;
        int kw = put_str(y, kx, w - used, sty(C_HINT_KEY), k);
        used += kw;
        used += put_str(y, x + used, w - used, sty(C_HINT), " ");
        used += put_str(y, x + used, w - used, sty(C_HINT), kv[i + 1]);
        ui_hit_add(y, kx, 1, x + used - kx, HIT_HINT, i, (long)(intptr_t)kv);
    }
    return used;
}

void draw_scroll_edge(int y, int x, int h, long top, long total)
{
    if (total <= h || h < 2) return;
    int thumb = (int)HP_MAX(1, (long)h * h / total);
    int pos = (int)((long)(h - thumb) * top / HP_MAX(1, total - h));
    for (int i = pos; i < pos + thumb && i < h; i++) put_str(y + i, x, 1, sty(C_ACCENT) & ~A_BOLD, G.thumb);
}

/* ======================================================================
 * mouse regions
 * ====================================================================== */

#define MAX_HITS 1024
static hit_t hits[MAX_HITS];
static int nhits;

void ui_hit_add(int y, int x, int h, int w, int kind, long a, long b)
{
    if (nhits >= MAX_HITS || h <= 0 || w <= 0) return;
    hit_t *t = &hits[nhits++];
    t->y = y; t->x = x; t->h = h; t->w = w; t->kind = kind; t->a = a; t->b = b;
}

const hit_t *ui_hit_at(int y, int x)
{
    /* later (more specific) regions win */
    for (int i = nhits - 1; i >= 0; i--) {
        const hit_t *t = &hits[i];
        if (y >= t->y && y < t->y + t->h && x >= t->x && x < t->x + t->w) return t;
    }
    return NULL;
}

/* ======================================================================
 * keys
 * ====================================================================== */

static mouse_ev last_mouse;
static int mouse_on;
static int mouse_down;           /* button 1 held */
static int click_count, click_y, click_x;
static long long click_ms;

const mouse_ev *ui_last_mouse(void) { return &last_mouse; }

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* translate a curses mouse event; 0 if it should be ignored */
/* fill last_mouse from a decoded event; 0 if it is to be ignored */
static int mouse_event(int y, int x, int wheel, int button, int press, int release, int motion,
                       int mods)
{
    mouse_ev *ev = &last_mouse;
    memset(ev, 0, sizeof(*ev));
    ev->y = y;
    ev->x = x;
    ev->mods = mods;
    if (wheel) {
        ev->type = wheel < 0 ? MB_WHEEL_UP : MB_WHEEL_DOWN;
        return 1;
    }
    if (motion) {
        if (!mouse_down) return 0;
        ev->type = MB_DRAG;
        ev->button = 1;
        return 1;
    }
    if (button == 2 && press) {
        ev->type = MB_MIDDLE;
        ev->button = 2;
        return 1;
    }
    if (button != 1) return 0;
    if (press) {
        long long t = now_ms();
        if (t - click_ms < 400 && y == click_y && abs(x - click_x) <= 1) click_count++;
        else click_count = 1;
        click_ms = t;
        click_y = y;
        click_x = x;
        mouse_down = press == 1;
        ev->button = 1;
        ev->type = click_count >= 3 ? MB_CLICK3 : click_count == 2 ? MB_CLICK2 : MB_PRESS;
        return 1;
    }
    if (release) {
        mouse_down = 0;
        ev->type = MB_RELEASE;
        ev->button = 1;
        return 1;
    }
    return 0;
}

static int mouse_translate(void)
{
    MEVENT me;
    if (getmouse(&me) != OK) return 0;
    mmask_t b = me.bstate;
    int mods = (b & BUTTON_SHIFT ? 1 : 0) | (b & BUTTON_CTRL ? 2 : 0) | (b & BUTTON_ALT ? 4 : 0);
    int wheel = (b & BUTTON4_PRESSED) ? -1 : 0;
#ifdef BUTTON5_PRESSED
    if (b & BUTTON5_PRESSED) wheel = 1;
#endif
    if (wheel) return mouse_event(me.y, me.x, wheel, 0, 0, 0, 0, mods);
    if (b & (BUTTON2_PRESSED | BUTTON2_CLICKED)) return mouse_event(me.y, me.x, 0, 2, 1, 0, 0, mods);
    if (b & (BUTTON1_PRESSED | BUTTON1_CLICKED | BUTTON1_DOUBLE_CLICKED))
        return mouse_event(me.y, me.x, 0, 1, (b & BUTTON1_PRESSED) ? 1 : 2, 0, 0, mods);
    if (b & BUTTON1_RELEASED) return mouse_event(me.y, me.x, 0, 1, 0, 1, 0, mods);
    if (b & REPORT_MOUSE_POSITION) return mouse_event(me.y, me.x, 0, 1, 0, 0, 1, mods);
    return 0;
}

/* a mouse report that curses did not recognise (it arrived split, or the
 * terminal uses the X10 encoding): read the rest after "ESC [" and decode
 * it so it is not taken for keys.  Returns 1 with last_mouse set, 0 for a
 * report to ignore, -1 if this is no mouse report (c is pushed back). */
static int mouse_raw(wint_t c)
{
    if (c == '<') { /* SGR: ESC [ < b ; x ; y M|m */
        int v[3] = {0, 0, 0}, k = 0;
        for (int n = 0; n < 24; n++) {
            wint_t d;
            timeout(50);
            if (get_wch(&d) == ERR) return 0;
            if (d >= '0' && d <= '9') v[k] = v[k] * 10 + (int)(d - '0');
            else if (d == ';' && k < 2) k++;
            else if (d == 'M' || d == 'm') {
                int b = v[0], mods = (b & 4 ? 1 : 0) | (b & 16 ? 2 : 0) | (b & 8 ? 4 : 0);
                if (b & 128) return 0; /* buttons 8-11 (back/forward) */
                if (b & 64) {
                    /* 64/65: wheel up/down; 66/67: horizontal wheel (touchpads
                     * send these for any sideways movement) - not vertical */
                    if (d != 'M' || (b & 2)) return 0;
                    return mouse_event(v[2] - 1, v[1] - 1, b & 1 ? 1 : -1, 0, 0, 0, 0, mods);
                }
                int btn = (b & 3) + 1;
                if (b & 32) return mouse_event(v[2] - 1, v[1] - 1, 0, btn, 0, 0, 1, mods);
                return mouse_event(v[2] - 1, v[1] - 1, 0, btn, d == 'M', d == 'm', 0, mods);
            } else return 0;
        }
        return 0;
    }
    if (c == 'M') { /* X10: ESC [ M b x y, each byte + 32 */
        wint_t r[3];
        for (int n = 0; n < 3; n++) {
            timeout(50);
            if (get_wch(&r[n]) == ERR) return 0;
        }
        int b = (int)r[0] - 32, x = (int)r[1] - 33, y = (int)r[2] - 33;
        int mods = (b & 4 ? 1 : 0) | (b & 16 ? 2 : 0) | (b & 8 ? 4 : 0);
        if (b & 128) return 0;
        if (b & 64) return (b & 2) ? 0 : mouse_event(y, x, b & 1 ? 1 : -1, 0, 0, 0, 0, mods);
        if (b & 32) return mouse_event(y, x, 0, 1, 0, 0, 1, mods);
        if ((b & 3) == 3) return mouse_event(y, x, 0, 1, 0, 1, 0, mods);
        return mouse_event(y, x, 0, (b & 3) + 1, 1, 0, 0, mods);
    }
    unget_wch((wchar_t)c);
    return -1;
}

/* more input is already waiting: a redraw now would only be overwritten, so
 * callers skip it and catch up (mouse drags and wheel turns arrive far faster
 * than a full screen can be drawn, and would otherwise queue up and trail) */
int ui_input_pending(void)
{
    struct pollfd p = {STDIN_FILENO, POLLIN, 0};
    return poll(&p, 1, 0) > 0 && (p.revents & POLLIN);
}

/* whether to skip this redraw: input is pending, but never for longer than
 * ~80ms at a stretch so a continuous drag still shows where it is */
static long long coalesce_since;
static int coalesce_redraw(void)
{
    if (!ui_input_pending()) {
        coalesce_since = 0;
        return 0;
    }
    long long t = now_ms();
    if (!coalesce_since) coalesce_since = t;
    if (t - coalesce_since < 80) return 1;
    coalesce_since = t;
    return 0;
}

/* when the last two input events arrived (for deferring images while
 * scrolling fast) */
static long long input_ms, input_prev_ms;

static int getkey_raw(int timeout_ms);

int ui_getkey(int timeout_ms)
{
    int k = getkey_raw(timeout_ms);
    if (k >= 0) {
        input_prev_ms = input_ms;
        input_ms = now_ms();
    }
    return k;
}

static int getkey_raw(int timeout_ms)
{
    for (;;) {
        timeout(timeout_ms);
        wint_t ch;
        int r = get_wch(&ch);
        if (r == ERR) return -1;
        if (r == KEY_CODE_YES) {
            if (ch == KEY_MOUSE) {
                if (mouse_translate()) return KEY_MOUSE_EV;
                continue; /* plain motion */
            }
            if (ch == KEY_BACKSPACE) return 127;
            if (ch == KEY_ENTER) return '\r';
            return KFUNC | (int)ch;
        }
        if (ch == 27) {
            timeout(40);
            wint_t c2;
            int r2 = get_wch(&c2);
            if (r2 == ERR) return 27;
            if (r2 == KEY_CODE_YES) return KMETA | KFUNC | (int)c2;
            if (c2 == 27) return 27;
            if (c2 == '[' && mouse_on) {
                timeout(100);
                wint_t c3;
                int r3 = get_wch(&c3);
                if (r3 == OK) {
                    int m = mouse_raw(c3);
                    if (m == 1) return KEY_MOUSE_EV;
                    if (m == 0) continue;
                } else if (r3 == KEY_CODE_YES) {
                    ungetch((int)c3);
                }
            }
            return KMETA | (int)c2;
        }
        if (ch == '\n') return CTRL('j');
        if (ch == KEY_BACKSPACE || ch == 8) return ch == 8 ? CTRL('h') : 127;
        return (int)ch;
    }
}

/* ======================================================================
 * selection / clipboard
 * ====================================================================== */

static char *last_copy;

static int have_prog(const char *name)
{
    const char *path = getenv("PATH");
    if (!path) return 0;
    char *dup = xstrdup(path);
    int found = 0;
    for (char *save = NULL, *d = strtok_r(dup, ":", &save); d && !found; d = strtok_r(NULL, ":", &save)) {
        char *f = xasprintf("%s/%s", *d ? d : ".", name);
        found = access(f, X_OK) == 0;
        free(f);
    }
    free(dup);
    return found;
}

static const char *copy_cmd(int clipboard)
{
    const char *u = cfg_get(&A->cfg, "ui", clipboard ? "clipboard_command" : "copy_command");
    if (u) return *u ? u : NULL;
    if (getenv("WAYLAND_DISPLAY") && have_prog("wl-copy"))
        return clipboard ? "wl-copy" : "wl-copy --primary";
    if (getenv("DISPLAY")) {
        if (have_prog("xclip"))
            return clipboard ? "xclip -selection clipboard -in" : "xclip -selection primary -in";
        if (have_prog("xsel")) return clipboard ? "xsel --clipboard --input" : "xsel --primary --input";
    }
    return NULL;
}

void ui_copy(const char *text, int clipboard)
{
    if (!text) return;
    free(last_copy);
    last_copy = xstrdup(text);
    const char *cmd = copy_cmd(clipboard);
    const char *osc = cfg_str(&A->cfg, "ui", "osc52", "auto");
    int use_osc = str_ieq(osc, "yes") || str_ieq(osc, "true") || (str_ieq(osc, "auto") && !cmd);
    if (cmd) {
        char *full = xasprintf("(%s) >/dev/null 2>&1", cmd);
        FILE *f = popen(full, "w");
        if (f) {
            fputs(text, f);
            if (pclose(f) != 0) use_osc = !str_ieq(osc, "no") && !str_ieq(osc, "false");
        }
        free(full);
    }
    if (use_osc) {
        char *b64 = base64_encode((const unsigned char *)text, strlen(text), 0);
        for (char *p = b64, *q = b64;; p++) { /* strip line breaks */
            if (*p != '\r' && *p != '\n') *q++ = *p;
            if (!*p) break;
        }
        printf("\033]52;%c;%s\a", clipboard ? 'c' : 'p', b64);
        fflush(stdout);
        free(b64);
    }
}

char *ui_paste_primary(void)
{
    const char *cmd = cfg_get(&A->cfg, "ui", "paste_command");
    if (!cmd) {
        if (getenv("WAYLAND_DISPLAY") && have_prog("wl-paste")) cmd = "wl-paste --primary --no-newline";
        else if (getenv("DISPLAY") && have_prog("xclip")) cmd = "xclip -selection primary -out";
        else if (getenv("DISPLAY") && have_prog("xsel")) cmd = "xsel --primary --output";
    }
    if (cmd && *cmd) {
        char *full = xasprintf("(%s) 2>/dev/null", cmd);
        FILE *f = popen(full, "r");
        free(full);
        if (f) {
            strbuf b;
            sb_init(&b);
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && b.len < 1 << 20) sb_addn(&b, buf, n);
            int st = pclose(f);
            if (st == 0 && b.len) return sb_steal(&b);
            sb_free(&b);
        }
    }
    return last_copy ? xstrdup(last_copy) : NULL;
}

static const struct { int code; const char *name; } fkeys[] = {
    {KEY_UP, "<up>"}, {KEY_DOWN, "<down>"}, {KEY_LEFT, "<left>"}, {KEY_RIGHT, "<right>"},
    {KEY_PPAGE, "<prior>"}, {KEY_NPAGE, "<next>"}, {KEY_HOME, "<home>"}, {KEY_END, "<end>"},
    {KEY_DC, "<delete>"}, {KEY_IC, "<insert>"}, {KEY_BTAB, "<backtab>"},
    {KEY_F(1), "<f1>"}, {KEY_F(2), "<f2>"}, {KEY_F(3), "<f3>"}, {KEY_F(4), "<f4>"},
    {KEY_F(5), "<f5>"}, {KEY_F(6), "<f6>"}, {KEY_F(7), "<f7>"}, {KEY_F(8), "<f8>"},
    {KEY_F(9), "<f9>"}, {KEY_F(10), "<f10>"}, {KEY_F(11), "<f11>"}, {KEY_F(12), "<f12>"},
    {KEY_RESIZE, "<resize>"}};

char *hp_key_name(int k)
{
    strbuf b;
    sb_init(&b);
    if (k & KMETA) {
        int base = k & ~KMETA;
        if (!(base & KFUNC) && base < 32 && base != 27 && base != '\r' && base != '\t') {
            sb_printf(&b, "C-M-%c", base + 96);
            return sb_steal(&b);
        }
        sb_add(&b, "M-");
        k = base;
    }
    if (k & KFUNC) {
        int c = k & ~KFUNC;
        const char *nm = NULL;
        for (size_t i = 0; i < ARRAY_LEN(fkeys); i++)
            if (fkeys[i].code == c) nm = fkeys[i].name;
        if (nm) sb_add(&b, nm);
        else sb_printf(&b, "<key-%d>", c);
    } else if (k == '\r') sb_add(&b, "RET");
    else if (k == '\t') sb_add(&b, "TAB");
    else if (k == ' ') sb_add(&b, "SPC");
    else if (k == 127) sb_add(&b, "DEL");
    else if (k == 27) sb_add(&b, "ESC");
    else if (k == 0) sb_add(&b, "C-SPC");
    else if (k < 32) sb_printf(&b, "C-%c", k + 96);
    else {
        char u[8];
        wchar_t wc = (wchar_t)k;
        mbstate_t st;
        memset(&st, 0, sizeof(st));
        size_t n = wcrtomb(u, wc, &st);
        if (n != (size_t)-1) sb_addn(&b, u, n);
    }
    return sb_steal(&b);
}

static int parse_one_key(const char *t)
{
    int meta = 0, ctrl = 0;
    for (;;) {
        if (strncmp(t, "C-", 2) == 0 && t[2]) { ctrl = 1; t += 2; continue; }
        if (strncmp(t, "M-", 2) == 0 && t[2]) { meta = 1; t += 2; continue; }
        break;
    }
    int k = -1;
    if (!strcmp(t, "RET")) k = '\r';
    else if (!strcmp(t, "TAB")) k = '\t';
    else if (!strcmp(t, "SPC")) k = ' ';
    else if (!strcmp(t, "DEL")) k = 127;
    else if (!strcmp(t, "ESC")) k = 27;
    else if (t[0] == '<') {
        for (size_t i = 0; i < ARRAY_LEN(fkeys); i++)
            if (!strcmp(fkeys[i].name, t)) k = KFUNC | fkeys[i].code;
    } else {
        wchar_t wc;
        int n = u8_decode(t, &wc);
        if (t[n] == 0) k = (int)wc;
    }
    if (k < 0) return -1;
    if (ctrl) {
        if (k == ' ') k = 0;
        else if (k >= 'a' && k <= 'z') k = k - 96;
        else if (k >= '@' && k <= '_') k = k - 64;
        else if (k == '/') k = 31;
        else return -1;
    }
    if (meta) k |= KMETA;
    return k;
}

int key_parse_seq(const char *spec, int *keys, int max)
{
    strlist w;
    sl_init(&w);
    sl_split(&w, spec, ' ', 1);
    int n = 0;
    for (size_t i = 0; i < w.n && n < max; i++) {
        int k = parse_one_key(w.v[i]);
        if (k < 0) {
            sl_free(&w);
            return -1;
        }
        keys[n++] = k;
    }
    sl_free(&w);
    return n;
}

/* ======================================================================
 * bindings
 * ====================================================================== */

typedef struct {
    int views;
    int keys[4];
    int nkeys;
    const char *cmd;
    char *owned; /* user-defined command name */
} binding;

static binding *bind_tab;
static size_t nbind;

static const struct { int views; const char *spec, *cmd; } default_bindings[] = {
    /* global */
    {VM_ALL, "C-x C-c", "quit"},
    {VM_ALL, "C-g", "keyboard-quit"},
    {VM_ALL, "M-x", "execute-extended-command"},
    {VM_ALL, "TAB", "toggle-view"},
    {VM_ALL, "<f1>", "switch-to-mail"},
    {VM_ALL, "<f2>", "switch-to-calendar"},
    {VM_ALL, "C-c m", "switch-to-mail"},
    {VM_ALL, "C-c c", "switch-to-calendar"},
    {VM_ALL, "C-l", "redraw"},
    {VM_ALL, "C-h b", "describe-bindings"},
    {VM_ALL, "C-h m", "describe-bindings"},
    {VM_ALL, "C-h k", "describe-key"},
    {VM_ALL, "C-h ?", "describe-bindings"},
    {VM_ALL, "C-x C-z", "suspend"},
    {VM_ALL, "C-z", "suspend"},
    {VM_ALL, "C-u", "universal-argument"},
    {VM_ALL, "C-x m", "compose"},
    {VM_ALL, "C", "compose"},
    {VM_ALL, "C-x b", "jump-to-folder"},

    /* mail */
    {VM_MAIL, "n", "next-message"},
    {VM_MAIL, "C-n", "next-line"},
    {VM_MAIL, "<down>", "next-line"},
    {VM_MAIL, "p", "previous-message"},
    {VM_MAIL, "C-p", "previous-line"},
    {VM_MAIL, "<up>", "previous-line"},
    {VM_MAIL, "C-v", "scroll-up"},
    {VM_MAIL, "<next>", "scroll-up"},
    {VM_MAIL, "M-v", "scroll-down"},
    {VM_MAIL, "<prior>", "scroll-down"},
    {VM_MAIL, "M-<", "beginning-of-buffer"},
    {VM_MAIL, "<home>", "beginning-of-buffer"},
    {VM_MAIL, "M->", "end-of-buffer"},
    {VM_MAIL, "<end>", "end-of-buffer"},
    {VM_MAIL, "SPC", "scroll-message-or-next"},
    {VM_MAIL, "DEL", "scroll-message-back"},
    {VM_MAIL, "M-n", "scroll-message-line-up"},
    {VM_MAIL, "M-p", "scroll-message-line-down"},
    {VM_MAIL, "C-M-v", "scroll-message-or-next"},
    {VM_MAIL, "]", "next-unread"},
    {VM_MAIL, "[", "previous-unread"},
    {VM_MAIL, "RET", "toggle-zoom"},
    {VM_MAIL, "C-x 1", "zoom-message"},
    {VM_MAIL, "C-x 2", "unzoom-message"},
    {VM_MAIL, "C-x o", "other-pane"},
    {VM_MAIL, "<backtab>", "backward-link"},
    {VM_MAIL, "TAB", "forward-link"},
    {VM_MAIL, "y", "copy-link"},
    {VM_MAIL, "b", "view-in-browser"},
    {VM_MAIL, "I", "load-remote-images"},
    {VM_MAIL, "q", "quit-window"},
    {VM_MAIL, "j", "jump-to-folder"},
    {VM_MAIL, "C-x d", "toggle-sidebar"},
    {VM_MAIL, "C-c C-f", "toggle-sidebar"},
    {VM_MAIL, "<f9>", "toggle-sidebar"},
    {VM_MAIL, "M-w", "copy-selection"},
    {VM_MAIL, "s", "search"},
    {VM_MAIL, "/", "search"},
    {VM_MAIL, "M-s", "search-everywhere"},
    {VM_MAIL, "C-s", "isearch-forward"},
    {VM_MAIL, "C-r", "isearch-backward"},
    {VM_MAIL, "R", "reply"},
    {VM_MAIL, "r", "reply"},
    {VM_MAIL, "W", "reply-all"},
    {VM_MAIL, "F", "forward"},
    {VM_MAIL, "f", "forward"},
    {VM_MAIL, "E", "edit-as-new"},
    {VM_MAIL, "d", "trash-message"},
    {VM_MAIL, "C-d", "trash-message"},
    {VM_MAIL, "<delete>", "trash-message"},
    {VM_MAIL, "D", "delete-message"},
    {VM_MAIL, "u", "undelete-message"},
    {VM_MAIL, "x", "expunge"},
    {VM_MAIL, "m", "move-message"},
    {VM_MAIL, "c", "copy-message"},
    {VM_MAIL, "a", "archive-message"},
    {VM_MAIL, "+", "flag-message"},
    {VM_MAIL, "*", "toggle-flag"},
    {VM_MAIL, "-", "unflag-message"},
    {VM_MAIL, "!", "mark-read"},
    {VM_MAIL, "?", "mark-unread"},
    {VM_MAIL, "A", "attachments"},
    {VM_MAIL, "o", "attachments"},
    {VM_MAIL, "i", "invitation"},
    {VM_MAIL, "H", "toggle-headers"},
    {VM_MAIL, "w", "toggle-html"},
    {VM_MAIL, ".", "view-raw"},
    {VM_MAIL, "|", "pipe-message"},
    {VM_MAIL, "L", "open-link"},
    {VM_MAIL, "g", "refresh"},
    {VM_MAIL, "G", "update-folders"},
    {VM_MAIL, "M-g", "goto-message"},

    /* calendar (Emacs calendar-mode style) */
    {VM_CAL, "C-f", "forward-day"},
    {VM_CAL, "<right>", "forward-day"},
    {VM_CAL, "l", "forward-day"},
    {VM_CAL, "C-b", "backward-day"},
    {VM_CAL, "<left>", "backward-day"},
    {VM_CAL, "h", "backward-day"},
    {VM_CAL, "C-n", "forward-week"},
    {VM_CAL, "<down>", "forward-week"},
    {VM_CAL, "C-p", "backward-week"},
    {VM_CAL, "<up>", "backward-week"},
    {VM_CAL, "M-}", "forward-month"},
    {VM_CAL, "<next>", "forward-month"},
    {VM_CAL, "C-v", "forward-month"},
    {VM_CAL, "M-{", "backward-month"},
    {VM_CAL, "<prior>", "backward-month"},
    {VM_CAL, "M-v", "backward-month"},
    {VM_CAL, "C-x ]", "forward-year"},
    {VM_CAL, "C-x [", "backward-year"},
    {VM_CAL, "C-a", "beginning-of-week"},
    {VM_CAL, "C-e", "end-of-week"},
    {VM_CAL, "M-a", "beginning-of-month"},
    {VM_CAL, "M-e", "end-of-month"},
    {VM_CAL, ".", "goto-today"},
    {VM_CAL, "t", "goto-today"},
    {VM_CAL, "o", "goto-date"},
    {VM_CAL, "M", "month-view"},
    {VM_CAL, "W", "week-view"},
    {VM_CAL, "D", "day-view"},
    {VM_CAL, "A", "agenda-view"},
    {VM_CAL, "v", "cycle-view"},
    {VM_CAL, "n", "next-event"},
    {VM_CAL, "M-n", "next-event"},
    {VM_CAL, "p", "previous-event"},
    {VM_CAL, "M-p", "previous-event"},
    {VM_CAL, "RET", "show-event"},
    {VM_CAL, "+", "new-event"},
    {VM_CAL, "c", "new-event"},
    {VM_CAL, "e", "edit-event"},
    {VM_CAL, "E", "edit-event-text"},
    {VM_CAL, "k", "delete-event"},
    {VM_CAL, "C-d", "delete-event"},
    {VM_CAL, "<delete>", "delete-event"},
    {VM_CAL, "i", "respond-to-event"},
    {VM_CAL, "g", "refresh-calendars"},
    {VM_CAL, "q", "switch-to-mail"},
};

static void bind_add(int views, const char *spec, const char *cmd, int owned)
{
    binding b;
    memset(&b, 0, sizeof(b));
    b.views = views;
    b.nkeys = key_parse_seq(spec, b.keys, 4);
    if (b.nkeys <= 0) {
        logmsg("bad key spec '%s'", spec);
        return;
    }
    if (owned) {
        b.owned = xstrdup(cmd);
        b.cmd = b.owned;
    } else {
        b.cmd = cmd;
    }
    bind_tab = xrealloc(bind_tab, (nbind + 1) * sizeof(binding));
    bind_tab[nbind++] = b;
}

void bindings_init(void)
{
    for (size_t i = 0; i < nbind; i++) free(bind_tab[i].owned);
    free(bind_tab);
    bind_tab = NULL;
    nbind = 0;
    for (size_t i = 0; i < ARRAY_LEN(default_bindings); i++)
        bind_add(default_bindings[i].views, default_bindings[i].spec, default_bindings[i].cmd, 0);
    /* user bindings: [keys] mail.C-c r = reply */
    for (size_t i = 0; i < A->cfg.n; i++) {
        cfg_entry *e = &A->cfg.e[i];
        if (!str_ieq(e->section, "keys")) continue;
        const char *k = e->key;
        int views = VM_ALL;
        if (str_istarts(k, "mail.")) { views = VM_MAIL; k += 5; }
        else if (str_istarts(k, "calendar.")) { views = VM_CAL; k += 9; }
        else if (str_istarts(k, "global.")) { k += 7; }
        if (!command_find(e->value)) {
            logmsg("unknown command '%s' in [keys]", e->value);
            continue;
        }
        bind_add(views, k, e->value, 1);
    }
}

static int view_mask(void) { return A->view == VIEW_CAL ? VM_CAL : VM_MAIL; }

/* 2 exact match, 1 prefix of a longer binding, 0 none */
static int bind_lookup(const int *seq, int n, const char **cmd)
{
    int vm = view_mask();
    int prefix = 0;
    /* later bindings (user) override earlier; view-specific beats global */
    const char *found = NULL;
    int found_specific = 0;
    for (size_t i = 0; i < nbind; i++) {
        binding *b = &bind_tab[i];
        if (!(b->views & vm)) continue;
        if (b->nkeys < n) continue;
        int match = 1;
        for (int j = 0; j < n; j++)
            if (b->keys[j] != seq[j]) { match = 0; break; }
        if (!match) continue;
        if (b->nkeys == n) {
            int specific = b->views != VM_ALL;
            if (!found || specific >= found_specific) {
                found = b->cmd;
                found_specific = specific;
            }
        } else {
            prefix = 1;
        }
    }
    if (found && !prefix) {
        *cmd = found;
        return 2;
    }
    if (found && prefix) { /* exact wins (emacs would not allow both) */
        *cmd = found;
        return 2;
    }
    return prefix ? 1 : 0;
}

const command_t *command_find(const char *name)
{
    const command_t *tabs[] = {global_commands, mail_commands, cal_commands};
    size_t ns[] = {n_global_commands, n_mail_commands, n_cal_commands};
    for (int t = 0; t < 3; t++)
        for (size_t i = 0; i < ns[t]; i++)
            if (str_ieq(tabs[t][i].name, name)) return &tabs[t][i];
    return NULL;
}

static char echo_buf[1024];
enum { ECHO_NORMAL = 0, ECHO_ERROR, ECHO_BUSY, ECHO_PREFIX };
static int echo_kind;
static int echo_attr;
static int echo_sticky; /* survives the next key */

static void run_command(const char *name)
{
    const command_t *c = command_find(name);
    if (!c) {
        ui_error("Unknown command: %s", name);
        return;
    }
    if (!(c->views & view_mask())) {
        ui_error("%s is not available in this view", name);
        return;
    }
    c->fn();
}

static int pending_universal;

static void mouse_dispatch(const mouse_ev *ev);

void ui_dispatch_key(int key)
{
    if (key == KEY_MOUSE_EV) {
        mouse_dispatch(ui_last_mouse());
        return;
    }
    int seq[4];
    int n = 0;
    seq[n++] = key;
    if (!echo_sticky) echo_buf[0] = 0;
    echo_sticky = 0;
    for (;;) {
        const char *cmd = NULL;
        int r = bind_lookup(seq, n, &cmd);
        if (r == 2) {
            if (!pending_universal) {
                ui_prefix_arg = 1;
                ui_prefix_given = 0;
            }
            int was_universal = !strcmp(cmd, "universal-argument");
            run_command(cmd);
            if (!was_universal) pending_universal = 0;
            return;
        }
        if (r == 0 || n == 4) {
            strbuf b;
            sb_init(&b);
            for (int i = 0; i < n; i++) {
                char *kn = hp_key_name(seq[i]);
                if (i) sb_addc(&b, ' ');
                sb_add(&b, kn);
                free(kn);
            }
            if (!(n == 1 && (key == (KFUNC | KEY_RESIZE))))
                ui_error("%s is undefined", b.s);
            sb_free(&b);
            pending_universal = 0;
            return;
        }
        /* prefix: show it and read the next key */
        strbuf b;
        sb_init(&b);
        for (int i = 0; i < n; i++) {
            char *kn = hp_key_name(seq[i]);
            sb_add(&b, kn);
            sb_add(&b, "-");
            free(kn);
            if (i + 1 < n) sb_addc(&b, ' ');
        }
        snprintf(echo_buf, sizeof(echo_buf), "%s", b.s);
        echo_attr = sty(C_PROMPT);
        echo_kind = ECHO_PREFIX;
        sb_free(&b);
        ui_redraw();
        int k;
        do {
            k = ui_getkey(-1);
        } while (k == (KFUNC | KEY_RESIZE));
        echo_buf[0] = 0;
        if (k == CTRL('g')) {
            ui_message("Quit");
            pending_universal = 0;
            ui_prefix_arg = 1;
            ui_prefix_given = 0;
            return;
        }
        seq[n++] = k;
    }
}

/* ======================================================================
 * echo area
 * ====================================================================== */

static int busy_now; /* a blocking operation is running (status pill) */
static size_t prog_done, prog_total; /* echo-line progress bar (total 0: none) */

static void echo_set(int kind, const char *fmt, va_list ap)
{
    vsnprintf(echo_buf, sizeof(echo_buf), fmt, ap);
    for (char *p = echo_buf; *p; p++)
        if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    echo_kind = kind;
    prog_total = 0;
    echo_attr = kind == ECHO_ERROR ? sty(C_ERROR) : kind == ECHO_BUSY ? sty(C_WARN) : sty(C_NORMAL);
    echo_sticky = 1;
}

void ui_message(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    echo_set(ECHO_NORMAL, fmt, ap);
    va_end(ap);
}

void ui_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    echo_set(ECHO_ERROR, fmt, ap);
    va_end(ap);
    logmsg("error: %s", echo_buf);
    beep();
}

static void draw_topbar(void);
static void draw_echo(void);

void ui_busy(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    echo_set(ECHO_BUSY, fmt, ap);
    va_end(ap);
    busy_now = 1;
    if (!isendwin()) {
        draw_topbar();
        draw_echo();
        refresh();
    }
}

void ui_progress(size_t done, size_t total)
{
    static struct timespec last;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int fresh = prog_total != total || done >= total;
    prog_done = done > total ? total : done;
    prog_total = total;
    if (!total || isendwin()) return;
    long ms = (now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000;
    if (!fresh && ms < 50) return;
    last = now;
    draw_echo();
    refresh();
}

/* one filled cell of the progress bar: a gradient from a deep shade of
 * the accent at the tail to the accent itself at the head (as in qe) */
static int bar_cell_attr(int i, int n)
{
    if (!has_colors()) return A_REVERSE;
    int acc = token_named("accent"), panel = token_named("panel");
    int fg = acc, at = 0;
    if (depth == DEPTH_DIRECT && (acc & UI_RGB) && (panel & UI_RGB)) {
        /* 16 steps keep the number of colour pairs small */
        int step = n > 1 ? i * 15 / (n - 1) : 15;
        fg = UI_RGB | rgb_mix(acc & 0xffffff, panel & 0xffffff, 35 + step * 65 / 15);
    }
    int f = resolve(fg, 0, &at), b = resolve(panel, 1, &at);
    return (int)COLOR_PAIR(pair_for(f, b)) | at;
}

static int bar_track_attr(void)
{
    if (!has_colors()) return A_NORMAL;
    int at = 0;
    int b = resolve(token_named("panel"), 1, &at);
    return (int)COLOR_PAIR(pair_for(-1, b)) | at;
}

/* label, bar filled to an eighth of a cell, and "done / total" */
static void draw_progress(int y)
{
    static const char *eighth[8] = {"", "▏", "▎", "▍", "▌", "▋", "▊", "▉"};
    int ascii = G.h[0] == '-';
    char cnt[64];
    snprintf(cnt, sizeof(cnt), "%zu / %zu", prog_done, prog_total);
    int cw = (int)strlen(cnt);
    int x = 1;
    int lw = u8_width(echo_buf);
    if (lw > COLS / 3) lw = COLS / 3;
    x += put_str_ell(y, x, lw, echo_attr, echo_buf) + 2;
    int w = COLS - x - cw - 3;
    if (w > 60) w = 60;
    if (w < 4) {
        put_str(y, x, COLS - x - 1, sty(C_DIM), cnt);
        return;
    }
    long e = (long)((double)prog_done / (double)prog_total * w * 8 + 0.5);
    if (e > (long)w * 8) e = (long)w * 8;
    int full = (int)(e / 8), rem = ascii ? 0 : (int)(e % 8);
    /* the gradient spans the filled part, so the moving head is always the accent */
    int n = full + (rem ? 1 : 0);
    for (int i = 0; i < full; i++)
        put_str(y, x + i, 1, bar_cell_attr(i, n), ascii ? "#" : "█");
    if (rem) put_str(y, x + full, 1, bar_cell_attr(n - 1, n), eighth[rem]);
    int track = bar_track_attr();
    for (int i = full + (rem ? 1 : 0); i < w; i++)
        put_str(y, x + i, 1, track, ascii && !has_colors() ? "." : " ");
    put_str(y, x + w + 2, cw, sty(C_DIM), cnt);
}

/* ======================================================================
 * top bar, echo line, frame
 * ====================================================================== */

const char *ui_key_for(const char *cmd)
{
    static char buf[64];
    int vm = view_mask();
    char *best = NULL;
    int bestw = 0;
    for (size_t i = 0; i < nbind; i++) {
        binding *b = &bind_tab[i];
        if (!(b->views & vm) || strcmp(b->cmd, cmd) != 0) continue;
        strbuf s;
        sb_init(&s);
        for (int j = 0; j < b->nkeys; j++) {
            char *kn = hp_key_name(b->keys[j]);
            if (j) sb_addc(&s, ' ');
            sb_add(&s, kn);
            free(kn);
        }
        /* prefer short, printable keys over function keys */
        int w = 2 * (u8_width(s.s) + (s.s[0] == '<' ? 8 : 0)) +
                (s.s[0] >= 'A' && s.s[0] <= 'Z' && !s.s[1] ? 1 : 0);
        if (!best || w < bestw) {
            free(best);
            best = sb_steal(&s);
            bestw = w;
        } else {
            sb_free(&s);
        }
    }
    if (!best) return NULL;
    snprintf(buf, sizeof(buf), "%s", best);
    free(best);
    return buf;
}

static void draw_topbar(void)
{
    int w = COLS;
    fill(0, 0, w, sty(C_NORMAL));
    int x = 0;
    x += put_str(0, x, w - x, sty(C_BADGE), " hoopoe ");
    x += put_str(0, x, w - x, sty(C_NORMAL), " ");
    const char *tabs[] = {"Mail", "Calendar"};
    for (int i = 0; i < 2; i++) {
        int active = A->view == i;
        int x0 = x;
        x += put_str(0, x, w - x, sty(C_NORMAL), " ");
        x += put_str(0, x, w - x, active ? sty(C_TAB_ACTIVE) : sty(C_TAB), tabs[i]);
        if (i == 0) {
            int inbox = folder_special(FOLDER_INBOX);
            if (inbox >= 0 && A->folders[inbox].unseen > 0) {
                char n[16];
                snprintf(n, sizeof(n), " %d", A->folders[inbox].unseen);
                x += put_str(0, x, w - x, sty(C_FOLDER_COUNT), n);
            }
        }
        x += put_str(0, x, w - x, sty(C_NORMAL), " ");
        ui_hit_add(0, x0, 1, x - x0, HIT_TAB, i, 0);
    }

    /* right side, built from the right: clock, connection, account */
    char clock[64];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(clock, sizeof(clock), "%a %d %b %H:%M", &tm);
    int rx = w - 1 - u8_width(clock);
    if (rx <= x + 4) return;
    put_str(0, rx, w - rx, sty(C_LABEL), clock);

    const char *pill;
    int pslot;
    const char *mode = NULL;
    int mslot = C_DIM;
    if (busy_now) {
        pill = "SYNC";
        pslot = C_PILL_WARN;
    } else if (!A->imap) {
        pill = "OFFLINE";
        pslot = C_PILL_BAD;
    } else {
        pill = "IMAP";
        pslot = C_PILL_OK;
    }
    if (A->imap) {
        /* what the connection can do, not whether IDLE is running this very
         * moment (it pauses for every command) */
        if (A->s.idle && imap_has_cap(A->imap, "IDLE")) { mode = "push"; mslot = C_OK; }
        else mode = "poll";
    }
    int secure = A->s.imap.tls != TLS_NONE;
    const char *tls = !A->imap ? NULL : secure ? "tls" : "plain";
    int pw = u8_width(pill) + 2;
    int mw = mode ? u8_width(mode) + 1 : 0;
    int tw = tls ? u8_width(tls) + 1 : 0;
    int cx = rx - 3 - pw - mw - tw;
    if (cx <= x + 2) return;
    int px = cx;
    cx += put_pill(0, cx, pw, pslot, pill);
    if (mode) {
        cx += put_str(0, cx, 1, sty(C_NORMAL), " ");
        cx += put_str(0, cx, mw, sty(mslot), mode);
    }
    if (tls) {
        cx += put_str(0, cx, 1, sty(C_NORMAL), " ");
        cx += put_str(0, cx, tw, secure ? sty(C_DIM) : sty(C_WARN), tls);
    }
    ui_hit_add(0, px, 1, cx - px, HIT_STATUS, 0, 0);

    const char *acct = A->s.email ? A->s.email : A->s.imap.user;
    if (!str_empty(acct)) {
        int aw = u8_width(acct);
        int ax = px - 3 - aw;
        if (ax > x + 2) put_str(0, ax, aw, sty(C_DIM), acct);
    }
}

static const char *const *hints_override;

void ui_set_hints(const char *const *kv) { hints_override = kv; }

static void draw_echo(void)
{
    int y = LINES - 1;
    fill(y, 0, COLS, sty(C_NORMAL));
    if (echo_kind == ECHO_BUSY && prog_total && echo_buf[0]) {
        draw_progress(y);
        return;
    }
    if (echo_buf[0]) {
        int x = 1;
        if (echo_kind == ECHO_ERROR) x += put_pill(y, x, COLS - x, C_PILL_BAD, "error") + 1;
        put_str_ell(y, x, COLS - x - 1, echo_attr, echo_buf);
        return;
    }
    const char *const *kv = hints_override ? hints_override
                            : A->view == VIEW_MAIL ? mail_hints() : cal_hints();
    put_hints(y, 1, COLS - 2, kv);
}

/* image overlays recorded by the mail view during drawing */
typedef struct { int y, x; const char *data; size_t len; int rows, cols; } img_slot;
static img_slot img_cur[16], img_prev[16];
static int nimg_cur, nimg_prev;
static int force_images;

void ui_image_add(int y, int x, const char *data, size_t len, int rows, int cols)
{
    if (nimg_cur >= 16) return;
    img_cur[nimg_cur].y = y;
    img_cur[nimg_cur].x = x;
    img_cur[nimg_cur].data = data;
    img_cur[nimg_cur].len = len;
    img_cur[nimg_cur].rows = rows;
    img_cur[nimg_cur].cols = cols;
    nimg_cur++;
}

static int images_same(void)
{
    if (nimg_cur != nimg_prev) return 0;
    for (int i = 0; i < nimg_cur; i++)
        if (img_cur[i].y != img_prev[i].y || img_cur[i].x != img_prev[i].x ||
            img_cur[i].data != img_prev[i].data || img_cur[i].len != img_prev[i].len ||
            img_cur[i].rows != img_prev[i].rows)
            return 0;
    return 1;
}

static void draw_frame(void)
{
    erase();
    nimg_cur = 0;
    nhits = 0;
    draw_topbar();
    int h = LINES - 2;
    if (h > 2) {
        if (A->view == VIEW_MAIL) mail_draw(1, 0, h, COLS);
        else cal_draw(1, 0, h, COLS);
    }
    draw_echo();
}

static int images_deferred;

int ui_images_deferred(void) { return images_deferred; }

/* in the middle of fast scrolling (input arriving in quick succession):
 * moving images are left out until it pauses, since every step would send
 * the terminal a whole image again and it could not keep up */
#define IMAGE_SETTLE_MS 60
static int defer_images(void)
{
    long long t = now_ms();
    if (t - input_ms >= IMAGE_SETTLE_MS) return 0;
    return ui_input_pending() || input_ms - input_prev_ms < IMAGE_SETTLE_MS;
}

static void emit_images(void)
{
    int same = images_same();
    int defer = nimg_cur && !same && defer_images();
    images_deferred = defer;
    if (!same || force_images) {
        /* Wipe the old images off the terminal before curses updates it:
         * only printed characters remove sixel pixels in xterm (the erase
         * sequences curses uses for blank cells leave them), and when curses
         * scrolls a region to move text, the pixels move along with it -
         * either way fragments of old images stayed behind. */
        if (nimg_prev) {
            printf("\0337\033[m");
            for (int i = 0; i < nimg_prev; i++) {
                int w = HP_MIN(img_prev[i].cols, COLS - img_prev[i].x);
                for (int r = 0; r < img_prev[i].rows && img_prev[i].y + r < LINES; r++)
                    if (w > 0) printf("\033[%d;%dH%*s", img_prev[i].y + r + 1, img_prev[i].x + 1, w, "");
            }
            printf("\0338");
            fflush(stdout);
        }
        /* and make curses repaint those cells */
        for (int i = 0; i < nimg_prev; i++)
            wredrawln(stdscr, img_prev[i].y, img_prev[i].rows);
    }
    curs_set(0);
    refresh();
    if (nimg_cur && !defer && (!same || force_images || A->dirty)) {
        for (int i = 0; i < nimg_cur; i++) {
            /* save cursor, position, draw, restore */
            printf("\0337\033[%d;%dH", img_cur[i].y + 1, img_cur[i].x + 1);
            fwrite(img_cur[i].data, 1, img_cur[i].len, stdout);
            printf("\0338");
        }
        fflush(stdout);
    }
    memcpy(img_prev, img_cur, sizeof(img_cur));
    nimg_prev = defer ? 0 : nimg_cur; /* deferred: nothing is on screen */
    force_images = 0;
    A->dirty = 0;
}

void ui_force_full_redraw(void)
{
    clearok(curscr, TRUE);
    force_images = 1;
    A->dirty = 1;
}

/* the whole screen without refreshing: overlays draw on top of it */
void ui_draw_base(void)
{
    draw_frame();
}

void ui_redraw(void)
{
    busy_now = 0;
    draw_frame();
    emit_images();
}

/* ======================================================================
 * minibuffer
 * ====================================================================== */

static strlist history[HIST__COUNT];
static char *kill_ring;

static int is_word_char(char c)
{
    return isalnum((unsigned char)c) || ((unsigned char)c >= 0x80);
}

static size_t u8_prev(const char *s, size_t pos)
{
    if (pos == 0) return 0;
    pos--;
    while (pos > 0 && ((unsigned char)s[pos] & 0xc0) == 0x80) pos--;
    return pos;
}

static size_t u8_next(const char *s, size_t pos)
{
    if (!s[pos]) return pos;
    wchar_t wc;
    return pos + (size_t)u8_decode(s + pos, &wc);
}

static void filter_into(strlist *all, const char *needle, strlist *out)
{
    /* prefix matches first, then substring matches */
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 0; i < all->n; i++) {
            int pre = str_istarts(all->v[i], needle);
            if (pass == 0 && pre) sl_push(out, all->v[i]);
            else if (pass == 1 && !pre && str_istr(all->v[i], needle)) sl_push(out, all->v[i]);
        }
}

/* Emacs line editing of b at *cur (shared by the minibuffer and forms);
 * returns 1 if the key was handled */
int ui_edit_key(strbuf *b, size_t *cur, int k)
{
    if (!b->s) sb_add(b, "");
    switch (k) {
        case CTRL('a'):
        case KFUNC | KEY_HOME:
            (*cur) = 0;
            break;
        case CTRL('e'):
        case KFUNC | KEY_END:
            (*cur) = b->len;
            break;
        case CTRL('b'):
        case KFUNC | KEY_LEFT:
            (*cur) = u8_prev(b->s, (*cur));
            break;
        case CTRL('f'):
        case KFUNC | KEY_RIGHT:
            (*cur) = u8_next(b->s, (*cur));
            break;
        case KMETA | 'b':
            while ((*cur) > 0 && !is_word_char(b->s[(*cur) - 1])) (*cur)--;
            while ((*cur) > 0 && is_word_char(b->s[(*cur) - 1])) (*cur)--;
            break;
        case KMETA | 'f':
            while ((*cur) < b->len && !is_word_char(b->s[(*cur)])) (*cur)++;
            while ((*cur) < b->len && is_word_char(b->s[(*cur)])) (*cur)++;
            break;
        case 127:
        case CTRL('h'):
            if ((*cur) > 0) {
                size_t p = u8_prev(b->s, (*cur));
                memmove(b->s + p, b->s + (*cur), b->len - (*cur) + 1);
                b->len -= (*cur) - p;
                (*cur) = p;
            }
            break;
        case CTRL('d'):
        case KFUNC | KEY_DC:
            if ((*cur) < b->len) {
                size_t nx = u8_next(b->s, (*cur));
                memmove(b->s + (*cur), b->s + nx, b->len - nx + 1);
                b->len -= nx - (*cur);
            }
            break;
        case CTRL('k'):
            free(kill_ring);
            kill_ring = xstrdup(b->s + (*cur));
            b->s[(*cur)] = 0;
            b->len = (*cur);
            break;
        case CTRL('u'):
            free(kill_ring);
            kill_ring = xstrndup(b->s, (*cur));
            memmove(b->s, b->s + (*cur), b->len - (*cur) + 1);
            b->len -= (*cur);
            (*cur) = 0;
            break;
        case KMETA | 127:
        case CTRL('w'): {
            size_t p = (*cur);
            while (p > 0 && !is_word_char(b->s[p - 1])) p--;
            while (p > 0 && is_word_char(b->s[p - 1])) p--;
            free(kill_ring);
            kill_ring = xstrndup(b->s + p, (*cur) - p);
            memmove(b->s + p, b->s + (*cur), b->len - (*cur) + 1);
            b->len -= (*cur) - p;
            (*cur) = p;
            break;
        }
        case KMETA | 'd': {
            size_t p = (*cur);
            while (p < b->len && !is_word_char(b->s[p])) p++;
            while (p < b->len && is_word_char(b->s[p])) p++;
            memmove(b->s + (*cur), b->s + p, b->len - p + 1);
            b->len -= p - (*cur);
            break;
        }
        case CTRL('y'):
            if (kill_ring) {
                char *rest = xstrdup(b->s + (*cur));
                b->len = (*cur);
                b->s[(*cur)] = 0;
                sb_add(b, kill_ring);
                size_t nc = b->len;
                sb_add(b, rest);
                free(rest);
                (*cur) = nc;
            }
            break;
        default:
            if (k >= 32 && !(k & (KMETA | KFUNC)) && k != 127) {
                char u[8];
                mbstate_t st;
                memset(&st, 0, sizeof(st));
                size_t n = wcrtomb(u, (wchar_t)k, &st);
                if (n != (size_t)-1) {
                    char *rest = xstrdup(b->s + (*cur));
                    b->len = (*cur);
                    b->s[(*cur)] = 0;
                    sb_addn(b, u, n);
                    size_t nc = b->len;
                    sb_add(b, rest);
                    free(rest);
                    (*cur) = nc;
                    return 1;
                }
            }
            return 0;
    }
    return 1;
}

static char *mb_read(const char *prompt, const char *initial, completer_fn comp, int hist,
                     int password)
{
    strbuf b;
    sb_init(&b);
    if (initial) sb_add(&b, initial);
    size_t cur = b.len;
    long hpos = -1;
    char *saved = NULL;
    long csel = -1;
    long ctop = 0;
    char *result = NULL;
    int done = 0;
    while (!done) {
        /* compute candidates */
        strlist cands;
        sl_init(&cands);
        size_t rf = 0;
        if (comp) {
            strlist raw;
            sl_init(&raw);
            comp(b.s, &raw, &rf);
            if (rf > b.len) rf = b.len;
            filter_into(&raw, b.s + rf, &cands);
            sl_free(&raw);
        }
        if (csel >= (long)cands.n) csel = (long)cands.n - 1;

        /* draw base, then candidate list and prompt line */
        draw_frame();
        int maxrows = HP_MIN(10, LINES / 3);
        int rows = (int)HP_MIN((size_t)maxrows, cands.n);
        if (csel >= 0 && csel < ctop) ctop = csel;
        if (csel >= ctop + rows) ctop = csel - rows + 1;
        if (ctop > (long)cands.n - rows) ctop = (long)cands.n - rows;
        if (ctop < 0) ctop = 0;
        int y0 = LINES - 1 - rows - 2;
        if (rows > 0) {
            for (int i = 0; i < rows + 2; i++) fill(y0 + i, 0, COLS, sty(C_NORMAL));
            box_u(y0, 0, rows + 2, COLS, sty(C_BORDER), NULL);
            char cnt[64];
            if (csel >= 0) snprintf(cnt, sizeof(cnt), "%ld/%zu", csel + 1, cands.n);
            else snprintf(cnt, sizeof(cnt), "%zu", cands.n);
            edge_text(y0, 2, COLS - 4, sty(C_TITLE), cnt);
            for (int i = 0; i < rows; i++) {
                long ci = ctop + i;
                int y = y0 + 1 + i;
                int a = ci == csel ? sty(C_COMPLETION_SEL) : sty(C_COMPLETION);
                fill(y, 1, COLS - 2, a);
                put_str(y, 1, 1, ci == csel ? sty(C_CURSORBAR) : a, ci == csel ? G.bar : " ");
                put_str_ell(y, 3, COLS - 5, a, cands.v[ci]);
            }
            draw_scroll_edge(y0 + 1, COLS - 1, rows, ctop, (long)cands.n);
        }
        int y = LINES - 1;
        fill(y, 0, COLS, sty(C_NORMAL));
        int pw = 1 + put_str(y, 1, COLS - 10, sty(C_PROMPT), prompt);
        char *shown;
        if (password) {
            strbuf s;
            sb_init(&s);
            for (size_t i = 0; i < b.len; i = u8_next(b.s, i)) sb_add(&s, G.dot);
            shown = sb_steal(&s);
        } else {
            shown = xstrdup(b.s);
        }
        /* horizontal scrolling so the cursor stays visible */
        int avail = COLS - pw - 1;
        size_t cur_shown = password ? (size_t)u8_nwidth(b.s, cur) * strlen(G.dot) : cur;
        int curcol = u8_nwidth(shown, cur_shown);
        size_t start = 0;
        while (curcol - u8_nwidth(shown, start) >= avail && shown[start]) start = u8_next(shown, start);
        put_str(y, pw, avail, sty(C_NORMAL), shown + start);
        curcol -= u8_nwidth(shown, start);
        free(shown);
        move(y, pw + curcol);
        curs_set(1);
        refresh();

        int k = ui_getkey(-1);
        curs_set(0);
        if (k == KEY_MOUSE_EV) {
            const mouse_ev *me = ui_last_mouse();
            if (me->type == MB_MIDDLE && !password) {
                char *pp = ui_paste_primary();
                if (pp) {
                    for (char *q = pp; *q; q++)
                        if (*q == '\n' || *q == '\r' || *q == '\t') *q = ' ';
                    char *rest = xstrdup(b.s + cur);
                    b.len = cur;
                    b.s[cur] = 0;
                    sb_add(&b, pp);
                    cur = b.len;
                    sb_add(&b, rest);
                    free(rest);
                    free(pp);
                    csel = -1;
                }
            } else if (rows > 0 && (me->type == MB_WHEEL_DOWN || me->type == MB_WHEEL_UP)) {
                if (me->type == MB_WHEEL_DOWN) csel = HP_MIN(csel + 1, (long)cands.n - 1);
                else csel = HP_MAX(csel - 1, 0);
            } else if (rows > 0 && (me->type == MB_PRESS || me->type == MB_CLICK2) &&
                       me->y > y0 && me->y < y0 + 1 + rows) {
                long ci = ctop + (me->y - y0 - 1);
                if (ci == csel || me->type == MB_CLICK2) k = '\r';
                csel = ci;
            }
            if (k == KEY_MOUSE_EV) {
                sl_free(&cands);
                continue;
            }
        }
        switch (k) {
        case CTRL('g'):
        case 27:
            done = 1;
            break;
        case '\r':
            if (csel >= 0 && csel < (long)cands.n) {
                b.len = rf;
                b.s[rf] = 0;
                sb_add(&b, cands.v[csel]);
            }
            /* fallthrough */
        case CTRL('j'):
            result = xstrdup(b.s);
            done = 1;
            break;
        case '\t':
            if (cands.n) {
                long i = csel >= 0 ? csel : 0;
                b.len = rf;
                b.s[rf] = 0;
                sb_add(&b, cands.v[i]);
                cur = b.len;
                csel = -1;
            }
            break;
        case CTRL('n'):
        case KFUNC | KEY_DOWN:
            if (cands.n) csel = (csel + 1) % (long)cands.n;
            break;
        case CTRL('p'):
        case KFUNC | KEY_UP:
            if (cands.n) csel = csel <= 0 ? (long)cands.n - 1 : csel - 1;
            break;
        case KMETA | 'p':
        case KMETA | 'n': {
            strlist *h = &history[hist];
            if (!h->n) break;
            if (hpos < 0) {
                free(saved);
                saved = xstrdup(b.s);
            }
            if (k == (KMETA | 'p')) {
                if (hpos + 1 < (long)h->n) hpos++;
            } else {
                hpos--;
            }
            sb_clear(&b);
            if (hpos >= 0) sb_add(&b, h->v[h->n - 1 - (size_t)hpos]);
            else { hpos = -1; sb_add(&b, saved ? saved : ""); }
            cur = b.len;
            break;
        }
        case KFUNC | KEY_RESIZE:
            break;
        default: {
            size_t before = b.len;
            ui_edit_key(&b, &cur, k);
            if (b.len != before) {
                csel = -1;
                ctop = 0;
            }
        }
        }
        sl_free(&cands);
    }
    free(saved);
    sb_free(&b);
    echo_buf[0] = 0;
    if (result && !password && *result) {
        strlist *h = &history[hist];
        if (!h->n || strcmp(h->v[h->n - 1], result) != 0) sl_push(h, result);
    }
    A->dirty = 1;
    force_images = 1;
    return result;
}

char *ui_read(const char *prompt, const char *initial, completer_fn comp, int hist)
{
    return mb_read(prompt, initial, comp, hist, 0);
}

char *ui_read_password(const char *prompt)
{
    return mb_read(prompt, NULL, NULL, HIST_GENERIC, 1);
}

int ui_yes_no(const char *prompt)
{
    char *p = xasprintf("%s (y or n) ", prompt);
    int r = 0;
    for (;;) {
        draw_frame();
        fill(LINES - 1, 0, COLS, sty(C_NORMAL));
        int w = 1 + put_str(LINES - 1, 1, COLS - 2, sty(C_PROMPT), p);
        move(LINES - 1, HP_MIN(w, COLS - 1));
        curs_set(1);
        refresh();
        int k = ui_getkey(-1);
        curs_set(0);
        if (k == 'y' || k == 'Y') { r = 1; break; }
        if (k == 'n' || k == 'N' || k == CTRL('g') || k == 27) { r = 0; break; }
    }
    free(p);
    echo_buf[0] = 0;
    force_images = 1;
    return r;
}

int ui_choice(const char *prompt, const char *choices)
{
    for (;;) {
        draw_frame();
        fill(LINES - 1, 0, COLS, sty(C_NORMAL));
        int w = 1 + put_str(LINES - 1, 1, COLS - 2, sty(C_PROMPT), prompt);
        move(LINES - 1, HP_MIN(w, COLS - 1));
        curs_set(1);
        refresh();
        int k = ui_getkey(-1);
        curs_set(0);
        if (k == CTRL('g') || k == 27) { echo_buf[0] = 0; return 0; }
        if (k > 0 && k < 128 && strchr(choices, k)) { echo_buf[0] = 0; force_images = 1; return k; }
    }
}

/* ---- completers ------------------------------------------------------ */

void complete_folder(const char *in, strlist *c, size_t *rf)
{
    (void)in;
    *rf = 0;
    for (size_t i = 0; i < A->nfolders; i++)
        if (!A->folders[i].noselect) sl_push(c, A->folders[i].display);
}

void complete_address(const char *in, strlist *c, size_t *rf)
{
    /* complete the last element of a comma separated list */
    const char *comma = strrchr(in, ',');
    size_t start = comma ? (size_t)(comma - in) + 1 : 0;
    while (in[start] == ' ') start++;
    *rf = start;
    if (!in[start]) return; /* don't list the whole address book */
    for (size_t i = 0; i < A->addrbook.n; i++) sl_push(c, A->addrbook.v[i]);
}

void complete_command(const char *in, strlist *c, size_t *rf)
{
    (void)in;
    *rf = 0;
    const command_t *tabs[] = {global_commands, mail_commands, cal_commands};
    size_t ns[] = {n_global_commands, n_mail_commands, n_cal_commands};
    int vm = view_mask();
    for (int t = 0; t < 3; t++)
        for (size_t i = 0; i < ns[t]; i++)
            if (tabs[t][i].views & vm) sl_push(c, tabs[t][i].name);
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

void complete_file(const char *in, strlist *c, size_t *rf)
{
    const char *slash = strrchr(in, '/');
    char *dir;
    if (slash) {
        char *d = xstrndup(in, (size_t)(slash - in) + 1);
        dir = expand_home(d);
        free(d);
        *rf = (size_t)(slash - in) + 1;
    } else {
        dir = xstrdup(".");
        *rf = 0;
    }
    DIR *dp = opendir(dir);
    if (dp) {
        strlist tmp;
        sl_init(&tmp);
        struct dirent *de;
        while ((de = readdir(dp))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            const char *base = slash ? slash + 1 : in;
            if (de->d_name[0] == '.' && base[0] != '.') continue;
            char *full = xasprintf("%s/%s", dir, de->d_name);
            struct stat st;
            int isdir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
            free(full);
            sl_push_own(&tmp, xasprintf("%s%s", de->d_name, isdir ? "/" : ""));
        }
        closedir(dp);
        if (tmp.n) qsort(tmp.v, tmp.n, sizeof(char *), cmp_str);
        for (size_t i = 0; i < tmp.n; i++) sl_push(c, tmp.v[i]);
        sl_free(&tmp);
    }
    free(dir);
}

/* ======================================================================
 * overlays
 * ====================================================================== */

/* wrap text into lines of at most w columns */
void ui_wrap_text(const char *text, int w, strlist *out)
{
    const char *p = text;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *line = xstrndup(p, n);
        for (char *t = line; *t; t++)
            if (*t == '\t') *t = ' ';
        const char *l = line;
        if (!*l) sl_push(out, "");
        while (*l) {
            int used;
            size_t fit = u8_fit(l, w, &used);
            if (l[fit]) {
                /* break at last space */
                size_t sp = fit;
                while (sp > 0 && l[sp] != ' ') sp--;
                if (sp > fit / 3) fit = sp + 1;
            }
            if (fit == 0) fit = (size_t)u8_next(l, 0);
            sl_push_own(out, xstrndup(l, fit));
            l += fit;
        }
        free(line);
        if (!e) break;
        p = e + 1;
    }
}

/* wrap like ui_wrap_text, also recording where each line starts in text
 * (lines are contiguous pieces of it, so a byte offset maps back) */
static void pager_wrap(const char *text, int w, strlist *out, size_t **offs)
{
    size_t cap = 64, n = 0;
    *offs = xmalloc(cap * sizeof(size_t));
    const char *p = text;
    for (;;) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char *line = xstrndup(p, len);
        for (char *t = line; *t; t++)
            if (*t == '\t') *t = ' ';
        const char *l = line;
        do {
            size_t fit = 0;
            if (*l) {
                int used;
                fit = u8_fit(l, w, &used);
                if (l[fit]) {
                    size_t sp = fit;
                    while (sp > 0 && l[sp] != ' ') sp--;
                    if (sp > fit / 3) fit = sp + 1;
                }
                if (fit == 0) fit = (size_t)u8_next(l, 0);
            }
            if (n == cap) *offs = xrealloc(*offs, (cap *= 2) * sizeof(size_t));
            (*offs)[n++] = (size_t)(p - text) + (size_t)(l - line);
            sl_push_own(out, xstrndup(l, fit));
            l += fit;
        } while (*l);
        free(line);
        if (!e) break;
        p = e + 1;
    }
}

static int pager_word_byte(unsigned char c)
{
    return c >= 0x80 || isalnum(c) || c == '_' || c == '-' || c == '.' || c == '@' ||
           c == '/' || c == ':' || c == '%' || c == '?' || c == '=' || c == '&' || c == '+' ||
           c == '~' || c == '#';
}

void ui_pager(const char *title, const char *text)
{
    long top = 0;
    strlist lines;
    sl_init(&lines);
    size_t *offs = NULL;
    /* links found in the text, and the mouse selection as byte offsets */
    mime_link *links = NULL;
    size_t nlinks = 0;
    mime_text_links(text, &links, &nlinks);
    size_t sel_a = 0, sel_b = 0;
    int dragging = 0;
    size_t tlen = strlen(text);
    /* the view behind the pager does not change while it is open: draw it
     * (and wrap the text) only when the screen size changes, not on every
     * mouse movement - a full calendar or mail redraw per drag event made
     * the selection crawl behind the pointer */
    int base_lines = -1, base_cols = -1, wrap_w = -1;
    for (;;) {
        if (LINES != base_lines || COLS != base_cols) {
            draw_frame();
            base_lines = LINES;
            base_cols = COLS;
        }
        int bw = HP_MIN(COLS - 4, 100), bh = LINES - 4;
        if (bw < 20 || bh < 5) { bw = COLS; bh = LINES; }
        int bx = (COLS - bw) / 2, by = (LINES - bh) / 2;
        int tw = bw - 4, tx = bx + 2, ty = by + 1;
        if (tw != wrap_w) {
            sl_free(&lines);
            sl_init(&lines);
            free(offs);
            offs = NULL;
            pager_wrap(text, tw, &lines, &offs);
            wrap_w = tw;
        }
        int inner = bh - 2;
        long maxtop = (long)lines.n - inner;
        if (maxtop < 0) maxtop = 0;
        if (top > maxtop) top = maxtop;
        if (top < 0) top = 0;
        size_t s0 = HP_MIN(sel_a, sel_b), s1 = HP_MAX(sel_a, sel_b);
        for (int i = 0; i < bh; i++) fill(by + i, bx, bw, sty(C_NORMAL));
        box_u(by, bx, bh, bw, sty(C_BORDER), title);
        for (int i = 0; i < inner && top + i < (long)lines.n; i++) {
            const char *l = lines.v[top + i];
            size_t lo = offs[top + i], ll = strlen(l), le = lo + ll;
            put_str(ty + i, tx, tw, sty(C_NORMAL), l);
            for (size_t k = 0; k < nlinks; k++) {
                size_t b0 = HP_MAX(links[k].start, lo), b1 = HP_MIN(links[k].end, le);
                if (b1 <= b0) continue;
                char *seg = xstrndup(l + (b0 - lo), b1 - b0);
                int sx = tx + u8_nwidth(l, b0 - lo);
                put_str(ty + i, sx, tw - (sx - tx), sty(C_URL), seg);
                free(seg);
            }
            if (s1 > s0 && s0 <= le && s1 > lo) {
                size_t b0 = HP_MAX(s0, lo), b1 = HP_MIN(s1, le);
                int sx = tx + u8_nwidth(l, b0 - lo), used = 0;
                if (b1 > b0) {
                    char *seg = xstrndup(l + (b0 - lo), b1 - b0);
                    used = put_str(ty + i, sx, tw - (sx - tx), sty(C_SELECTION), seg);
                    free(seg);
                }
                /* a selected line break */
                if (s1 > le && text[le] == '\n' && sx + used < tx + tw)
                    fill(ty + i, sx + used, 1, sty(C_SELECTION));
            }
        }
        char pos[64];
        snprintf(pos, sizeof(pos), "%ld-%ld of %zu", lines.n ? top + 1 : 0,
                 HP_MIN(top + inner, (long)lines.n), lines.n);
        edge_text_right(by + bh - 1, bx + bw - 2, bw - 4, sty(C_TITLE), pos);
        static const char *const keys[] = {"=q", "close", "=SPC", "page", "=DEL", "back", NULL};
        int hx = bx + 2;
        hx += put_str(by + bh - 1, hx, 1, sty(C_BORDER), " ");
        hx += put_hints(by + bh - 1, hx, bw / 2, keys);
        put_str(by + bh - 1, hx, 1, sty(C_BORDER), " ");
        draw_scroll_edge(by + 1, bx + bw - 1, inner, top, (long)lines.n);
        int skipped = coalesce_redraw();
        if (!skipped) refresh();
        int k = ui_getkey(skipped ? 30 : -1);
        if (k == KEY_MOUSE_EV) {
            const mouse_ev *me = ui_last_mouse();
            int inside = me->y >= by && me->y < by + bh && me->x >= bx && me->x < bx + bw;
            /* text offset under the pointer (clamped to the text area) */
            long li = top + (me->y - ty);
            if (me->y < ty && top > 0 && dragging) top--;
            if (me->y >= ty + inner && top < maxtop && dragging) top++;
            if (li < 0) li = 0;
            if (li >= (long)lines.n) li = (long)lines.n - 1;
            int col = me->x - tx;
            size_t at = 0;
            int past_end = 1;
            if (li >= 0) {
                const char *l = lines.v[li];
                int used;
                size_t bt = col > 0 ? u8_fit(l, col, &used) : 0;
                past_end = !l[bt] || col < 0;
                at = offs[li] + bt;
                if (me->y < ty) at = offs[li];
                else if (me->y >= ty + inner) at = offs[li] + strlen(l);
            }
            switch (me->type) {
            case MB_WHEEL_DOWN: top += 3; break;
            case MB_WHEEL_UP: top -= 3; break;
            case MB_PRESS:
                if (!inside) { k = 'q'; break; }
                sel_a = sel_b = at;
                dragging = 1;
                break;
            case MB_DRAG:
                if (dragging) sel_b = at;
                break;
            case MB_RELEASE:
                if (!dragging) break;
                dragging = 0;
                if (sel_a != sel_b) {
                    size_t a = HP_MIN(sel_a, sel_b), b = HP_MAX(sel_a, sel_b);
                    char *t = xstrndup(text + a, b - a);
                    ui_copy(t, 0);
                    free(t);
                } else if (!past_end) {
                    /* a plain click on a link follows it */
                    for (size_t j = 0; j < nlinks; j++)
                        if (sel_a >= links[j].start && sel_a < links[j].end) {
                            ui_follow_url(links[j].url);
                            base_lines = -1; /* it may have left the screen */
                            break;
                        }
                }
                break;
            case MB_CLICK2: /* a word (or a whole link) */
            case MB_CLICK3: /* a line */
                if (!inside || li < 0) break;
                dragging = 0;
                sel_a = sel_b = at;
                if (me->type == MB_CLICK3) {
                    while (sel_a > 0 && text[sel_a - 1] != '\n') sel_a--;
                    while (sel_b < tlen && text[sel_b] != '\n') sel_b++;
                } else {
                    for (size_t j = 0; j < nlinks; j++)
                        if (at >= links[j].start && at < links[j].end) {
                            sel_a = links[j].start;
                            sel_b = links[j].end;
                        }
                    if (sel_a == sel_b) {
                        while (sel_a > 0 && pager_word_byte((unsigned char)text[sel_a - 1])) sel_a--;
                        while (sel_b < tlen && pager_word_byte((unsigned char)text[sel_b])) sel_b++;
                    }
                }
                if (sel_a != sel_b) {
                    char *t = xstrndup(text + sel_a, sel_b - sel_a);
                    ui_copy(t, 0);
                    free(t);
                }
                break;
            default: break;
            }
            if (k == KEY_MOUSE_EV) continue;
        }
        switch (k) {
        case 'q': case CTRL('g'): case 27: case '\r':
            A->dirty = 1;
            force_images = 1;
            sl_free(&lines);
            free(offs);
            mime_links_free(links, nlinks);
            return;
        case 'n': case CTRL('n'): case KFUNC | KEY_DOWN: case 'j': top++; break;
        case 'p': case CTRL('p'): case KFUNC | KEY_UP: case 'k': top--; break;
        case ' ': case CTRL('v'): case KFUNC | KEY_NPAGE: top += inner - 1; break;
        case 127: case KMETA | 'v': case KFUNC | KEY_PPAGE: top -= inner - 1; break;
        case KMETA | '<': case KFUNC | KEY_HOME: top = 0; break;
        case KMETA | '>': case KFUNC | KEY_END: top = maxtop; break;
        default: break;
        }
    }
}

long ui_menu(const char *title, char **items, size_t n, long sel, const char *keys, int *key)
{
    long top = 0;
    if (sel < 0 || sel >= (long)n) sel = 0;
    for (;;) {
        draw_frame();
        int maxw = 24;
        for (size_t i = 0; i < n; i++) maxw = HP_MAX(maxw, u8_width(items[i]) + 6);
        maxw = HP_MAX(maxw, u8_width(title) + 8);
        int bw = HP_MIN(maxw, COLS - 4);
        int inner = (int)HP_MIN(n, (size_t)(LINES - 8));
        int bh = inner + 2;
        int bx = (COLS - bw) / 2, by = (LINES - bh) / 2;
        if (sel < top) top = sel;
        if (sel >= top + inner) top = sel - inner + 1;
        for (int i = 0; i < bh; i++) fill(by + i, bx, bw, sty(C_NORMAL));
        box_u(by, bx, bh, bw, sty(C_BORDER), title);
        for (int i = 0; i < inner; i++) {
            long idx = top + i;
            int a = idx == sel ? sty(C_COMPLETION_SEL) : sty(C_NORMAL);
            fill(by + 1 + i, bx + 1, bw - 2, a);
            put_str(by + 1 + i, bx + 1, 1, idx == sel ? sty(C_CURSORBAR) : a,
                    idx == sel ? G.bar : " ");
            put_str_ell(by + 1 + i, bx + 3, bw - 5, a, items[idx]);
        }
        draw_scroll_edge(by + 1, bx + bw - 1, inner, top, (long)n);
        char pos[64];
        snprintf(pos, sizeof(pos), "%ld/%zu", sel + 1, n);
        edge_text_right(by + bh - 1, bx + bw - 2, bw - 4, sty(C_TITLE), pos);
        refresh();
        int k = ui_getkey(-1);
        if (k == KEY_MOUSE_EV) {
            const mouse_ev *me = ui_last_mouse();
            int inside = me->y > by && me->y < by + bh - 1 && me->x > bx && me->x < bx + bw - 1;
            if (me->type == MB_WHEEL_DOWN) { if (sel + 1 < (long)n) sel++; }
            else if (me->type == MB_WHEEL_UP) { if (sel > 0) sel--; }
            else if ((me->type == MB_PRESS || me->type == MB_CLICK2) && inside) {
                long idx = top + (me->y - by - 1);
                if (idx < (long)n) {
                    if (idx == sel || me->type == MB_CLICK2) k = '\r';
                    sel = idx;
                }
            } else if (me->type == MB_PRESS && !inside) {
                k = CTRL('g');
            }
            if (k == KEY_MOUSE_EV) continue;
        }
        switch (k) {
        case CTRL('g'): case 27: case 'q':
            A->dirty = 1;
            force_images = 1;
            return -1;
        case '\r':
            if (key) *key = '\r';
            A->dirty = 1;
            force_images = 1;
            return sel;
        case 'n': case CTRL('n'): case KFUNC | KEY_DOWN:
            if (sel + 1 < (long)n) sel++;
            break;
        case 'p': case CTRL('p'): case KFUNC | KEY_UP:
            if (sel > 0) sel--;
            break;
        case KMETA | '<': sel = 0; break;
        case KMETA | '>': sel = (long)n - 1; break;
        default:
            if (keys && k > 0 && k < 128 && strchr(keys, k)) {
                if (key) *key = k;
                A->dirty = 1;
                force_images = 1;
                return sel;
            }
        }
    }
}

/* ======================================================================
 * lifecycle and external programs
 * ====================================================================== */

static volatile sig_atomic_t got_winch;

static void mouse_enable(int on)
{
    if (!A->s.mouse) on = 0;
    if (on) {
        mousemask(ALL_MOUSE_EVENTS | REPORT_MOUSE_POSITION, NULL);
        mouseinterval(0);
        /* let curses write its mouse mode first (see ui_resume) */
        refresh();
        /* button-event tracking: motion is reported only while a button is
         * held, which is what dragging needs */
        printf("\033[?1002h\033[?1006h");
    } else if (mouse_on) {
        printf("\033[?1002l\033[?1003l");
        mousemask(0, NULL);
    }
    fflush(stdout);
    mouse_on = on;
}

void ui_mouse_reconfigure(void)
{
    if (!isendwin()) mouse_enable(1);
}

/* open the screen with the terminfo entry for direct (24-bit) colour if
 * the terminal is likely to support it; NULL otherwise */
static SCREEN *open_direct(void)
{
    const char *want = cfg_str(&A->cfg, "colors", "depth", "auto");
    const char *term = getenv("TERM");
    if (!term || strstr(term, "direct") || str_ieq(cfg_str(&A->cfg, "colors", "theme", ""), "terminal"))
        return NULL;
    if (str_ieq(want, "256") || str_ieq(want, "16") || str_ieq(want, "8")) return NULL;
    const char *ct = getenv("COLORTERM");
    int truec = str_ieq(want, "truecolor") || str_ieq(want, "24bit") || str_ieq(want, "direct") ||
                (ct && (strstr(ct, "truecolor") || strstr(ct, "24bit"))) ||
                !strncmp(term, "xterm", 5);
    if (!truec) return NULL;
    char base[64];
    snprintf(base, sizeof(base), "%s", term);
    char *dash = strstr(base, "-256color");
    if (!dash) dash = strstr(base, "-color");
    if (dash) *dash = 0;
    const char *cands[2] = {base, !strncmp(term, "xterm", 5) ? "xterm" : NULL};
    for (int i = 0; i < 2; i++) {
        if (!cands[i]) continue;
        char *name = xasprintf("%s-direct", cands[i]);
        SCREEN *scr = newterm(name, stdout, stdin);
        if (scr) logmsg("using terminfo %s for 24-bit colour", name);
        free(name);
        if (scr) return scr;
    }
    return NULL;
}

void ui_init(void)
{
    setlocale(LC_ALL, "");
    SCREEN *scr = open_direct();
    if (scr) {
        set_term(scr);
        depth = has_colors() ? DEPTH_DIRECT : DEPTH_16;
    } else {
        initscr();
        depth = has_colors() && COLORS >= 256 ? DEPTH_256 : DEPTH_16;
    }
    raw();
    noecho();
    nonl();
    keypad(stdscr, TRUE);
    set_escdelay(40);
    curs_set(0);
    meta(stdscr, TRUE);
    ui_colors_load();
    bindings_init();
    mouse_enable(1);
}

void ui_end(void)
{
    if (!isendwin()) {
        mouse_enable(0);
        endwin();
    }
}

void ui_suspend(void)
{
    def_prog_mode();
    if (mouse_on) {
        printf("\033[?1002l");
        fflush(stdout);
    }
    endwin();
}

void ui_resume(void)
{
    reset_prog_mode();
    ui_force_full_redraw();
    refresh();
    /* after the refresh: curses re-sends its own mouse mode (?1000, clicks
     * only) when it redraws, and the last mode set wins in xterm, so drag
     * tracking (?1002) has to come after it */
    if (mouse_on) mouse_enable(1);
}

int ui_run_external(const char *cmd)
{
    ui_suspend();
    /* clear the screen so a terminal editor starts clean */
    fputs("\033[H\033[2J", stdout);
    fflush(stdout);
    int r = system(cmd);
    ui_resume();
    return r;
}

/* does the editor command open its own window? emacsclient does unless
 * told to use the terminal (-t, -nw, --tty) or there is no display; other
 * editors are assumed to run in the terminal */
static int editor_is_gui(const char *cmd)
{
    if (str_empty(getenv("DISPLAY")) && str_empty(getenv("WAYLAND_DISPLAY"))) return 0;
    const char *e = cmd;
    while (*e == ' ') e++;
    /* skip a directory part of the program name */
    const char *sp = strchr(e, ' ');
    size_t plen = sp ? (size_t)(sp - e) : strlen(e);
    const char *base = e;
    for (const char *p = e; p < e + plen; p++)
        if (*p == '/') base = p + 1;
    size_t blen = plen - (size_t)(base - e);
    if (blen != 11 || strncmp(base, "emacsclient", 11)) return 0;
    for (const char *p = e + plen; *p;) {
        while (*p == ' ') p++;
        const char *w = p;
        while (*p && *p != ' ') p++;
        size_t n = (size_t)(p - w);
        if ((n == 2 && !strncmp(w, "-t", 2)) || (n == 3 && !strncmp(w, "-nw", 3)) ||
            (n == 5 && !strncmp(w, "--tty", 5)))
            return 0;
    }
    return 1;
}

int ui_edit_file(const char *path)
{
    char *q = shell_quote(path);
    char *cmd = xasprintf("%s %s", A->s.editor, q);
    int r;
    if (editor_is_gui(A->s.editor)) {
        /* the editor opens its own window: keep the screen and wait */
        ui_busy("Editing in Emacs; C-x # there when done");
        char *full = xasprintf("%s </dev/null >/dev/null 2>&1", cmd);
        r = system(full);
        free(full);
        flushinp(); /* keys and clicks typed here meanwhile */
        if (r != 0) ui_error("The editor failed: %s (see [ui] editor)", A->s.editor);
        else ui_message("%s", "");
        ui_force_full_redraw();
    } else {
        r = ui_run_external(cmd);
    }
    free(q);
    free(cmd);
    return r;
}

/* ======================================================================
 * global commands
 * ====================================================================== */

static void cmd_quit(void)
{
    if (!A->s.confirm_quit || ui_yes_no("Really quit hoopoe?")) A->quit = 1;
}

static void cmd_keyboard_quit(void)
{
    ui_message("Quit");
}

static void cmd_mx(void)
{
    char *prompt = ui_prefix_given ? xasprintf("C-u %d M-x ", ui_prefix_arg) : xstrdup("M-x ");
    char *c = ui_read(prompt, NULL, complete_command, HIST_COMMAND);
    free(prompt);
    if (!c) return;
    str_trim(c);
    if (*c) run_command(c);
    free(c);
}

static void cmd_toggle_view(void)
{
    A->view = A->view == VIEW_MAIL ? VIEW_CAL : VIEW_MAIL;
    if (A->view == VIEW_CAL) cal_ensure_loaded(0);
    ui_force_full_redraw();
}

static void cmd_mail(void)
{
    A->view = VIEW_MAIL;
    ui_force_full_redraw();
}

static void cmd_calendar(void)
{
    A->view = VIEW_CAL;
    cal_ensure_loaded(0);
    ui_force_full_redraw();
}

static void cmd_redraw(void)
{
    ui_force_full_redraw();
}

static void cmd_describe_bindings(void)
{
    strbuf b;
    sb_init(&b);
    int vm = view_mask();
    sb_printf(&b, "Key bindings for the %s view\n", vm == VM_MAIL ? "mail" : "calendar");
    sb_add(&b, "──────────────────────────────────────────\n\n");
    for (int pass = 0; pass < 2; pass++) {
        sb_add(&b, pass == 0 ? (vm == VM_MAIL ? "Mail\n\n" : "Calendar\n\n") : "\nGlobal\n\n");
        for (size_t i = 0; i < nbind; i++) {
            binding *bd = &bind_tab[i];
            int global = bd->views == VM_ALL;
            if (pass == 0 && (global || !(bd->views & vm))) continue;
            if (pass == 1 && !global) continue;
            strbuf k;
            sb_init(&k);
            for (int j = 0; j < bd->nkeys; j++) {
                char *kn = hp_key_name(bd->keys[j]);
                if (j) sb_addc(&k, ' ');
                sb_add(&k, kn);
                free(kn);
            }
            const command_t *c = command_find(bd->cmd);
            int pad = 14 - u8_width(k.s);
            sb_printf(&b, "  %s%*s %-26s %s\n", k.s, pad > 0 ? pad : 1, "", bd->cmd,
                      c && c->doc ? c->doc : "");
            sb_free(&k);
        }
    }
    sb_add(&b, "\nMinibuffer: C-a C-e C-b C-f M-b M-f C-d DEL C-k C-u C-w C-y, "
               "TAB complete, C-n/C-p select candidate, M-p/M-n history, "
               "C-j accept input literally, C-g cancel.\n");
    sb_add(&b, "\nSearch syntax: from: to: cc: subject: body: is:unread is:starred "
               "has:attachment has:invite after: before: newer_than:7d older_than:1m "
               "larger:5M smaller: in:Folder in:anywhere \"phrase\" -exclude a OR b ( ).\n");
    ui_pager("Help", b.s);
    sb_free(&b);
}

static void cmd_describe_key(void)
{
    ui_message("Describe key: ");
    echo_attr = sty(C_PROMPT);
    ui_redraw();
    int seq[4], n = 0;
    for (;;) {
        seq[n++] = ui_getkey(-1);
        const char *cmd = NULL;
        int r = bind_lookup(seq, n, &cmd);
        if (r == 1 && n < 4) continue;
        strbuf b;
        sb_init(&b);
        for (int i = 0; i < n; i++) {
            char *kn = hp_key_name(seq[i]);
            if (i) sb_addc(&b, ' ');
            sb_add(&b, kn);
            free(kn);
        }
        if (r == 2) {
            const command_t *c = command_find(cmd);
            ui_message("%s runs %s — %s", b.s, cmd, c && c->doc ? c->doc : "");
        } else {
            ui_message("%s is undefined", b.s);
        }
        sb_free(&b);
        return;
    }
}

static void cmd_suspend(void)
{
    ui_suspend();
    kill(getpid(), SIGTSTP);
    ui_resume();
}

static void cmd_universal(void)
{
    if (pending_universal) ui_prefix_arg *= 4;
    else ui_prefix_arg = 4;
    ui_prefix_given = 1;
    pending_universal = 1;
    ui_message("C-u %d-", ui_prefix_arg);
    echo_sticky = 1;
}

void cmd_edit_config(void);
void cmd_reload_config(void);
void cmd_upload_config(void);
void cmd_compose(void);
void cmd_jump_folder(void);

const command_t global_commands[] = {
    {"quit", cmd_quit, VM_ALL, "Quit hoopoe"},
    {"keyboard-quit", cmd_keyboard_quit, VM_ALL, "Cancel"},
    {"execute-extended-command", cmd_mx, VM_ALL, "Run a command by name"},
    {"toggle-view", cmd_toggle_view, VM_ALL, "Switch between mail and calendar"},
    {"switch-to-mail", cmd_mail, VM_ALL, "Show the mail view"},
    {"switch-to-calendar", cmd_calendar, VM_ALL, "Show the calendar view"},
    {"redraw", cmd_redraw, VM_ALL, "Redraw the screen"},
    {"describe-bindings", cmd_describe_bindings, VM_ALL, "List key bindings"},
    {"describe-key", cmd_describe_key, VM_ALL, "Show what a key does"},
    {"suspend", cmd_suspend, VM_ALL, "Suspend to the shell"},
    {"universal-argument", cmd_universal, VM_ALL, "Prefix argument"},
    {"edit-config", cmd_edit_config, VM_ALL, "Edit the (remote) configuration"},
    {"reload-config", cmd_reload_config, VM_ALL, "Reload the configuration"},
    {"upload-config", cmd_upload_config, VM_ALL, "Store the local config on the IMAP server"},
    {"compose", cmd_compose, VM_ALL, "Write a new message"},
    {"jump-to-folder", cmd_jump_folder, VM_ALL, "Switch to another folder"},
};
const size_t n_global_commands = ARRAY_LEN(global_commands);

/* ======================================================================
 * main loop
 * ====================================================================== */

static void mouse_dispatch(const mouse_ev *ev)
{
    const hit_t *h = ui_hit_at(ev->y, ev->x);
    if (!echo_sticky && ev->type != MB_DRAG && ev->type != MB_RELEASE) echo_buf[0] = 0;
    echo_sticky = 0;
    if (h && (ev->type == MB_PRESS || ev->type == MB_CLICK2)) {
        switch (h->kind) {
        case HIT_TAB:
            run_command(h->a == VIEW_CAL ? "switch-to-calendar" : "switch-to-mail");
            return;
        case HIT_STATUS:
            if (A->view == VIEW_MAIL) run_command("refresh");
            else run_command("refresh-calendars");
            return;
        case HIT_HINT: {
            const char *const *kv = (const char *const *)(intptr_t)h->b;
            if (kv && kv[h->a] && kv[h->a][0] != '=') run_command(kv[h->a]);
            return;
        }
        default: break;
        }
    }
    hit_t none = {ev->y, ev->x, 0, 0, HIT_NONE, 0, 0};
    if (A->view == VIEW_MAIL) mail_mouse(ev, h ? h : &none);
    else cal_mouse(ev, h ? h : &none);
}

void ui_main_loop(void)
{
    A->last_check = time(NULL);
    time_t last_minute = 0;
    while (!A->quit) {
        /* a skipped redraw is caught up after a short wait if the pending
         * input turns out to be nothing (an ignored mouse report) */
        int skipped = coalesce_redraw();
        if (!skipped) ui_redraw();
        int timeout_ms = skipped ? 30 : ui_images_deferred() ? IMAGE_SETTLE_MS + 10
                                       : A->body_wanted ? 150 : 1000;
        int k = ui_getkey(timeout_ms);
        if (k < 0) {
            if (skipped || ui_images_deferred()) continue; /* just catch up the redraw */
            mail_idle();
            time_t now = time(NULL);
            if (A->s.check_interval > 0 && now - A->last_check >= A->s.check_interval) {
                A->last_check = now;
                if (!mail_push_active()) mail_check_new(1);
                mail_check_inbox();
            }
            if (now / 60 != last_minute) last_minute = now / 60; /* clock redraw */
            continue;
        }
        if (k == (KFUNC | KEY_RESIZE)) {
            if (A->sixel_ok) sixel_cell_size(&A->cell_w, &A->cell_h);
            if (A->s.cell_w > 0) { A->cell_w = A->s.cell_w; A->cell_h = A->s.cell_h; }
            mail_invalidate_body();
            ui_force_full_redraw();
            continue;
        }
        if (k == KEY_MOUSE_EV) {
            mouse_dispatch(ui_last_mouse());
            continue;
        }
        ui_dispatch_key(k);
    }
}
