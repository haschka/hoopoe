/* ui.h - curses UI core: colours, keys, bindings, minibuffer, overlays */
#ifndef HOOPOE_UI_H
#define HOOPOE_UI_H

#include <stddef.h>
#include "util.h"

/* ---- colours / styles ------------------------------------------------ */
enum {
    C_NORMAL = 1, C_ACCENT, C_ACCENT2, C_DIM, C_LABEL, C_BORDER, C_TITLE, C_TITLE_FOCUS,
    C_BADGE, C_TAB_ACTIVE, C_TAB, C_PILL_OK, C_PILL_WARN, C_PILL_BAD, C_PILL_INFO,
    C_PILL_ALT, C_PILL_OFF, C_HINT_KEY, C_HINT, C_SELECTED, C_SELECTED_DIM, C_CURSORBAR,
    C_SELECTION, C_UNREAD, C_UNREAD_MARK, C_FLAGGED, C_DELETED, C_DATE, C_FROM, C_SUBJECT,
    C_TAG, C_ATTACH, C_FOLDER, C_FOLDER_COUNT, C_HDR_NAME, C_HDR_VALUE, C_HDR_SUBJECT,
    C_QUOTE1, C_QUOTE2, C_QUOTE3, C_SIGNATURE, C_URL, C_MATCH, C_ERROR, C_OK, C_WARN,
    C_INVITE, C_PROMPT, C_COMPLETION, C_COMPLETION_SEL, C_CAL_HEADER, C_CAL_TODAY,
    C_CAL_SEL, C_CAL_WEEKEND, C_CAL_OTHERMONTH, C_CAL_EVENT, C_CAL_HOUR, C_CAL_NOW,
    C_GRID, C__COUNT
};

/* curses attribute for a style slot */
int sty(int slot);
/* the foreground and attributes of slot on the background of bgslot */
int sty_on(int slot, int bgslot);
/* calendar colours (see ui_color_from_name): plain text, a chip (dark
 * text on the colour), a block (light text on a dark tint of the colour)
 * text in the colour on the selection background, or the colour on the
 * block tint (the edge of a block) */
enum { CA_FG = 0, CA_CHIP, CA_BLOCK, CA_ON_SEL, CA_BAR };
int cal_color_attr(int color, int mode);
void ui_colors_load(void);
/* colour name ("blue", "bright-red", "color12", "#66ccff", "default") ->
 * -1 for default, 0-255 for a palette index, UI_RGB|0xRRGGBB, -2 if invalid */
#define UI_RGB 0x1000000
int ui_color_from_name(const char *name);
int ui_truecolor(void);

/* ---- glyphs ----------------------------------------------------------- */
typedef struct {
    const char *h, *v, *tl, *tr, *bl, *br, *lt, *rt, *tt, *bt, *cross;
    const char *bar, *dot, *ring, *sep, *thumb, *ell;
} glyphs_t;
extern glyphs_t G;

/* ---- drawing helpers (stdscr) ---------------------------------------- */
/* draw s clipped to w columns; returns columns used */
int put_str(int y, int x, int w, int attr, const char *s);
/* like put_str, but ends a clipped string with an ellipsis */
int put_str_ell(int y, int x, int w, int attr, const char *s);
/* draw s right-aligned in a w wide field */
void put_str_right(int y, int x, int w, int attr, const char *s);
void fill(int y, int x, int w, int attr);
void hline_u(int y, int x, int w, int attr, const char *glyph);
void vline_u(int y, int x, int h, int attr, const char *glyph);
/* rounded box with an optional title in the top edge */
void box_u(int y, int x, int h, int w, int attr, const char *title);
/* " text " placed in a frame edge at x (title style); returns the width */
int edge_text(int y, int x, int w, int attr, const char *s);
/* the same, right-aligned so that it ends at column xend */
int edge_text_right(int y, int xend, int w, int attr, const char *s);
/* a pill: " LABEL " in a pill style slot; returns the width */
int put_pill(int y, int x, int w, int slot, const char *label);
/* key hints: pairs of key and label, NULL terminated; returns the width */
int put_hints(int y, int x, int w, const char *const *kv);
/* scroll indicator drawn over a vertical frame edge */
void draw_scroll_edge(int y, int x, int h, long top, long total);
/* the key bound to cmd in the current view, shortest first (static buffer) */
const char *ui_key_for(const char *cmd);

/* ---- mouse ------------------------------------------------------------ */
/* screen regions recorded while drawing, consulted for mouse events */
enum { HIT_NONE = 0, HIT_TAB, HIT_STATUS, HIT_FOLDER, HIT_LIST_ROW, HIT_LIST, HIT_BODY,
       HIT_SPLIT, HIT_SIDE_EDGE, HIT_SIDE_TOGGLE, HIT_CAL_DAY, HIT_CAL_EVENT,
       HIT_CAL_VIEW, HIT_CAL_PREV, HIT_CAL_NEXT, HIT_CAL_AREA, HIT_HINT, HIT_INVITE };
typedef struct { int y, x, h, w, kind; long a, b; } hit_t;
void ui_hit_add(int y, int x, int h, int w, int kind, long a, long b);
const hit_t *ui_hit_at(int y, int x);
/* mouse event as passed to the views */
enum { MB_PRESS = 1, MB_RELEASE, MB_DRAG, MB_CLICK2, MB_CLICK3, MB_WHEEL_UP, MB_WHEEL_DOWN,
       MB_MIDDLE };
typedef struct { int y, x, type, button, mods; } mouse_ev;
/* handled by the views; return 1 if the event was used */
int mail_mouse(const mouse_ev *ev, const hit_t *h);
int cal_mouse(const mouse_ev *ev, const hit_t *h);

/* ---- selection / clipboard -------------------------------------------- */
/* copy text to the PRIMARY selection (clipboard = 0) or CLIPBOARD (1) */
void ui_copy(const char *text, int clipboard);
/* the current PRIMARY selection, or NULL (malloc'd) */
char *ui_paste_primary(void);
/* follow a link: mailto: starts a message, others go to open_command */
void ui_follow_url(const char *url);

/* ---- keys ------------------------------------------------------------ */
#define KMETA 0x1000000
#define KFUNC 0x2000000 /* curses KEY_* codes are KFUNC | KEY_x */
#define CTRL(c) ((c) & 0x1f)
int ui_getkey(int timeout_ms); /* -1 on timeout; Meta keys have KMETA set */
int ui_input_pending(void);    /* input is waiting to be read */
#define KEY_MOUSE_EV (KFUNC | KEY_MOUSE) /* ui_getkey: a mouse event, see ui_last_mouse */
const mouse_ev *ui_last_mouse(void);
char *hp_key_name(int k);          /* malloc'd "C-x", "M-<", "RET" ... */
int key_parse_seq(const char *spec, int *keys, int max); /* returns count or -1 */

/* ---- commands & bindings --------------------------------------------- */
#define VM_MAIL 1
#define VM_CAL 2
#define VM_ALL 3

typedef struct {
    const char *name;
    void (*fn)(void);
    int views;
    const char *doc;
} command_t;

extern const command_t mail_commands[];
extern const size_t n_mail_commands;
extern const command_t cal_commands[];
extern const size_t n_cal_commands;
extern const command_t global_commands[];
extern const size_t n_global_commands;

const command_t *command_find(const char *name);
void bindings_init(void);
void ui_dispatch_key(int key);
/* prefix argument for the running command (C-u), 1 if none */
extern int ui_prefix_arg;
extern int ui_prefix_given;

/* ---- echo area / minibuffer ------------------------------------------ */
void ui_message(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void ui_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* show a message and update the screen immediately (before blocking) */
void ui_busy(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* a progress bar in the echo line behind the current ui_busy text;
 * total 0 removes it. Redraws at most every 50 ms. */
void ui_progress(size_t done, size_t total);

/* completion callback: fill cands for input; *replace_from is the byte
 * offset in input that a chosen candidate replaces (default 0) */
typedef void (*completer_fn)(const char *input, strlist *cands, size_t *replace_from);

enum { HIST_GENERIC = 0, HIST_FOLDER, HIST_SEARCH, HIST_ADDR, HIST_COMMAND, HIST_FILE,
       HIST_EVENT, HIST__COUNT };

/* read a line in the minibuffer; NULL if cancelled with C-g */
char *ui_read(const char *prompt, const char *initial, completer_fn comp, int hist);
char *ui_read_password(const char *prompt);
int ui_yes_no(const char *prompt);           /* 1 yes, 0 no / cancel */
/* single key choice: returns the chosen character from choices or 0 */
int ui_choice(const char *prompt, const char *choices);

void complete_folder(const char *in, strlist *c, size_t *rf);
void complete_address(const char *in, strlist *c, size_t *rf);
void complete_file(const char *in, strlist *c, size_t *rf);
void complete_command(const char *in, strlist *c, size_t *rf);

/* Emacs line editing (C-a C-e C-b C-f M-b M-f DEL C-d C-k C-u C-w M-d
 * C-y, inserting text) of b at byte *cur; 1 if k was handled */
int ui_edit_key(strbuf *b, size_t *cur, int k);

/* ---- overlays -------------------------------------------------------- */
/* break text into lines of at most w columns */
void ui_wrap_text(const char *text, int w, strlist *out);
/* scrollable text viewer */
void ui_pager(const char *title, const char *text);
/* list menu; returns selected index or -1. If keys is non-NULL, pressing
 * one of those characters returns the index with *key set */
long ui_menu(const char *title, char **items, size_t n, long sel, const char *keys,
             int *key);

/* ---- lifecycle ------------------------------------------------------- */
void ui_init(void);
void ui_mouse_reconfigure(void); /* after a configuration change */
void ui_end(void);
void ui_suspend(void);
void ui_resume(void);
void ui_redraw(void);        /* draw everything */
void ui_draw_base(void);     /* draw the screen under an overlay, no refresh */
void ui_main_loop(void);
/* run an external command on the terminal (editor, viewer) */
int ui_run_external(const char *cmd);
int ui_edit_file(const char *path);
void ui_force_full_redraw(void);
/* register a sixel image to be drawn at screen position after refresh */
void ui_image_add(int y, int x, const char *data, size_t len, int rows, int cols);
/* key hints shown in the echo area when it is empty */
const char *const *mail_hints(void);
const char *const *cal_hints(void);
/* replace the echo area hints (NULL restores the view's own) */
void ui_set_hints(const char *const *kv);

#endif
