/* ui_mail.c - the mail view: folder sidebar, message list, message pane */
#include "config.h"
#include "app.h"
#include "ui.h"
#include "sixel.h"
#include <curl/curl.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <curses.h>

#define CACHE_MAX 40

/* ======================================================================
 * folders
 * ====================================================================== */

int folder_find(const char *name)
{
    if (str_empty(name)) return -1;
    for (size_t i = 0; i < A->nfolders; i++)
        if (!strcmp(A->folders[i].display, name) || !strcmp(A->folders[i].name, name))
            return (int)i;
    for (size_t i = 0; i < A->nfolders; i++)
        if (str_ieq(A->folders[i].display, name) || str_ieq(A->folders[i].name, name))
            return (int)i;
    /* unique substring match */
    int found = -1;
    for (size_t i = 0; i < A->nfolders; i++) {
        if (str_istr(A->folders[i].display, name)) {
            if (found >= 0) return -1;
            found = (int)i;
        }
    }
    return found;
}

int folder_special(int special)
{
    const char *over = NULL;
    switch (special) {
    case FOLDER_SENT: over = A->s.sent_folder; break;
    case FOLDER_DRAFTS: over = A->s.drafts_folder; break;
    case FOLDER_TRASH: over = A->s.trash_folder; break;
    case FOLDER_ARCHIVE: over = cfg_get(&A->cfg, "folders", "archive"); break;
    default: break;
    }
    if (!str_empty(over)) {
        int i = folder_find(over);
        if (i >= 0) return i;
    }
    for (size_t i = 0; i < A->nfolders; i++)
        if (A->folders[i].special == special) return (int)i;
    return -1;
}

/* make sure the folder of message index mi is selected on the server */
static int select_for(size_t mi)
{
    int f = A->msg_folder ? A->msg_folder[mi] : A->cur_folder;
    if (f < 0 || (size_t)f >= A->nfolders || !A->imap) return -1;
    /* a search leaves folders open read-only (EXAMINE): re-SELECT those */
    if (imap_selected_rw(A->imap, A->folders[f].name)) return 0;
    unsigned ex;
    if (imap_select(A->imap, A->folders[f].name, 0, &ex) < 0) {
        ui_error("Cannot select %s: %s", A->folders[f].display, imap_error(A->imap));
        return -1;
    }
    return 0;
}

static int msg_folder_of(size_t mi)
{
    return A->msg_folder ? A->msg_folder[mi] : A->cur_folder;
}

/* ======================================================================
 * message list management
 * ====================================================================== */

static int sort_desc;

static int cmp_date(const void *a, const void *b)
{
    const imap_msg *x = &A->msgs[*(const size_t *)a], *y = &A->msgs[*(const size_t *)b];
    time_t dx = x->date, dy = y->date;
    int r = dx < dy ? -1 : dx > dy ? 1 : (x->uid < y->uid ? -1 : x->uid > y->uid ? 1 : 0);
    return sort_desc ? -r : r;
}

static int msg_matches_filter(const imap_msg *m, const char *f)
{
    return str_istr(m->subject, f) || str_istr(m->from, f) || str_istr(m->to, f) ||
           str_istr(m->cc, f);
}

static int list_free;       /* list scrolled by the wheel, selection may be off view */
static long list_sel_seen = -1;

/* the selected message and the first one shown, by identity, so a rebuild
 * of the order can find them again. A->order indexes into A->msgs, so this
 * has to be taken before A->msgs is changed (see mail_check_new). */
static struct {
    int valid;
    unsigned sel_uid, top_uid;
    int sel_folder, top_folder;
} anchor;

static void order_remember(void)
{
    memset(&anchor, 0, sizeof(anchor));
    anchor.valid = 1;
    if (A->sel >= 0 && (size_t)A->sel < A->norder && A->order[A->sel] < A->nmsgs) {
        anchor.sel_uid = A->msgs[A->order[A->sel]].uid;
        anchor.sel_folder = msg_folder_of(A->order[A->sel]);
    }
    if (A->top >= 0 && (size_t)A->top < A->norder && A->order[A->top] < A->nmsgs) {
        anchor.top_uid = A->msgs[A->order[A->top]].uid;
        anchor.top_folder = msg_folder_of(A->order[A->top]);
    }
}

static long order_find(unsigned uid, int folder)
{
    if (!uid) return -1;
    for (size_t i = 0; i < A->norder; i++) {
        size_t mi = A->order[i];
        if (A->msgs[mi].uid == uid && msg_folder_of(mi) == folder) return (long)i;
    }
    return -1;
}

/* rebuild A->order from msgs, keeping the selected message (and, while the
 * list is scrolled freely, the view) where they were if possible */
static void rebuild_order(void)
{
    if (!anchor.valid) order_remember();
    anchor.valid = 0;
    unsigned keep_uid = anchor.sel_uid;
    int keep_folder = anchor.sel_folder;
    free(A->order);
    A->order = xmalloc((A->nmsgs + 1) * sizeof(size_t));
    A->norder = 0;
    for (size_t i = 0; i < A->nmsgs; i++) {
        if (A->quickfilter && *A->quickfilter && !msg_matches_filter(&A->msgs[i], A->quickfilter))
            continue;
        A->order[A->norder++] = i;
    }
    sort_desc = A->s.sort_newest_first;
    qsort(A->order, A->norder, sizeof(size_t), cmp_date);
    long old_sel = A->sel;
    long found = order_find(keep_uid, keep_folder);
    A->sel = found >= 0 ? found : 0;
    if (A->sel >= (long)A->norder) A->sel = (long)A->norder - 1;
    if (A->sel < 0) A->sel = 0;
    if (list_free) {
        long t = order_find(anchor.top_uid, anchor.top_folder);
        if (t >= 0) A->top = t;
        /* the same message is still selected, only at another index (mail
         * arrived above it): no reason to jump to it */
        if (found >= 0 && list_sel_seen == old_sel) list_sel_seen = A->sel;
    }
}

imap_msg *mail_current(void)
{
    if (A->sel < 0 || (size_t)A->sel >= A->norder) return NULL;
    return &A->msgs[A->order[A->sel]];
}

static void clear_messages(void)
{
    imap_msgs_free(A->msgs, A->nmsgs);
    A->msgs = NULL;
    A->nmsgs = 0;
    free(A->msg_folder);
    A->msg_folder = NULL;
    free(A->order);
    A->order = NULL;
    A->norder = 0;
    A->sel = A->top = 0;
}

/* mouse text selection in the message pane: line index and column */
static struct {
    int active;
    long l0, l1;
    int c0, c1;
} tsel;

/* where the links of the message are on the laid out lines */
typedef struct {
    long line;
    size_t b0, b1; /* bytes of the line text */
    int link;      /* index into body->links */
} lspan;
static lspan *lspans;
static size_t nlspans;
static lspan *sspans; /* style spans; link holds the HS_* flags */
static size_t nsspans;
static long link_cur = -1; /* link focused from the keyboard */
static void open_link(int k);

static void lines_free(void)
{
    tsel.active = 0;
    free(lspans);
    lspans = NULL;
    nlspans = 0;
    free(sspans);
    sspans = NULL;
    nsspans = 0;
    link_cur = -1;
    for (size_t i = 0; i < A->nlines; i++) free(A->lines[i].text);
    free(A->lines);
    A->lines = NULL;
    A->nlines = 0;
    A->lines_width = 0;
    for (size_t i = 0; i < A->nimages; i++) {
        free(A->images[i].sixel);
        sixel_img_free(A->images[i].dec);
        free(A->images[i].crop);
    }
    free(A->images);
    A->images = NULL;
    A->nimages = 0;
}

void mail_invalidate_body(void)
{
    lines_free();
}

void mail_body_free(msgbody *b)
{
    if (!b) return;
    mime_free(b->inner);
    mime_free(b->mm);
    crypto_result_free(&b->crypto);
    free(b->inline_text);
    free(b->crypto_base);
    free(b->text);
    mime_links_free(b->links, b->nlinks);
    free(b->styles);
    free(b->imgs);
    for (size_t i = 0; i < b->nsrcs; i++) {
        free(b->srcs[i].src);
        free(b->srcs[i].data);
        free(b->srcs[i].sixel);
    }
    free(b->srcs);
    sl_free(&b->remote);
    free(b->att);
    free(b->cal_ics);
    cal_event_free(b->cal_ev);
    free(b);
}

static void cache_clear(void)
{
    for (size_t i = 0; i < A->ncache; i++) mail_body_free(A->cache[i]);
    free(A->cache);
    A->cache = NULL;
    A->ncache = 0;
    A->body = NULL;
    lines_free();
}

static void selection_changed(void)
{
    A->btop = 0;
    lines_free();
    A->body = NULL;
    imap_msg *m = mail_current();
    if (!m) return;
    int f = msg_folder_of(A->order[A->sel]);
    for (size_t i = 0; i < A->ncache; i++)
        if (A->cache[i]->uid == m->uid && A->cache[i]->folder == f) {
            A->body = A->cache[i];
            A->body->stamp = ++A->stamp;
            return;
        }
    A->body_wanted = 1;
}

static void collect_addresses(void)
{
    size_t start = A->nmsgs > 500 ? A->nmsgs - 500 : 0;
    for (size_t i = start; i < A->nmsgs; i++) {
        addrbook_add_list(A->msgs[i].from);
        addrbook_add_list(A->msgs[i].to);
        addrbook_add_list(A->msgs[i].cc);
    }
}

static void hdr_progress(void *ud, size_t done)
{
    ui_progress(done, *(size_t *)ud);
}

/* imap_fetch_headers with a progress bar of `total` messages */
static int fetch_headers_progress(const char *set, size_t total, imap_msg **out, size_t *n)
{
    imap_set_progress(A->imap, hdr_progress, &total);
    int r = imap_fetch_headers(A->imap, set, out, n);
    imap_set_progress(A->imap, NULL, NULL);
    ui_progress(0, 0);
    return r;
}

static int fetch_folder_headers(int idx, imap_msg **out, size_t *n)
{
    unsigned exists = 0;
    if (imap_select(A->imap, A->folders[idx].name, 0, &exists) < 0) {
        ui_error("Cannot open %s: %s", A->folders[idx].display, imap_error(A->imap));
        return -1;
    }
    /* loaded from scratch now: changes up to here are covered */
    imap_take_changed(A->imap);
    *out = NULL;
    *n = 0;
    if (exists == 0) return 0;
    char *set = NULL;
    if (A->s.max_messages > 0 && exists > (unsigned)A->s.max_messages) {
        unsigned *uids = NULL;
        size_t nu = 0;
        if (imap_search(A->imap, "ALL", &uids, &nu) == 0 && nu > (size_t)A->s.max_messages) {
            set = imap_uidset(uids + nu - (size_t)A->s.max_messages, (size_t)A->s.max_messages);
        }
        free(uids);
    }
    size_t total = set ? (size_t)A->s.max_messages : exists;
    int r = fetch_headers_progress(set ? set : "1:*", total, out, n);
    free(set);
    if (r < 0) ui_error("Fetching headers failed: %s", imap_error(A->imap));
    return r;
}

static void update_folder_counts(int idx)
{
    if (idx < 0 || (size_t)idx >= A->nfolders || A->cur_folder != idx) return;
    if (A->search_str) return; /* the list holds search results, not the folder */
    int unseen = 0;
    for (size_t i = 0; i < A->nmsgs; i++)
        if (!(A->msgs[i].flags & MF_SEEN)) unseen++;
    A->folders[idx].unseen = unseen;
    A->folders[idx].total = (int)A->nmsgs;
}

int mail_open_folder(int idx)
{
    if (idx < 0 || (size_t)idx >= A->nfolders) return -1;
    if (!A->imap && app_connect() < 0) return -1;
    if (A->folders[idx].noselect) {
        ui_error("%s cannot hold messages", A->folders[idx].display);
        return -1;
    }
    ui_busy("Opening %s…", A->folders[idx].display);
    imap_msg *msgs;
    size_t n;
    if (fetch_folder_headers(idx, &msgs, &n) < 0) return -1;
    clear_messages();
    cache_clear();
    free(A->search_str);
    A->search_str = NULL;
    sl_free(&A->search_terms);
    free(A->quickfilter);
    A->quickfilter = NULL;
    A->msgs = msgs;
    A->nmsgs = n;
    A->cur_folder = idx;
    A->side_sel = idx;
    rebuild_order();
    A->sel = 0;
    A->top = 0;
    update_folder_counts(idx);
    collect_addresses();
    selection_changed();
    ui_message("%s: %zu messages, %d unread", A->folders[idx].display, n,
               A->folders[idx].unseen);
    return 0;
}

static void do_search(const char *query);

void mail_reload(int keep_sel)
{
    if (A->search_str) { /* refresh the results, not the whole folder */
        char *q = xstrdup(A->search_str);
        do_search(q);
        free(q);
        return;
    }
    if (A->cur_folder < 0) return;
    unsigned keep = keep_sel && mail_current() ? mail_current()->uid : 0;
    int f = A->cur_folder;
    imap_msg *msgs;
    size_t n;
    if (fetch_folder_headers(f, &msgs, &n) < 0) return;
    clear_messages();
    A->msgs = msgs;
    A->nmsgs = n;
    rebuild_order();
    if (keep)
        for (size_t i = 0; i < A->norder; i++)
            if (A->msgs[A->order[i]].uid == keep) A->sel = (long)i;
    update_folder_counts(f);
    selection_changed();
}

static void flags_cb(unsigned uid, unsigned flags, void *ud)
{
    (void)ud;
    for (size_t i = 0; i < A->nmsgs; i++)
        if (A->msgs[i].uid == uid) {
            A->msgs[i].flags = flags;
            return;
        }
}

static void notify_new(size_t n, const imap_msg *last, int fidx);

void mail_check_new(int quiet)
{
    if (!A->imap) {
        /* not connected (e.g. started offline): retry in the background as
         * long as that needs no password prompt */
        if (quiet && !app_can_connect_silently()) return;
        if (app_connect() < 0) return;
        app_initial_load(NULL);
        return;
    }
    if (A->search_str && !quiet) { /* explicit refresh: run the search again */
        mail_reload(1);
        return;
    }
    if (A->cur_folder < 0 || A->search_str) { /* search results: just keep alive */
        int ch;
        imap_noop(A->imap, &ch);
        return;
    }
    const char *sel = imap_selected(A->imap);
    if (!sel || strcmp(sel, A->folders[A->cur_folder].name) != 0) {
        unsigned ex;
        if (imap_select(A->imap, A->folders[A->cur_folder].name, 0, &ex) < 0) return;
    }
    if (!quiet) ui_busy("Checking for new mail…");
    int changed = 0;
    if (imap_noop(A->imap, &changed) < 0) {
        if (!quiet) ui_error("Connection problem: %s", imap_error(A->imap));
        return;
    }
    if (!changed && quiet) return;
    if (changed == 2) {
        /* UIDVALIDITY changed: every UID we hold may now name another
         * message, so nothing known can be kept */
        logmsg("folder %s was reset by the server, reloading", A->folders[A->cur_folder].name);
        cache_clear();
        mail_reload(0);
        return;
    }
    unsigned maxuid = 0;
    for (size_t i = 0; i < A->nmsgs; i++)
        if (A->msgs[i].uid > maxuid) maxuid = A->msgs[i].uid;
    order_remember(); /* A->order is invalid once A->msgs changes below */
    /* drop expunged messages */
    unsigned *uids = NULL;
    size_t nu = 0;
    if (imap_search(A->imap, "ALL", &uids, &nu) == 0) {
        size_t w = 0;
        for (size_t i = 0; i < A->nmsgs; i++) {
            int found = 0;
            /* uids are ascending; binary search */
            size_t lo = 0, hi = nu;
            while (lo < hi) {
                size_t mid = (lo + hi) / 2;
                if (uids[mid] == A->msgs[i].uid) { found = 1; break; }
                if (uids[mid] < A->msgs[i].uid) lo = mid + 1;
                else hi = mid;
            }
            if (found) A->msgs[w++] = A->msgs[i];
            else imap_msg_free(&A->msgs[i]);
        }
        A->nmsgs = w;
    }
    free(uids);
    /* flags of known messages */
    if (A->nmsgs) imap_fetch_flags(A->imap, "1:*", flags_cb, NULL);
    /* new messages */
    char *set = xasprintf("%u:*", maxuid + 1);
    imap_msg *nm = NULL;
    size_t nn = 0;
    size_t newcount = 0;
    if (imap_fetch_headers(A->imap, set, &nm, &nn) == 0) {
        A->msgs = xrealloc(A->msgs, (A->nmsgs + nn + 1) * sizeof(imap_msg));
        for (size_t i = 0; i < nn; i++) {
            if (nm[i].uid <= maxuid) {
                imap_msg_free(&nm[i]);
                continue;
            }
            A->msgs[A->nmsgs++] = nm[i];
            if (!(nm[i].flags & MF_SEEN)) newcount++;
            addrbook_add_list(nm[i].from);
        }
        free(nm);
    }
    free(set);
    rebuild_order();
    update_folder_counts(A->cur_folder);
    if (newcount) {
        ui_message("%zu new message%s", newcount, newcount == 1 ? "" : "s");
        beep();
        notify_new(newcount, A->nmsgs ? &A->msgs[A->nmsgs - 1] : NULL, A->cur_folder);
    } else if (!quiet) {
        ui_message("No new mail");
    }
    /* the selected message may have gone: the pane must not keep showing
     * it while the highlight is on another one */
    imap_msg *cm = mail_current();
    if (!A->body || !cm || A->body->uid != cm->uid ||
        A->body->folder != msg_folder_of(A->order[A->sel]))
        selection_changed();
}

/* IDLE and NOOP only watch the open folder: while another folder (or a
 * search) is shown, ask the server about INBOX now and then so that its
 * unread count stays current and new mail there is announced */
void mail_check_inbox(void)
{
    if (!A->imap) return;
    int f = folder_special(FOLDER_INBOX);
    if (f < 0 || f == A->cur_folder || A->folders[f].noselect) return;
    int before = A->folders[f].unseen;
    if (imap_status(A->imap, &A->folders[f]) < 0) return;
    int after = A->folders[f].unseen;
    if (before >= 0 && after > before) {
        int n = after - before;
        ui_message("%d new message%s in %s", n, n == 1 ? "" : "s", A->folders[f].display);
        beep();
        notify_new((size_t)n, NULL, f);
    }
}

/* ======================================================================
 * message bodies
 * ====================================================================== */

static int body_w_hint; /* text width of the message pane at the last layout */

typedef struct { const char *cid; mime_part *found; } cid_find;

static int cid_cb(mime_part *p, void *ud)
{
    cid_find *f = ud;
    const char *id = mime_part_header(p, "Content-ID");
    if (!id) return 0;
    while (*id == ' ' || *id == '<') id++;
    size_t il = strcspn(id, "> \r\n");
    if (il == strlen(f->cid) && !strncmp(id, f->cid, il)) {
        f->found = p;
        return 1;
    }
    return 0;
}

/* the html renderer asks for every <img>: find (and encode) the picture;
 * embedded and data: pictures are shown, remote ones only once fetched */
static int body_image_cb(void *ud, const char *src, int wattr, int hattr, int maxcols,
                         int *cols, int *rows)
{
    msgbody *b = ud;
    if (!A->sixel_ok || A->cell_w <= 0 || A->cell_h <= 0 || maxcols < 4) return -1;
    size_t i;
    for (i = 0; i < b->nsrcs; i++)
        if (!strcmp(b->srcs[i].src, src)) break;
    if (i == b->nsrcs) {
        bsrc e;
        memset(&e, 0, sizeof(e));
        if (!strncasecmp(src, "cid:", 4)) {
            cid_find f = {src + 4, NULL};
            mime_msg *content = b->inner ? b->inner : b->mm;
            mime_walk(content->root, cid_cb, &f);
            if (!f.found) return -1;
            e.part = f.found;
        } else if (!strncasecmp(src, "data:image/", 11)) {
            const char *c = strstr(src, ";base64,");
            if (!c) return -1;
            e.data = base64_decode(c + 8, strlen(c + 8), &e.len);
            if (!e.data) return -1;
        } else {
            return -1; /* remote: only after load-remote-images */
        }
        e.src = xstrdup(src);
        b->srcs = xrealloc(b->srcs, (b->nsrcs + 1) * sizeof(bsrc));
        b->srcs[b->nsrcs++] = e;
    }
    bsrc *e = &b->srcs[i];
    if (e->failed) return -1;
    if (!e->data && e->part) e->data = mime_part_decode(e->part, &e->len);
    if (!e->data || !e->len) {
        e->failed = 1;
        return -1;
    }
    int maxrows = HP_MAX(4, HP_MIN(LINES * 2 / 3, 40));
    int mw = maxcols * A->cell_w, mh = maxrows * A->cell_h;
    /* not larger than the sender meant it to be */
    if (wattr > 0 && wattr < mw) mw = wattr;
    if (hattr > 0 && hattr < mh) mh = hattr;
    if (!e->sixel || e->enc_w != mw || e->enc_h != mh) {
        free(e->sixel);
        int pw = 0, ph = 0;
        e->sixel = sixel_encode(e->data, e->len, mw, mh, &e->sixlen, &pw, &ph);
        if (!e->sixel) {
            e->failed = 1;
            return -1;
        }
        e->enc_w = mw;
        e->enc_h = mh;
        e->cols = (pw + A->cell_w - 1) / A->cell_w;
        e->rows = (ph + A->cell_h - 1) / A->cell_h;
    }
    e->used = 1;
    *cols = e->cols;
    *rows = e->rows;
    return (int)i;
}


/* (re)render the message text for width w, with its links and images */
static void body_render(msgbody *b, int w)
{
    mime_msg *content = b->inner ? b->inner : b->mm;
    free(b->text);
    mime_links_free(b->links, b->nlinks);
    free(b->styles);
    free(b->imgs);
    sl_free(&b->remote);
    for (size_t i = 0; i < b->nsrcs; i++) b->srcs[i].used = 0;
    int rw = A->s.html_width > 0 && w > A->s.html_width ? A->s.html_width : w;
    mime_render_info ri;
    memset(&ri, 0, sizeof(ri));
    ri.image_cb = body_image_cb;
    ri.image_ud = b;
    b->text = mime_render_body_ex(content, b->html, A->s.html_command, rw, &ri);
    b->links = ri.links;
    b->nlinks = ri.nlinks;
    b->styles = ri.styles;
    b->nstyles = ri.nstyles;
    b->imgs = ri.images;
    b->nimgs = ri.nimages;
    b->remote = ri.remote;
    b->from_html = ri.is_html;
    b->render_w = w;
    mime_part *bp = mime_body_part(content, b->html);
    if (bp && bp->type && !strcmp(bp->type, "text/plain") && !b->inline_done) {
        /* once per message: a re-render (resize) must not decrypt again
         * (passphrase prompt) or repeat the status lines */
        b->inline_done = 1;
        char *raw = mime_part_text(bp);
        if (raw && strstr(raw, "-----BEGIN PGP")) {
            b->inline_block = 1;
            free(b->crypto_base);
            b->crypto_base = b->crypto.status ? xstrdup(b->crypto.status) : NULL;
            b->crypto_base_flags = b->crypto.flags;
            b->inline_text = crypto_inline(raw, &b->crypto, b->inline_force);
        }
        free(raw);
    }
    if (bp && bp->type && !strcmp(bp->type, "text/plain") && b->inline_text) {
        {
            const char *dec = b->inline_text;
            char *san = utf8_sanitize(dec, strlen(dec));
            free(b->text);
            b->text = mime_expand_tabs(san);
            free(san);
            /* keep the further inline parts (list footer, ...) */
            char *extra = mime_render_extras(content, bp, b->html);
            if (extra) {
                char *t = xasprintf("%s\n\n%s", b->text, extra);
                free(b->text);
                b->text = t;
                free(extra);
            }
            mime_links_free(b->links, b->nlinks);
            b->links = NULL;
            b->nlinks = 0;
            free(b->styles);
            b->styles = NULL;
            b->nstyles = 0;
            free(b->imgs);
            b->imgs = NULL;
            b->nimgs = 0;
            mime_text_links(b->text, &b->links, &b->nlinks);
        }
    }
}

static msgbody *load_body(size_t mi)
{
    imap_msg *m = &A->msgs[mi];
    if (!A->imap && app_connect() < 0) return NULL;
    if (select_for(mi) < 0) return NULL;
    char *raw = NULL;
    size_t len = 0;
    if (imap_fetch_message(A->imap, m->uid, &raw, &len) < 0) {
        ui_error("Cannot fetch message: %s", imap_error(A->imap));
        return NULL;
    }
    msgbody *b = xcalloc(1, sizeof(*b));
    b->uid = m->uid;
    b->folder = msg_folder_of(mi);
    b->mm = mime_parse(raw, len);
    free(raw);
    int html = A->show_html >= 0 ? A->show_html : A->s.prefer_html;
    b->html = html;
    /* decrypt / verify; the inner message replaces the body content */
    b->inner = crypto_process(b->mm, &b->crypto);
    mime_msg *content = b->inner ? b->inner : b->mm;
    body_render(b, body_w_hint > 20 ? body_w_hint : HP_MAX(40, COLS - 4));
    mime_part *bp = mime_body_part(content, html);
    b->natt = mime_attachments(content, bp, &b->att);
    /* a terminal pinentry may have drawn over the screen */
    if (b->crypto.flags & (CR_ENCRYPTED | CR_SIGNED)) ui_force_full_redraw();
    mime_part *cp = mime_calendar_part(content);
    if (cp) {
        b->cal_ics = mime_part_text(cp);
        b->cal_ev = cal_event_parse(b->cal_ics);
        b->cal_method = itip_method(b->cal_ics);
    }
    /* mark as read */
    if (A->s.mark_read && !(m->flags & MF_SEEN)) {
        char set[32];
        snprintf(set, sizeof(set), "%u", m->uid);
        if (imap_store_flags(A->imap, set, MF_SEEN, 1) == 0) {
            m->flags |= MF_SEEN;
            int f = msg_folder_of(mi);
            if (f >= 0 && A->folders[f].unseen > 0) A->folders[f].unseen--;
        }
    }
    /* cache with LRU eviction */
    if (A->ncache >= CACHE_MAX) {
        size_t old = 0;
        for (size_t i = 1; i < A->ncache; i++)
            if (A->cache[i]->stamp < A->cache[old]->stamp) old = i;
        if (A->cache[old] == A->body) A->body = NULL;
        mail_body_free(A->cache[old]);
        A->cache[old] = A->cache[--A->ncache];
    }
    A->cache = xrealloc(A->cache, (A->ncache + 1) * sizeof(msgbody *));
    A->cache[A->ncache++] = b;
    b->stamp = ++A->stamp;
    return b;
}

msgbody *mail_current_body(void)
{
    imap_msg *m = mail_current();
    if (!m) return NULL;
    int f = msg_folder_of(A->order[A->sel]);
    if (A->body && A->body->uid == m->uid && A->body->folder == f) return A->body;
    for (size_t i = 0; i < A->ncache; i++)
        if (A->cache[i]->uid == m->uid && A->cache[i]->folder == f) {
            A->body = A->cache[i];
            lines_free();
            return A->body;
        }
    ui_busy("Fetching message…");
    lines_free();
    A->body = load_body(A->order[A->sel]);
    A->body_wanted = 0;
    if (A->body) ui_message("%s", "");
    return A->body;
}

/* Called whenever the user has been inactive for a moment (main loop
 * timeout). Loads a pending message body, then keeps the connection in IMAP
 * IDLE on the current folder so new mail shows up immediately. Any command
 * the user triggers ends the IDLE automatically inside the IMAP layer. */
static time_t idle_retry_after;

void mail_idle(void)
{
    if (A->body_wanted && A->view == VIEW_MAIL) {
        A->body_wanted = 0;
        mail_current_body();
        return;
    }
    if (!A->imap || !A->s.idle || A->cur_folder < 0 || A->search_str) return;
    if (!imap_has_cap(A->imap, "IDLE")) return;
    time_t now = time(NULL);
    if (imap_idling(A->imap)) {
        int changed = 0;
        if (imap_idle_poll(A->imap, &changed) < 0) {
            logmsg("idle: connection lost, reconnecting");
            mail_check_new(1); /* reconnects and resynchronises */
            return;
        }
        if (changed) {
            mail_check_new(1); /* ends IDLE, syncs; IDLE resumes next tick */
            return;
        }
        /* RFC 2177: re-issue IDLE at least every 29 minutes */
        if (now - imap_idle_since(A->imap) > 25 * 60) imap_idle_done(A->imap);
        return;
    }
    if (now < idle_retry_after) return;
    const char *sel = imap_selected(A->imap);
    if (!sel || strcmp(sel, A->folders[A->cur_folder].name) != 0) {
        unsigned ex;
        if (imap_select(A->imap, A->folders[A->cur_folder].name, 0, &ex) < 0) {
            idle_retry_after = now + 60;
            return;
        }
    }
    if (imap_idle_start(A->imap) < 0) {
        logmsg("idle: %s", imap_error(A->imap));
        idle_retry_after = now + 60;
    }
}

int mail_push_active(void)
{
    return A->imap && imap_idling(A->imap);
}

static void notify_new(size_t n, const imap_msg *last, int fidx)
{
    if (str_empty(A->s.notify_command) || !n) return;
    char cnt[32];
    snprintf(cnt, sizeof(cnt), "%zu", n);
    const char *folder = fidx >= 0 ? A->folders[fidx].display : "";
    char *summary = n == 1 && last
                        ? xasprintf("%s: %s", last->from_name ? last->from_name : "?",
                                    last->subject ? last->subject : "")
                        : xasprintf("%zu new messages in %s", n, folder);
    char *qs = shell_quote(summary), *qf = shell_quote(folder);
    /* placeholders are substituted shell-quoted; strip quotes the user
     * may have put around them */
    char *c1 = str_subst(A->s.notify_command, "'%s'", "%s");
    char *c2 = str_subst(c1, "\"%s\"", "%s");
    char *c3 = str_subst(c2, "%s", qs);
    char *c4 = str_subst(c3, "%f", qf);
    char *c5 = str_subst(c4, "%n", cnt);
    char *cmd = xasprintf("(%s) >/dev/null 2>&1 &", c5);
    if (system(cmd) != 0) logmsg("notify_command failed");
    free(summary); free(qs); free(qf); free(c1); free(c2); free(c3); free(c4); free(c5); free(cmd);
}

static void drop_body_from_cache(unsigned uid, int folder)
{
    for (size_t i = 0; i < A->ncache; i++)
        if (A->cache[i]->uid == uid && A->cache[i]->folder == folder) {
            if (A->cache[i] == A->body) {
                A->body = NULL;
                lines_free();
            }
            mail_body_free(A->cache[i]);
            A->cache[i] = A->cache[--A->ncache];
            return;
        }
}

/* ======================================================================
 * body layout
 * ====================================================================== */

static void add_line(int style, const char *text, int qlevel, int hdr_len)
{
    A->lines = xrealloc(A->lines, (A->nlines + 1) * sizeof(bline));
    bline *l = &A->lines[A->nlines++];
    l->text = xstrdup(text);
    l->style = (short)style;
    l->qlevel = (short)qlevel;
    l->cont = 0;
    l->image = -1;
    l->image_row = 0;
    l->hdr_len = hdr_len;
    l->off = -1;
}

/* byte offset in the message text of the line handed to add_wrapped, or
 * -1; lets wrapped lines know where they came from (links) */
static long wrap_base = -1;

/* add text wrapped to width w; continuation lines are marked so that a
 * copied selection can join them again */
static void add_wrapped(int style, const char *text, int w, int qlevel)
{
    if (w < 10) w = 10;
    char *t = xstrdup(text);
    long base = wrap_base;
    /* expand tabs */
    if (strchr(t, '\t')) {
        base = -1;
        strbuf b;
        sb_init(&b);
        int col = 0;
        for (const char *p = t; *p;) {
            if (*p == '\t') {
                int n = 8 - col % 8;
                for (int i = 0; i < n; i++) sb_addc(&b, ' ');
                col += n;
                p++;
            } else {
                wchar_t wc;
                int l = u8_decode(p, &wc);
                sb_addn(&b, p, (size_t)l);
                col += u8_nwidth(p, (size_t)l);
                p += l;
            }
        }
        free(t);
        t = sb_steal(&b);
    }
    const char *l = t;
    if (!*l) {
        add_line(style, "", qlevel, 0);
        A->lines[A->nlines - 1].off = base;
    }
    int first = 1;
    while (*l) {
        int used;
        size_t fit = u8_fit(l, w, &used);
        if (l[fit]) {
            size_t sp = fit;
            while (sp > 0 && l[sp] != ' ') sp--;
            if (sp > fit / 3) fit = sp + 1;
        }
        if (fit == 0) {
            wchar_t wc;
            fit = (size_t)u8_decode(l, &wc);
        }
        char *seg = xstrndup(l, fit);
        add_line(style, seg, qlevel, 0);
        A->lines[A->nlines - 1].cont = (short)!first;
        if (base >= 0) A->lines[A->nlines - 1].off = base + (long)(l - t);
        first = 0;
        free(seg);
        l += fit;
    }
    free(t);
}

#define HDR_W 10 /* width of the header name column */

static void add_header(const char *name, const char *value, int w, int style)
{
    if (str_empty(value)) return;
    char *v = xstrdup(value);
    for (char *p = v; *p; p++)
        if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    char *line = xasprintf("%-*s%s", HDR_W, name, v);
    size_t start = A->nlines;
    add_wrapped(style, line, w, 0);
    A->lines[start].hdr_len = (int)strlen(name);
    for (size_t i = start + 1; i < A->nlines; i++) {
        /* indent continuation lines */
        char *ind = xasprintf("%*s%s", HDR_W, "", A->lines[i].text);
        free(A->lines[i].text);
        A->lines[i].text = ind;
    }
    free(line);
    free(v);
}

static char *human_size(size_t n)
{
    if (n < 1024) return xasprintf("%zu B", n);
    if (n < 1024 * 1024) return xasprintf("%.0f KB", n / 1024.0);
    return xasprintf("%.1f MB", n / (1024.0 * 1024.0));
}

static int quote_level(const char *s)
{
    int q = 0;
    while (*s == '>' || *s == ' ') {
        if (*s == '>') q++;
        else if (q == 0) break;
        s++;
    }
    return q;
}

/* pill label of a crypto status line style */
static const char *crypto_pill(int style, int *slot)
{
    switch (style) {
    case BL_CRYPTO_OK: *slot = C_PILL_OK; return "VERIFIED";
    case BL_CRYPTO_SIGNED: *slot = C_PILL_WARN; return "SIGNED";
    case BL_CRYPTO_WARN: *slot = C_PILL_WARN; return "UNVERIFIED";
    case BL_CRYPTO_BAD: *slot = C_PILL_BAD; return "FAILED";
    default: *slot = C_PILL_INFO; return "DECRYPTED";
    }
}

static const char *invite_pill(int method)
{
    switch (method) {
    case ITIP_REQUEST: return "INVITATION";
    case ITIP_REPLY: return "REPLY";
    case ITIP_CANCEL: return "CANCELLED";
    case ITIP_COUNTER: return "COUNTER";
    default: return "EVENT";
    }
}

static size_t remote_failed(const msgbody *b)
{
    size_t n = 0;
    for (size_t i = 0; i < b->remote.n; i++)
        for (size_t k = 0; k < b->nsrcs; k++)
            if (!strcmp(b->srcs[k].src, b->remote.v[i]) && b->srcs[k].failed) n++;
    return n;
}

static void layout_styles(void)
{
    msgbody *b = A->body;
    if (!b || !b->nstyles) return;
    size_t k0 = 0;
    for (size_t li = 0; li < A->nlines; li++) {
        const bline *l = &A->lines[li];
        if (l->off < 0) continue;
        size_t ls = (size_t)l->off, le = ls + strlen(l->text);
        /* styles are sorted by start; skip those that ended before */
        while (k0 < b->nstyles && b->styles[k0].end <= ls && b->styles[k0].start < ls) k0++;
        for (size_t k = k0; k < b->nstyles; k++) {
            const mime_style *st = &b->styles[k];
            if (st->start >= le) break;
            if (st->end <= ls) continue;
            size_t b0 = HP_MAX(st->start, ls) - ls, b1 = HP_MIN(st->end, le) - ls;
            if (b1 <= b0) continue;
            sspans = xrealloc(sspans, (nsspans + 1) * sizeof(lspan));
            sspans[nsspans++] = (lspan){(long)li, b0, b1, st->flags};
        }
    }
}

static void lspan_add(long li, size_t b0, size_t b1, int link)
{
    lspans = xrealloc(lspans, (nlspans + 1) * sizeof(lspan));
    lspans[nlspans++] = (lspan){li, b0, b1, link};
}

/* the meeting link on the invitation card: a link of the message, so
 * that TAB, the link menu and clicks reach it */
static void layout_join_link(msgbody *b)
{
    if (!b->cal_ev || !b->cal_ev->join_url) return;
    const char *url = b->cal_ev->join_url;
    int k = -1;
    for (size_t i = 0; i < b->nlinks && k < 0; i++)
        if (!strcmp(b->links[i].url, url) && b->links[i].start == SIZE_MAX) k = (int)i;
    if (k < 0) {
        int occ = 0;
        for (size_t i = 0; i < b->nlinks; i++)
            if (b->links[i].occ >= occ) occ = b->links[i].occ + 1;
        b->links = xrealloc(b->links, (b->nlinks + 1) * sizeof(mime_link));
        mime_link *l = &b->links[b->nlinks];
        l->url = xstrdup(url);
        l->label = xstrdup("Join the meeting");
        l->start = l->end = SIZE_MAX;
        l->occ = occ;
        k = (int)b->nlinks++;
    }
    for (size_t li = 0; li < A->nlines; li++) {
        const bline *l = &A->lines[li];
        if (l->style != BL_INVITE || l->cont || strncmp(l->text, "Join:", 5)) continue;
        const char *u = strstr(l->text, "https://");
        if (!u) continue;
        lspan_add((long)li, (size_t)(u - l->text), strlen(l->text), k);
        for (size_t c = li + 1; c < A->nlines && A->lines[c].cont; c++)
            lspan_add((long)c, 0, strlen(A->lines[c].text), k);
        break;
    }
}

static void layout_links(void)
{
    msgbody *b = A->body;
    layout_styles();
    if (b) layout_join_link(b);
    if (!b || !b->nlinks) return;
    for (size_t li = 0; li < A->nlines; li++) {
        const bline *l = &A->lines[li];
        if (l->off < 0) continue;
        size_t ls = (size_t)l->off, le = ls + strlen(l->text);
        for (size_t k = 0; k < b->nlinks; k++) {
            const mime_link *lk = &b->links[k];
            if (lk->start >= le) break;
            if (lk->end <= ls) continue;
            size_t b0 = HP_MAX(lk->start, ls) - ls, b1 = HP_MIN(lk->end, le) - ls;
            if (b1 <= b0) continue;
            lspans = xrealloc(lspans, (nlspans + 1) * sizeof(lspan));
            lspans[nlspans].line = (long)li;
            lspans[nlspans].b0 = b0;
            lspans[nlspans].b1 = b1;
            lspans[nlspans].link = (int)k;
            nlspans++;
        }
    }
}

/* letters and digits of s, lower case (ASCII), at most max */
static char *alnum_only(const char *s, size_t max)
{
    strbuf b;
    sb_init(&b);
    for (; *s && b.len < max; s++)
        if (isalnum((unsigned char)*s)) sb_addc(&b, (char)tolower((unsigned char)*s));
    return sb_steal(&b);
}

/* does the mail text already contain the event description? compares
 * the first substantial line, ignoring punctuation and spacing */
static int desc_in_text(const char *desc, const char *text)
{
    if (!text) return 0;
    for (const char *p = desc; *p;) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *line = xstrndup(p, n);
        char *a = alnum_only(line, 40);
        free(line);
        if (strlen(a) >= 12) {
            char *t = alnum_only(text, 1 << 20);
            int hit = strstr(t, a) != NULL;
            free(t);
            free(a);
            return hit;
        }
        free(a);
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

static void layout_body(int w)
{
    lines_free();
    A->lines_width = w;
    msgbody *b = A->body;
    imap_msg *m = mail_current();
    if (!b || !m) return;
    /* html is laid out by the renderer: render again for this width */
    if (b->from_html && b->render_w != w && !A->raw_view) body_render(b, w);
    mime_msg *mm = b->mm;

    if (A->raw_view) {
        char *raw = utf8_sanitize(mm->raw, mm->len);
        const char *p = raw;
        while (*p) {
            const char *e = strchr(p, '\n');
            size_t n = e ? (size_t)(e - p) : strlen(p);
            char *ln = xstrndup(p, n);
            add_wrapped(BL_TEXT, ln, w, 0);
            free(ln);
            if (!e) break;
            p = e + 1;
        }
        free(raw);
        return;
    }

    /* headers */
    if (A->full_headers) {
        for (size_t i = 0; i < mm->root->nhdr; i++) {
            char *dec = rfc2047_decode(mm->root->hdr[i].value);
            char *nm = xasprintf("%s:", mm->root->hdr[i].name);
            if (strlen(nm) >= HDR_W) {
                add_wrapped(BL_HDR, nm, w, 0);
                A->lines[A->nlines - 1].hdr_len = (int)strlen(nm);
                char *ind = xasprintf("%*s%s", HDR_W, "", dec ? dec : "");
                add_wrapped(BL_HDR, ind, w, 0);
                free(ind);
            } else {
                add_header(nm, dec, w, BL_HDR);
            }
            free(nm);
            free(dec);
        }
    } else {
        char *from = mime_header_decoded(mm, "From");
        char *to = mime_header_decoded(mm, "To");
        char *cc = mime_header_decoded(mm, "Cc");
        char *subj = mime_header_decoded(mm, "Subject");
        char *rt = mime_header_decoded(mm, "Reply-To");
        add_wrapped(BL_SUBJECT, str_empty(subj) ? "(no subject)" : subj, w, 0);
        add_line(BL_BLANK, "", 0, 0);
        add_header("From", from, w, BL_HDR);
        add_header("To", to, w, BL_HDR);
        add_header("Cc", cc, w, BL_HDR);
        if (!str_empty(rt) && strcmp(rt, from) != 0) add_header("Reply-To", rt, w, BL_HDR);
        char date[96] = "";
        if (m->date > 0) {
            struct tm tm;
            localtime_r(&m->date, &tm);
            strftime(date, sizeof(date), "%A, %d %B %Y, %H:%M", &tm);
        }
        add_header("Date", date, w, BL_HDR);
        if (A->msg_folder) add_header("Folder", A->folders[b->folder].display, w, BL_HDR);
        free(from); free(to); free(cc); free(subj); free(rt);
    }

    /* attachments, one per line (calendar data is shown as the card,
     * images shown inside the html text are not repeated; both stay in
     * the attachment menu) */
    int natt_shown = 0;
    for (size_t i = 0; i < b->natt; i++) {
        if (b->cal_ev && b->att[i]->type &&
            (!strcmp(b->att[i]->type, "text/calendar") || !strcmp(b->att[i]->type, "application/ics")))
            continue;
        int inline_shown = 0;
        for (size_t k = 0; k < b->nsrcs && !inline_shown; k++)
            inline_shown = b->srcs[k].part == b->att[i] && b->srcs[k].used && b->srcs[k].sixel;
        if (inline_shown) continue;
        char *hs = human_size(b->att[i]->body_len * 3 / 4);
        char *v = xasprintf("%s  %s", mime_part_name(b->att[i]), hs);
        add_header(natt_shown++ == 0 ? "Attached" : "", v, w, BL_ATTACH);
        free(v);
        free(hs);
    }

    /* encryption / signature status: "+ good", "~ partial", "? unknown",
     * "! failed", "* decrypted" */
    if (b->crypto.status) {
        add_line(BL_BLANK, "", 0, 0);
        const char *p = b->crypto.status;
        while (*p) {
            const char *e = strchr(p, '\n');
            size_t n = e ? (size_t)(e - p) : strlen(p);
            char *ln = xstrndup(p, n);
            int st = ln[0] == '+' ? BL_CRYPTO_OK : ln[0] == '!' ? BL_CRYPTO_BAD
                     : ln[0] == '?' ? BL_CRYPTO_WARN : ln[0] == '~' ? BL_CRYPTO_SIGNED
                     : BL_CRYPTO_INFO;
            const char *txt = ln;
            if (strchr("+!?~*", txt[0]) && txt[1] == ' ') txt += 2;
            add_wrapped(st, txt, w - 13, 0);
            free(ln);
            if (!e) break;
            p = e + 1;
        }
    }

    /* invitation card */
    if (b->cal_ev) {
        cal_event *e = b->cal_ev;
        if (A->cal.ncals && !A->cal_loaded) cal_ensure_loaded(0);
        add_line(BL_BLANK, "", 0, 0);
        add_line(BL_INVITE_TITLE, e->summary ? e->summary : "(untitled)", b->cal_method, 0);
        char *desc = cal_event_describe_brief(e);
        /* the event's own text only if the mail does not already say it
         * (Outlook repeats the mail, Google puts the real text there) */
        if (e->description) {
            int in_body = desc_in_text(e->description, b->text);
            if (!in_body) {
                char *full = cal_event_describe(e);
                free(desc);
                desc = full;
            }
        }
        /* skip the first line (summary) */
        const char *d = desc ? strchr(desc, '\n') : NULL;
        if (d) {
            d++;
            const char *p = d;
            int nl = 0;
            while (*p && nl < 24) {
                const char *e2 = strchr(p, '\n');
                size_t n = e2 ? (size_t)(e2 - p) : strlen(p);
                char *ln = xstrndup(p, n);
                add_wrapped(BL_INVITE, ln, w - 2, 0);
                free(ln);
                nl++;
                if (!e2) break;
                p = e2 + 1;
            }
            /* no empty line at the end of the card */
            while (A->nlines && A->lines[A->nlines - 1].style == BL_INVITE &&
                   !A->lines[A->nlines - 1].text[0]) {
                free(A->lines[A->nlines - 1].text);
                A->nlines--;
            }
        }
        free(desc);
        if (b->cal_method == ITIP_REQUEST || b->cal_method == ITIP_REPLY ||
            b->cal_method == ITIP_CANCEL) {
            add_line(BL_INVITE, "", 0, 0);
            add_line(BL_INVITE_ACTION, "", b->cal_method, 0);
        }
    }
    add_line(BL_RULE, "", 0, 0);

    /* remote pictures wait for the user */
    if (A->sixel_ok && b->remote.n) {
        const char *key = ui_key_for("load-remote-images");
        char *note = b->remote_ok
                         ? xasprintf("Remote images: %zu could not be loaded.", remote_failed(b))
                         : xasprintf("%zu remote image%s blocked: loading tells the sender "
                                     "that you opened this mail. Press %s to load.",
                                     b->remote.n, b->remote.n == 1 ? "" : "s",
                                     key ? key : "M-x load-remote-images");
        if (!b->remote_ok || remote_failed(b)) {
            add_wrapped(BL_NOTE, note, w, 0);
            add_line(BL_BLANK, "", 0, 0);
        }
        free(note);
    }

    /* body text */
    size_t start_body = A->nlines;
    int in_sig = 0;
    const char *p = b->text ? b->text : "";
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *ln = xstrndup(p, n);
        if (!strcmp(ln, "-- ") || !strcmp(ln, "--")) in_sig = 1;
        int q = quote_level(ln);
        wrap_base = (long)(p - b->text);
        add_wrapped(in_sig ? BL_SIG : q ? BL_QUOTE : BL_TEXT, ln, w, q);
        wrap_base = -1;
        free(ln);
        if (!e) break;
        p = e + 1;
    }

    /* pictures placed in the text by the html renderer */
    for (size_t k = 0; k < b->nimgs; k++) {
        const mime_image *mi = &b->imgs[k];
        if (mi->id < 0 || (size_t)mi->id >= b->nsrcs || !b->srcs[mi->id].sixel) continue;
        size_t li = start_body;
        while (li < A->nlines && A->lines[li].off != (long)mi->off) li++;
        if (li + (size_t)mi->rows > A->nlines) continue;
        bsrc *e = &b->srcs[mi->id];
        A->images = xrealloc(A->images, (A->nimages + 1) * sizeof(bimage));
        bimage *im = &A->images[A->nimages];
        memset(im, 0, sizeof(*im));
        im->part = e->part;
        im->sixel = xmalloc(e->sixlen + 1);
        memcpy(im->sixel, e->sixel, e->sixlen + 1);
        im->sixlen = e->sixlen;
        im->cols = mi->cols;
        im->rows = mi->rows;
        im->xoff = mi->x;
        for (int r = 0; r < mi->rows; r++) {
            bline *l = &A->lines[li + (size_t)r];
            l->style = BL_IMAGE;
            l->image = (int)A->nimages;
            l->image_row = r;
        }
        A->nimages++;
    }

    /* other pictures below the text */
    if (A->sixel_ok && b->natt) {
        for (size_t i = 0; i < b->natt; i++) {
            mime_part *ap = b->att[i];
            if (!str_istarts(ap->type, "image/")) continue;
            int inline_shown = 0;
            for (size_t k = 0; k < b->nsrcs && !inline_shown; k++)
                inline_shown = b->srcs[k].part == ap && b->srcs[k].used;
            if (inline_shown) continue;
            size_t dl;
            unsigned char *data = mime_part_decode(ap, &dl);
            int maxrows = HP_MAX(4, HP_MIN(LINES / 2, 30));
            size_t sl;
            int pw, ph;
            char *six = sixel_encode(data, dl, (w - 2) * A->cell_w, maxrows * A->cell_h, &sl,
                                     &pw, &ph);
            free(data);
            if (!six) continue;
            A->images = xrealloc(A->images, (A->nimages + 1) * sizeof(bimage));
            bimage *im = &A->images[A->nimages];
            memset(im, 0, sizeof(*im));
            im->part = ap;
            im->sixel = six;
            im->sixlen = sl;
            im->cols = (pw + A->cell_w - 1) / A->cell_w;
            im->rows = (ph + A->cell_h - 1) / A->cell_h;
            im->failed = 0;
            im->xoff = 0;
            add_line(BL_BLANK, "", 0, 0);
            add_line(BL_NOTE, mime_part_name(ap), 0, 0);
            for (int r = 0; r < im->rows; r++) {
                add_line(BL_IMAGE, "", 0, 0);
                A->lines[A->nlines - 1].image = (int)A->nimages;
                A->lines[A->nlines - 1].image_row = r;
            }
            A->nimages++;
        }
    }
    layout_links();
}

/* ======================================================================
 * geometry
 *
 * The mail view is one rounded frame. The folder pane, when shown, sits
 * left of a vertical divider; the main pane holds the message list over
 * the message, separated by a titled rule.
 * ====================================================================== */

typedef struct {
    int y, x, h, w;     /* the frame */
    int sw;             /* divider column offset from x (0: no sidebar) */
    int cx, cw;         /* main pane inner columns */
    int list_y, list_h; /* message list rows */
    int sep_y;          /* separator row, -1 when zoomed */
    int body_y, body_h; /* message rows */
    int tx, tw;         /* message text column and width */
} mlayout;

static mlayout L;
static int split_rows = -1;  /* list height set by dragging the separator */
static int side_cols = -1;   /* sidebar width set by dragging the divider */
static int side_transient;   /* sidebar opened on demand; hide after use */

static void compute_layout(int y, int x, int h, int w)
{
    memset(&L, 0, sizeof(L));
    L.y = y; L.x = x; L.h = h; L.w = w;
    if (A->sidebar && !A->zoom && w > 60) {
        L.sw = side_cols > 0 ? HP_MAX(12, HP_MIN(side_cols, w / 2))
                             : HP_MAX(12, HP_MIN(A->s.sidebar_width, w / 4));
    }
    L.cx = x + L.sw + 1;
    L.cw = w - L.sw - 2;
    int inner = h - 2;
    if (A->zoom) {
        L.sep_y = -1;
        L.body_y = y + 1;
        L.body_h = inner;
    } else {
        int lh = split_rows > 0 ? split_rows : (inner - 1) * A->s.list_percent / 100;
        if (lh > inner - 4) lh = inner - 4;
        if (lh < 2) lh = 2;
        L.list_y = y + 1;
        L.list_h = lh;
        L.sep_y = y + 1 + lh;
        L.body_y = L.sep_y + 1;
        L.body_h = inner - lh - 1;
    }
    L.tx = L.cx + 1;
    L.tw = L.cw - 2;
    body_w_hint = L.tw;
}

static void ensure_layout(void)
{
    if (!L.w || L.h != LINES - 2 || L.w != COLS) compute_layout(1, 0, LINES - 2, COLS);
}

/* ======================================================================
 * text selection in the message pane (mouse)
 * ====================================================================== */

/* columns of a line's text start this far right of the text column */
static int line_offset(const bline *l)
{
    switch (l->style) {
    case BL_INVITE: case BL_INVITE_ACTION: return 2;
    case BL_CRYPTO_OK: case BL_CRYPTO_BAD: case BL_CRYPTO_WARN: case BL_CRYPTO_SIGNED:
    case BL_CRYPTO_INFO: {
        int slot;
        return u8_width(crypto_pill(l->style, &slot)) + 3;
    }
    default: return 0;
    }
}

static int sel_has(void)
{
    return tsel.active && (tsel.l0 != tsel.l1 || tsel.c0 != tsel.c1);
}

/* ordered selection bounds */
static void sel_bounds(long *la, int *ca, long *lb, int *cb)
{
    if (tsel.l0 < tsel.l1 || (tsel.l0 == tsel.l1 && tsel.c0 <= tsel.c1)) {
        *la = tsel.l0; *ca = tsel.c0; *lb = tsel.l1; *cb = tsel.c1;
    } else {
        *la = tsel.l1; *ca = tsel.c1; *lb = tsel.l0; *cb = tsel.c0;
    }
}

/* byte offset of display column col in s (clamped) */
static size_t col_byte(const char *s, int col)
{
    if (col <= 0) return 0;
    int used;
    return u8_fit(s, col, &used);
}

static char *sel_text(void)
{
    if (!sel_has() || !A->lines) return NULL;
    long la, lb;
    int ca, cb;
    sel_bounds(&la, &ca, &lb, &cb);
    strbuf b;
    sb_init(&b);
    for (long i = la; i <= lb && i < (long)A->nlines; i++) {
        const bline *l = &A->lines[i];
        if (l->style == BL_IMAGE || l->style == BL_RULE) continue;
        int off = line_offset(l);
        int c0 = i == la ? ca - off : 0;
        int c1 = i == lb ? cb - off : 1 << 20;
        const char *t = l->text;
        size_t b0 = col_byte(t, c0), b1 = col_byte(t, c1);
        if (i > la && !l->cont) {
            /* strip trailing blanks of the previous line before the break */
            while (b.len && b.s[b.len - 1] == ' ') b.s[--b.len] = 0;
            sb_addc(&b, '\n');
        }
        if (b1 > b0) sb_addn(&b, t + b0, b1 - b0);
    }
    return sb_steal(&b);
}

static void sel_copy(int clipboard)
{
    char *t = sel_text();
    if (!t || !*t) {
        free(t);
        return;
    }
    ui_copy(t, clipboard);
    ui_message("Copied %d character%s%s", u8_width(t), u8_width(t) == 1 ? "" : "s",
               clipboard ? " to the clipboard" : "");
    free(t);
}

/* overlay the selected part of a drawn line */
static void draw_selection(int y, int x, int w, long li, const bline *l)
{
    if (!sel_has()) return;
    long la, lb;
    int ca, cb;
    sel_bounds(&la, &ca, &lb, &cb);
    if (li < la || li > lb) return;
    int off = line_offset(l);
    int c0 = li == la ? ca : off;
    int tw = off + u8_width(l->text);
    int c1 = li == lb ? HP_MIN(cb, tw) : tw + (li < lb && !A->lines[li + 1].cont ? 1 : 0);
    if (c0 < off) c0 = off;
    if (c1 > w) c1 = w;
    if (c1 <= c0) return;
    const char *t = l->text;
    size_t b0 = col_byte(t, c0 - off), b1 = col_byte(t, c1 - off);
    int sx = x + off + u8_nwidth(t, b0);
    char *seg = xstrndup(t + b0, b1 - b0);
    int used = put_str(y, sx, w - (sx - x), sty(C_SELECTION), seg);
    free(seg);
    /* selecting past the end of the text marks the line break */
    int end = x + c1;
    if (sx + used < end) fill(y, sx + used, end - sx - used, sty(C_SELECTION));
}

/* ======================================================================
 * drawing
 * ====================================================================== */

static int line_attr(const bline *l)
{
    switch (l->style) {
    case BL_HDR: return sty(C_HDR_VALUE);
    case BL_SUBJECT: return sty(C_HDR_SUBJECT);
    case BL_QUOTE:
        return l->qlevel == 1 ? sty(C_QUOTE1) : l->qlevel == 2 ? sty(C_QUOTE2) : sty(C_QUOTE3);
    case BL_SIG: return sty(C_SIGNATURE);
    case BL_ATTACH: return sty(C_ATTACH);
    case BL_INVITE: return sty(C_NORMAL);
    case BL_INVITE_TITLE: return sty(C_NORMAL) | A_BOLD;
    case BL_INVITE_ACTION: return sty(C_ACCENT2);
    case BL_NOTE: return sty(C_DIM);
    case BL_CRYPTO_OK: case BL_CRYPTO_BAD: case BL_CRYPTO_WARN: case BL_CRYPTO_SIGNED:
    case BL_CRYPTO_INFO: return sty(C_NORMAL);
    default: return sty(C_NORMAL);
    }
}

/* the answer buttons of an invitation card */
static void draw_invite_actions(int y, int x, int w, int method)
{
    msgbody *b = A->body;
    if (!b || !b->cal_ev) return;
    cal_event *e = b->cal_ev;
    cal_event *stored = A->cal.ncals ? cal_find_uid(&A->cal, e->uid) : NULL;
    int xx = x, end = x + w;
    if (method == ITIP_REQUEST) {
        /* an update of an event already answered: say what changed */
        int outdated = stored && e->sequence > stored->sequence;
        int ps = cal_my_partstat(stored && !outdated ? stored : e, A->me.v);
        if (ps == PS_UNKNOWN) ps = PS_NEEDS_ACTION;
        char changes[64] = "";
        if (outdated) {
            if (e->start != stored->start || e->end != stored->end) strcat(changes, ", time");
            if (!!e->location != !!stored->location ||
                (e->location && strcmp(e->location, stored->location)))
                strcat(changes, ", place");
            if (e->summary && stored->summary && strcmp(e->summary, stored->summary))
                strcat(changes, ", title");
            if (e->rrule && (!stored->rrule || strcmp(e->rrule, stored->rrule)))
                strcat(changes, ", repetition");
        }
        static const struct { int ps; const char *label; int slot; } btn[] = {
            {PS_ACCEPTED, "Accept", C_PILL_OK},
            {PS_TENTATIVE, "Tentative", C_PILL_WARN},
            {PS_DECLINED, "Decline", C_PILL_BAD}};
        for (size_t i = 0; i < ARRAY_LEN(btn) && xx < end; i++) {
            int bw = put_pill(y, xx, end - xx, ps == btn[i].ps ? btn[i].slot : C_PILL_OFF,
                              btn[i].label);
            ui_hit_add(y, xx, 1, bw, HIT_INVITE, btn[i].ps, 0);
            xx += bw + 1;
        }
        const char *key = ui_key_for("invitation");
        char t[96];
        if (outdated) {
            int before = cal_my_partstat(stored, A->me.v);
            snprintf(t, sizeof(t), "  updated%s%s since you answered (%s)", *changes ? ": " : "",
                     *changes ? changes + 2 : "", partstat_label(before));
            put_str(y, xx, end - xx, sty(C_WARN), t);
            return;
        }
        snprintf(t, sizeof(t), "  %s%s%s%s", ps == PS_NEEDS_ACTION ? "not answered yet" : partstat_label(ps),
                 stored ? ", in your calendar" : "", key ? " \xc2\xb7 " : "", key ? key : "");
        put_str(y, xx, end - xx, sty(C_DIM), t);
    } else if (method == ITIP_REPLY) {
        const char *who = e->natt ? (e->att[0].name ? e->att[0].name : e->att[0].email) : "?";
        int ps = e->natt ? e->att[0].partstat : PS_UNKNOWN;
        char t[160];
        snprintf(t, sizeof(t), "%s: %s  ", who, partstat_label(ps));
        xx += put_str(y, xx, end - xx, sty(C_NORMAL), t);
        if (stored) {
            int bw = put_pill(y, xx, end - xx, C_PILL_INFO, "Update my calendar");
            ui_hit_add(y, xx, 1, bw, HIT_INVITE, -1, 0);
        } else {
            put_str(y, xx, end - xx, sty(C_DIM), "(the event is not in your calendar)");
        }
    } else if (method == ITIP_CANCEL) {
        xx += put_str(y, xx, end - xx, sty(C_WARN), "The organizer cancelled this event.  ");
        if (stored) {
            int bw = put_pill(y, xx, end - xx, C_PILL_BAD, "Remove from calendar");
            ui_hit_add(y, xx, 1, bw, HIT_INVITE, -1, 0);
        } else {
            put_str(y, xx, end - xx, sty(C_DIM), "(not in your calendar)");
        }
    }
}

/* draw a body line with URL and search term highlighting */
/* incremental search in the message: the string while searching (all
 * matches highlighted) and the current match */
static char *is_str;
static int is_fold = 1;
static long is_line = -1;
static size_t is_b0, is_b1;

/* the next match of needle in hay at or after from (case folded if fold) */
static const char *is_find(const char *hay, const char *needle, int fold)
{
    return fold ? str_istr(hay, needle) : strstr(hay, needle);
}

static void draw_text_line(int y, int x, int w, long li, const bline *l)
{
    int base = line_attr(l);
    const char *s = l->text;
    int label_len = 0;
    if ((l->style == BL_HDR || l->style == BL_ATTACH) && l->hdr_len > 0)
        label_len = l->hdr_len; /* "Name:" in the header name colour */
    if (l->style == BL_INVITE || l->style == BL_INVITE_TITLE || l->style == BL_INVITE_ACTION) {
        put_str(y, x, 1, sty(C_INVITE) & ~A_BOLD, G.bar);
        int xx = x + 2;
        if (l->style == BL_INVITE_TITLE) {
            xx += put_pill(y, xx, w - 2, C_PILL_ALT, invite_pill(l->qlevel)) + 1;
            put_str_ell(y, xx, w - (xx - x), base, s);
            return;
        }
        if (l->style == BL_INVITE_ACTION) {
            draw_invite_actions(y, xx, w - 2, l->qlevel);
            return;
        }
        /* "When:      ..." lines: the label like header names */
        if (!l->cont && isupper((unsigned char)s[0])) {
            const char *c = strchr(s, ':');
            if (c && c - s < 12 && (c[1] == ' ' || !c[1]) && !memchr(s, ' ', (size_t)(c - s)))
                label_len = (int)(c - s) + 1;
        }
        x += 2;
        w -= 2;
    }
    if (l->style >= BL_CRYPTO_OK && l->style <= BL_CRYPTO_SIGNED) {
        int slot;
        const char *label = crypto_pill(l->style, &slot);
        int off = line_offset(l);
        if (!l->cont) put_pill(y, x, off - 1, slot, label);
        put_str(y, x + off, w - off, base, s);
        return;
    }
    /* attributes per byte: html styles, links, search matches */
    size_t len = strlen(s);
    if (!len) return;
    int *attr = xcalloc(len + 1, sizeof(int));
    int *flag = xcalloc(len + 1, sizeof(int));
    for (size_t k = 0; k < nsspans; k++) {
        const lspan *sp = &sspans[k];
        if (sp->line != li || sp->b1 > len) continue;
        for (size_t q = sp->b0; q < sp->b1; q++) flag[q] |= sp->link;
    }
    for (size_t q = 0; q < len; q++) {
        int f = flag[q];
        int a = f & HS_HEADING ? (sty(C_HDR_SUBJECT) | A_BOLD) : f & HS_CODE ? sty(C_ACCENT2)
                : f & HS_DIM ? sty(C_DIM) : base;
        if (f & HS_BOLD) a |= A_BOLD;
        if (f & HS_ITALIC) a |= A_ITALIC;
        if (f & HS_UNDERLINE) a |= A_UNDERLINE;
        attr[q] = a;
    }
    for (int q = 0; q < label_len && (size_t)q < len; q++) attr[q] = sty(C_HDR_NAME);
    int focus_occ = link_cur >= 0 && A->body && (size_t)link_cur < A->body->nlinks
                        ? A->body->links[link_cur].occ : -1;
    for (size_t k = 0; k < nlspans; k++) {
        const lspan *sp = &lspans[k];
        if (sp->line != li || sp->b1 > len) continue;
        int focused = focus_occ >= 0 && A->body->links[sp->link].occ == focus_occ;
        for (size_t q = sp->b0; q < sp->b1; q++)
            attr[q] = focused ? (sty(C_SELECTION) | A_UNDERLINE | A_BOLD)
                              : (sty(C_URL) | (flag[q] & HS_BOLD ? A_BOLD : 0));
    }
    for (size_t t = 0; t < A->search_terms.n; t++) {
        const char *term = A->search_terms.v[t];
        size_t tl = strlen(term);
        if (!tl) continue;
        for (const char *u = s; (u = str_istr(u, term)) != NULL; u += tl)
            for (size_t q = 0; q < tl; q++) attr[(size_t)(u - s) + q] = sty(C_MATCH);
    }
    if (is_str && *is_str) {
        size_t tl = strlen(is_str);
        for (const char *u = s; (u = is_find(u, is_str, is_fold)) != NULL; u += tl)
            for (size_t q = 0; q < tl; q++) attr[(size_t)(u - s) + q] = sty(C_MATCH);
        if (li == is_line && is_b1 <= len)
            for (size_t q = is_b0; q < is_b1; q++) attr[q] = sty(C_SELECTION) | A_BOLD;
    }
    int col = 0;
    size_t i = 0;
    while (i < len && col < w) {
        size_t j = i;
        while (j < len && attr[j] == attr[i]) j++;
        char *seg = xstrndup(s + i, j - i);
        col += put_str(y, x + col, w - col, attr[i], seg);
        free(seg);
        i = j;
    }
    free(attr);
    free(flag);
}

static void draw_placeholder(int y, int h, const char *msg)
{
    int mw = u8_width(msg);
    put_str(y + h / 2, L.tx + HP_MAX(0, (L.tw - mw) / 2), L.tw, sty(C_DIM), msg);
}

/* im cut to its cell rows top .. top+n-1 (im->crop), 0 if that fails */
static int image_crop(bimage *im, int top, int n)
{
    if (im->crop && im->crop_top == top && im->crop_n == n) return 1;
    if (!im->dec && !im->dec_failed) {
        im->dec = sixel_decode(im->sixel, im->sixlen);
        im->dec_failed = !im->dec;
    }
    if (!im->dec || A->cell_h <= 0) return 0;
    int y0 = top * A->cell_h, ph = n * A->cell_h;
    if (y0 >= sixel_img_height(im->dec)) return 0;
    size_t len;
    char *c = sixel_crop(im->dec, y0, ph, &len);
    if (!c) return 0;
    free(im->crop);
    im->crop = c;
    im->croplen = len;
    im->crop_top = top;
    im->crop_n = n;
    return 1;
}

static void draw_body(void)
{
    int y = L.body_y, h = L.body_h, x = L.tx, tw = L.tw;
    if (h <= 0) return;
    ui_hit_add(y, L.cx, h, L.cw, HIT_BODY, 0, 0);
    imap_msg *m = mail_current();
    if (!m) {
        draw_placeholder(y, h, A->norder ? "No message selected" : "");
        return;
    }
    if (!A->body) {
        draw_placeholder(y, h, "Loading");
        return;
    }
    if (!A->lines || A->lines_width != tw) layout_body(tw);
    long maxtop = (long)A->nlines - h;
    if (maxtop < 0) maxtop = 0;
    if (A->btop > maxtop) A->btop = maxtop;
    if (A->btop < 0) A->btop = 0;
    for (int r = 0; r < h; r++) {
        long li = A->btop + r;
        if (li >= (long)A->nlines) break;
        bline *l = &A->lines[li];
        if (l->style == BL_RULE) {
            hline_u(y + r, x, tw, sty(C_BORDER), G.h);
            continue;
        }
        if (l->style == BL_IMAGE) {
            /* the image starts here, or above the view: show what is visible */
            if ((l->image_row == 0 || r == 0) && l->image >= 0) {
                bimage *im = &A->images[l->image];
                int vis = HP_MIN(im->rows - l->image_row, h - r);
                if (l->image_row == 0 && vis == im->rows)
                    ui_image_add(y + r, x + im->xoff, im->sixel, im->sixlen, im->rows, im->cols);
                else if (vis > 0 && image_crop(im, l->image_row, vis))
                    ui_image_add(y + r, x + im->xoff, im->crop, im->croplen, vis, im->cols);
                else if (l->image_row == 0)
                    put_str(y + r, x, tw, sty(C_DIM), "(scroll down to see the image)");
            }
            continue;
        }
        draw_text_line(y + r, x, tw, li, l);
        draw_selection(y + r, x, tw, li, l);
    }
    if (link_cur >= 0) {
        int vis = 0;
        for (size_t k = 0; k < nlspans && !vis; k++)
            vis = lspans[k].link == link_cur && lspans[k].line >= A->btop &&
                  lspans[k].line < A->btop + h;
        if (!vis) link_cur = -1;
    }
    draw_scroll_edge(y, L.x + L.w - 1, h, A->btop, (long)A->nlines);
}

static const char *pretty_folder(const imap_folder *f)
{
    if (f->special == FOLDER_INBOX && str_ieq(f->display, "INBOX")) return "Inbox";
    const char *name = f->display;
    if (f->delim)
        for (const char *p = f->display; *p; p++)
            if (*p == f->delim) name = p + 1;
    return name;
}

static int side_free;
static long side_top, side_anchor_seen = -1;

static void draw_sidebar(void)
{
    int focus = A->focus == FOCUS_SIDEBAR;
    int y = L.y + 1, h = L.h - 2, x = L.x + 1, w = L.sw - 1;
    long n = (long)A->nfolders;
    long anchor = focus ? A->side_sel : A->cur_folder;
    if (!side_free || anchor != side_anchor_seen) {
        side_free = 0;
        if (anchor < side_top) side_top = anchor;
        if (anchor >= side_top + h) side_top = anchor - h + 1;
    }
    if (side_top > n - h) side_top = n - h;
    if (side_top < 0) side_top = 0;
    side_anchor_seen = anchor;
    long top = side_top;
    for (int r = 0; r < h && top + r < n; r++) {
        long i = top + r;
        imap_folder *f = &A->folders[i];
        int yy = y + r;
        int is_cur = (int)i == A->cur_folder;
        int is_sel = i == A->side_sel && focus;
        int bg = is_sel ? C_SELECTED : 0;
        int a = bg ? sty(C_SELECTED) : sty(C_FOLDER);
        if (is_cur) a = bg ? sty_on(C_ACCENT, bg) : sty(C_ACCENT);
        if (f->noselect) a = bg ? sty_on(C_DIM, bg) : sty(C_DIM);
        if (bg) fill(yy, x, w, sty(bg));
        if (is_cur || is_sel) put_str(yy, x, 1, bg ? sty(C_CURSORBAR) : sty(C_ACCENT) & ~A_BOLD, G.bar);
        int depth = 0;
        if (f->delim)
            for (const char *p = f->display; *p; p++)
                if (*p == f->delim) depth++;
        char cnt[16] = "";
        if (f->unseen > 0) snprintf(cnt, sizeof(cnt), "%d", f->unseen);
        int cw = (int)strlen(cnt);
        int xx = x + 2 + HP_MIN(depth * 2, 8);
        int avail = w - (xx - x) - cw - 2;
        put_str_ell(yy, xx, avail, (f->unseen > 0 && !f->noselect) ? (a | A_BOLD) : a,
                    pretty_folder(f));
        if (cw) put_str(yy, x + w - cw - 1, cw, bg ? sty_on(C_FOLDER_COUNT, bg) : sty(C_FOLDER_COUNT), cnt);
        ui_hit_add(yy, x, 1, w, HIT_FOLDER, i, 0);
    }
    draw_scroll_edge(y, L.x + L.sw, h, top, n);
}

/* short tags shown before the date */
static void msg_tags(const imap_msg *m, char *buf, size_t n)
{
    buf[0] = 0;
    const char *ct = m->content_type ? m->content_type : "";
    if (m->has_cal || strstr(ct, "calendar")) strncat(buf, " inv", n - strlen(buf) - 1);
    if (!strcmp(ct, "multipart/encrypted") || strstr(ct, "pkcs7-mime"))
        strncat(buf, " enc", n - strlen(buf) - 1);
    else if (!strcmp(ct, "multipart/signed"))
        strncat(buf, " sig", n - strlen(buf) - 1);
    if (m->has_attach) strncat(buf, " att", n - strlen(buf) - 1);
}

static void draw_list(void)
{
    int focus = A->focus == FOCUS_LIST;
    int y = L.list_y, h = L.list_h, x = L.cx, w = L.cw;
    ui_hit_add(y, x, h, w, HIT_LIST, 0, 0);
    if (A->norder == 0) {
        const char *msg = A->quickfilter ? "No messages match the filter"
                          : A->search_str ? "No messages match the search"
                          : A->imap ? "This folder is empty" : "Not connected";
        put_str(y + h / 2, x + HP_MAX(0, (w - u8_width(msg)) / 2), w, sty(C_DIM), msg);
        return;
    }
    /* the wheel scrolls the view on its own; any other change of the
     * selection brings it back into view */
    if (!list_free || A->sel != list_sel_seen) {
        list_free = 0;
        if (A->sel < A->top) A->top = A->sel;
        if (A->sel >= A->top + h) A->top = A->sel - h + 1;
    }
    if (A->top > (long)A->norder - h) A->top = (long)A->norder - h;
    if (A->top < 0) A->top = 0;
    list_sel_seen = A->sel;
    int date_w = 10;
    int folder_w = A->msg_folder ? HP_MIN(16, w / 6) : 0;
    int from_w = HP_MAX(12, HP_MIN(24, w / 4));
    for (int r = 0; r < h; r++) {
        long idx = A->top + r;
        if (idx >= (long)A->norder) break;
        imap_msg *m = &A->msgs[A->order[idx]];
        int yy = y + r;
        int sel = idx == A->sel;
        int unread = !(m->flags & MF_SEEN);
        int deleted = (m->flags & MF_DELETED) != 0;
        int bg = sel ? (focus ? C_SELECTED : C_SELECTED_DIM) : 0;
#define ON(slot) (bg ? sty_on((slot), bg) : sty(slot))
        int text = deleted ? ON(C_DELETED) : unread ? ON(C_UNREAD) : (bg ? sty(bg) : sty(C_NORMAL));
        if (bg) fill(yy, x, w, sty(bg));
        if (sel && focus) put_str(yy, x, 1, sty(C_CURSORBAR), G.bar);
        /* status mark */
        if (m->flags & MF_FLAGGED) put_str(yy, x + 1, 1, ON(C_FLAGGED), G.dot);
        else if (unread && !deleted) put_str(yy, x + 1, 1, ON(C_UNREAD_MARK), G.dot);
        int col = 3;
        /* from (or the recipient in sent folders) */
        const char *who = m->from_name;
        char *tmp = NULL;
        int f = msg_folder_of(A->order[idx]);
        if (f >= 0 && (A->folders[f].special == FOLDER_SENT ||
                       A->folders[f].special == FOLDER_DRAFTS) && m->to) {
            mail_addr *ad;
            size_t na = addr_parse(m->to, &ad);
            if (na) tmp = xasprintf("to %s", ad[0].name ? ad[0].name : ad[0].email);
            addr_free(ad, na);
            who = tmp;
        }
        put_str_ell(yy, x + col, from_w - 2, deleted ? text : unread ? ON(C_UNREAD) : ON(C_FROM),
                    who ? who : "");
        free(tmp);
        col += from_w;
        if (folder_w && f >= 0) {
            put_str_ell(yy, x + col, folder_w - 2, ON(C_DIM), pretty_folder(&A->folders[f]));
            col += folder_w;
        }
        /* subject, tags, date */
        char tags[32];
        msg_tags(m, tags, sizeof(tags));
        if (deleted) strncat(tags, " del", sizeof(tags) - strlen(tags) - 1);
        int tg = u8_width(tags);
        int subj_w = w - col - date_w - 2 - tg - (tg ? 1 : 0);
        put_str_ell(yy, x + col, subj_w, deleted ? text : unread ? ON(C_UNREAD) : ON(C_SUBJECT),
                    str_empty(m->subject) ? "(no subject)" : m->subject);
        if (tg) put_str(yy, x + w - date_w - 2 - tg, tg, ON(C_TAG), tags);
        char d[32];
        format_short_date(m->date, d, sizeof(d));
        put_str_right(yy, x + w - date_w - 1, date_w, unread && !deleted ? ON(C_DATE) | A_BOLD : ON(C_DATE), d);
#undef ON
        ui_hit_add(yy, x, 1, w, HIT_LIST_ROW, idx, 0);
    }
    draw_scroll_edge(y, L.x + L.w - 1, h, A->top, (long)A->norder);
}

static void draw_mail_frame(void)
{
    int y = L.y, x = L.x, h = L.h, w = L.w;
    int b = sty(C_BORDER);
    box_u(y, x, h, w, b, NULL);
    if (L.sw) {
        put_str(y, x + L.sw, 1, b, G.tt);
        vline_u(y + 1, x + L.sw, h - 2, b, G.v);
        put_str(y + h - 1, x + L.sw, 1, b, G.bt);
    }
    if (L.sep_y > 0) {
        hline_u(L.sep_y, x + L.sw + 1, w - L.sw - 2, b, G.h);
        put_str(L.sep_y, x + L.sw, 1, b, G.lt);
        put_str(L.sep_y, x + w - 1, 1, b, G.rt);
        ui_hit_add(L.sep_y, x + L.sw + 1, 1, w - L.sw - 2, HIT_SPLIT, 0, 0);
    }
    if (L.sw) ui_hit_add(y + 1, x + L.sw, h - 2, 1, HIT_SIDE_EDGE, 0, 0);
}

static void draw_titles(void)
{
    int y = L.y;
    int tf = sty(C_TITLE_FOCUS), tn = sty(C_TITLE);
    /* folder pane */
    if (L.sw) {
        int used = edge_text(y, L.x + 2, L.sw - 3, A->focus == FOCUS_SIDEBAR ? tf : tn, "Folders");
        ui_hit_add(y, L.x + 2, 1, used, HIT_SIDE_TOGGLE, 0, 0);
    }
    /* main pane: what is listed, and counts */
    int x0 = L.x + L.sw + 2, xend = L.x + L.w - 2;
    char title[256], info[128] = "";
    if (A->search_str) {
        snprintf(title, sizeof(title), "Search: %s", A->search_str);
        snprintf(info, sizeof(info), "%zu result%s", A->nmsgs, A->nmsgs == 1 ? "" : "s");
    } else if (A->cur_folder >= 0 && (size_t)A->cur_folder < A->nfolders) {
        imap_folder *f = &A->folders[A->cur_folder];
        snprintf(title, sizeof(title), "%s", f->special == FOLDER_INBOX ? "Inbox" : f->display);
        if (f->unseen > 0) snprintf(info, sizeof(info), "%d unread %s %zu", f->unseen, G.sep, A->nmsgs);
        else snprintf(info, sizeof(info), "%zu message%s", A->nmsgs, A->nmsgs == 1 ? "" : "s");
    } else {
        snprintf(title, sizeof(title), "%s", A->imap ? "Mail" : "Not connected");
    }
    int focus_list = A->focus == FOCUS_LIST && !A->zoom;
    int used = edge_text(y, x0, (xend - x0) / 2, focus_list || A->zoom ? tf : tn, title);
    if (!L.sw && !A->zoom) ui_hit_add(y, x0, 1, used, HIT_SIDE_TOGGLE, 0, 0);
    int ix = x0 + used;
    ix += edge_text(y, ix, xend - ix - 20, sty(C_DIM), info);
    /* right: filter and ordering */
    int rx = xend;
    if (!A->zoom) rx -= edge_text_right(y, rx, rx - ix, sty(C_DIM),
                                        A->s.sort_newest_first ? "newest first" : "oldest first");
    else rx -= edge_text_right(y, rx, rx - ix, sty(C_DIM), "zoom");
    if (A->quickfilter) {
        char *fl = xasprintf("filter: %s (%zu)", A->quickfilter, A->norder);
        rx -= edge_text_right(y, rx, rx - ix, sty(C_WARN), fl);
        free(fl);
    }

    /* separator: position in the list and in the message */
    int sy = L.sep_y > 0 ? L.sep_y : -1;
    if (sy > 0 && A->norder) {
        char pos[64];
        snprintf(pos, sizeof(pos), "%ld of %zu", A->sel + 1, A->norder);
        edge_text(sy, x0, (xend - x0) / 2, A->focus == FOCUS_BODY ? tf : tn, pos);
    }
    int by = sy > 0 ? sy : L.y + L.h - 1;
    int brx = xend;
    if (mail_current() && A->body && A->nlines) {
        char p[64];
        if ((long)A->nlines <= L.body_h) snprintf(p, sizeof(p), "all");
        else if (A->btop == 0) snprintf(p, sizeof(p), "top");
        else if (A->btop + L.body_h >= (long)A->nlines) snprintf(p, sizeof(p), "end");
        else snprintf(p, sizeof(p), "%ld%%", (long)(100 * (A->btop + L.body_h) / (long)A->nlines));
        brx -= edge_text_right(by, brx, 12, sty(C_DIM), p);
        if (A->raw_view) brx -= edge_text_right(by, brx, 12, sty(C_DIM), "raw");
        else if (A->full_headers) brx -= edge_text_right(by, brx, 12, sty(C_DIM), "all headers");
        if (A->body->html) brx -= edge_text_right(by, brx, 12, sty(C_DIM), "html");
    }
}

void mail_draw(int y, int x, int h, int w)
{
    compute_layout(y, x, h, w);
    draw_mail_frame();
    if (L.sw) draw_sidebar();
    if (!A->zoom) draw_list();
    draw_body();
    draw_titles();
}

const char *const *mail_hints(void)
{
    static const char *const list[] = {
        "toggle-zoom", "open", "reply", "reply", "compose", "compose", "search", "search",
        "trash-message", "trash", "jump-to-folder", "go to folder", "toggle-sidebar", "folders",
        "describe-bindings", "help", NULL};
    static const char *const side[] = {
        "toggle-zoom", "open folder", "other-pane", "messages", "toggle-sidebar", "hide folders",
        "update-folders", "update counts", "describe-bindings", "help", NULL};
    static const char *body[24];
    size_t n = 0;
#define H(c, l) (body[n++] = (c), body[n++] = (l))
    msgbody *b = A->body;
    if (link_cur >= 0) {
        H("toggle-zoom", "open link");
        H("copy-link", "copy link");
        H("forward-link", "next link");
    } else {
        H("scroll-message-or-next", "page");
        H("reply", "reply");
        H("forward", "forward");
        if (nlspans) H("forward-link", "links");
        else if (b && b->nlinks) H("open-link", "links");
        H("attachments", "attachments");
        H("toggle-zoom", "zoom");
    }
    if (b && A->sixel_ok && b->remote.n && !b->remote_ok) H("load-remote-images", "images");
    if (b && b->from_html) H("view-in-browser", "browser");
    H("describe-bindings", "help");
    body[n] = NULL;
#undef H
    if (A->focus == FOCUS_SIDEBAR && L.sw) return side;
    if (A->focus == FOCUS_BODY || A->zoom) return body;
    return list;
}

/* ======================================================================
 * commands
 * ====================================================================== */

static void move_sel(long d)
{
    if (!A->norder) return;
    long ns = A->sel + d;
    if (ns < 0) ns = 0;
    if (ns >= (long)A->norder) ns = (long)A->norder - 1;
    if (ns != A->sel) {
        A->sel = ns;
        selection_changed();
    }
}

static int list_height(void)
{
    ensure_layout();
    return HP_MAX(1, L.list_h);
}

static int body_height(void)
{
    ensure_layout();
    return HP_MAX(1, L.body_h);
}

static void body_scroll(long d)
{
    A->btop += d;
    if (A->btop < 0) A->btop = 0;
    long maxtop = (long)A->nlines - body_height();
    if (A->btop > maxtop) A->btop = HP_MAX(0, maxtop);
}

static void side_move(long d)
{
    long n = (long)A->nfolders;
    if (!n) return;
    A->side_sel += d;
    if (A->side_sel < 0) A->side_sel = 0;
    if (A->side_sel >= n) A->side_sel = n - 1;
}

static void cmd_next_message(void) { move_sel(ui_prefix_arg); }
static void cmd_prev_message(void) { move_sel(-ui_prefix_arg); }

static void cmd_next_line(void)
{
    if (A->focus == FOCUS_SIDEBAR) side_move(1);
    else if (A->focus == FOCUS_BODY || A->zoom) body_scroll(1);
    else move_sel(ui_prefix_arg);
}

static void cmd_prev_line(void)
{
    if (A->focus == FOCUS_SIDEBAR) side_move(-1);
    else if (A->focus == FOCUS_BODY || A->zoom) body_scroll(-1);
    else move_sel(-ui_prefix_arg);
}

static void cmd_scroll_up(void)
{
    if (A->focus == FOCUS_SIDEBAR) side_move(LINES / 2);
    else if (A->focus == FOCUS_BODY || A->zoom) body_scroll(body_height() - 2);
    else move_sel(list_height() - 1);
}

static void cmd_scroll_down(void)
{
    if (A->focus == FOCUS_SIDEBAR) side_move(-LINES / 2);
    else if (A->focus == FOCUS_BODY || A->zoom) body_scroll(-(body_height() - 2));
    else move_sel(-(list_height() - 1));
}

static void cmd_bob(void)
{
    if (A->focus == FOCUS_SIDEBAR) A->side_sel = 0;
    else if (A->focus == FOCUS_BODY || A->zoom) A->btop = 0;
    else move_sel(-(long)A->norder);
}

static void cmd_eob(void)
{
    if (A->focus == FOCUS_SIDEBAR) A->side_sel = (long)A->nfolders - 1;
    else if (A->focus == FOCUS_BODY || A->zoom) body_scroll((long)A->nlines);
    else move_sel((long)A->norder);
}

static void cmd_scroll_msg_or_next(void)
{
    if (!A->body) {
        mail_current_body();
        return;
    }
    long maxtop = (long)A->nlines - body_height();
    if (A->btop < maxtop) body_scroll(body_height() - 2);
    else move_sel(1);
}

static void cmd_scroll_msg_back(void) { body_scroll(-(body_height() - 2)); }
static void cmd_msg_line_up(void) { body_scroll(ui_prefix_arg); }
static void cmd_msg_line_down(void) { body_scroll(-ui_prefix_arg); }

static void find_unread(int dir)
{
    for (long i = A->sel + dir; i >= 0 && i < (long)A->norder; i += dir)
        if (!(A->msgs[A->order[i]].flags & MF_SEEN)) {
            A->sel = i;
            selection_changed();
            return;
        }
    ui_message("No more unread messages");
}

static void cmd_next_unread(void) { find_unread(1); }
static void cmd_prev_unread(void) { find_unread(-1); }

static void sidebar_hide_if_transient(void)
{
    if (side_transient) {
        A->sidebar = 0;
        side_transient = 0;
        lines_free();
        ui_force_full_redraw();
    }
}

static void open_folder_from_sidebar(long i)
{
    if (i < 0 || (size_t)i >= A->nfolders || A->folders[i].noselect) return;
    A->side_sel = i;
    mail_open_folder((int)i);
    A->focus = FOCUS_LIST;
    sidebar_hide_if_transient();
}

static void cmd_toggle_zoom(void)
{
    if (A->focus == FOCUS_SIDEBAR) {
        open_folder_from_sidebar(A->side_sel);
        return;
    }
    if (!mail_current()) return;
    if ((A->focus == FOCUS_BODY || A->zoom) && link_cur >= 0 && A->body &&
        (size_t)link_cur < A->body->nlinks) {
        open_link((int)link_cur);
        return;
    }
    A->zoom = !A->zoom;
    A->focus = A->zoom ? FOCUS_BODY : FOCUS_LIST;
    mail_current_body();
    ui_force_full_redraw();
}

static void cmd_zoom(void)
{
    A->zoom = 1;
    A->focus = FOCUS_BODY;
    mail_current_body();
    ui_force_full_redraw();
}

static void cmd_unzoom(void)
{
    A->zoom = 0;
    A->focus = FOCUS_LIST;
    ui_force_full_redraw();
}

static void cmd_other_pane(void)
{
    if (A->zoom) return;
    if (A->focus == FOCUS_SIDEBAR && side_transient) {
        A->focus = FOCUS_LIST;
        sidebar_hide_if_transient();
        return;
    }
    if (A->focus == FOCUS_LIST) A->focus = FOCUS_BODY;
    else if (A->focus == FOCUS_BODY) A->focus = A->sidebar ? FOCUS_SIDEBAR : FOCUS_LIST;
    else A->focus = FOCUS_LIST;
    if (A->focus == FOCUS_SIDEBAR && A->cur_folder >= 0) A->side_sel = A->cur_folder;
}

static void exit_search(void)
{
    int f = A->search_return >= 0 ? A->search_return : folder_special(FOLDER_INBOX);
    if (f < 0) f = 0;
    mail_open_folder(f);
}

static void cmd_quit_window(void)
{
    if (A->focus == FOCUS_SIDEBAR && A->sidebar && A->s.sidebar == 2) {
        side_transient = 1;
        A->focus = FOCUS_LIST;
        sidebar_hide_if_transient();
        return;
    }
    if (A->zoom) {
        cmd_unzoom();
        return;
    }
    if (A->quickfilter) {
        free(A->quickfilter);
        A->quickfilter = NULL;
        rebuild_order();
        selection_changed();
        return;
    }
    if (A->search_str) {
        exit_search();
        return;
    }
    const command_t *q = command_find("quit");
    if (q) q->fn();
}

void cmd_jump_folder(void)
{
    if (!A->nfolders) {
        ui_error("No folders (not connected?)");
        return;
    }
    char *f = ui_read("Folder: ", NULL, complete_folder, HIST_FOLDER);
    if (!f) return;
    int idx = folder_find(f);
    if (idx < 0) ui_error("No such folder: %s", f);
    else {
        A->view = VIEW_MAIL;
        mail_open_folder(idx);
    }
    free(f);
}

/* show the folder pane (focused) or hide it. With sidebar = auto the pane
 * is hidden again once a folder has been chosen. */
static void cmd_toggle_sidebar(void)
{
    if (A->zoom) {
        A->zoom = 0;
        A->sidebar = 0;
    }
    A->sidebar = !A->sidebar;
    side_transient = A->sidebar && A->s.sidebar == 2;
    if (A->sidebar) {
        A->focus = FOCUS_SIDEBAR;
        if (A->cur_folder >= 0) A->side_sel = A->cur_folder;
    } else if (A->focus == FOCUS_SIDEBAR) {
        A->focus = FOCUS_LIST;
    }
    lines_free();
    ui_force_full_redraw();
}

static void cmd_copy_selection(void)
{
    if (!sel_has()) {
        ui_message("No text selected (drag with the mouse in the message)");
        return;
    }
    sel_copy(1);
}

/* ---- mouse ----------------------------------------------------------- */

enum { DRAG_NONE = 0, DRAG_TEXT, DRAG_SPLIT, DRAG_SIDE };
static int drag_mode;

/* message line and column under a screen position (clamped to the pane) */
static void body_pos(int y, int x, long *line, int *col)
{
    int r = y - L.body_y;
    if (r < 0) r = 0;
    if (r >= L.body_h) r = L.body_h - 1;
    long li = A->btop + r;
    if (li >= (long)A->nlines) li = (long)A->nlines - 1;
    if (li < 0) li = 0;
    *line = li;
    int c = x - L.tx;
    *col = c < 0 ? 0 : c > L.tw ? L.tw : c;
}

static int is_word_byte(unsigned char c)
{
    return c >= 0x80 || isalnum(c) || c == '_' || c == '-' || c == '.' || c == '@' ||
           c == '/' || c == ':' || c == '%' || c == '?' || c == '=' || c == '&' || c == '+' ||
           c == '~' || c == '#';
}

/* select the word (or URL) at the position; returns the URL if it is one */
static char *select_word(long li, int col)
{
    if (!A->lines || li < 0 || li >= (long)A->nlines) return NULL;
    const bline *l = &A->lines[li];
    int off = line_offset(l);
    const char *t = l->text;
    size_t b = col_byte(t, col - off);
    if (!t[b] || !is_word_byte((unsigned char)t[b])) return NULL;
    size_t s0 = b, s1 = b;
    while (s0 > 0 && is_word_byte((unsigned char)t[s0 - 1])) s0--;
    while (t[s1] && is_word_byte((unsigned char)t[s1])) s1++;
    /* trailing punctuation is rarely part of the word */
    while (s1 > s0 && strchr(".,:;?", t[s1 - 1])) s1--;
    tsel.active = 1;
    tsel.l0 = tsel.l1 = li;
    tsel.c0 = off + u8_nwidth(t, s0);
    tsel.c1 = off + u8_nwidth(t, s1);
    char *w = xstrndup(t + s0, s1 - s0);
    if (str_istarts(w, "http://") || str_istarts(w, "https://")) {
        /* a URL may continue on the next (wrapped) line */
        for (long n = li + 1; n < (long)A->nlines && A->lines[n].cont && !t[s1]; n++) {
            const char *nt = A->lines[n].text;
            size_t e = 0;
            while (nt[e] && is_word_byte((unsigned char)nt[e])) e++;
            if (!e) break;
            char *j = xasprintf("%s%.*s", w, (int)e, nt);
            free(w);
            w = j;
            tsel.l1 = n;
            tsel.c1 = u8_nwidth(nt, e);
            if (nt[e]) break;
            t = nt;
            s1 = e;
        }
        return w;
    }
    free(w);
    return NULL;
}

static void open_url(const char *url)
{
    char *q = shell_quote(url);
    char *cmd = xasprintf("(%s %s >/dev/null 2>&1 &)", A->s.open_command, q);
    if (system(cmd) != 0) ui_error("Could not run %s", A->s.open_command);
    else ui_message("Opening %s", url);
    free(cmd);
    free(q);
}

static char *pct_decode(const char *s, size_t n)
{
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) &&
            isxdigit((unsigned char)s[i + 2])) {
            char hx[3] = {s[i + 1], s[i + 2], 0};
            sb_addc(&b, (char)strtol(hx, NULL, 16));
            i += 2;
        } else {
            sb_addc(&b, s[i] == '+' ? ' ' : s[i]);
        }
    }
    if (!b.s) sb_add(&b, "");
    return sb_steal(&b);
}

/* follow a link: mail links start a message, everything else goes to
 * open_command */
void ui_follow_url(const char *url)
{
    if (str_istarts(url, "mailto:")) {
        const char *a = url + 7;
        const char *q = strchr(a, '?');
        char *to = pct_decode(a, q ? (size_t)(q - a) : strlen(a));
        char *subject = NULL;
        for (const char *p = q; p && *p; p = strchr(p, '&')) {
            p++;
            if (!strncasecmp(p, "subject=", 8)) {
                const char *e = strchr(p, '&');
                subject = pct_decode(p + 8, e ? (size_t)(e - p - 8) : strlen(p + 8));
            }
        }
        compose_to(to, subject ? subject : "");
        free(to);
        free(subject);
        return;
    }
    open_url(url);
}

static void open_link(int k)
{
    msgbody *b = A->body;
    if (!b || k < 0 || (size_t)k >= b->nlinks) return;
    link_cur = k;
    ui_follow_url(b->links[k].url);
}

/* link under a body position, or -1 */
static int link_at(long li, int col)
{
    if (li < 0 || li >= (long)A->nlines) return -1;
    const bline *l = &A->lines[li];
    int off = line_offset(l);
    if (col < off) return -1;
    size_t bt = col_byte(l->text, col - off);
    if (!l->text[bt]) return -1;
    for (size_t k = 0; k < nlspans; k++)
        if (lspans[k].line == li && bt >= lspans[k].b0 && bt < lspans[k].b1)
            return lspans[k].link;
    return -1;
}

/* first laid out line of link k, or -1 */
static long link_line(int k)
{
    for (size_t i = 0; i < nlspans; i++)
        if (lspans[i].link == k) return lspans[i].line;
    return -1;
}

static void link_announce(int k)
{
    const mime_link *lk = &A->body->links[k];
    if (lk->label && strcmp(lk->label, lk->url) != 0)
        ui_message("%s  <%s>", lk->label, lk->url);
    else
        ui_message("%s", lk->url);
}

int mail_mouse(const mouse_ev *ev, const hit_t *h)
{
    ensure_layout();
    /* drags continue wherever the pointer goes */
    if (ev->type == MB_DRAG && drag_mode) {
        if (drag_mode == DRAG_SPLIT) {
            split_rows = HP_MAX(2, HP_MIN(ev->y - L.list_y, L.h - 6));
        } else if (drag_mode == DRAG_SIDE) {
            side_cols = HP_MAX(12, HP_MIN(ev->x - L.x, L.w / 2));
            lines_free();
        } else if (drag_mode == DRAG_TEXT && A->lines) {
            if (ev->y < L.body_y) body_scroll(-1);
            else if (ev->y >= L.body_y + L.body_h) body_scroll(1);
            body_pos(ev->y, ev->x, &tsel.l1, &tsel.c1);
            tsel.active = 1;
        }
        return 1;
    }
    if (ev->type == MB_RELEASE) {
        int was = drag_mode;
        drag_mode = DRAG_NONE;
        if (was == DRAG_TEXT && sel_has()) {
            sel_copy(0);
        } else if (was == DRAG_TEXT && A->lines) {
            /* a plain click on a link follows it */
            int k = link_at(tsel.l0, tsel.c0);
            if (k >= 0) open_link(k);
        }
        if (was == DRAG_SIDE || was == DRAG_SPLIT) ui_force_full_redraw();
        return 1;
    }
    int wheel = ev->type == MB_WHEEL_UP ? -1 : ev->type == MB_WHEEL_DOWN ? 1 : 0;
    switch (h->kind) {
    case HIT_INVITE:
        if (ev->type == MB_PRESS && A->body && A->body->cal_ev) {
            if (h->a >= 0) invite_respond(A->body, (int)h->a);
            else invite_apply(A->body);
            lines_free();
        }
        return 1;
    case HIT_SPLIT:
        if (ev->type == MB_PRESS) drag_mode = DRAG_SPLIT;
        return 1;
    case HIT_SIDE_EDGE:
        if (ev->type == MB_PRESS) drag_mode = DRAG_SIDE;
        return 1;
    case HIT_SIDE_TOGGLE:
        if (ev->type == MB_PRESS) cmd_toggle_sidebar();
        return 1;
    case HIT_FOLDER:
        if (wheel) {
            side_free = 1;
            side_top += wheel * 3; /* clamped when drawn */
            if (side_top < 0) side_top = 0;
            return 1;
        }
        if (ev->type == MB_PRESS || ev->type == MB_CLICK2) {
            A->focus = FOCUS_SIDEBAR;
            open_folder_from_sidebar(h->a);
        }
        return 1;
    case HIT_LIST_ROW:
    case HIT_LIST:
        if (wheel) {
            list_free = 1;
            A->top += wheel * 3; /* clamped when drawn */
            if (A->top < 0) A->top = 0;
            return 1;
        }
        if (h->kind == HIT_LIST_ROW && (ev->type == MB_PRESS || ev->type == MB_CLICK2)) {
            A->focus = FOCUS_LIST;
            if (A->sel != h->a) {
                A->sel = h->a;
                selection_changed();
            }
            if (ev->type == MB_CLICK2) cmd_zoom();
        }
        return 1;
    case HIT_BODY:
        if (wheel) {
            body_scroll(wheel * 3);
            return 1;
        }
        if (!A->lines) return 1;
        if (ev->type == MB_PRESS) {
            A->focus = FOCUS_BODY;
            tsel.active = 0;
            body_pos(ev->y, ev->x, &tsel.l0, &tsel.c0);
            tsel.l1 = tsel.l0;
            tsel.c1 = tsel.c0;
            drag_mode = DRAG_TEXT;
        } else if (ev->type == MB_CLICK2) {
            long li;
            int col;
            body_pos(ev->y, ev->x, &li, &col);
            drag_mode = DRAG_NONE;
            if (link_at(li, col) >= 0) return 1; /* the first click opened it */
            char *word = select_word(li, col);
            if (sel_has()) sel_copy(0);
            free(word);
        } else if (ev->type == MB_CLICK3) {
            long li;
            int col;
            body_pos(ev->y, ev->x, &li, &col);
            long a = li, b = li;
            while (a > 0 && A->lines[a].cont) a--;
            while (b + 1 < (long)A->nlines && A->lines[b + 1].cont) b++;
            tsel.active = 1;
            tsel.l0 = a;
            tsel.c0 = line_offset(&A->lines[a]);
            tsel.l1 = b;
            tsel.c1 = line_offset(&A->lines[b]) + u8_width(A->lines[b].text);
            sel_copy(0);
            drag_mode = DRAG_NONE;
        }
        return 1;
    default:
        return 0;
    }
}

/* ---- search ---------------------------------------------------------- */

typedef struct {
    imap_msg *msgs;
    int *folder;
    size_t n;
} result_set;

static void search_folder(int f, const search_query *q, int gmail, result_set *rs, int *nfolders_hit)
{
    unsigned ex;
    if (imap_select(A->imap, A->folders[f].name, 1, &ex) < 0 || ex == 0) return;
    char *crit;
    if (gmail && !str_empty(q->gmail_raw)) {
        char *qq = imap_quote(q->gmail_raw);
        crit = xasprintf("X-GM-RAW %s", qq);
        free(qq);
    } else {
        crit = xstrdup(q->criteria);
    }
    unsigned *uids = NULL;
    size_t nu = 0;
    int r = imap_search(A->imap, crit, &uids, &nu);
    free(crit);
    if (r < 0 || nu == 0) {
        free(uids);
        return;
    }
    size_t lim = 2000;
    size_t off = nu > lim ? nu - lim : 0;
    char *set = imap_uidset(uids + off, nu - off);
    free(uids);
    imap_msg *got = NULL;
    size_t ng = 0;
    if (fetch_headers_progress(set, nu - off, &got, &ng) == 0 && ng) {
        rs->msgs = xrealloc(rs->msgs, (rs->n + ng) * sizeof(imap_msg));
        rs->folder = xrealloc(rs->folder, (rs->n + ng) * sizeof(int));
        for (size_t i = 0; i < ng; i++) {
            rs->msgs[rs->n] = got[i];
            rs->folder[rs->n] = f;
            rs->n++;
        }
        (*nfolders_hit)++;
    }
    free(got);
    free(set);
}

static void do_search(const char *query)
{
    if (!A->imap && app_connect() < 0) return;
    if (!A->nfolders) {
        ui_error("Search: no folders loaded (try update-folders)");
        return;
    }
    search_query q;
    if (search_parse(query, &q) < 0) {
        ui_error("Search: %s", q.error ? q.error : "syntax error");
        search_query_free(&q);
        return;
    }
    int gmail = imap_has_cap(A->imap, "X-GM-EXT-1");
    int base_folder = A->cur_folder >= 0 ? A->cur_folder
                      : A->search_return >= 0 ? A->search_return : 0;
    result_set rs = {0};
    int hit = 0, searched = 0;
    if (q.all_folders) {
        for (size_t i = 0; i < A->nfolders; i++) {
            if (A->folders[i].noselect) continue;
            /* Gmail: "All Mail" already contains everything */
            if (gmail && A->folders[i].special == FOLDER_ARCHIVE) continue;
            ui_busy("Searching %s… (%zu found)", A->folders[i].display, rs.n);
            search_folder((int)i, &q, gmail, &rs, &hit);
            searched++;
        }
    } else {
        int f = base_folder;
        if (q.folder) {
            f = folder_find(q.folder);
            if (f < 0) {
                ui_error("Search: unknown folder '%s'", q.folder);
                search_query_free(&q);
                return;
            }
        }
        ui_busy("Searching %s…", A->folders[f].display);
        search_folder(f, &q, gmail, &rs, &hit);
        searched = 1;
        base_folder = f;
    }
    int ret = A->search_str ? A->search_return : A->cur_folder;
    clear_messages();
    cache_clear();
    A->msgs = rs.msgs;
    A->nmsgs = rs.n;
    if (q.all_folders) {
        A->msg_folder = rs.folder;
        A->cur_folder = -1;
    } else {
        free(rs.folder);
        A->cur_folder = base_folder;
    }
    free(A->search_str);
    A->search_str = xstrdup(query);
    A->search_return = ret >= 0 ? ret : base_folder;
    sl_free(&A->search_terms);
    for (size_t i = 0; i < q.terms.n; i++)
        if (strlen(q.terms.v[i]) >= 2) sl_push(&A->search_terms, q.terms.v[i]);
    free(A->quickfilter);
    A->quickfilter = NULL;
    rebuild_order();
    A->sel = A->top = 0;
    selection_changed();
    A->focus = FOCUS_LIST;
    A->zoom = 0;
    ui_message("%zu message%s match \"%s\"%s", rs.n, rs.n == 1 ? "" : "s", query,
               searched > 1 ? " in all folders" : "");
    (void)hit;
    search_query_free(&q);
}

void mail_search(const char *query)
{
    do_search(query);
}

static void cmd_search(void)
{
    char *q = ui_read("Search: ", A->search_str, NULL, HIST_SEARCH);
    if (!q) return;
    str_trim(q);
    if (*q) do_search(q);
    else if (A->search_str) exit_search();
    free(q);
}

static void cmd_search_everywhere(void)
{
    char *q = ui_read("Search all folders: ", NULL, NULL, HIST_SEARCH);
    if (!q) return;
    str_trim(q);
    if (*q) {
        char *full = xasprintf("in:anywhere %s", q);
        do_search(full);
        free(full);
    }
    free(q);
}

/* incremental local filter on the loaded headers */
static void cmd_filter(void)
{
    char *saved = xstrdup(A->quickfilter);
    strbuf b;
    sb_init(&b);
    if (A->quickfilter) sb_add(&b, A->quickfilter);
    for (;;) {
        free(A->quickfilter);
        A->quickfilter = b.len ? xstrdup(b.s) : NULL;
        rebuild_order();
        A->body = NULL;
        lines_free();
        char *msg = xasprintf("Filter (%zu): %s", A->norder, b.s);
        ui_message("%s", msg);
        free(msg);
        ui_redraw();
        int k = ui_getkey(-1);
        if (k == CTRL('g') || k == 27) {
            free(A->quickfilter);
            A->quickfilter = saved;
            saved = NULL;
            break;
        }
        if (k == '\r' || k == CTRL('j')) break;
        if (k == 127 || k == CTRL('h')) {
            if (b.len) {
                size_t p = b.len - 1;
                while (p > 0 && ((unsigned char)b.s[p] & 0xc0) == 0x80) p--;
                b.len = p;
                b.s[p] = 0;
            }
            continue;
        }
        if (k == CTRL('n') || k == (KFUNC | KEY_DOWN)) { move_sel(1); continue; }
        if (k == CTRL('p') || k == (KFUNC | KEY_UP)) { move_sel(-1); continue; }
        if (k == CTRL('s')) continue;
        if (k >= 32 && !(k & (KMETA | KFUNC))) {
            char u[8];
            mbstate_t st;
            memset(&st, 0, sizeof(st));
            size_t n = wcrtomb(u, (wchar_t)k, &st);
            if (n != (size_t)-1) sb_addn(&b, u, n);
        }
    }
    free(saved);
    sb_free(&b);
    if (A->quickfilter && !*A->quickfilter) {
        free(A->quickfilter);
        A->quickfilter = NULL;
    }
    rebuild_order();
    selection_changed();
    ui_message("%s", A->quickfilter ? "Filter active — q clears it" : "");
}

/* ---- compose shortcuts ------------------------------------------------ */

static void cmd_reply(void) { compose_start(COMPOSE_REPLY); }
static void cmd_reply_all(void) { compose_start(COMPOSE_REPLY_ALL); }
static void cmd_forward(void) { compose_start(COMPOSE_FORWARD); }
static void cmd_edit_as_new(void) { compose_start(COMPOSE_DRAFT); }
void cmd_compose(void) { compose_start(COMPOSE_NEW); }

/* ---- flags, moving, deleting ----------------------------------------- */

static void remove_current_from_list(void)
{
    if (A->sel < 0 || (size_t)A->sel >= A->norder) return;
    size_t mi = A->order[A->sel];
    drop_body_from_cache(A->msgs[mi].uid, msg_folder_of(mi));
    imap_msg_free(&A->msgs[mi]);
    memmove(&A->msgs[mi], &A->msgs[mi + 1], (A->nmsgs - mi - 1) * sizeof(imap_msg));
    if (A->msg_folder)
        memmove(&A->msg_folder[mi], &A->msg_folder[mi + 1], (A->nmsgs - mi - 1) * sizeof(int));
    A->nmsgs--;
    long keep = A->sel;
    /* rebuild order without trying to keep the removed uid */
    free(A->order);
    A->order = NULL;
    A->norder = 0;
    A->sel = -1;
    anchor.valid = 0;
    rebuild_order();
    A->sel = HP_MIN(keep, (long)A->norder - 1);
    if (A->sel < 0) A->sel = 0;
    update_folder_counts(A->cur_folder);
    selection_changed();
}

static int store_current(unsigned flags, int add)
{
    imap_msg *m = mail_current();
    if (!m) return -1;
    if (select_for(A->order[A->sel]) < 0) return -1;
    char set[32];
    snprintf(set, sizeof(set), "%u", m->uid);
    if (imap_store_flags(A->imap, set, flags, add) < 0) {
        ui_error("Cannot change flags: %s", imap_error(A->imap));
        return -1;
    }
    if (add) m->flags |= flags;
    else m->flags &= ~flags;
    update_folder_counts(A->cur_folder);
    return 0;
}

static void move_current_to(int dest, int copy)
{
    imap_msg *m = mail_current();
    if (!m || dest < 0) return;
    if (select_for(A->order[A->sel]) < 0) return;
    char set[32];
    snprintf(set, sizeof(set), "%u", m->uid);
    int r = copy ? imap_copy(A->imap, set, A->folders[dest].name)
                 : imap_move(A->imap, set, A->folders[dest].name);
    if (r < 0) {
        ui_error("%s failed: %s", copy ? "Copy" : "Move", imap_error(A->imap));
        return;
    }
    ui_message("%s to %s", copy ? "Copied" : "Moved", A->folders[dest].display);
    if (A->folders[dest].unseen >= 0 && !(m->flags & MF_SEEN)) A->folders[dest].unseen++;
    if (!copy) remove_current_from_list();
}

static void cmd_trash(void)
{
    imap_msg *m = mail_current();
    if (!m) return;
    int trash = folder_special(FOLDER_TRASH);
    int f = msg_folder_of(A->order[A->sel]);
    if (A->s.delete_to_trash && trash >= 0 && trash != f) {
        move_current_to(trash, 0);
    } else {
        if (store_current(MF_DELETED, 1) == 0) {
            ui_message("Marked as deleted — x expunges");
            move_sel(1);
        }
    }
}

static void cmd_delete(void)
{
    if (store_current(MF_DELETED, 1) == 0) {
        ui_message("Marked as deleted — x expunges");
        move_sel(1);
    }
}

static void cmd_undelete(void)
{
    if (store_current(MF_DELETED, 0) == 0) ui_message("Undeleted");
}

static void cmd_expunge(void)
{
    if (A->cur_folder < 0) {
        ui_error("Expunge works on a single folder");
        return;
    }
    size_t n = 0;
    for (size_t i = 0; i < A->nmsgs; i++)
        if (A->msgs[i].flags & MF_DELETED) n++;
    if (!n) {
        ui_message("No deleted messages");
        return;
    }
    char *p = xasprintf("Permanently remove %zu deleted message%s?", n, n == 1 ? "" : "s");
    int ok = ui_yes_no(p);
    free(p);
    if (!ok) return;
    unsigned ex;
    if (imap_select(A->imap, A->folders[A->cur_folder].name, 0, &ex) < 0 ||
        imap_expunge(A->imap) < 0) {
        ui_error("Expunge failed: %s", imap_error(A->imap));
        return;
    }
    cache_clear();
    mail_reload(1);
    ui_message("Expunged %zu message%s", n, n == 1 ? "" : "s");
}

static void cmd_move(void)
{
    if (!mail_current()) return;
    char *f = ui_read("Move to folder: ", NULL, complete_folder, HIST_FOLDER);
    if (!f) return;
    int d = folder_find(f);
    if (d < 0) {
        if (ui_yes_no("Folder does not exist. Create it?")) {
            /* the server wants modified UTF-7, in which a plain '&' is "&-" */
        char *wire = imap_utf7_encode(f);
        int cr = imap_create(A->imap, wire);
        free(wire);
        if (cr == 0) {
                app_load_folders();
                d = folder_find(f);
            } else {
                ui_error("Create failed: %s", imap_error(A->imap));
            }
        }
    }
    if (d >= 0) move_current_to(d, 0);
    free(f);
}

static void cmd_copy(void)
{
    if (!mail_current()) return;
    char *f = ui_read("Copy to folder: ", NULL, complete_folder, HIST_FOLDER);
    if (!f) return;
    int d = folder_find(f);
    if (d < 0) ui_error("No such folder: %s", f);
    else move_current_to(d, 1);
    free(f);
}

static void cmd_archive(void)
{
    int d = folder_special(FOLDER_ARCHIVE);
    if (d < 0) {
        ui_error("No archive folder (set [folders] archive = ...)");
        return;
    }
    move_current_to(d, 0);
}

static void cmd_flag(void)
{
    if (store_current(MF_FLAGGED, 1) == 0) ui_message("Flagged");
}

static void cmd_unflag(void)
{
    if (store_current(MF_FLAGGED, 0) == 0) ui_message("Unflagged");
}

static void cmd_toggle_flag(void)
{
    imap_msg *m = mail_current();
    if (!m) return;
    if (m->flags & MF_FLAGGED) cmd_unflag();
    else cmd_flag();
}

static void cmd_mark_read(void)
{
    if (store_current(MF_SEEN, 1) == 0) move_sel(1);
}

static void cmd_mark_unread(void)
{
    if (store_current(MF_SEEN, 0) == 0) ui_message("Marked unread");
}

/* ---- attachments ------------------------------------------------------ */

static char *save_part(mime_part *p, const char *path)
{
    size_t len;
    unsigned char *data = mime_part_decode(p, &len);
    char *full = expand_home(path);
    int r = write_file(full, (const char *)data, len);
    free(data);
    if (r < 0) {
        ui_error("Cannot write %s", full);
        free(full);
        return NULL;
    }
    return full;
}

static void open_part(mime_part *p)
{
    const char *name = mime_part_name(p);
    const char *dot = strrchr(name, '.');
    char *tmp = make_tempfile(dot ? dot : "");
    if (!tmp) return;
    char *saved = save_part(p, tmp);
    if (saved) {
        char *q = shell_quote(saved);
        if (str_istarts(p->type, "text/") && !str_ieq(p->type, "text/html") &&
            !str_ieq(p->type, "text/calendar")) {
            char *t = mime_part_text(p);
            ui_pager(name, t);
            free(t);
        } else {
            char *cmd = xasprintf("(%s %s >/dev/null 2>&1 &)", A->s.open_command, q);
            if (system(cmd) != 0) ui_error("Could not run %s", A->s.open_command);
            else ui_message("Opened %s", name);
            free(cmd);
        }
        free(q);
        free(saved);
    }
    free(tmp);
}

static void cmd_attachments(void)
{
    msgbody *b = mail_current_body();
    if (!b) return;
    if (!b->natt) {
        ui_message("No attachments");
        return;
    }
    char **items = xmalloc(b->natt * sizeof(char *));
    for (size_t i = 0; i < b->natt; i++) {
        char *hs = human_size(b->att[i]->body_len * 3 / 4);
        items[i] = xasprintf("%-32s %-24s %6s", mime_part_name(b->att[i]), b->att[i]->type, hs);
        free(hs);
    }
    long sel = 0;
    for (;;) {
        int key = 0;
        sel = ui_menu("Attachments — RET/o open · s save · S save all · v view", items, b->natt,
                      sel, "osSv", &key);
        if (sel < 0) break;
        mime_part *p = b->att[sel];
        if (key == '\r' || key == 'o') {
            open_part(p);
        } else if (key == 's') {
            char *def = xasprintf("%s/%s", A->s.download_dir, mime_part_name(p));
            char *path = ui_read("Save to: ", def, complete_file, HIST_FILE);
            free(def);
            if (path) {
                char *saved = save_part(p, path);
                if (saved) ui_message("Saved %s", saved);
                free(saved);
                free(path);
            }
            break;
        } else if (key == 'S') {
            mkdir_p(A->s.download_dir, 0755);
            size_t ok = 0;
            for (size_t i = 0; i < b->natt; i++) {
                char *path = xasprintf("%s/%s", A->s.download_dir, mime_part_name(b->att[i]));
                char *saved = save_part(b->att[i], path);
                if (saved) ok++;
                free(saved);
                free(path);
            }
            ui_message("Saved %zu attachment%s to %s", ok, ok == 1 ? "" : "s", A->s.download_dir);
            break;
        } else if (key == 'v') {
            if (str_istarts(p->type, "text/")) {
                char *t = mime_part_text(p);
                ui_pager(mime_part_name(p), t);
                free(t);
            } else {
                open_part(p);
            }
        }
    }
    for (size_t i = 0; i < b->natt; i++) free(items[i]);
    free(items);
}

static void cmd_invitation(void)
{
    msgbody *b = mail_current_body();
    if (!b || !b->cal_ev) {
        ui_message("This message contains no calendar invitation");
        return;
    }
    if (b->cal_method == ITIP_REQUEST || b->cal_method == ITIP_PUBLISH ||
        b->cal_method == ITIP_NONE) {
        int c = ui_choice("Invitation: [a]ccept  [t]entative  [d]ecline  [s]how in calendar  "
                          "[C-g] cancel ", "atds");
        switch (c) {
        case 'a': invite_respond(b, PS_ACCEPTED); break;
        case 't': invite_respond(b, PS_TENTATIVE); break;
        case 'd': invite_respond(b, PS_DECLINED); break;
        case 's':
            A->view = VIEW_CAL;
            cal_ensure_loaded(0);
            cal_goto_event(b->cal_ev);
            ui_force_full_redraw();
            break;
        default: break;
        }
    } else {
        invite_apply(b);
    }
    lines_free();
}

static void cmd_toggle_headers(void)
{
    A->full_headers = !A->full_headers;
    lines_free();
}

static void cmd_toggle_html(void)
{
    int cur = A->show_html >= 0 ? A->show_html : A->s.prefer_html;
    A->show_html = !cur;
    cache_clear();
    selection_changed();
    mail_current_body();
    ui_message("Showing %s part", A->show_html ? "HTML" : "plain text");
}

/* decrypt an inline PGP block that sits among other text: not done
 * automatically (see crypto_inline) */
static void cmd_decrypt_inline(void)
{
    msgbody *b = mail_current_body();
    if (!b) return;
    if (!b->inline_block) {
        ui_message("This message has no inline PGP block");
        return;
    }
    if (b->inline_text) {
        ui_message("The inline PGP block has already been processed");
        return;
    }
    if (!ui_yes_no("Decrypt the PGP block embedded in this message? (a reply would quote it)"))
        return;
    /* back to the status before the inline attempt, then process again */
    free(b->crypto.status);
    b->crypto.status = b->crypto_base ? xstrdup(b->crypto_base) : NULL;
    b->crypto.flags = b->crypto_base_flags;
    b->inline_force = 1;
    b->inline_done = 0;
    body_render(b, b->render_w > 0 ? b->render_w : HP_MAX(40, COLS - 4));
    lines_free();
    ui_force_full_redraw();
}

static void cmd_view_raw(void)
{
    msgbody *b = mail_current_body();
    if (!b) return;
    char *raw = utf8_sanitize(b->mm->raw, b->mm->len);
    ui_pager("Message source", raw);
    free(raw);
}

static void cmd_pipe(void)
{
    msgbody *b = mail_current_body();
    if (!b) return;
    char *cmd = ui_read("Pipe message to command: ", NULL, NULL, HIST_GENERIC);
    if (!cmd || !*cmd) {
        free(cmd);
        return;
    }
    char *tmp = make_tempfile(".eml");
    if (tmp && write_file(tmp, b->mm->raw, b->mm->len) == 0) {
        char *q = shell_quote(tmp);
        char *full = xasprintf("%s < %s; printf '\\n[press RET] '; read _", cmd, q);
        ui_run_external(full);
        free(full);
        free(q);
        unlink(tmp);
    }
    free(tmp);
    free(cmd);
}

/* the message is laid out (links need the lines) */
static msgbody *body_with_lines(void)
{
    msgbody *b = mail_current_body();
    if (!b) return NULL;
    ensure_layout();
    if (!A->lines || A->lines_width != L.tw) layout_body(L.tw);
    return b;
}

/* ---- incremental search in the message (C-s / C-r) -------------------- */

static char *is_last; /* the previous search string, for C-s C-s */

/* lines drawn as text (not images, pills or buttons) */
static int is_searchable(const bline *l)
{
    return l->text && l->style != BL_IMAGE && l->style != BL_INVITE_TITLE &&
           l->style != BL_INVITE_ACTION &&
           !(l->style >= BL_CRYPTO_OK && l->style <= BL_CRYPTO_SIGNED);
}

/* search lines for is_str from line li byte b in direction dir (b is the
 * start of the match to try first); sets is_line/is_b0/is_b1, 1 if found */
static int is_search(long li, size_t b, int dir)
{
    size_t tl = strlen(is_str);
    if (!tl) return 0;
    long n = (long)A->nlines;
    for (; li >= 0 && li < n; li += dir) {
        const char *t = A->lines[li].text;
        size_t len = t ? strlen(t) : 0;
        if (!is_searchable(&A->lines[li])) {
            b = dir > 0 ? 0 : SIZE_MAX;
            continue;
        }
        if (dir > 0) {
            if (b <= len) {
                const char *u = is_find(t + b, is_str, is_fold);
                if (u) {
                    is_line = li;
                    is_b0 = (size_t)(u - t);
                    is_b1 = is_b0 + tl;
                    return 1;
                }
            }
            b = 0;
        } else {
            const char *best = NULL;
            for (const char *u = t; (u = is_find(u, is_str, is_fold)) != NULL; u++) {
                if ((size_t)(u - t) > b) break;
                best = u;
            }
            if (best) {
                is_line = li;
                is_b0 = (size_t)(best - t);
                is_b1 = is_b0 + tl;
                return 1;
            }
            b = SIZE_MAX;
        }
    }
    return 0;
}

/* number of matches, and the index of the current one (1-based) */
static size_t is_count(size_t *cur)
{
    size_t tl = strlen(is_str), n = 0;
    *cur = 0;
    if (!tl) return 0;
    for (size_t li = 0; li < A->nlines; li++) {
        const char *t = A->lines[li].text;
        if (!is_searchable(&A->lines[li])) continue;
        for (const char *u = t; (u = is_find(u, is_str, is_fold)) != NULL; u += tl) {
            n++;
            if ((long)li == is_line && (size_t)(u - t) == is_b0) *cur = n;
        }
    }
    return n;
}

static void is_show_match(void)
{
    if (is_line < 0) return;
    long h = body_height();
    if (is_line < A->btop || is_line >= A->btop + h) {
        A->btop = is_line - h / 3;
        body_scroll(0);
    }
}

static void is_set(const char *str)
{
    free(is_str);
    is_str = xstrdup(str ? str : "");
    is_fold = 1; /* case folding unless there is an upper case letter */
    for (const char *p = is_str; *p; p++)
        if (isupper((unsigned char)*p)) is_fold = 0;
}

static void isearch(int dir)
{
    if (A->focus != FOCUS_BODY && !A->zoom) {
        cmd_filter();
        return;
    }
    if (!body_with_lines() || !A->nlines) {
        ui_message("No message to search");
        return;
    }
    long top0 = A->btop;
    strbuf b;
    sb_init(&b);
    /* match positions per typed character, so DEL goes back */
    typedef struct { long line; size_t b0, b1; int ok; } ispos;
    ispos *stack = NULL;
    size_t nstack = 0, cap = 0;
    is_line = -1;
    int ok = 1, wrapped = 0, again = 0;
    for (;;) {
        is_set(b.s);
        if (again) {
            /* C-s / C-r: the next match; after a failure wrap around */
            int d = again;
            again = 0;
            if (!ok) {
                wrapped = 1;
                ok = is_search(d > 0 ? 0 : (long)A->nlines - 1, d > 0 ? 0 : SIZE_MAX, d);
            } else if (is_line >= 0) {
                if (d > 0) ok = is_search(is_line, is_b0 + 1, 1);
                else ok = is_b0 ? is_search(is_line, is_b0 - 1, -1)
                                : is_search(is_line - 1, SIZE_MAX, -1);
            } else {
                ok = is_search(d > 0 ? A->btop : A->btop + body_height() - 1,
                               d > 0 ? 0 : SIZE_MAX, d);
            }
            dir = d;
        }
        is_show_match();
        size_t cur, tot = *is_str ? is_count(&cur) : 0;
        char cnt[48] = "";
        if (tot && cur) snprintf(cnt, sizeof cnt, "[%zu/%zu] ", cur, tot);
        else if (tot) snprintf(cnt, sizeof cnt, "[%zu] ", tot);
        ui_message("%s%s%sI-search%s: %s", cnt, ok ? "" : "Failing ", wrapped ? "Wrapped " : "",
                   dir < 0 ? " backward" : "", is_str);
        ui_redraw();
        int k = ui_getkey(-1);
        if (k == CTRL('s') || k == CTRL('r')) {
            int d = k == CTRL('s') ? 1 : -1;
            if (!b.len && is_last) {
                sb_add(&b, is_last); /* C-s C-s: the previous string */
                is_set(b.s);
                ok = is_search(d > 0 ? A->btop : A->btop + body_height() - 1,
                               d > 0 ? 0 : SIZE_MAX, d);
                dir = d;
                continue;
            }
            if (b.len) again = d;
            dir = d;
            continue;
        }
        if (k == CTRL('g')) {
            if (!ok && b.len && nstack) {
                /* drop the failing part, like Emacs */
                while (nstack && !stack[nstack - 1].ok) {
                    nstack--;
                    size_t p = b.len - 1;
                    while (p > 0 && ((unsigned char)b.s[p] & 0xc0) == 0x80) p--;
                    b.len = p;
                    b.s[p] = 0;
                }
                if (nstack) {
                    is_line = stack[nstack - 1].line;
                    is_b0 = stack[nstack - 1].b0;
                    is_b1 = stack[nstack - 1].b1;
                    ok = 1;
                    continue;
                }
            }
            A->btop = top0;
            is_line = -1;
            ui_message("Quit");
            break;
        }
        if (k == 127 || k == CTRL('h') || k == (KFUNC | KEY_BACKSPACE)) {
            if (!b.len) continue;
            size_t p = b.len - 1;
            while (p > 0 && ((unsigned char)b.s[p] & 0xc0) == 0x80) p--;
            b.len = p;
            b.s[p] = 0;
            if (nstack) nstack--;
            if (nstack) {
                is_line = stack[nstack - 1].line;
                is_b0 = stack[nstack - 1].b0;
                is_b1 = stack[nstack - 1].b1;
                ok = stack[nstack - 1].ok;
            } else {
                is_line = -1;
                ok = 1;
                A->btop = top0;
            }
            wrapped = 0;
            continue;
        }
        if (k == CTRL('w') && is_line >= 0) {
            /* add the rest of the word at the match */
            const char *t = A->lines[is_line].text + is_b1;
            const char *e = t;
            while (*e == ' ') e++;
            while (*e && *e != ' ') e++;
            if (e > t) {
                sb_addn(&b, t, (size_t)(e - t));
                is_b1 += (size_t)(e - t);
                if (nstack == cap) stack = xrealloc(stack, (cap = cap ? cap * 2 : 16) * sizeof *stack);
                stack[nstack++] = (ispos){is_line, is_b0, is_b1, 1};
            }
            continue;
        }
        if (k == '\r' || k == CTRL('j') || k == 27) {
            ui_message("%s", "");
            break;
        }
        if (k >= 32 && !(k & (KMETA | KFUNC))) {
            char u[8];
            mbstate_t st;
            memset(&st, 0, sizeof(st));
            size_t n = wcrtomb(u, (wchar_t)k, &st);
            if (n == (size_t)-1) continue;
            sb_addn(&b, u, n);
            is_set(b.s);
            if (ok) {
                /* extend: stay at the current match if it still matches */
                if (is_line >= 0)
                    ok = dir > 0 ? is_search(is_line, is_b0, 1)
                                 : is_search(is_line, is_b0, -1);
                else
                    ok = is_search(dir > 0 ? A->btop : A->btop + body_height() - 1,
                                   dir > 0 ? 0 : SIZE_MAX, dir);
            }
            if (nstack == cap) stack = xrealloc(stack, (cap = cap ? cap * 2 : 16) * sizeof *stack);
            stack[nstack++] = (ispos){is_line, is_b0, is_b1, ok};
            continue;
        }
        /* any other key ends the search and does its usual job */
        ui_message("%s", "");
        if (k == (KFUNC | KEY_RESIZE)) {
            mail_invalidate_body();
            ui_force_full_redraw();
        } else {
            free(is_str);
            is_str = NULL;
            if (b.len) { free(is_last); is_last = xstrdup(b.s); }
            sb_free(&b);
            free(stack);
            ui_dispatch_key(k);
            return;
        }
        break;
    }
    if (b.len) {
        free(is_last);
        is_last = xstrdup(b.s);
    }
    free(is_str);
    is_str = NULL;
    sb_free(&b);
    free(stack);
}

static void cmd_isearch_forward(void) { isearch(1); }
static void cmd_isearch_backward(void) { isearch(-1); }

/* choose a link from a menu; -1 if cancelled */
static int choose_link(const char *title, msgbody *b, int *key, const char *keys)
{
    char **items = xcalloc(b->nlinks, sizeof(char *));
    int *map = xcalloc(b->nlinks, sizeof(int));
    size_t n = 0;
    for (size_t k = 0; k < b->nlinks; k++) {
        int dup = 0;
        for (size_t j = 0; j < k && !dup; j++) dup = !strcmp(b->links[j].url, b->links[k].url);
        if (dup) continue;
        const mime_link *lk = &b->links[k];
        if (lk->label && strcmp(lk->label, lk->url) != 0) {
            char *lab = xstrdup(lk->label);
            if (u8_width(lab) > 34) {
                size_t cut = col_byte(lab, 33);
                lab[cut] = 0;
                char *t = xasprintf("%s%s", lab, G.ell);
                free(lab);
                lab = t;
            }
            items[n] = xasprintf("%-*s  %s", 34 + (int)(strlen(lab) - (size_t)u8_width(lab)), lab,
                                 lk->url);
            free(lab);
        } else {
            items[n] = xstrdup(lk->url);
        }
        map[n++] = (int)k;
    }
    long sel = 0;
    if (link_cur >= 0)
        for (size_t i = 0; i < n; i++)
            if (!strcmp(b->links[map[i]].url, b->links[link_cur].url)) sel = (long)i;
    long r = ui_menu(title, items, n, sel, keys, key);
    int res = r >= 0 ? map[r] : -1;
    for (size_t i = 0; i < n; i++) free(items[i]);
    free(items);
    free(map);
    return res;
}

static void cmd_open_link(void)
{
    msgbody *b = body_with_lines();
    if (!b) return;
    if (!b->nlinks) {
        ui_message("No links in this message");
        return;
    }
    int key = 0;
    int k = choose_link("Links  (RET open, y copy)", b, &key, "y");
    if (k < 0) return;
    if (key == 'y') {
        ui_copy(b->links[k].url, 1);
        ui_copy(b->links[k].url, 0);
        ui_message("Copied %s", b->links[k].url);
        return;
    }
    open_link(k);
}

static void cmd_copy_link(void)
{
    msgbody *b = body_with_lines();
    if (!b) return;
    int k = link_cur;
    if (k < 0 && b->nlinks == 1) k = 0;
    if (k < 0 && b->nlinks > 1) k = choose_link("Copy link", b, NULL, NULL);
    if (k < 0) {
        if (!b->nlinks) ui_message("No links in this message");
        return;
    }
    ui_copy(b->links[k].url, 1);
    ui_copy(b->links[k].url, 0);
    ui_message("Copied %s", b->links[k].url);
}

/* move the keyboard focus to the next / previous link in the message */
static void link_step(int dir, const char *fallback)
{
    if (A->focus != FOCUS_BODY && !A->zoom) {
        const command_t *c = command_find(fallback);
        if (c) c->fn();
        return;
    }
    msgbody *b = body_with_lines();
    if (!b) return;
    if (!nlspans) {
        ui_message("No links in this message");
        return;
    }
    long h = body_height();
    int next = -1;
    if (link_cur >= 0) {
        int occ = b->links[link_cur].occ;
        for (int k = link_cur + dir; k >= 0 && (size_t)k < b->nlinks; k += dir)
            if (link_line(k) >= 0 && b->links[k].occ != occ) { next = k; break; }
    } else if (dir > 0) {
        for (size_t k = 0; k < b->nlinks; k++)
            if (link_line((int)k) >= A->btop) { next = (int)k; break; }
    } else {
        for (int k = (int)b->nlinks - 1; k >= 0; k--) {
            long ln = link_line(k);
            if (ln >= 0 && ln < A->btop + h) { next = k; break; }
        }
    }
    if (next < 0) {
        ui_message(dir > 0 ? "No more links below" : "No more links above");
        return;
    }
    /* focus the first piece of a link split by the layout */
    for (int k = 0; k < next; k++)
        if (b->links[k].occ == b->links[next].occ && link_line(k) >= 0) { next = k; break; }
    link_cur = next;
    long ln = link_line(next);
    if (ln < A->btop || ln >= A->btop + h) body_scroll(ln - h / 3 - A->btop);
    link_announce(next);
}

/* ---- view in browser ------------------------------------------------ */

typedef struct { mime_part *html; mime_part **cids; size_t ncids; } html_find;

static int find_html_cb(mime_part *p, void *ud)
{
    html_find *f = ud;
    if (!p->type) return 0;
    if (!f->html && !strcmp(p->type, "text/html")) f->html = p;
    if (mime_part_header(p, "Content-ID")) {
        f->cids = xrealloc(f->cids, (f->ncids + 1) * sizeof(mime_part *));
        f->cids[f->ncids++] = p;
    }
    return 0;
}

static strlist browser_files;

static void browser_files_cleanup(void)
{
    for (size_t i = 0; i < browser_files.n; i++) unlink(browser_files.v[i]);
    sl_free(&browser_files);
}

/* replace cid: references by data: urls so inline images show */
static char *inline_cids(const char *html, const html_find *f)
{
    strbuf b;
    sb_init(&b);
    const char *p = html;
    for (const char *c; (c = str_istr(p, "cid:")) != NULL;) {
        sb_addn(&b, p, (size_t)(c - p));
        const char *e = c + 4;
        while (*e && *e != '"' && *e != '\'' && *e != ')' && *e != '>' && !isspace((unsigned char)*e))
            e++;
        mime_part *hit = NULL;
        for (size_t i = 0; i < f->ncids && !hit; i++) {
            const char *id = mime_part_header(f->cids[i], "Content-ID");
            while (*id == ' ' || *id == '<') id++;
            size_t il = strcspn(id, "> \r\n");
            if (il == (size_t)(e - c - 4) && !strncmp(id, c + 4, il)) hit = f->cids[i];
        }
        if (hit) {
            size_t dl;
            unsigned char *data = mime_part_decode(hit, &dl);
            char *b64 = base64_encode(data, dl, 0);
            sb_printf(&b, "data:%s;base64,%s", hit->type, b64);
            free(b64);
            free(data);
        } else {
            sb_addn(&b, c, (size_t)(e - c));
        }
        p = e;
    }
    sb_add(&b, p);
    return sb_steal(&b);
}

static void cmd_view_in_browser(void)
{
    msgbody *b = mail_current_body();
    if (!b) return;
    html_find f = {0};
    mime_msg *content = b->inner ? b->inner : b->mm;
    mime_walk(content->root, find_html_cb, &f);
    if (!f.html) {
        ui_message("This message has no HTML part");
        free(f.cids);
        return;
    }
    char *html = mime_part_text(f.html);
    char *full = inline_cids(html, &f);
    free(html);
    free(f.cids);
    /* the text is UTF-8 now, whatever the document claims */
    char *doc = xasprintf("<meta charset=\"utf-8\">\n%s", full);
    free(full);
    char *path = make_tempfile(".html");
    if (!path || write_file(path, doc, strlen(doc)) != 0) {
        ui_error("Cannot write a temporary file");
        free(path);
        free(doc);
        return;
    }
    free(doc);
    if (!browser_files.n) atexit(browser_files_cleanup);
    sl_push(&browser_files, path);
    const char *bc = cfg_get(&A->cfg, "ui", "browser_command");
    if (str_empty(bc)) bc = A->s.open_command;
    char *q = shell_quote(path);
    char *cmd = strstr(bc, "%s") ? str_subst(bc, "%s", q) : xasprintf("%s %s", bc, q);
    char *bg = xasprintf("(%s) >/dev/null 2>&1 &", cmd);
    if (system(bg) != 0) ui_error("Could not run %s", bc);
    else ui_message("Opened the HTML part in the browser");
    free(bg);
    free(cmd);
    free(q);
    free(path);
}

/* ---- remote images ---------------------------------------------------- */

#define REMOTE_MAX 60                     /* pictures per message */
#define REMOTE_BYTES (8L * 1024 * 1024)   /* per picture */

typedef struct {
    strbuf data;
    int too_big;
} fetch_buf;

static size_t fetch_write(char *p, size_t sz, size_t nm, void *ud)
{
    fetch_buf *f = ud;
    size_t n = sz * nm;
    if (f->data.len + n > (size_t)REMOTE_BYTES) {
        f->too_big = 1;
        return 0;
    }
    sb_addn(&f->data, p, n);
    return n;
}

/* fetch the remote pictures of the message: only on request, http(s)
 * only, limited in number, size and time, without cookies or referer */
static void cmd_load_remote_images(void)
{
    msgbody *b = mail_current_body();
    if (!b) return;
    if (!A->sixel_ok) {
        ui_message("This terminal does not show images (see images in hoopoerc(5))");
        return;
    }
    if (!b->remote.n) {
        ui_message(b->remote_ok ? "Remote images are loaded" : "No remote images in this message");
        return;
    }
    size_t n = HP_MIN(b->remote.n, (size_t)REMOTE_MAX);
    CURLM *multi = curl_multi_init();
    if (!multi) return;
    curl_multi_setopt(multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, 6L);
    CURL **easy = xcalloc(n, sizeof(CURL *));
    fetch_buf *bufs = xcalloc(n, sizeof(fetch_buf));
    char **urls = xcalloc(n, sizeof(char *));
    for (size_t i = 0; i < n; i++) {
        urls[i] = xstrdup(b->remote.v[i]);
        sb_init(&bufs[i].data);
        CURL *c = curl_easy_init();
        if (!c) continue;
        curl_easy_setopt(c, CURLOPT_URL, urls[i]);
        curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
        curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)REMOTE_BYTES);
        curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(c, CURLOPT_USERAGENT, "Mozilla/5.0");
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, fetch_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &bufs[i]);
        curl_multi_add_handle(multi, c);
        easy[i] = c;
    }
    int running = 1;
    size_t done = 0;
    int cancelled = 0;
    while (running && !cancelled) {
        ui_busy("Loading remote images %zu/%zu  (C-g cancels)", done, n);
        curl_multi_perform(multi, &running);
        CURLMsg *msg;
        int left;
        while ((msg = curl_multi_info_read(multi, &left)) != NULL)
            if (msg->msg == CURLMSG_DONE) done++;
        if (running) curl_multi_poll(multi, NULL, 0, 200, NULL);
        /* C-g stops */
        timeout(0);
        int ch = getch();
        if (ch == 7) cancelled = 1;
        else if (ch != ERR) ungetch(ch);
    }
    size_t ok = 0;
    for (size_t i = 0; i < n; i++) {
        long code = 0;
        int good = 0;
        if (easy[i]) {
            curl_easy_getinfo(easy[i], CURLINFO_RESPONSE_CODE, &code);
            good = !cancelled && code >= 200 && code < 300 && bufs[i].data.len && !bufs[i].too_big;
            curl_multi_remove_handle(multi, easy[i]);
            curl_easy_cleanup(easy[i]);
        }
        bsrc e;
        memset(&e, 0, sizeof(e));
        e.src = urls[i];
        if (good) {
            e.len = bufs[i].data.len;
            e.data = (unsigned char *)sb_steal(&bufs[i].data);
            ok++;
        } else {
            e.failed = 1;
            sb_free(&bufs[i].data);
        }
        b->srcs = xrealloc(b->srcs, (b->nsrcs + 1) * sizeof(bsrc));
        b->srcs[b->nsrcs++] = e;
    }
    curl_multi_cleanup(multi);
    free(easy);
    free(bufs);
    free(urls);
    b->remote_ok = 1;
    lines_free();
    body_render(b, body_w_hint > 20 ? body_w_hint : HP_MAX(40, COLS - 4));
    ui_force_full_redraw();
    if (cancelled) ui_message("Cancelled");
    else ui_message("Loaded %zu of %zu remote image%s", ok, n, n == 1 ? "" : "s");
}

static void cmd_forward_link(void) { link_step(1, "toggle-view"); }
static void cmd_backward_link(void) { link_step(-1, "other-pane"); }

static void cmd_refresh(void)
{
    mail_check_new(0);
}

static void cmd_update_folders(void)
{
    if (!A->imap && app_connect() < 0) return;
    ui_busy("Updating folders…");
    if (app_load_folders() < 0) return;
    for (size_t i = 0; i < A->nfolders; i++) {
        if (A->folders[i].noselect) continue;
        ui_busy("Counting %s…", A->folders[i].display);
        imap_status(A->imap, &A->folders[i]);
    }
    if (A->cur_folder >= 0) {
        unsigned ex;
        imap_select(A->imap, A->folders[A->cur_folder].name, 0, &ex);
    }
    ui_message("Folder list updated");
}

static void cmd_goto_message(void)
{
    char *s = ui_read("Go to message number: ", NULL, NULL, HIST_GENERIC);
    if (!s) return;
    long n = atol(s);
    free(s);
    if (n >= 1 && n <= (long)A->norder) {
        A->sel = n - 1;
        selection_changed();
    }
}

const command_t mail_commands[] = {
    {"next-message", cmd_next_message, VM_MAIL, "Select the next message"},
    {"previous-message", cmd_prev_message, VM_MAIL, "Select the previous message"},
    {"next-line", cmd_next_line, VM_MAIL, "Next line in the focused pane"},
    {"previous-line", cmd_prev_line, VM_MAIL, "Previous line in the focused pane"},
    {"scroll-up", cmd_scroll_up, VM_MAIL, "Page down in the focused pane"},
    {"scroll-down", cmd_scroll_down, VM_MAIL, "Page up in the focused pane"},
    {"beginning-of-buffer", cmd_bob, VM_MAIL, "First message / top"},
    {"end-of-buffer", cmd_eob, VM_MAIL, "Last message / bottom"},
    {"scroll-message-or-next", cmd_scroll_msg_or_next, VM_MAIL,
     "Page through the message, then go to the next"},
    {"scroll-message-back", cmd_scroll_msg_back, VM_MAIL, "Page back in the message"},
    {"scroll-message-line-up", cmd_msg_line_up, VM_MAIL, "Scroll the message one line"},
    {"scroll-message-line-down", cmd_msg_line_down, VM_MAIL, "Scroll the message back one line"},
    {"next-unread", cmd_next_unread, VM_MAIL, "Next unread message"},
    {"previous-unread", cmd_prev_unread, VM_MAIL, "Previous unread message"},
    {"toggle-zoom", cmd_toggle_zoom, VM_MAIL, "Maximise the message / open folder"},
    {"zoom-message", cmd_zoom, VM_MAIL, "Show only the message (C-x 1)"},
    {"unzoom-message", cmd_unzoom, VM_MAIL, "Split list and message (C-x 2)"},
    {"other-pane", cmd_other_pane, VM_MAIL, "Move focus to the next pane"},
    {"quit-window", cmd_quit_window, VM_MAIL, "Unzoom / leave search / quit"},
    {"toggle-sidebar", cmd_toggle_sidebar, VM_MAIL, "Show or hide the folder sidebar"},
    {"copy-selection", cmd_copy_selection, VM_MAIL, "Copy the mouse selection to the clipboard"},
    {"search", cmd_search, VM_MAIL, "Server-side full text search (Gmail syntax)"},
    {"search-everywhere", cmd_search_everywhere, VM_MAIL, "Search all folders"},
    {"filter", cmd_filter, VM_MAIL, "Incrementally filter the message list"},
    {"isearch-forward", cmd_isearch_forward, VM_MAIL,
     "Search the message as you type (in the message list: filter it)"},
    {"isearch-backward", cmd_isearch_backward, VM_MAIL,
     "Search the message backward as you type (in the message list: filter it)"},
    {"reply", cmd_reply, VM_MAIL, "Reply to the sender"},
    {"reply-all", cmd_reply_all, VM_MAIL, "Reply to all recipients"},
    {"forward", cmd_forward, VM_MAIL, "Forward the message"},
    {"edit-as-new", cmd_edit_as_new, VM_MAIL, "Edit a copy of the message (drafts)"},
    {"trash-message", cmd_trash, VM_MAIL, "Move to trash"},
    {"delete-message", cmd_delete, VM_MAIL, "Mark as deleted"},
    {"undelete-message", cmd_undelete, VM_MAIL, "Remove the deleted mark"},
    {"expunge", cmd_expunge, VM_MAIL, "Remove deleted messages"},
    {"move-message", cmd_move, VM_MAIL, "Move to another folder"},
    {"copy-message", cmd_copy, VM_MAIL, "Copy to another folder"},
    {"archive-message", cmd_archive, VM_MAIL, "Move to the archive folder"},
    {"flag-message", cmd_flag, VM_MAIL, "Flag (star) the message"},
    {"unflag-message", cmd_unflag, VM_MAIL, "Remove the flag"},
    {"toggle-flag", cmd_toggle_flag, VM_MAIL, "Toggle the flag"},
    {"mark-read", cmd_mark_read, VM_MAIL, "Mark as read and advance"},
    {"mark-unread", cmd_mark_unread, VM_MAIL, "Mark as unread"},
    {"attachments", cmd_attachments, VM_MAIL, "Open or save attachments"},
    {"invitation", cmd_invitation, VM_MAIL, "Respond to a meeting invitation"},
    {"toggle-headers", cmd_toggle_headers, VM_MAIL, "Show all headers"},
    {"toggle-html", cmd_toggle_html, VM_MAIL, "Switch between plain text and HTML"},
    {"view-raw", cmd_view_raw, VM_MAIL, "Show the message source"},
    {"decrypt-inline", cmd_decrypt_inline, VM_MAIL, "Decrypt a PGP block embedded among other text"},
    {"pipe-message", cmd_pipe, VM_MAIL, "Pipe the message to a shell command"},
    {"open-link", cmd_open_link, VM_MAIL, "Choose a link of the message to open or copy"},
    {"forward-link", cmd_forward_link, VM_MAIL,
     "Focus the next link (in the message pane; elsewhere toggle-view)"},
    {"backward-link", cmd_backward_link, VM_MAIL,
     "Focus the previous link (in the message pane; elsewhere other-pane)"},
    {"load-remote-images", cmd_load_remote_images, VM_MAIL,
     "Fetch the remote images of the message (never done automatically)"},
    {"view-in-browser", cmd_view_in_browser, VM_MAIL, "Open the HTML part in a web browser"},
    {"copy-link", cmd_copy_link, VM_MAIL, "Copy the focused link to clipboard and primary"},
    {"refresh", cmd_refresh, VM_MAIL, "Check for new mail"},
    {"update-folders", cmd_update_folders, VM_MAIL, "Refresh folders and unread counts"},
    {"goto-message", cmd_goto_message, VM_MAIL, "Jump to message number"},
};
const size_t n_mail_commands = ARRAY_LEN(mail_commands);
