/* app.h - global application state shared by the UI modules */
#ifndef HOOPOE_APP_H
#define HOOPOE_APP_H

#include <time.h>
#include "util.h"
#include "conf.h"
#include "imap.h"
#include "mime.h"
#include "cal.h"
#include "search.h"
#include "crypto.h"

enum { VIEW_MAIL = 0, VIEW_CAL };
enum { FOCUS_SIDEBAR = 0, FOCUS_LIST, FOCUS_BODY };
enum { CALV_MONTH = 0, CALV_WEEK, CALV_DAY, CALV_AGENDA };

/* line styles in the message body pane */
enum { BL_TEXT = 0, BL_HDR, BL_SUBJECT, BL_QUOTE, BL_SIG, BL_ATTACH, BL_INVITE,
       BL_INVITE_TITLE, BL_IMAGE, BL_RULE, BL_NOTE, BL_CRYPTO_OK, BL_CRYPTO_BAD,
       BL_CRYPTO_WARN, BL_CRYPTO_INFO, BL_CRYPTO_SIGNED, BL_BLANK, BL_INVITE_ACTION };

typedef struct {
    char *text;
    short style;
    short qlevel;   /* quote depth for BL_QUOTE, iTIP method for BL_INVITE_TITLE */
    short cont;     /* continuation of the previous (wrapped) line */
    int image;      /* index into body images for BL_IMAGE, else -1 */
    int image_row;  /* row inside the image block */
    int hdr_len;    /* BL_HDR: bytes of "Name:" part */
    long off;       /* byte offset of text in the message text, -1 if none */
} bline;

typedef struct {
    mime_part *part;
    char *sixel;    /* encoded sixel data for the current width */
    size_t sixlen;
    int cols, rows; /* size in character cells */
    int failed;
    int xoff;       /* column offset inside the text */
    struct sixel_img *dec; /* decoded for cropping, made on demand */
    int dec_failed;
    char *crop;     /* the last cropped part shown: cell rows crop_top.. */
    size_t croplen;
    int crop_top, crop_n;
} bimage;

/* an image source of a message: an embedded part (cid:), a data: url
 * or a fetched remote image, with its sixel encoding for some size */
typedef struct {
    char *src;
    mime_part *part;     /* cid: */
    unsigned char *data; /* decoded / fetched */
    size_t len;
    char *sixel;
    size_t sixlen;
    int enc_w, enc_h;    /* pixel box the encoding was made for */
    int cols, rows;
    int failed;
    int used;            /* placed in the text by the last rendering */
} bsrc;

/* a fetched and parsed message */
typedef struct {
    unsigned uid;
    int folder;            /* index into A->folders */
    mime_msg *mm;          /* the message as received (headers, source) */
    mime_msg *inner;       /* decrypted / signed content, or NULL */
    crypto_result crypto;  /* encryption / signature status */
    int inline_done;       /* inline PGP looked at (once, not per rendering) */
    int inline_force;      /* the user asked to decrypt a mixed inline block */
    int inline_block;      /* the text has an inline PGP block */
    char *inline_text;     /* body text after inline PGP processing, or NULL */
    char *crypto_base;     /* crypto.status before inline processing */
    unsigned crypto_base_flags;
    char *text;            /* rendered body text (unwrapped) */
    int html;              /* html preferred when rendering */
    int from_html;         /* text was rendered from an html part */
    int render_w;          /* width the html was rendered for */
    mime_link *links;      /* links in text, sorted by position */
    size_t nlinks;
    mime_style *styles;    /* bold, headings, ... of rendered html */
    size_t nstyles;
    mime_image *imgs;      /* images placed in text (ids index srcs) */
    size_t nimgs;
    bsrc *srcs;
    size_t nsrcs;
    strlist remote;        /* remote images not shown */
    int remote_ok;         /* the user asked to load remote images */
    mime_part **att;
    size_t natt;
    char *cal_ics;         /* calendar part text if any */
    cal_event *cal_ev;     /* parsed invitation */
    int cal_method;        /* ITIP_* */
    unsigned long stamp;   /* LRU stamp */
} msgbody;

struct app {
    config_t cfg;          /* effective config (local + remote) */
    config_t local_cfg;
    settings_t s;
    char *config_path;
    char *remote_text;     /* last remote config text */

    imap_t *imap;
    imap_folder *folders;
    size_t nfolders;
    int cur_folder;        /* -1 when showing cross-folder search results */

    /* message list */
    imap_msg *msgs;
    int *msg_folder;       /* per message folder (search results), else NULL */
    size_t nmsgs;
    size_t *order;         /* visible messages, indices into msgs */
    size_t norder;
    long sel, top;
    char *search_str;      /* active server search or NULL */
    strlist search_terms;  /* words to highlight */
    int search_return;     /* folder to return to after search */
    char *quickfilter;     /* local filter (C-s) or NULL */

    /* body pane */
    msgbody *body;         /* currently displayed message (owned by cache) */
    msgbody **cache;
    size_t ncache;
    unsigned long stamp;
    bline *lines;
    size_t nlines;
    int lines_width;
    long btop;
    bimage *images;
    size_t nimages;
    int body_wanted;       /* selection changed: load when idle */
    int full_headers;
    int raw_view;
    int show_html;         /* -1 settings default, 0 plain, 1 html */

    int view;              /* VIEW_* */
    int focus;             /* FOCUS_* */
    int zoom;              /* body pane maximised */
    int sidebar;
    long side_sel;

    /* calendar */
    calstore cal;
    time_t cal_sel;        /* selected day (local midnight) */
    int cal_view;          /* CALV_* */
    long cal_ev_sel;       /* selected event among the selected day's */
    int cal_loaded;

    strlist addrbook;      /* addresses seen, for completion */
    strlist me;            /* my addresses (email + aliases) */

    time_t last_check;
    int sixel_ok;
    int cell_w, cell_h;
    int quit;
    int dirty;             /* full redraw needed */
};

extern struct app *A;

/* ---- main.c ---------------------------------------------------------- */
int app_connect(void);                    /* (re)connect IMAP */
int app_load_folders(void);
void app_initial_load(const char *start_folder); /* after connect: folders, first folder */
int app_can_connect_silently(void);       /* connecting would not prompt */
int remote_config_fetch(char **text);     /* 0 ok (text may be NULL if none) */
int remote_config_store(const char *text);
void app_apply_config(void);              /* rebuild settings from A->cfg */
void app_setup_calendars(void);
int is_me(const char *email);
void addrbook_add_list(const char *addrs);

/* ---- ui_mail.c ------------------------------------------------------- */
void mail_draw(int y, int x, int h, int w);
void mail_idle(void);
void mail_check_inbox(void);               /* refresh INBOX count when not shown */
int mail_push_active(void);                /* IMAP IDLE running */
int mail_open_folder(int idx);
void mail_reload(int keep_sel);
void mail_check_new(int quiet);
void mail_search(const char *query);      /* Gmail-style server search */
int folder_find(const char *name);        /* by display or raw name, -1 */
int folder_special(int special);          /* index of special folder, -1 */
imap_msg *mail_current(void);
msgbody *mail_current_body(void);         /* fetch synchronously if needed */
void mail_invalidate_body(void);
void mail_body_free(msgbody *b);

/* ---- ui_cal.c -------------------------------------------------------- */
void cal_draw(int y, int x, int h, int w);
void cal_ensure_loaded(int force);
void cal_goto_event(const cal_event *ev);
void cal_changed(void);                   /* calendar data modified */

/* ---- compose.c ------------------------------------------------------- */
enum { COMPOSE_NEW = 0, COMPOSE_REPLY, COMPOSE_REPLY_ALL, COMPOSE_FORWARD,
       COMPOSE_DRAFT };
void compose_start(int kind);
void compose_to(const char *to, const char *subject);
/* send a prepared message (also saves to Sent). Returns 0 on success. */
int send_message(compose_t *c, int ask);
void invite_respond(msgbody *b, int partstat);
void invite_apply(msgbody *b);            /* REPLY / CANCEL handling */
int event_send_invites(const char *ics, const cal_event *ev, const char *method);
char *my_from(void);                      /* "Name <email>" */

#endif
