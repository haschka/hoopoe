/* ui_cal.c - calendar view: month, week, day and agenda views */
#include "config.h"
#include "app.h"
#include "ui.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <curses.h>

int send_itip(const cal_event *ev, const char *ics, const char *method, const char *to,
              const char *subject, const char *body);

/* ======================================================================
 * time helpers
 * ====================================================================== */

static time_t add_days(time_t t, int n)
{
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_mday += n;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

static time_t add_months(time_t t, int n)
{
    struct tm tm;
    localtime_r(&t, &tm);
    int mday = tm.tm_mday;
    tm.tm_mday = 1;
    tm.tm_mon += n;
    tm.tm_isdst = -1;
    time_t first = mktime(&tm);
    localtime_r(&first, &tm);
    /* clamp day to month length */
    static const int ml[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int y = tm.tm_year + 1900;
    int len = ml[tm.tm_mon] + (tm.tm_mon == 1 && ((y % 4 == 0 && y % 100) || y % 400 == 0));
    tm.tm_mday = HP_MIN(mday, len);
    tm.tm_isdst = -1;
    return mktime(&tm);
}

static time_t month_start(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_mday = 1;
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

static int weekday(time_t t) /* 0 = first day of week */
{
    struct tm tm;
    localtime_r(&t, &tm);
    return (tm.tm_wday - A->s.week_start + 7) % 7;
}

static time_t week_start(time_t t)
{
    return add_days(day_start(t), -weekday(t));
}

static int same_day(time_t a, time_t b)
{
    return day_start(a) == day_start(b);
}

static int is_today(time_t t)
{
    return same_day(t, time(NULL));
}

static void fmt_time(time_t t, char *buf, size_t n)
{
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, n, "%H:%M", &tm);
}

/* ======================================================================
 * data
 * ====================================================================== */

static unsigned cal_gen = 1;          /* bumped when calendar data changes */
static cal_instance *inst;
static size_t ninst;
static time_t inst_from, inst_to;
static unsigned inst_gen;

void cal_changed(void)
{
    cal_gen++;
}

static void instances_for(time_t from, time_t to)
{
    if (inst && inst_from == from && inst_to == to && inst_gen == cal_gen) return;
    free(inst);
    inst = NULL;
    ninst = cal_instances(&A->cal, from, to, &inst);
    inst_from = from;
    inst_to = to;
    inst_gen = cal_gen;
}

/* CalDAV calendars with a user but no password/token: reuse the IMAP
 * password when the user names match (like SMTP), else ask once. Without
 * this an empty password is sent and the server answers 401. */
static void ensure_cal_secrets(void)
{
    for (size_t i = 0; i < A->cal.ncals; i++) {
        calendar_t *c = &A->cal.cals[i];
        if (c->type != CAL_CALDAV || c->pass || !str_empty(c->oauth_token) || str_empty(c->user))
            continue;
        if (A->s.imap.pass && A->s.imap.user && str_ieq(c->user, A->s.imap.user)) {
            c->pass = xstrdup(A->s.imap.pass);
            continue;
        }
        /* same user as an earlier calendar: don't ask twice */
        for (size_t j = 0; j < i && !c->pass; j++)
            if (A->cal.cals[j].type == CAL_CALDAV && A->cal.cals[j].pass &&
                str_ieq(A->cal.cals[j].user, c->user))
                c->pass = xstrdup(A->cal.cals[j].pass);
        if (c->pass) continue;
        char *p = xasprintf("CalDAV password for %s (%s): ", c->user, c->name);
        c->pass = ui_read_password(p);
        free(p);
    }
}

void cal_ensure_loaded(int force)
{
    if (!A->cal.ncals) return;
    ensure_cal_secrets();
    time_t sel = A->cal_sel ? A->cal_sel : day_start(time(NULL));
    if (!force && A->cal_loaded && sel >= add_days(A->cal.loaded_from, 40) &&
        sel < add_days(A->cal.loaded_to, -40))
        return;
    ui_busy("Loading calendars…");
    time_t from = add_months(month_start(sel), -3);
    time_t to = add_months(month_start(sel), 9);
    int fails = cal_load_all(&A->cal, from, to);
    A->cal_loaded = 1;
    cal_gen++;
    if (fails) {
        for (size_t i = 0; i < A->cal.ncals; i++)
            if (A->cal.cals[i].error) {
                ui_error("Calendar %s: %s", A->cal.cals[i].name, A->cal.cals[i].error);
                break;
            }
    } else {
        size_t n = 0;
        for (size_t i = 0; i < A->cal.ncals; i++) n += A->cal.cals[i].nev;
        ui_message("%zu events in %zu calendar%s", n, A->cal.ncals, A->cal.ncals == 1 ? "" : "s");
    }
}

/* instances overlapping a given day, in order */
static size_t day_instances(time_t day, cal_instance **out)
{
    time_t d0 = day_start(day), d1 = add_days(d0, 1);
    instances_for(add_days(week_start(month_start(d0)), -7),
                  add_days(week_start(month_start(d0)), 49));
    if (d0 < inst_from || d1 > inst_to) {
        /* outside cache window (agenda): compute directly */
        cal_instance *tmp = NULL;
        size_t n = cal_instances(&A->cal, d0, d1, &tmp);
        *out = tmp;
        return n;
    }
    cal_instance *r = NULL;
    size_t n = 0;
    for (size_t i = 0; i < ninst; i++) {
        if (inst[i].start < d1 && (inst[i].end > d0 || (inst[i].end == inst[i].start &&
                                                         inst[i].start >= d0))) {
            r = xrealloc(r, (n + 1) * sizeof(cal_instance));
            r[n++] = inst[i];
        }
    }
    *out = r;
    return n;
}

static cal_instance selected_instance(int *ok)
{
    cal_instance *di = NULL;
    size_t n = day_instances(A->cal_sel, &di);
    cal_instance r = {0};
    *ok = 0;
    if (n) {
        if (A->cal_ev_sel >= (long)n) A->cal_ev_sel = (long)n - 1;
        if (A->cal_ev_sel < 0) A->cal_ev_sel = 0;
        r = di[A->cal_ev_sel];
        *ok = 1;
    }
    free(di);
    return r;
}

static int ev_color(const cal_event *e)
{
    if (e->cal >= 0 && (size_t)e->cal < A->cal.ncals) return A->cal.cals[e->cal].color;
    return -1;
}

static int ev_cancelled(const cal_event *e)
{
    return e->status && str_ieq(e->status, "CANCELLED");
}

/* ======================================================================
 * event styling
 * ====================================================================== */

static int ev_muted(const cal_event *e)
{
    return ev_cancelled(e) || cal_my_partstat(e, A->me.v) == PS_DECLINED;
}

/* a short ASCII marker for events that need attention */
static const char *ev_prefix(const cal_event *e)
{
    int ps = cal_my_partstat(e, A->me.v);
    if (ev_cancelled(e)) return "cancelled: ";
    if (ps == PS_NEEDS_ACTION) return "? ";
    if (ps == PS_TENTATIVE) return "~ ";
    return "";
}

/* index of an instance among the day's instances (for selection) */
static long inst_index(time_t day, const cal_instance *in)
{
    cal_instance *di = NULL;
    size_t n = day_instances(day, &di);
    long r = 0;
    for (size_t i = 0; i < n; i++)
        if (di[i].ev == in->ev && di[i].start == in->start) { r = (long)i; break; }
    free(di);
    return r;
}

static const char *wd_short[] = {"Su", "Mo", "Tu", "We", "Th", "Fr", "Sa"};
static const char *wd_name[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};

static int day_has_events(time_t d)
{
    cal_instance *di = NULL;
    size_t n = day_instances(d, &di);
    free(di);
    return n > 0;
}

/* ======================================================================
 * geometry
 * ====================================================================== */

typedef struct {
    int y, x, h, w; /* frame */
    int sw;         /* divider offset (0: no sidebar) */
    int mx, mw;     /* main pane inner columns */
    int my, mh;     /* main pane inner rows */
} clayout;

static clayout CL;

/* ======================================================================
 * mini month (sidebar)
 * ====================================================================== */

static void draw_mini_month(int y, int x, int w, time_t month, int header)
{
    struct tm tm;
    localtime_r(&month, &tm);
    int gx = x + HP_MAX(0, (w - 20) / 2);
    if (header) {
        char title[64];
        strftime(title, sizeof(title), "%B %Y", &tm);
        put_str(y, gx + (20 - u8_width(title)) / 2, 20, sty(C_CAL_HEADER), title);
        y++;
    }
    for (int i = 0; i < 7; i++) {
        int wd = (i + A->s.week_start) % 7;
        put_str(y, gx + i * 3, 2, (wd == 0 || wd == 6) ? sty(C_CAL_WEEKEND) : sty(C_LABEL),
                wd_short[wd]);
    }
    time_t ms = month_start(month);
    time_t d = week_start(ms);
    for (int row = 0; row < 6; row++) {
        for (int c = 0; c < 7; c++) {
            struct tm dt;
            localtime_r(&d, &dt);
            if (dt.tm_mon == tm.tm_mon) {
                char num[4];
                snprintf(num, sizeof(num), "%2d", dt.tm_mday);
                int a = sty(C_NORMAL);
                if (dt.tm_wday == 0 || dt.tm_wday == 6) a = sty(C_CAL_WEEKEND);
                if (day_has_events(d)) a = sty(C_ACCENT);
                if (same_day(d, A->cal_sel)) a = sty(C_CAL_SEL);
                if (is_today(d)) a = sty(C_CAL_TODAY);
                put_str(y + 1 + row, gx + c * 3, 2, a, num);
                ui_hit_add(y + 1 + row, gx + c * 3, 1, 2, HIT_CAL_DAY, (long)d, 0);
            }
            d = add_days(d, 1);
        }
    }
}

/* ======================================================================
 * month view
 * ====================================================================== */

static void draw_month(void)
{
    int y = CL.my, x = CL.mx, h = CL.mh, w = CL.mw;
    time_t ms = month_start(A->cal_sel);
    time_t gs = week_start(ms);
    instances_for(gs, add_days(gs, 42));
    struct tm mt;
    localtime_r(&ms, &mt);
    int cw = (w + 1) / 7;           /* cell width including its right rule */
    int lastw = w - 6 * cw;         /* the last column takes the remainder */
    int rows = 6;
    int ch = (h - 1) / rows;        /* cell height including its top rule */
    if (ch < 2) ch = 2;
    int g = sty(C_GRID);
    /* weekday header */
    for (int c = 0; c < 7; c++) {
        int wd = (c + A->s.week_start) % 7;
        put_str(y, x + c * cw + 1, cw - 1, (wd == 0 || wd == 6) ? sty(C_CAL_WEEKEND) : sty(C_LABEL),
                wd_name[wd]);
        if (c) put_str(y, x + c * cw - 1, 1, g, G.v);
    }
    int ok;
    cal_instance si = selected_instance(&ok);
    time_t d = gs;
    for (int r = 0; r < rows; r++) {
        int yy = y + 1 + r * ch;
        int cellh = r == rows - 1 ? h - 1 - r * ch : ch;
        if (yy >= y + h) break;
        /* horizontal rule joined to the frame */
        hline_u(yy, x, w, g, G.h);
        put_str(yy, x - 1, 1, sty(C_BORDER), G.lt);
        put_str(yy, x + w, 1, sty(C_BORDER), G.rt);
        for (int c = 0; c < 7; c++) {
            int xx = x + c * cw;
            int ww = c == 6 ? lastw : cw - 1;
            if (c) {
                vline_u(yy + 1, xx - 1, cellh - 1, g, G.v);
                put_str(yy, xx - 1, 1, g, G.cross);
            }
            struct tm dt;
            localtime_r(&d, &dt);
            int other = dt.tm_mon != mt.tm_mon;
            int selday = same_day(d, A->cal_sel);
            int bg = selday ? C_CAL_SEL : 0;
            if (selday)
                for (int k = 1; k < cellh; k++) fill(yy + k, xx, ww, sty(C_CAL_SEL));
            ui_hit_add(yy, xx, cellh, ww, HIT_CAL_DAY, (long)d, 0);
            char num[16];
            snprintf(num, sizeof(num), " %d ", dt.tm_mday);
            int a = other ? sty(C_CAL_OTHERMONTH) : sty(C_LABEL);
            if (is_today(d)) a = sty(C_CAL_TODAY);
            else if (selday) a = sty_on(C_ACCENT, C_CAL_SEL);
            put_str(yy, xx, ww, a, num);
            /* events */
            cal_instance *di = NULL;
            size_t n = day_instances(d, &di);
            int avail = cellh - 1;
            for (size_t i = 0; i < n && (int)i < avail; i++) {
                int ly = yy + 1 + (int)i;
                if ((int)i == avail - 1 && n > (size_t)avail) {
                    char more[32];
                    snprintf(more, sizeof(more), "+%zu more", n - i);
                    put_str(ly, xx + 1, ww - 1, bg ? sty_on(C_DIM, bg) : sty(C_DIM), more);
                    break;
                }
                cal_event *e = di[i].ev;
                int sel = ok && selday && si.ev == e && si.start == di[i].start;
                char *txt = xasprintf("%s%s", ev_prefix(e), e->summary ? e->summary : "(untitled)");
                int col = ev_color(e);
                if (e->allday || di[i].start < day_start(d)) {
                    int at = sel ? sty(C_CAL_TODAY) : ev_muted(e) ? sty(C_CAL_EVENT)
                                                                 : cal_color_attr(col, CA_CHIP);
                    fill(ly, xx, ww, at);
                    put_str_ell(ly, xx + 1, ww - 1, at, txt);
                } else {
                    char t[8];
                    fmt_time(di[i].start, t, sizeof(t));
                    int bar = bg ? cal_color_attr(col, CA_ON_SEL) : cal_color_attr(col, CA_FG);
                    put_str(ly, xx, 1, sel ? sty(C_CURSORBAR) : bar, G.bar);
                    int tx = xx + 1;
                    if (ww >= 14) tx += put_str(ly, tx, 6, bg ? sty_on(C_DIM, bg) : sty(C_DIM), t) + 1;
                    int ta = sel ? sty_on(C_ACCENT, C_CAL_SEL)
                             : ev_muted(e) ? (bg ? sty_on(C_DIM, bg) : sty(C_DIM))
                             : bg ? sty(C_CAL_SEL) & ~A_BOLD : sty(C_NORMAL);
                    put_str_ell(ly, tx, ww - (tx - xx), ta, txt);
                }
                ui_hit_add(ly, xx, 1, ww, HIT_CAL_EVENT, (long)d, (long)i);
                free(txt);
            }
            free(di);
            d = add_days(d, 1);
        }
    }
    /* column rules meet the bottom frame edge */
    for (int c = 1; c < 7; c++) put_str(CL.y + CL.h - 1, x + c * cw - 1, 1, sty(C_BORDER), G.bt);
}

/* ======================================================================
 * week / day time grid
 * ====================================================================== */

typedef struct { cal_instance in; int lane, lanes; } placed;

static size_t place_day(time_t day, placed **out, cal_instance **allday, size_t *nallday)
{
    cal_instance *di = NULL;
    size_t n = day_instances(day, &di);
    placed *p = NULL;
    size_t np = 0;
    *allday = NULL;
    *nallday = 0;
    time_t d0 = day_start(day), d1 = add_days(d0, 1);
    for (size_t i = 0; i < n; i++) {
        int multi = di[i].start < d0 && di[i].end > d1;
        if (di[i].ev->allday || multi) {
            *allday = xrealloc(*allday, (*nallday + 1) * sizeof(cal_instance));
            (*allday)[(*nallday)++] = di[i];
            continue;
        }
        p = xrealloc(p, (np + 1) * sizeof(placed));
        p[np].in = di[i];
        p[np].lane = 0;
        p[np].lanes = 1;
        np++;
    }
    free(di);
    /* greedy lane assignment within overlapping clusters */
    size_t cs = 0;
    time_t cend = 0;
    time_t lane_end[16];
    int nl = 0;
    for (size_t i = 0; i <= np; i++) {
        if (i == np || (i > cs && p[i].in.start >= cend)) {
            for (size_t j = cs; j < i; j++) p[j].lanes = nl ? nl : 1;
            if (i == np) break;
            cs = i;
            nl = 0;
        }
        int lane = -1;
        for (int l = 0; l < nl; l++)
            if (lane_end[l] <= p[i].in.start) { lane = l; break; }
        if (lane < 0) lane = nl < 16 ? nl++ : 15;
        lane_end[lane] = p[i].in.end > p[i].in.start ? p[i].in.end : p[i].in.start + 900;
        p[i].lane = lane;
        if (i == cs || lane_end[lane] > cend) cend = HP_MAX(cend, lane_end[lane]);
    }
    *out = p;
    return np;
}

static void draw_grid(time_t first, int ndays)
{
    int y = CL.my, x = CL.mx, h = CL.mh, w = CL.mw;
    int gutter = 7;
    int cw = (w - gutter) / ndays;
    if (cw < 4) cw = 4;
    int g = sty(C_GRID);
    int ok;
    cal_instance si = selected_instance(&ok);
    instances_for(add_days(week_start(month_start(first)), -7),
                  add_days(week_start(month_start(first)), 49));

    /* header: day names */
    for (int c = 0; c < ndays; c++) {
        time_t d = add_days(first, c);
        struct tm tm;
        localtime_r(&d, &tm);
        char hd[64];
        if (ndays == 1) strftime(hd, sizeof(hd), "%A %d %B", &tm);
        else snprintf(hd, sizeof(hd), "%s %d", wd_name[tm.tm_wday], tm.tm_mday);
        int xx = x + gutter + c * cw;
        int sel = same_day(d, A->cal_sel) && ndays > 1;
        int a = (tm.tm_wday == 0 || tm.tm_wday == 6) ? sty(C_CAL_WEEKEND) : sty(C_LABEL);
        if (sel) {
            fill(y, xx, cw - 1, sty(C_CAL_SEL));
            a = sty_on(C_ACCENT, C_CAL_SEL);
        }
        int hx = xx + HP_MAX(0, (cw - 1 - u8_width(hd) - 2) / 2);
        if (is_today(d)) put_pill(y, hx, cw - 1, C_CAL_TODAY, hd);
        else put_str(y, hx + 1, cw - 2, a, hd);
        ui_hit_add(y, xx, 1, cw - 1, HIT_CAL_DAY, (long)d, 0);
    }
    /* all-day rows */
    int maxall = 0;
    for (int c = 0; c < ndays; c++) {
        placed *p;
        cal_instance *ad;
        size_t na;
        place_day(add_days(first, c), &p, &ad, &na);
        maxall = HP_MAX(maxall, (int)na);
        free(p);
        free(ad);
    }
    maxall = HP_MIN(maxall, 3);
    int gy = y + 1;
    for (int c = 0; c < ndays; c++) {
        time_t d = add_days(first, c);
        placed *p;
        cal_instance *ad;
        size_t na;
        place_day(d, &p, &ad, &na);
        for (int i = 0; i < maxall && (size_t)i < na; i++) {
            const cal_event *e = ad[i].ev;
            int sel = ok && same_day(d, A->cal_sel) && si.ev == e;
            int at = sel ? sty(C_CAL_TODAY) : ev_muted(e) ? sty(C_CAL_EVENT)
                                                          : cal_color_attr(ev_color(e), CA_CHIP);
            int xx = x + gutter + c * cw;
            fill(gy + i, xx, cw - 1, at);
            char *t = xasprintf("%s%s", ev_prefix(e), e->summary ? e->summary : "");
            put_str_ell(gy + i, xx + 1, cw - 2, at, t);
            free(t);
            ui_hit_add(gy + i, xx, 1, cw - 1, HIT_CAL_EVENT, (long)d, inst_index(d, &ad[i]));
        }
        free(p);
        free(ad);
    }
    if (maxall) put_str(gy, x, gutter - 1, sty(C_CAL_HOUR), "all day");
    gy += maxall;
    hline_u(gy, x, w, g, G.h);
    put_str(gy, x - 1, 1, sty(C_BORDER), G.lt);
    put_str(gy, x + w, 1, sty(C_BORDER), G.rt);
    gy++;
    int gh = y + h - gy;
    if (gh < 2) return;

    /* time rows */
    int start_h = A->s.day_start_hour;
    int hours = 24 - start_h;
    int rph = gh >= hours * 2 ? 2 : 1; /* rows per hour */
    int vis_hours = gh / rph;
    if (vis_hours > 24) vis_hours = 24;
    if (start_h + vis_hours > 24) start_h = HP_MAX(0, 24 - vis_hours);
    for (int r = 0; r < gh; r++) {
        int hour = start_h + r / rph;
        if (hour >= 24) break;
        if (r % rph == 0) {
            char hs[16];
            snprintf(hs, sizeof(hs), "%02d:00", hour);
            put_str(gy + r, x + 1, gutter - 2, sty(C_CAL_HOUR), hs);
        }
    }
    for (int c = 0; c < ndays; c++) {
        int cx = x + gutter + c * cw;
        vline_u(gy - maxall - 2, cx - 1, gh + maxall + 2, g, G.v);
        put_str(gy - 1, cx - 1, 1, g, G.cross);
        ui_hit_add(gy, cx, gh, cw - 1, HIT_CAL_DAY, (long)add_days(first, c), 0);
        if (c) put_str(CL.y + CL.h - 1, cx - 1, 1, sty(C_BORDER), G.bt);
    }
    put_str(CL.y + CL.h - 1, x + gutter - 1, 1, sty(C_BORDER), G.bt);

    int secs_per_row = 3600 / rph;
    time_t now = time(NULL);
    for (int c = 0; c < ndays; c++) {
        time_t d = add_days(first, c);
        /* DST-safe: compute from local midnight via mktime */
        struct tm tm;
        localtime_r(&d, &tm);
        tm.tm_hour = start_h;
        tm.tm_min = tm.tm_sec = 0;
        tm.tm_isdst = -1;
        time_t vis0 = mktime(&tm);
        placed *p;
        cal_instance *ad;
        size_t na;
        size_t np = place_day(d, &p, &ad, &na);
        int colx = x + gutter + c * cw;
        int colw = cw - 1;
        /* current time line */
        long nowr = -1;
        if (same_day(now, d)) {
            nowr = (long)(now - vis0) / secs_per_row;
            if (nowr >= 0 && nowr < gh) {
                hline_u(gy + (int)nowr, colx, colw, sty(C_CAL_NOW) & ~A_BOLD, G.h);
                char ts[8];
                fmt_time(now, ts, sizeof(ts));
                put_str(gy + (int)nowr, x + 1, gutter - 2, sty(C_CAL_NOW), ts);
            }
        }
        for (size_t i = 0; i < np; i++) {
            time_t s = p[i].in.start, e = p[i].in.end > s ? p[i].in.end : s + 1800;
            long r0 = (long)(s - vis0) / secs_per_row;
            long r1 = (long)(e - vis0 + secs_per_row - 1) / secs_per_row;
            int clipped_top = 0;
            if (r1 <= 0) { r0 = 0; r1 = 1; clipped_top = 1; }
            if (r0 < 0) { r0 = 0; clipped_top = 1; }
            if (r0 >= gh) continue;
            if (r1 > gh) r1 = gh;
            if (r1 <= r0) r1 = r0 + 1;
            int lw = colw / p[i].lanes;
            int lx = colx + p[i].lane * lw;
            if (p[i].lane == p[i].lanes - 1) lw = colw - p[i].lane * lw;
            const cal_event *ev = p[i].in.ev;
            int sel = ok && same_day(d, A->cal_sel) && si.ev == ev && si.start == p[i].in.start;
            int col = ev_color(ev);
            int at = sel ? cal_color_attr(col, CA_CHIP) | A_BOLD
                     : ev_muted(ev) ? sty(C_CAL_EVENT) : cal_color_attr(col, CA_BLOCK);
            int edge = sel ? at : ev_muted(ev) ? sty_on(C_DIM, C_CAL_EVENT) : cal_color_attr(col, CA_BAR);
            int gap = (p[i].lanes > 1 && p[i].lane < p[i].lanes - 1 && lw > 3) ? 1 : 0;
            for (long r = r0; r < r1; r++) {
                fill(gy + (int)r, lx, lw - gap, at);
                put_str(gy + (int)r, lx, 1, edge, G.bar);
            }
            char t1[8], t2[8];
            fmt_time(s, t1, sizeof(t1));
            fmt_time(e, t2, sizeof(t2));
            char *l1 = xasprintf("%s%s%s", clipped_top ? "^ " : "", ev_prefix(ev),
                                 ev->summary ? ev->summary : "(untitled)");
            int tw = lw - gap - 2;
            if (r1 - r0 >= 2) {
                put_str_ell(gy + (int)r0, lx + 1, tw, at | A_BOLD, l1);
                char *l2 = xasprintf("%s-%s", t1, t2);
                put_str_ell(gy + (int)r0 + 1, lx + 1, tw, at, l2);
                free(l2);
                if (r1 - r0 >= 3 && ev->location) put_str_ell(gy + (int)r0 + 2, lx + 1, tw, at, ev->location);
            } else {
                char *one = xasprintf("%s %s", t1, l1);
                put_str_ell(gy + (int)r0, lx + 1, tw, at | A_BOLD, one);
                free(one);
            }
            free(l1);
            ui_hit_add(gy + (int)r0, lx, (int)(r1 - r0), lw - gap, HIT_CAL_EVENT, (long)d,
                       inst_index(d, &p[i].in));
        }
        free(p);
        free(ad);
    }
}

/* ======================================================================
 * agenda
 * ====================================================================== */

static void draw_agenda(void)
{
    int y = CL.my, x = CL.mx, h = CL.mh, w = CL.mw;
    time_t d = A->cal_sel;
    int row = 0;
    int ok;
    cal_instance si = selected_instance(&ok);
    time_t until = add_days(d, 60);
    time_t lastday = 0;
    cal_instance *all = NULL;
    size_t n = cal_instances(&A->cal, d, until, &all);
    ui_hit_add(y, x, h, w, HIT_CAL_AREA, 0, 0);
    if (!n) put_str(y + 1, x + 2, w - 4, sty(C_DIM), "No events in the next 60 days");
    long day_idx = 0;
    for (size_t i = 0; i < n && row < h; i++) {
        time_t ds = day_start(HP_MAX(all[i].start, d));
        if (ds != lastday) {
            if (row) row++;
            if (row >= h) break;
            struct tm tm;
            localtime_r(&ds, &tm);
            char hd[64];
            strftime(hd, sizeof(hd), "%A, %d %B %Y", &tm);
            int hx = x + 1;
            hx += put_str(y + row, hx, w - 2, sty(C_CAL_HEADER), hd);
            if (is_today(ds)) put_pill(y + row, hx + 2, 9, C_CAL_TODAY, "today");
            ui_hit_add(y + row, x, 1, w, HIT_CAL_DAY, (long)ds, 0);
            row++;
            lastday = ds;
            day_idx = 0;
        }
        if (row >= h) break;
        cal_event *e = all[i].ev;
        char when[32];
        if (e->allday) snprintf(when, sizeof(when), "all day");
        else {
            char t1[8], t2[8];
            fmt_time(all[i].start, t1, sizeof(t1));
            fmt_time(all[i].end, t2, sizeof(t2));
            snprintf(when, sizeof(when), "%s-%s", t1, t2);
        }
        int sel = ok && si.ev == e && si.start == all[i].start;
        int bg = sel ? C_SELECTED : 0;
        int yy = y + row;
        if (sel) {
            fill(yy, x, w, sty(C_SELECTED));
            put_str(yy, x, 1, sty(C_CURSORBAR), G.bar);
        }
        int col = 3;
        col += put_str(yy, x + col, 12, bg ? sty_on(C_DATE, bg) : sty(C_DATE), when);
        col = HP_MAX(col, 16);
        put_str(yy, x + col, 1, bg ? cal_color_attr(ev_color(e), CA_ON_SEL) : cal_color_attr(ev_color(e), CA_FG), G.dot);
        col += 2;
        int ea = ev_muted(e) ? (bg ? sty_on(C_DIM, bg) : sty(C_DIM))
                             : (bg ? sty(bg) : sty(C_NORMAL)) | A_BOLD;
        char *t = xasprintf("%s%s", ev_prefix(e), e->summary ? e->summary : "(untitled)");
        int right = 0;
        char *calname = NULL;
        if (A->cal.ncals > 1 && e->cal >= 0) {
            calname = xstrdup(A->cal.cals[e->cal].name);
            right = u8_width(calname) + 2;
        }
        col += put_str_ell(yy, x + col, w - col - right - 1, ea, t);
        free(t);
        if (e->location && col + 6 < w - right) {
            col += put_str(yy, x + col, 2, ea, "  ");
            col += put_str_ell(yy, x + col, w - col - right - 1, bg ? sty_on(C_DIM, bg) : sty(C_DIM),
                               e->location);
        }
        if (calname) {
            put_str_right(yy, x, w - 1, bg ? sty_on(C_DIM, bg) : sty(C_DIM), calname);
            free(calname);
        }
        ui_hit_add(yy, x, 1, w, HIT_CAL_EVENT, (long)ds, day_idx);
        day_idx++;
        row++;
    }
    free(all);
}

/* ======================================================================
 * sidebar: mini months + the selected day's events
 * ====================================================================== */

static void draw_cal_sidebar(void)
{
    int y = CL.y + 1, x = CL.x + 1, w = CL.sw - 1, h = CL.h - 2;
    draw_mini_month(y, x, w, A->cal_sel, 0);
    /* month name with previous / next buttons in the frame edge */
    char mt[64];
    struct tm tm;
    localtime_r(&A->cal_sel, &tm);
    strftime(mt, sizeof(mt), "%B %Y", &tm);
    int mtw = u8_width(mt);
    int ex = x + HP_MAX(1, (w - mtw - 8) / 2);
    ex += put_str(CL.y, ex, 1, sty(C_BORDER), " ");
    put_str(CL.y, ex, 1, sty(C_HINT_KEY), "<");
    ui_hit_add(CL.y, ex - 1, 1, 3, HIT_CAL_PREV, 1, 0);
    ex += 1;
    ex += put_str(CL.y, ex, 1, sty(C_BORDER), " ");
    ex += put_str(CL.y, ex, mtw, sty(C_TITLE), mt);
    ex += put_str(CL.y, ex, 1, sty(C_BORDER), " ");
    put_str(CL.y, ex, 1, sty(C_HINT_KEY), ">");
    ui_hit_add(CL.y, ex - 1, 1, 3, HIT_CAL_NEXT, 1, 0);
    ex += 1;
    put_str(CL.y, ex, 1, sty(C_BORDER), " ");
    int yy = y + 8;
    if (h > 26) {
        draw_mini_month(yy, x, w, add_months(month_start(A->cal_sel), 1), 1);
        yy += 9;
    }
    /* separator with the selected day */
    hline_u(yy, x, w, sty(C_BORDER), G.h);
    put_str(yy, CL.x, 1, sty(C_BORDER), G.lt);
    put_str(yy, CL.x + CL.sw, 1, sty(C_BORDER), G.rt);
    char hd[64];
    strftime(hd, sizeof(hd), is_today(A->cal_sel) ? "Today, %a %d %b" : "%A %d %b", &tm);
    edge_text(yy, x + 1, w - 2, sty(C_TITLE), hd);
    yy++;
    cal_instance *di = NULL;
    size_t n = day_instances(A->cal_sel, &di);
    if (!n) put_str(yy + 1, x + 2, w - 3, sty(C_DIM), "No events");
    for (size_t i = 0; i < n && yy < y + h; i++, yy++) {
        cal_event *e = di[i].ev;
        int sel = (long)i == A->cal_ev_sel;
        int bg = sel ? C_SELECTED : 0;
        if (sel) {
            fill(yy, x, w, sty(C_SELECTED));
            put_str(yy, x, 1, sty(C_CURSORBAR), G.bar);
        }
        char t[16] = "all day";
        if (!e->allday) fmt_time(di[i].start, t, sizeof(t));
        put_str(yy, x + 2, 7, bg ? sty_on(C_DATE, bg) : sty(C_DATE), t);
        put_str(yy, x + 10, 1, bg ? cal_color_attr(ev_color(e), CA_ON_SEL)
                                  : cal_color_attr(ev_color(e), CA_FG), G.dot);
        char *s = xasprintf("%s%s", ev_prefix(e), e->summary ? e->summary : "(untitled)");
        put_str_ell(yy, x + 12, w - 13, ev_muted(e) ? (bg ? sty_on(C_DIM, bg) : sty(C_DIM))
                                                     : bg ? sty(bg) : sty(C_NORMAL), s);
        free(s);
        ui_hit_add(yy, x, 1, w, HIT_CAL_EVENT, (long)A->cal_sel, (long)i);
    }
    free(di);
}

static void cal_titles(void)
{
    int y = CL.y;
    int x0 = CL.x + CL.sw + 2, xend = CL.x + CL.w - 2;
    char title[128];
    time_t s = A->cal_sel;
    struct tm tm;
    localtime_r(&s, &tm);
    switch (A->cal_view) {
    case CALV_MONTH: strftime(title, sizeof(title), "%B %Y", &tm); break;
    case CALV_WEEK: {
        time_t ws = week_start(s), we = add_days(ws, 6);
        struct tm a, b;
        localtime_r(&ws, &a);
        localtime_r(&we, &b);
        char wk[8], d1[32], d2[32];
        strftime(wk, sizeof(wk), "%V", &a);
        strftime(d1, sizeof(d1), a.tm_mon == b.tm_mon ? "%d" : "%d %b", &a);
        strftime(d2, sizeof(d2), "%d %b %Y", &b);
        snprintf(title, sizeof(title), "Week %s  %s %s %s", wk, d1, "-", d2);
        break;
    }
    case CALV_DAY: strftime(title, sizeof(title), "%A, %d %B %Y", &tm); break;
    default: snprintf(title, sizeof(title), "Agenda"); break;
    }
    int used = edge_text(y, x0, (xend - x0) / 2, sty(C_TITLE_FOCUS), title);
    /* prev / next */
    int px = x0 + used;
    px += put_str(y, px, 3, sty(C_HINT_KEY), " < ");
    ui_hit_add(y, px - 3, 1, 3, HIT_CAL_PREV, 0, 0);
    px += put_str(y, px, 3, sty(C_HINT_KEY), " > ");
    ui_hit_add(y, px - 3, 1, 3, HIT_CAL_NEXT, 0, 0);
    /* view switcher */
    static const char *vn[] = {"Month", "Week", "Day", "Agenda"};
    int tw = 1;
    for (int i = 0; i < 4; i++) tw += u8_width(vn[i]) + 2;
    int vx = xend - tw;
    if (vx > px + 2) {
        vx += put_str(y, vx, 1, sty(C_BORDER), " ");
        for (int i = 0; i < 4; i++) {
            int a = i == A->cal_view ? sty(C_TAB_ACTIVE) : sty(C_TAB);
            int vw = u8_width(vn[i]) + 2;
            char *t = xasprintf(" %s ", vn[i]);
            put_str(y, vx, vw, a, t);
            free(t);
            ui_hit_add(y, vx, 1, vw, HIT_CAL_VIEW, i, 0);
            vx += vw;
        }
    }
    /* bottom edge: calendars legend and errors */
    int by = CL.y + CL.h - 1;
    int lx = x0;
    if (A->cal.ncals > 1) {
        lx += put_str(by, lx, 1, sty(C_BORDER), " ");
        for (size_t i = 0; i < A->cal.ncals && lx < xend - 10; i++) {
            lx += put_str(by, lx, 1, cal_color_attr(A->cal.cals[i].color, CA_FG), G.dot);
            lx += put_str(by, lx, 1, sty(C_NORMAL), " ");
            lx += put_str(by, lx, xend - lx, sty(C_DIM), A->cal.cals[i].name);
            lx += put_str(by, lx, 2, sty(C_NORMAL), "  ");
        }
    }
    int errs = 0;
    for (size_t i = 0; i < A->cal.ncals; i++)
        if (A->cal.cals[i].error) errs++;
    if (errs) {
        char *e = xasprintf("%d calendar%s failed to load", errs, errs == 1 ? "" : "s");
        edge_text_right(by, xend, xend - lx, sty(C_WARN), e);
        free(e);
    }
}

void cal_draw(int y, int x, int h, int w)
{
    if (!A->cal_sel) A->cal_sel = day_start(time(NULL));
    memset(&CL, 0, sizeof(CL));
    CL.y = y; CL.x = x; CL.h = h; CL.w = w;
    box_u(y, x, h, w, sty(C_BORDER), NULL);
    if (!A->cal.ncals) {
        put_str(y + h / 2 - 1, x + 4, w - 8, sty(C_ACCENT), "No calendars configured.");
        put_str(y + h / 2 + 1, x + 4, w - 8, sty(C_DIM),
                "Add a [calendar NAME] section (type = local, file or caldav) to your configuration.");
        return;
    }
    if (w >= 90) CL.sw = 26;
    CL.mx = x + CL.sw + 1;
    CL.mw = w - CL.sw - 2;
    CL.my = y + 1;
    CL.mh = h - 2;
    if (CL.sw) {
        put_str(y, x + CL.sw, 1, sty(C_BORDER), G.tt);
        vline_u(y + 1, x + CL.sw, h - 2, sty(C_BORDER), G.v);
        put_str(y + h - 1, x + CL.sw, 1, sty(C_BORDER), G.bt);
        draw_cal_sidebar();
    }
    ui_hit_add(CL.my, CL.mx, CL.mh, CL.mw, HIT_CAL_AREA, 0, 0);
    switch (A->cal_view) {
    case CALV_MONTH: draw_month(); break;
    case CALV_WEEK: draw_grid(week_start(A->cal_sel), 7); break;
    case CALV_DAY: draw_grid(A->cal_sel, 1); break;
    default: draw_agenda(); break;
    }
    cal_titles();
}

const char *const *cal_hints(void)
{
    static const char *const kv[] = {
        "new-event", "new", "show-event", "details", "edit-event", "edit", "respond-to-event",
        "respond", "goto-today", "today", "cycle-view", "view", "goto-date", "go to date",
        "describe-bindings", "help", NULL};
    return kv;
}

void cal_goto_event(const cal_event *ev)
{
    if (!ev) return;
    A->cal_sel = day_start(ev->start);
    cal_ensure_loaded(0);
    cal_instance *di = NULL;
    size_t n = day_instances(A->cal_sel, &di);
    A->cal_ev_sel = 0;
    for (size_t i = 0; i < n; i++)
        if (di[i].ev->uid && ev->uid && !strcmp(di[i].ev->uid, ev->uid)) A->cal_ev_sel = (long)i;
    free(di);
    if (A->cal_view == CALV_AGENDA) A->cal_view = CALV_WEEK;
}

/* ======================================================================
 * commands
 * ====================================================================== */

static void set_day(time_t d)
{
    A->cal_sel = day_start(d);
    A->cal_ev_sel = 0;
    cal_ensure_loaded(0);
}

static void cmd_fwd_day(void) { set_day(add_days(A->cal_sel, ui_prefix_arg)); }
static void cmd_back_day(void) { set_day(add_days(A->cal_sel, -ui_prefix_arg)); }
static void cmd_fwd_week(void) { set_day(add_days(A->cal_sel, 7 * ui_prefix_arg)); }
static void cmd_back_week(void) { set_day(add_days(A->cal_sel, -7 * ui_prefix_arg)); }
static void cmd_fwd_month(void) { set_day(add_months(A->cal_sel, ui_prefix_arg)); }
static void cmd_back_month(void) { set_day(add_months(A->cal_sel, -ui_prefix_arg)); }
static void cmd_fwd_year(void) { set_day(add_months(A->cal_sel, 12 * ui_prefix_arg)); }
static void cmd_back_year(void) { set_day(add_months(A->cal_sel, -12 * ui_prefix_arg)); }
static void cmd_bow(void) { set_day(week_start(A->cal_sel)); }
static void cmd_eow(void) { set_day(add_days(week_start(A->cal_sel), 6)); }
static void cmd_bom(void) { set_day(month_start(A->cal_sel)); }
static void cmd_eom(void) { set_day(add_days(month_start(add_months(month_start(A->cal_sel), 1)), -1)); }
static void cmd_today(void) { set_day(time(NULL)); }

static void cmd_goto_date(void)
{
    char *s = ui_read("Go to date: ", NULL, NULL, HIST_GENERIC);
    if (!s) return;
    time_t d = cal_parse_date(s, A->cal_sel);
    if (d == (time_t)-1) ui_error("Cannot parse date '%s'", s);
    else set_day(d);
    free(s);
}

static void cmd_month(void) { A->cal_view = CALV_MONTH; }
static void cmd_week(void) { A->cal_view = CALV_WEEK; }
static void cmd_day(void) { A->cal_view = CALV_DAY; }
static void cmd_agenda(void) { A->cal_view = CALV_AGENDA; }
static void cmd_cycle(void) { A->cal_view = (A->cal_view + 1) % 4; }

static void step_event(int dir)
{
    cal_instance *di = NULL;
    size_t n = day_instances(A->cal_sel, &di);
    free(di);
    long ns = A->cal_ev_sel + dir;
    if (ns >= 0 && ns < (long)n) {
        A->cal_ev_sel = ns;
        return;
    }
    /* move to the next/previous day with events */
    time_t d = A->cal_sel;
    for (int i = 0; i < 366; i++) {
        d = add_days(d, dir);
        if (d < A->cal.loaded_from || d >= A->cal.loaded_to) {
            A->cal_sel = d;
            cal_ensure_loaded(0);
        }
        size_t m = day_instances(d, &di);
        free(di);
        if (m) {
            A->cal_sel = d;
            A->cal_ev_sel = dir > 0 ? 0 : (long)m - 1;
            return;
        }
    }
    ui_message("No more events");
}

static void cmd_next_event(void) { step_event(1); }
static void cmd_prev_event(void) { step_event(-1); }

static cal_event *current_event(void)
{
    int ok;
    cal_instance si = selected_instance(&ok);
    return ok ? si.ev : NULL;
}

static void cmd_show_event(void)
{
    cal_event *e = current_event();
    if (!e) {
        ui_message("No event selected");
        return;
    }
    char *d = cal_event_describe(e);
    strbuf b;
    sb_init(&b);
    sb_add(&b, d ? d : "");
    if (e->cal >= 0 && (size_t)e->cal < A->cal.ncals)
        sb_printf(&b, "\n\nCalendar: %s", A->cal.cals[e->cal].name);
    ui_pager(e->summary ? e->summary : "Event", b.s);
    sb_free(&b);
    free(d);
}

static void fill_attendees(cal_event *ev, const char *list)
{
    mail_addr *ad;
    size_t n = addr_parse(list, &ad);
    ev->att = n ? xcalloc(n, sizeof(cal_attendee)) : NULL;
    ev->natt = 0;
    for (size_t i = 0; i < n; i++) {
        if (str_empty(ad[i].email)) continue;
        cal_attendee *a = &ev->att[ev->natt++];
        a->email = xstrdup(ad[i].email);
        a->name = xstrdup(ad[i].name);
        a->partstat = PS_NEEDS_ACTION;
        a->rsvp = 1;
    }
    addr_free(ad, n);
}

/* store an event and optionally send invitations */
static void save_event(cal_event *ev, long ci, int is_update)
{
    char *ics = cal_build(ev, NULL);
    char *err = NULL;
    if (cal_put(&A->cal, (size_t)ci, ics, &err) < 0) {
        ui_error("Saving event failed: %s", err ? err : "?");
        free(err);
        free(ics);
        return;
    }
    cal_gen++;
    free(ics);
    if (ev->natt && ev->organizer && is_me(ev->organizer)) {
        char *p = xasprintf("Send %s to %zu attendee%s?", is_update ? "update" : "invitation",
                            ev->natt, ev->natt == 1 ? "" : "s");
        if (ui_yes_no(p)) {
            char *req = cal_build(ev, "REQUEST");
            if (event_send_invites(req, ev, "REQUEST") == 0) ui_message("Invitations sent");
            free(req);
        } else {
            ui_message("Event saved");
        }
        free(p);
    } else {
        ui_message("Event saved to %s", A->cal.cals[ci].name);
    }
}

/* ======================================================================
 * event form
 *
 * One screen with all fields of an event. Every field says what it
 * accepts, and what was understood is shown next to it as you type
 * ("Friday, 4 December 2026", "1 h 30 min") or why it is not accepted.
 * ==================================================================== */

enum { F_TITLE, F_CAL, F_ALLDAY, F_SDATE, F_STIME, F_EDATE, F_ETIME, F_REPEAT, F_LOC,
       F_INVITE, F_NOTES, F_SAVE, F_CANCEL, F_N };
enum { FK_TEXT, FK_CHOICE, FK_CHECK, FK_BUTTON };

static const struct { const char *label; const char *rrule; } repeat_opts[] = {
    {"never", NULL},
    {"every day", "FREQ=DAILY"},
    {"every weekday (Mon-Fri)", "FREQ=WEEKLY;BYDAY=MO,TU,WE,TH,FR"},
    {"every week", "FREQ=WEEKLY"},
    {"every 2 weeks", "FREQ=WEEKLY;INTERVAL=2"},
    {"every month", "FREQ=MONTHLY"},
    {"every year", "FREQ=YEARLY"},
};
#define N_REPEAT ((int)ARRAY_LEN(repeat_opts))

typedef struct {
    strbuf v[F_N];
    size_t cur[F_N];
    int focus;
    int allday;
    long cal;         /* calendar index */
    int repeat;       /* index into repeat_opts, N_REPEAT: keep custom rule */
    const char *custom_rrule;
    int is_edit;
    const cal_event *self; /* the event being edited */
    char *notes;      /* description (multi-line) */
    char *error;      /* shown at the bottom until the next key */
    /* screen positions of fields, for the mouse */
    int fy[F_N], fx[F_N], fw[F_N];
} eform;

static int field_kind(int f)
{
    switch (f) {
    case F_CAL: case F_REPEAT: return FK_CHOICE;
    case F_ALLDAY: return FK_CHECK;
    case F_SAVE: case F_CANCEL: return FK_BUTTON;
    default: return FK_TEXT;
    }
}

static int field_active(const eform *fm, int f)
{
    if (fm->allday && (f == F_STIME || f == F_ETIME)) return 0;
    if (f == F_CAL && fm->is_edit) return 0; /* moving between calendars: not here */
    return 1;
}

static void fset(eform *fm, int f, const char *s)
{
    fm->v[f].len = 0;
    fm->v[f].s[0] = 0;
    sb_add(&fm->v[f], s ? s : "");
    fm->cur[f] = fm->v[f].len;
}

static void fmt_date(time_t t, char *buf, size_t n)
{
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, n, "%Y-%m-%d", &tm);
}

static time_t at_time(time_t day, int secs)
{
    struct tm t;
    localtime_r(&day, &t);
    t.tm_hour = secs / 3600;
    t.tm_min = (secs % 3600) / 60;
    t.tm_sec = 0;
    t.tm_isdst = -1;
    return mktime(&t);
}

/* parse the form; NULL if fine, else what is wrong (and *bad = field) */
static const char *form_times(const eform *fm, time_t *start, time_t *end, int *bad)
{
    time_t sd = cal_parse_date(fm->v[F_SDATE].s, A->cal_sel);
    if (sd == (time_t)-1) { *bad = F_SDATE; return "The start date is not understood. Try 2026-12-04, 4.12., fri or +3."; }
    time_t ed = str_empty(fm->v[F_EDATE].s) ? sd : cal_parse_date(fm->v[F_EDATE].s, sd);
    if (ed == (time_t)-1) { *bad = F_EDATE; return "The end date is not understood. Try 2026-12-04, 4.12., fri or +3, or leave it empty."; }
    if (fm->allday) {
        if (ed < sd) { *bad = F_EDATE; return "The event ends before it starts."; }
        *start = sd;
        *end = add_days(ed, 1);
        return NULL;
    }
    int st = cal_parse_time(fm->v[F_STIME].s);
    if (st < 0) { *bad = F_STIME; return "The start time is not understood. Try 14:00, 9.30, 2pm or noon."; }
    int et;
    const char *e = fm->v[F_ETIME].s;
    if (str_empty(e)) et = st + 3600;
    else if ((et = cal_parse_time(e)) < 0) {
        int d = cal_parse_duration(e);
        if (d <= 0) { *bad = F_ETIME; return "The end is not understood. Give a time (15:30) or a duration (90, 1h30)."; }
        *start = at_time(sd, st);
        *end = *start + d;
        return NULL;
    }
    *start = at_time(sd, st);
    *end = at_time(ed, et % 86400);
    if (et >= 86400) *end = add_days(*end, 1);
    if (*end <= *start) { *bad = F_ETIME; return "The event ends before it starts."; }
    return NULL;
}

static void duration_text(time_t a, time_t b, char *buf, size_t n)
{
    long m = (long)(b - a) / 60;
    long d = m / 1440, h = (m % 1440) / 60, mi = m % 60;
    char t[64] = "";
    if (d) snprintf(t + strlen(t), sizeof(t) - strlen(t), "%ld day%s ", d, d == 1 ? "" : "s");
    if (h) snprintf(t + strlen(t), sizeof(t) - strlen(t), "%ld h ", h);
    if (mi || (!d && !h)) snprintf(t + strlen(t), sizeof(t) - strlen(t), "%ld min", mi);
    snprintf(buf, n, "%s", str_trim(t));
}

/* help line for the focused field */
static const char *field_help(const eform *fm)
{
    switch (fm->focus) {
    case F_TITLE: return "What the event is called.";
    case F_CAL: return "Calendar to store it in.  SPC or left/right to change.";
    case F_ALLDAY: return "SPC toggles.  All-day events have dates but no times.";
    case F_SDATE: case F_EDATE:
        return "Date: 2026-12-04, 4.12.2026, 4.12., today, tomorrow, fri, +3 (days), +2w.  "
               "PgUp/PgDn: day earlier/later.";
    case F_STIME: return "Time: 14:00, 14.30, 9, 2pm, noon.  PgUp/PgDn: 15 minutes.";
    case F_ETIME:
        return "End time (15:30) or a duration (90, 1h, 1h30, 2d).  PgUp/PgDn: 15 minutes.";
    case F_REPEAT: return "SPC or left/right to change.";
    case F_LOC: return "A room, an address or a video call link.";
    case F_INVITE:
        return "Addresses, separated by commas.  RET: choose with address completion.  "
               "They get an invitation by mail when you save.";
    case F_NOTES: return "One line here; RET edits longer notes in your editor.";
    case F_SAVE: return "RET saves the event (also C-c C-c from any field).";
    case F_CANCEL: return "RET discards the form (also C-g).";
    }
    return "";
}

static void draw_field(eform *fm, int f, int y, int x, int w, const char *placeholder)
{
    fm->fy[f] = y;
    fm->fx[f] = x;
    fm->fw[f] = w;
    int focus = fm->focus == f;
    int active = field_active(fm, f);
    int kind = field_kind(f);
    if (kind == FK_TEXT) {
        int a = focus ? sty(C_SELECTED) : sty(C_PROMPT);
        fill(y, x, w, focus ? sty(C_SELECTED) : sty_on(C_NORMAL, C_GRID));
        if (!active) {
            put_str(y, x + 1, w - 1, sty_on(C_DIM, C_GRID), "-");
            return;
        }
        const char *t = fm->v[f].s;
        if (!*t) {
            if (placeholder) put_str(y, x + 1, w - 2, focus ? sty_on(C_DIM, C_SELECTED)
                                                         : sty_on(C_DIM, C_GRID), placeholder);
            if (focus) move(y, x + 1);
            return;
        }
        /* scroll so that the cursor is visible */
        size_t from = 0;
        int avail = w - 2;
        while (u8_nwidth(t + from, fm->cur[f] - from) > avail - 1) {
            wchar_t wc;
            from += (size_t)u8_decode(t + from, &wc);
        }
        put_str(y, x + 1, avail, focus ? a : sty_on(C_NORMAL, C_GRID), t + from);
        if (focus) move(y, x + 1 + u8_nwidth(t + from, fm->cur[f] - from));
    } else if (kind == FK_CHOICE) {
        char buf[128];
        if (f == F_CAL) {
            const calendar_t *c = &A->cal.cals[fm->cal];
            snprintf(buf, sizeof(buf), "%s", c->name);
        } else {
            snprintf(buf, sizeof(buf), "%s",
                     fm->repeat < N_REPEAT ? repeat_opts[fm->repeat].label : "custom rule (kept)");
        }
        int a = !active ? sty(C_DIM) : focus ? sty(C_SELECTED) : sty(C_NORMAL);
        int xx = x;
        if (active) xx += put_str(y, xx, 2, focus ? sty_on(C_ACCENT, C_SELECTED) : sty(C_DIM), "< ");
        if (f == F_CAL) {
            xx += put_str(y, xx, 1, cal_color_attr(A->cal.cals[fm->cal].color, CA_FG), G.dot);
            xx += put_str(y, xx, 1, a, " ");
        }
        xx += put_str(y, xx, w - (xx - x) - 2, a, buf);
        if (active) put_str(y, xx, 2, focus ? sty_on(C_ACCENT, C_SELECTED) : sty(C_DIM), " >");
        if (focus) move(y, x);
    } else if (kind == FK_CHECK) {
        put_str(y, x, 3, focus ? sty(C_SELECTED) : sty(C_NORMAL), fm->allday ? "[x]" : "[ ]");
        if (focus) move(y, x + 1);
    } else {
        const char *lab = f == F_SAVE ? (fm->is_edit ? " Save changes " : " Save ") : " Cancel ";
        put_str(y, x, w, focus ? sty(f == F_SAVE ? C_PILL_OK : C_PILL_OFF)
                                : sty_on(C_NORMAL, C_GRID), lab);
        if (focus) move(y, x);
    }
}

static void form_draw(eform *fm)
{
    ui_draw_base();
    int bw = HP_MIN(COLS - 2, 100), bh = HP_MIN(LINES - 2, 26);
    if (bw < 50) bw = COLS;
    if (bh < 20) bh = LINES;
    int bx = (COLS - bw) / 2, by = (LINES - bh) / 2;
    for (int i = 0; i < bh; i++) fill(by + i, bx, bw, sty(C_NORMAL));
    box_u(by, bx, bh, bw, sty(C_BORDER), NULL);
    edge_text(by, bx + 2, bw - 4, sty(C_TITLE_FOCUS), fm->is_edit ? "Edit event" : "New event");
    const int lx = bx + 3, fx = bx + 15, ix = bw - 18;
    int y = by + 2;
    int wide = HP_MIN(ix, 60);
    time_t s0 = 0, e0 = 0;
    int bad = -1;
    const char *err = form_times(fm, &s0, &e0, &bad);
    char info[160];

    put_str(y, lx, 11, sty(C_LABEL), "Title");
    draw_field(fm, F_TITLE, y, fx, wide, "required");
    y += 2;
    put_str(y, lx, 11, sty(C_LABEL), "Calendar");
    draw_field(fm, F_CAL, y, fx, 40, NULL);
    y++;
    put_str(y, lx, 11, sty(C_LABEL), "All day");
    draw_field(fm, F_ALLDAY, y, fx, 3, NULL);
    y += 2;

    /* starts / ends with what was understood */
    put_str(y, lx, 11, sty(C_LABEL), "Starts");
    draw_field(fm, F_SDATE, y, fx, 14, "YYYY-MM-DD");
    draw_field(fm, F_STIME, y, fx + 16, 9, "HH:MM");
    time_t sd = cal_parse_date(fm->v[F_SDATE].s, A->cal_sel);
    int ox = fx + 27;
    if (sd == (time_t)-1) {
        put_str(y, ox, bx + bw - 2 - ox, sty(C_ERROR), str_empty(fm->v[F_SDATE].s) ? "date needed"
                                                      : "not understood");
    } else {
        struct tm tm;
        localtime_r(&sd, &tm);
        strftime(info, sizeof(info), "%A, %d %B %Y", &tm);
        int st = cal_parse_time(fm->v[F_STIME].s);
        if (!fm->allday && st < 0 && !str_empty(fm->v[F_STIME].s))
            snprintf(info + strlen(info), sizeof(info) - strlen(info), ", time not understood");
        else if (!fm->allday && st >= 0)
            snprintf(info + strlen(info), sizeof(info) - strlen(info), ", %02d:%02d", st / 3600,
                     (st % 3600) / 60);
        put_str(y, ox, bx + bw - 2 - ox,
                !fm->allday && st < 0 && !str_empty(fm->v[F_STIME].s) ? sty(C_ERROR) : sty(C_ACCENT),
                info);
    }
    y++;
    put_str(y, lx, 11, sty(C_LABEL), "Ends");
    draw_field(fm, F_EDATE, y, fx, 14, "same day");
    draw_field(fm, F_ETIME, y, fx + 16, 9, "+1 h");
    if (!err) {
        char d[64];
        duration_text(s0, e0, d, sizeof(d));
        if (fm->allday) {
            long days = (long)((e0 - s0 + 43200) / 86400);
            snprintf(info, sizeof(info), "%ld day%s", days, days == 1 ? "" : "s");
        } else {
            struct tm tm;
            localtime_r(&e0, &tm);
            char et[32];
            strftime(et, sizeof(et), "%a %d %b, %H:%M", &tm);
            snprintf(info, sizeof(info), "%s  (%s)", et, d);
        }
        put_str(y, ox, bx + bw - 2 - ox, sty(C_ACCENT), info);
    } else if (bad == F_EDATE || bad == F_ETIME) {
        put_str(y, ox, bx + bw - 2 - ox, sty(C_ERROR), err);
    }
    y++;
    put_str(y, lx, 11, sty(C_LABEL), "Repeats");
    draw_field(fm, F_REPEAT, y, fx, 40, NULL);
    y += 2;
    put_str(y, lx, 11, sty(C_LABEL), "Location");
    draw_field(fm, F_LOC, y, fx, wide, "optional");
    y++;
    put_str(y, lx, 11, sty(C_LABEL), "Invite");
    draw_field(fm, F_INVITE, y, fx, wide, "optional: ada@example.org, Grace <grace@example.org>");
    y++;
    put_str(y, lx, 11, sty(C_LABEL), "Notes");
    draw_field(fm, F_NOTES, y, fx, wide, "optional");
    if (fm->notes && strchr(fm->notes, '\n')) {
        int nl = 1;
        for (const char *p = fm->notes; *p; p++) nl += *p == '\n';
        char t[32];
        snprintf(t, sizeof(t), "%d lines", nl);
        put_str(y, fx + wide + 1, 12, sty(C_DIM), t);
    }
    y += 2;
    draw_field(fm, F_SAVE, y, fx, fm->is_edit ? 14 : 6, NULL);
    draw_field(fm, F_CANCEL, y, fx + (fm->is_edit ? 16 : 8), 8, NULL);
    y += 2;

    /* help for the focused field, or the last error */
    hline_u(y, bx + 1, bw - 2, sty(C_BORDER), G.h);
    y++;
    strlist hl;
    sl_init(&hl);
    ui_wrap_text(fm->error ? fm->error : field_help(fm), bw - 6, &hl);
    for (size_t i = 0; i < hl.n && i < 2; i++)
        put_str(y + (int)i, lx, bw - 6, fm->error ? sty(C_ERROR) : sty(C_DIM), hl.v[i]);
    sl_free(&hl);
    y += 2;

    /* what else happens that day: helps to find a free slot */
    if (sd != (time_t)-1 && y < by + bh - 2) {
        cal_instance *in = NULL;
        size_t n = day_instances(sd, &in);
        put_str(y, lx, 11, sty(C_LABEL), "That day");
        if (!n) put_str(y, fx, bw - 18, sty(C_DIM), "nothing else");
        for (size_t i = 0; i < n && y < by + bh - 1; i++) {
            cal_instance *c = &in[i];
            if (fm->self && c->ev == fm->self) continue;
            char t[48];
            if (c->ev->allday) snprintf(t, sizeof(t), "all day    ");
            else {
                char a[8], b[8];
                fmt_time(c->start, a, sizeof(a));
                fmt_time(c->end, b, sizeof(b));
                snprintf(t, sizeof(t), "%s-%s", a, b);
            }
            int over = !err && !fm->allday && !c->ev->allday && c->start < e0 && c->end > s0;
            int xx = fx;
            xx += put_str(y, xx, 1, cal_color_attr(A->cal.cals[c->ev->cal].color, CA_FG), G.bar);
            xx += put_str(y, xx, 13, sty(C_DATE), " ");
            put_str(y, fx + 2, 12, sty(C_DATE), t);
            int ex = fx + 15;
            ex += put_str_ell(y, ex, bw - 30, sty(C_NORMAL),
                              c->ev->summary ? c->ev->summary : "(untitled)");
            if (over) put_str(y, ex + 1, 10, sty(C_WARN), "overlaps");
            y++;
        }
        free(in);
    }
    static const char *const keys[] = {"=TAB", "next", "=S-TAB", "back", "=PgUp/PgDn", "change",
                                       "=C-c C-c", "save", "=C-g", "cancel", NULL};
    int hx = bx + 2;
    hx += put_str(by + bh - 1, hx, 1, sty(C_BORDER), " ");
    hx += put_hints(by + bh - 1, hx, bw - 6, keys);
    put_str(by + bh - 1, hx, 1, sty(C_BORDER), " ");
    int tf = field_kind(fm->focus);
    curs_set(tf == FK_TEXT && field_active(fm, fm->focus) ? 1 : 0);
    /* the cursor was placed by draw_field of the focused field */
    if (tf == FK_TEXT) move(fm->fy[fm->focus], fm->fx[fm->focus] + 1 +
                            (fm->v[fm->focus].len ? 0 : 0));
    refresh();
}

/* rewrite what was understood in its canonical form when leaving a
 * field: "fri" becomes 2026-12-04, "2pm" 14:00, "90m" the end time */
static void form_normalize(eform *fm, int f)
{
    char b[32];
    if (f == F_SDATE || (f == F_EDATE && !str_empty(fm->v[F_EDATE].s))) {
        time_t base = f == F_EDATE ? cal_parse_date(fm->v[F_SDATE].s, A->cal_sel) : A->cal_sel;
        time_t d = cal_parse_date(fm->v[f].s, base == (time_t)-1 ? A->cal_sel : base);
        if (d != (time_t)-1) {
            fmt_date(d, b, sizeof(b));
            fset(fm, f, b);
        }
        /* an end date equal to the start says nothing */
        if (f == F_EDATE && d != (time_t)-1 && d == base) fset(fm, F_EDATE, "");
    } else if (f == F_STIME || f == F_ETIME) {
        int t = cal_parse_time(fm->v[f].s);
        if (t < 0 && f == F_ETIME) {
            int st = cal_parse_time(fm->v[F_STIME].s), du = cal_parse_duration(fm->v[f].s);
            if (st >= 0 && du > 0 && st + du < 86400) t = st + du;
        }
        if (t >= 0) {
            snprintf(b, sizeof(b), "%02d:%02d", t / 3600, (t % 3600) / 60);
            fset(fm, f, b);
        }
    }
}

static void form_move(eform *fm, int dir)
{
    form_normalize(fm, fm->focus);
    int f = fm->focus;
    for (int i = 0; i < F_N; i++) {
        f = (f + dir + F_N) % F_N;
        if (field_active(fm, f)) break;
    }
    fm->focus = f;
}

/* PgUp/PgDn, wheel, arrows on choices: change a value by a step */
static void form_step(eform *fm, int f, int dir)
{
    if (f == F_SDATE || f == F_EDATE) {
        time_t base = f == F_EDATE && str_empty(fm->v[F_EDATE].s)
                          ? cal_parse_date(fm->v[F_SDATE].s, A->cal_sel)
                          : cal_parse_date(fm->v[f].s, A->cal_sel);
        if (base == (time_t)-1) base = A->cal_sel;
        char d[32];
        fmt_date(add_days(base, dir), d, sizeof(d));
        time_t olds = cal_parse_date(fm->v[F_SDATE].s, A->cal_sel);
        fset(fm, f, d);
        /* moving the start moves the end along */
        if (f == F_SDATE && olds != (time_t)-1 && !str_empty(fm->v[F_EDATE].s)) {
            time_t oe = cal_parse_date(fm->v[F_EDATE].s, olds);
            if (oe != (time_t)-1) {
                fmt_date(add_days(oe, dir), d, sizeof(d));
                fset(fm, F_EDATE, d);
            }
        }
    } else if (f == F_STIME || f == F_ETIME) {
        int t = cal_parse_time(fm->v[f].s);
        if (t < 0 && f == F_ETIME) {
            int st = cal_parse_time(fm->v[F_STIME].s);
            int d = cal_parse_duration(fm->v[F_ETIME].s);
            t = st >= 0 ? st + (d > 0 ? d : 3600) : -1;
        }
        if (t < 0) t = 9 * 3600;
        int ost = cal_parse_time(fm->v[F_STIME].s);
        int oet = cal_parse_time(fm->v[F_ETIME].s);
        t = ((t / 900) + dir) * 900;
        if (t < 0) t += 86400;
        t %= 86400;
        char b[16];
        snprintf(b, sizeof(b), "%02d:%02d", t / 3600, (t % 3600) / 60);
        fset(fm, f, b);
        /* keep the duration when the start moves */
        if (f == F_STIME && ost >= 0 && oet >= 0) {
            int e = (oet + dir * 900 + 86400) % 86400;
            snprintf(b, sizeof(b), "%02d:%02d", e / 3600, (e % 3600) / 60);
            fset(fm, F_ETIME, b);
        }
    } else if (f == F_CAL) {
        long c = fm->cal;
        for (size_t i = 0; i < A->cal.ncals; i++) {
            c = (c + dir + (long)A->cal.ncals) % (long)A->cal.ncals;
            if (!A->cal.cals[c].readonly) break;
        }
        fm->cal = c;
    } else if (f == F_REPEAT) {
        int n = N_REPEAT + (fm->custom_rrule ? 1 : 0);
        fm->repeat = (fm->repeat + dir + n) % n;
    } else if (f == F_ALLDAY) {
        fm->allday = !fm->allday;
    }
}

static int form_validate(eform *fm)
{
    form_normalize(fm, fm->focus);
    free(fm->error);
    fm->error = NULL;
    if (str_empty(str_trim(fm->v[F_TITLE].s))) {
        fm->v[F_TITLE].len = strlen(fm->v[F_TITLE].s);
        fm->focus = F_TITLE;
        fm->error = xstrdup("The event needs a title.");
        return 0;
    }
    time_t a, b;
    int bad = -1;
    const char *err = form_times(fm, &a, &b, &bad);
    if (err) {
        fm->focus = bad;
        fm->error = xstrdup(err);
        return 0;
    }
    if (!str_empty(fm->v[F_INVITE].s)) {
        mail_addr *ad;
        size_t n = addr_parse(fm->v[F_INVITE].s, &ad);
        int ok = n > 0;
        for (size_t i = 0; i < n; i++)
            if (str_empty(ad[i].email) || !strchr(ad[i].email, '@')) ok = 0;
        addr_free(ad, n);
        if (!ok) {
            fm->focus = F_INVITE;
            fm->error = xstrdup("Not every invitee is a mail address (name <user@host>).");
            return 0;
        }
    }
    if (A->cal.cals[fm->cal].readonly) {
        fm->focus = F_CAL;
        fm->error = xasprintf("Calendar %s is read-only.", A->cal.cals[fm->cal].name);
        return 0;
    }
    return 1;
}

static void form_edit_notes(eform *fm)
{
    char *tmp = make_tempfile(".txt");
    const char *cur = fm->notes ? fm->notes : fm->v[F_NOTES].s;
    if (!tmp || write_file(tmp, cur, strlen(cur)) < 0) {
        free(tmp);
        return;
    }
    ui_edit_file(tmp);
    char *res = read_file(tmp, NULL);
    unlink(tmp);
    free(tmp);
    if (!res) return;
    size_t l = strlen(res);
    while (l && (res[l - 1] == '\n' || res[l - 1] == ' ')) res[--l] = 0;
    free(fm->notes);
    fm->notes = res;
    /* the line shows the first line */
    char *nl = strchr(res, '\n');
    char *first = nl ? xstrndup(res, (size_t)(nl - res)) : xstrdup(res);
    fset(fm, F_NOTES, first);
    free(first);
    ui_force_full_redraw();
}

/* run the form; 1 if saved (ev and *cal filled), 0 if cancelled */
static int event_form(eform *fm)
{
    int dirty = 0;
    for (;;) {
        form_draw(fm);
        int k = ui_getkey(-1);
        if (fm->error && k != KEY_MOUSE_EV) {
            free(fm->error);
            fm->error = NULL;
        }
        int f = fm->focus;
        if (k == KEY_MOUSE_EV) {
            const mouse_ev *me = ui_last_mouse();
            int hitf = -1;
            for (int i = 0; i < F_N; i++)
                if (me->y == fm->fy[i] && me->x >= fm->fx[i] && me->x < fm->fx[i] + fm->fw[i] &&
                    field_active(fm, i))
                    hitf = i;
            if (hitf < 0) continue;
            if (me->type == MB_WHEEL_UP || me->type == MB_WHEEL_DOWN) {
                form_step(fm, hitf, me->type == MB_WHEEL_UP ? 1 : -1);
                dirty = 1;
                continue;
            }
            if (me->type == MB_MIDDLE && field_kind(hitf) == FK_TEXT) {
                char *p = ui_paste_primary();
                if (p) {
                    fm->focus = hitf;
                    for (const char *q = p; *q; q++)
                        if (*q != '\n' && *q != '\r') ui_edit_key(&fm->v[hitf], &fm->cur[hitf], (unsigned char)*q);
                    free(p);
                    dirty = 1;
                }
                continue;
            }
            if (me->type != MB_PRESS && me->type != MB_CLICK2) continue;
            if (hitf != fm->focus) form_normalize(fm, fm->focus);
            fm->focus = hitf;
            int kind = field_kind(hitf);
            if (kind == FK_CHECK || kind == FK_CHOICE) {
                form_step(fm, hitf, kind == FK_CHOICE && me->x < fm->fx[hitf] + 2 ? -1 : 1);
                dirty = 1;
            } else if (kind == FK_BUTTON) {
                k = '\r';
                f = hitf;
            } else {
                /* cursor where clicked */
                const char *t = fm->v[hitf].s;
                int col = me->x - fm->fx[hitf] - 1;
                size_t b = 0;
                while (t[b] && u8_nwidth(t, b) < col) {
                    wchar_t wc;
                    b += (size_t)u8_decode(t + b, &wc);
                }
                fm->cur[hitf] = b;
            }
            if (k == KEY_MOUSE_EV) continue;
        }
        switch (k) {
        case CTRL('g'):
        case 27:
            if (!dirty || ui_yes_no("Discard this event?")) return 0;
            continue;
        case CTRL('c'): {
            int k2 = ui_getkey(-1);
            if (k2 == CTRL('c')) {
                if (form_validate(fm)) return 1;
            } else if (k2 == CTRL('k')) {
                if (!dirty || ui_yes_no("Discard this event?")) return 0;
            }
            continue;
        }
        case '\t': case CTRL('n'): case KFUNC | KEY_DOWN:
            form_move(fm, 1);
            continue;
        case KFUNC | KEY_BTAB: case CTRL('p'): case KFUNC | KEY_UP:
            form_move(fm, -1);
            continue;
        case KFUNC | KEY_PPAGE: case KMETA | 'p':
            form_step(fm, f, -1);
            dirty = 1;
            continue;
        case KFUNC | KEY_NPAGE: case KMETA | 'n':
            form_step(fm, f, 1);
            dirty = 1;
            continue;
        case '\r':
            if (f == F_SAVE) {
                if (form_validate(fm)) return 1;
            } else if (f == F_CANCEL) {
                if (!dirty || ui_yes_no("Discard this event?")) return 0;
            } else if (f == F_INVITE) {
                char *v = ui_read("Invite: ", fm->v[F_INVITE].s, complete_address, HIST_ADDR);
                if (v) {
                    fset(fm, F_INVITE, v);
                    dirty = 1;
                }
                free(v);
                form_move(fm, 1);
            } else if (f == F_NOTES) {
                form_edit_notes(fm);
                dirty = 1;
            } else {
                form_move(fm, 1);
            }
            continue;
        case KFUNC | KEY_RESIZE:
            continue;
        }
        int kind = field_kind(f);
        if (kind == FK_CHECK && (k == ' ' || k == 'x')) {
            form_step(fm, f, 1);
            dirty = 1;
        } else if (kind == FK_CHOICE &&
                   (k == ' ' || k == (KFUNC | KEY_RIGHT) || k == (KFUNC | KEY_LEFT) ||
                    k == CTRL('f') || k == CTRL('b'))) {
            form_step(fm, f, k == (KFUNC | KEY_LEFT) || k == CTRL('b') ? -1 : 1);
            dirty = 1;
        } else if (kind == FK_TEXT && field_active(fm, f)) {
            time_t olds = cal_parse_date(fm->v[F_SDATE].s, A->cal_sel);
            int ost = cal_parse_time(fm->v[F_STIME].s);
            size_t before = fm->v[f].len;
            ui_edit_key(&fm->v[f], &fm->cur[f], k);
            if (fm->v[f].len != before) dirty = 1;
            if (f == F_NOTES && fm->notes) { /* typing replaces long notes */
                free(fm->notes);
                fm->notes = NULL;
            }
            /* typing a new start keeps the length of the event */
            if (f == F_SDATE && olds != (time_t)-1 && !str_empty(fm->v[F_EDATE].s)) {
                time_t ns = cal_parse_date(fm->v[F_SDATE].s, A->cal_sel);
                time_t oe = cal_parse_date(fm->v[F_EDATE].s, olds);
                if (ns != (time_t)-1 && oe != (time_t)-1 && ns != olds) {
                    char d[32];
                    fmt_date(oe + (ns - olds), d, sizeof(d));
                    fset(fm, F_EDATE, d);
                }
            }
            if (f == F_STIME && ost >= 0) {
                int ns = cal_parse_time(fm->v[F_STIME].s);
                int oe = cal_parse_time(fm->v[F_ETIME].s);
                if (ns >= 0 && oe >= 0 && ns != ost) {
                    int e = ((oe + ns - ost) % 86400 + 86400) % 86400;
                    char b[16];
                    snprintf(b, sizeof(b), "%02d:%02d", e / 3600, (e % 3600) / 60);
                    fset(fm, F_ETIME, b);
                }
            }
        }
    }
}

static void form_init(eform *fm, int is_edit)
{
    memset(fm, 0, sizeof(*fm));
    for (int i = 0; i < F_N; i++) sb_init(&fm->v[i]);
    fm->is_edit = is_edit;
    fm->cal = -1;
    for (size_t i = 0; i < A->cal.ncals; i++)
        if (!A->cal.cals[i].readonly && (fm->cal < 0 || A->cal.cals[i].is_default)) fm->cal = (long)i;
}

static void form_free(eform *fm)
{
    for (int i = 0; i < F_N; i++) sb_free(&fm->v[i]);
    free(fm->notes);
    free(fm->error);
}

/* fill ev from the form (strings newly allocated) */
static void form_to_event(eform *fm, cal_event *ev)
{
    int bad;
    form_times(fm, &ev->start, &ev->end, &bad);
    ev->allday = fm->allday;
    ev->summary = xstrdup(str_trim(fm->v[F_TITLE].s));
    ev->location = str_empty(fm->v[F_LOC].s) ? NULL : xstrdup(str_trim(fm->v[F_LOC].s));
    const char *notes = fm->notes ? fm->notes : fm->v[F_NOTES].s;
    ev->description = str_empty(notes) ? NULL : xstrdup(notes);
    ev->rrule = fm->repeat < N_REPEAT ? (repeat_opts[fm->repeat].rrule
                                             ? xstrdup(repeat_opts[fm->repeat].rrule) : NULL)
                                      : (fm->custom_rrule ? xstrdup(fm->custom_rrule) : NULL);
    fill_attendees(ev, fm->v[F_INVITE].s);
}

static void event_strings_free(cal_event *ev)
{
    free(ev->summary);
    free(ev->location);
    free(ev->description);
    free(ev->rrule);
    for (size_t i = 0; i < ev->natt; i++) {
        free(ev->att[i].email);
        free(ev->att[i].name);
    }
    free(ev->att);
}

static void cmd_new_event(void)
{
    if (!A->cal.ncals) {
        ui_error("No calendars configured");
        return;
    }
    eform fm;
    form_init(&fm, 0);
    if (fm.cal < 0) {
        ui_error("No writable calendar");
        form_free(&fm);
        return;
    }
    char d[32];
    fmt_date(A->cal_sel, d, sizeof(d));
    fset(&fm, F_SDATE, d);
    /* a sensible default: the next full hour today, else 09:00 */
    int st = 9 * 3600;
    if (same_day(A->cal_sel, time(NULL))) {
        struct tm tm;
        time_t now = time(NULL);
        localtime_r(&now, &tm);
        st = (tm.tm_hour + 1) * 3600;
        if (st >= 23 * 3600) st = 9 * 3600;
    }
    char t[16];
    snprintf(t, sizeof(t), "%02d:00", st / 3600);
    fset(&fm, F_STIME, t);
    snprintf(t, sizeof(t), "%02d:00", st / 3600 + 1);
    fset(&fm, F_ETIME, t);
    fm.focus = F_TITLE;
    int ok = event_form(&fm);
    curs_set(0);
    ui_force_full_redraw();
    if (!ok) {
        form_free(&fm);
        ui_message("No event created");
        return;
    }
    cal_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.cal = -1;
    form_to_event(&fm, &ev);
    char *uuid = gen_uuid();
    ev.uid = xasprintf("%s@hoopoe", uuid);
    free(uuid);
    if (ev.natt) {
        ev.organizer = xstrdup(A->s.email);
        ev.organizer_name = xstrdup(A->s.real_name);
    }
    long ci = fm.cal;
    form_free(&fm);
    save_event(&ev, ci, 0);
    A->cal_sel = day_start(ev.start);
    free(ev.uid);
    free(ev.organizer);
    free(ev.organizer_name);
    event_strings_free(&ev);
}

static void cmd_edit_event(void)
{
    cal_event *e = current_event();
    if (!e) {
        ui_message("No event selected");
        return;
    }
    if (e->cal >= 0 && A->cal.cals[e->cal].readonly) {
        ui_error("Calendar is read-only");
        return;
    }
    if (e->organizer && !is_me(e->organizer)) {
        if (!ui_yes_no("You are not the organizer; changes stay local. Continue?")) return;
    }
    eform fm;
    form_init(&fm, 1);
    fm.cal = e->cal;
    fm.self = e;
    fm.allday = e->allday;
    fset(&fm, F_TITLE, e->summary);
    char d[32], t[8];
    fmt_date(e->start, d, sizeof(d));
    fset(&fm, F_SDATE, d);
    time_t last = e->allday ? add_days(e->end, -1) : e->end;
    if (!same_day(last, e->start) && last > e->start) {
        fmt_date(last, d, sizeof(d));
        fset(&fm, F_EDATE, d);
    }
    if (!e->allday) {
        fmt_time(e->start, t, sizeof(t));
        fset(&fm, F_STIME, t);
        fmt_time(e->end, t, sizeof(t));
        fset(&fm, F_ETIME, t);
    }
    fset(&fm, F_LOC, e->location);
    if (e->description) {
        char *nl = strchr(e->description, '\n');
        char *first = nl ? xstrndup(e->description, (size_t)(nl - e->description))
                         : xstrdup(e->description);
        fset(&fm, F_NOTES, first);
        free(first);
        if (nl) fm.notes = xstrdup(e->description);
    }
    strbuf att;
    sb_init(&att);
    for (size_t i = 0; i < e->natt; i++) {
        if (e->organizer && str_ieq(e->att[i].email, e->organizer)) continue;
        mail_addr a = {e->att[i].name, e->att[i].email};
        char *f = addr_format(&a, 0);
        if (att.len) sb_add(&att, ", ");
        sb_add(&att, f);
        free(f);
    }
    fset(&fm, F_INVITE, att.s);
    sb_free(&att);
    fm.repeat = 0;
    if (e->rrule) {
        fm.repeat = N_REPEAT; /* custom unless it is one of ours */
        fm.custom_rrule = e->rrule;
        for (int i = 1; i < N_REPEAT; i++)
            if (str_ieq(e->rrule, repeat_opts[i].rrule)) fm.repeat = i;
    }
    fm.focus = F_TITLE;
    int ok = event_form(&fm);
    curs_set(0);
    ui_force_full_redraw();
    if (!ok) {
        form_free(&fm);
        ui_message("Event unchanged");
        return;
    }
    cal_event nv;
    memset(&nv, 0, sizeof(nv));
    form_to_event(&fm, &nv);
    form_free(&fm);
    nv.uid = e->uid;
    nv.sequence = e->sequence + 1;
    nv.status = e->status;
    nv.organizer = e->organizer;
    nv.organizer_name = e->organizer_name;
    /* keep existing participation states */
    for (size_t i = 0; i < nv.natt; i++)
        for (size_t j = 0; j < e->natt; j++)
            if (str_ieq(nv.att[i].email, e->att[j].email)) nv.att[i].partstat = e->att[j].partstat;
    if (nv.natt && !nv.organizer) {
        nv.organizer = A->s.email;
        nv.organizer_name = A->s.real_name;
    }
    save_event(&nv, e->cal, 1);
    event_strings_free(&nv);
}

/* edit an event in the external editor as a simple text form */
static void cmd_edit_event_text(void)
{
    cal_event *e = current_event();
    if (!e) {
        ui_message("No event selected");
        return;
    }
    if (e->cal >= 0 && A->cal.cals[e->cal].readonly) {
        ui_error("Calendar is read-only");
        return;
    }
    if (e->organizer && !is_me(e->organizer)) {
        if (!ui_yes_no("You are not the organizer; changes stay local. Continue?")) return;
    }
    char ds[32], t1[8] = "", t2[8] = "";
    struct tm tm;
    localtime_r(&e->start, &tm);
    strftime(ds, sizeof(ds), "%Y-%m-%d", &tm);
    if (!e->allday) {
        fmt_time(e->start, t1, sizeof(t1));
        fmt_time(e->end, t2, sizeof(t2));
    }
    strbuf att;
    sb_init(&att);
    for (size_t i = 0; i < e->natt; i++) {
        if (e->organizer && str_ieq(e->att[i].email, e->organizer)) continue;
        mail_addr a = {e->att[i].name, e->att[i].email};
        char *f = addr_format(&a, 0);
        if (att.len) sb_add(&att, ", ");
        sb_add(&att, f);
        free(f);
    }
    int days = e->allday ? (int)((e->end - e->start + 43200) / 86400) : 0;
    char *form = xasprintf(
        "Summary: %s\nDate: %s\nStart: %s\nEnd: %s\nDays: %d\nLocation: %s\nAttendees: %s\n"
        "%s"
        "# Leave Start empty for an all-day event (Days = length).\n"
        "# Everything after the next line is the description.\n"
        "--description--\n%s\n",
        e->summary ? e->summary : "", ds, t1, t2, days ? days : 1, e->location ? e->location : "",
        att.s, e->rrule ? "# Note: recurring event — the rule is kept, exceptions are dropped.\n" : "",
        e->description ? e->description : "");
    sb_free(&att);
    char *tmp = make_tempfile(".txt");
    if (!tmp || write_file(tmp, form, strlen(form)) < 0) {
        free(form);
        free(tmp);
        return;
    }
    ui_edit_file(tmp);
    char *res = read_file(tmp, NULL);
    unlink(tmp);
    free(tmp);
    if (!res || !strcmp(res, form)) {
        ui_message("Event unchanged");
        free(res);
        free(form);
        return;
    }
    free(form);
    /* parse */
    cal_event nv;
    memset(&nv, 0, sizeof(nv));
    char *summary = NULL, *date = NULL, *start = NULL, *end = NULL, *location = NULL,
         *attendees = NULL;
    int ndays = 1;
    strbuf desc;
    sb_init(&desc);
    int in_desc = 0;
    char *save = NULL;
    for (char *ln = strtok_r(res, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        if (in_desc) {
            if (desc.len) sb_addc(&desc, '\n');
            sb_add(&desc, ln);
            continue;
        }
        if (ln[0] == '#') continue;
        if (!strcmp(ln, "--description--")) { in_desc = 1; continue; }
        char *c = strchr(ln, ':');
        if (!c) continue;
        *c = 0;
        char *v = str_trim(c + 1);
        if (str_ieq(ln, "Summary")) summary = xstrdup(v);
        else if (str_ieq(ln, "Date")) date = xstrdup(v);
        else if (str_ieq(ln, "Start")) start = xstrdup(v);
        else if (str_ieq(ln, "End")) end = xstrdup(v);
        else if (str_ieq(ln, "Days")) ndays = atoi(v);
        else if (str_ieq(ln, "Location")) location = xstrdup(v);
        else if (str_ieq(ln, "Attendees")) attendees = xstrdup(v);
    }
    free(res);
    time_t day = date ? cal_parse_date(date, e->start) : (time_t)-1;
    if (day == (time_t)-1) {
        ui_error("Bad date in form");
        goto out;
    }
    nv.uid = e->uid;
    nv.summary = summary;
    nv.location = str_empty(location) ? NULL : location;
    nv.description = desc.len ? desc.s : NULL;
    nv.sequence = e->sequence + 1;
    nv.status = e->status;
    nv.rrule = e->rrule;
    nv.organizer = e->organizer;
    nv.organizer_name = e->organizer_name;
    if (str_empty(start)) {
        nv.allday = 1;
        nv.start = day;
        nv.end = add_days(day, ndays > 0 ? ndays : 1);
    } else {
        int st = cal_parse_time(start), et = end ? cal_parse_time(end) : -1;
        if (st < 0) {
            ui_error("Bad start time");
            goto out;
        }
        struct tm t;
        localtime_r(&day, &t);
        t.tm_hour = st / 3600;
        t.tm_min = (st % 3600) / 60;
        t.tm_sec = 0;
        t.tm_isdst = -1;
        nv.start = mktime(&t);
        nv.end = nv.start + (et > st ? et - st : 3600);
    }
    fill_attendees(&nv, attendees ? attendees : "");
    /* keep existing participation states */
    for (size_t i = 0; i < nv.natt; i++)
        for (size_t j = 0; j < e->natt; j++)
            if (str_ieq(nv.att[i].email, e->att[j].email)) nv.att[i].partstat = e->att[j].partstat;
    if (nv.natt && !nv.organizer) {
        nv.organizer = A->s.email;
        nv.organizer_name = A->s.real_name;
    }
    {
        long ci = e->cal;
        save_event(&nv, ci, 1);
    }
    for (size_t i = 0; i < nv.natt; i++) {
        free(nv.att[i].email);
        free(nv.att[i].name);
    }
    free(nv.att);
out:
    free(summary); free(date); free(start); free(end); free(location); free(attendees);
    sb_free(&desc);
}

static void cmd_delete_event(void)
{
    cal_event *e = current_event();
    if (!e) {
        ui_message("No event selected");
        return;
    }
    char *p = xasprintf("Delete \"%s\"%s?", e->summary ? e->summary : "event",
                        e->rrule ? " (all occurrences)" : "");
    int ok = ui_yes_no(p);
    free(p);
    if (!ok) return;
    if (e->natt && e->organizer && is_me(e->organizer)) {
        if (ui_yes_no("Send cancellation to attendees?")) {
            char *c = itip_cancel(e->ics);
            if (c) event_send_invites(c, e, "CANCEL");
            free(c);
        }
    } else if (e->organizer && !is_me(e->organizer) &&
               cal_my_partstat(e, A->me.v) != PS_DECLINED && cal_my_partstat(e, A->me.v) != PS_UNKNOWN) {
        if (ui_yes_no("Send a decline to the organizer?")) {
            char *r = itip_reply(e->ics, A->s.email, PS_DECLINED);
            char *subj = xasprintf("Declined: %s", e->summary ? e->summary : "");
            char *body = xasprintf("%s has declined this invitation.", A->s.real_name ? A->s.real_name : A->s.email);
            if (r) send_itip(e, r, "REPLY", e->organizer, subj, body);
            free(r);
            free(subj);
            free(body);
        }
    }
    char *err = NULL;
    if (cal_delete(&A->cal, e, &err) < 0) {
        ui_error("Delete failed: %s", err ? err : "?");
        free(err);
        return;
    }
    cal_gen++;
    A->cal_ev_sel = 0;
    ui_message("Event deleted");
}

static void cmd_respond(void)
{
    cal_event *e = current_event();
    if (!e) {
        ui_message("No event selected");
        return;
    }
    if (!e->organizer || is_me(e->organizer)) {
        ui_message("You organise this event");
        return;
    }
    int c = ui_choice("Respond: [a]ccept  [t]entative  [d]ecline ", "atd");
    int ps = c == 'a' ? PS_ACCEPTED : c == 't' ? PS_TENTATIVE : c == 'd' ? PS_DECLINED : -1;
    if (ps < 0) return;
    char *stored = itip_for_storage(e->ics, A->s.email, ps);
    char *reply = itip_reply(e->ics, A->s.email, ps);
    char *summary = xstrdup(e->summary);
    char *organizer = xstrdup(e->organizer);
    cal_event *copy = cal_event_parse(e->ics);
    char *err = NULL;
    if (stored && cal_put(&A->cal, (size_t)e->cal, stored, &err) < 0) {
        ui_error("Updating calendar failed: %s", err ? err : "?");
        free(err);
    }
    cal_gen++;
    if (reply && ui_yes_no("Send response to the organizer?")) {
        char *subj = xasprintf("%s: %s", partstat_label(ps), summary ? summary : "");
        char *body = xasprintf("%s has %s this invitation.",
                               A->s.real_name ? A->s.real_name : A->s.email,
                               ps == PS_ACCEPTED ? "accepted" : ps == PS_DECLINED ? "declined"
                                                                                 : "tentatively accepted");
        if (send_itip(copy, reply, "REPLY", organizer, subj, body) == 0) ui_message("Response sent");
        free(subj);
        free(body);
    }
    cal_event_free(copy);
    free(stored);
    free(reply);
    free(summary);
    free(organizer);
}

static void cmd_refresh_cal(void)
{
    cal_ensure_loaded(1);
}

/* ---- mouse ----------------------------------------------------------- */

static void step_period(int dir, int month_only)
{
    if (month_only) {
        set_day(add_months(A->cal_sel, dir));
        return;
    }
    switch (A->cal_view) {
    case CALV_MONTH: set_day(add_months(A->cal_sel, dir)); break;
    case CALV_WEEK: set_day(add_days(A->cal_sel, 7 * dir)); break;
    default: set_day(add_days(A->cal_sel, dir)); break;
    }
}

int cal_mouse(const mouse_ev *ev, const hit_t *h)
{
    int wheel = ev->type == MB_WHEEL_UP ? -1 : ev->type == MB_WHEEL_DOWN ? 1 : 0;
    int click = ev->type == MB_PRESS || ev->type == MB_CLICK2;
    if (wheel) {
        if (A->cal_view == CALV_AGENDA && h->kind != HIT_NONE && ev->x > CL.x + CL.sw)
            set_day(add_days(A->cal_sel, wheel));
        else if (h->kind != HIT_NONE)
            step_period(wheel, ev->x <= CL.x + CL.sw && CL.sw);
        return 1;
    }
    switch (h->kind) {
    case HIT_CAL_VIEW:
        if (click) A->cal_view = (int)h->a;
        return 1;
    case HIT_CAL_PREV:
    case HIT_CAL_NEXT:
        if (click) step_period(h->kind == HIT_CAL_NEXT ? 1 : -1, (int)h->a);
        return 1;
    case HIT_CAL_DAY:
        if (!click) return 1;
        if (!same_day((time_t)h->a, A->cal_sel)) set_day((time_t)h->a);
        if (ev->type == MB_CLICK2) cmd_new_event();
        return 1;
    case HIT_CAL_EVENT:
        if (!click) return 1;
        if (!same_day((time_t)h->a, A->cal_sel)) set_day((time_t)h->a);
        A->cal_ev_sel = h->b;
        if (ev->type == MB_CLICK2) cmd_show_event();
        return 1;
    default:
        return 0;
    }
}

const command_t cal_commands[] = {
    {"forward-day", cmd_fwd_day, VM_CAL, "Next day"},
    {"backward-day", cmd_back_day, VM_CAL, "Previous day"},
    {"forward-week", cmd_fwd_week, VM_CAL, "Next week"},
    {"backward-week", cmd_back_week, VM_CAL, "Previous week"},
    {"forward-month", cmd_fwd_month, VM_CAL, "Next month"},
    {"backward-month", cmd_back_month, VM_CAL, "Previous month"},
    {"forward-year", cmd_fwd_year, VM_CAL, "Next year"},
    {"backward-year", cmd_back_year, VM_CAL, "Previous year"},
    {"beginning-of-week", cmd_bow, VM_CAL, "First day of the week"},
    {"end-of-week", cmd_eow, VM_CAL, "Last day of the week"},
    {"beginning-of-month", cmd_bom, VM_CAL, "First day of the month"},
    {"end-of-month", cmd_eom, VM_CAL, "Last day of the month"},
    {"goto-today", cmd_today, VM_CAL, "Go to today"},
    {"goto-date", cmd_goto_date, VM_CAL, "Go to a date"},
    {"month-view", cmd_month, VM_CAL, "Month view"},
    {"week-view", cmd_week, VM_CAL, "Week view"},
    {"day-view", cmd_day, VM_CAL, "Day view"},
    {"agenda-view", cmd_agenda, VM_CAL, "Agenda (upcoming events)"},
    {"cycle-view", cmd_cycle, VM_CAL, "Cycle month/week/day/agenda"},
    {"next-event", cmd_next_event, VM_CAL, "Select the next event"},
    {"previous-event", cmd_prev_event, VM_CAL, "Select the previous event"},
    {"show-event", cmd_show_event, VM_CAL, "Show event details"},
    {"new-event", cmd_new_event, VM_CAL, "Create an event / meeting invitation"},
    {"edit-event", cmd_edit_event, VM_CAL, "Edit the event in a form"},
    {"edit-event-text", cmd_edit_event_text, VM_CAL, "Edit the event as text in your editor"},
    {"delete-event", cmd_delete_event, VM_CAL, "Delete the event"},
    {"respond-to-event", cmd_respond, VM_CAL, "Accept, decline or tentatively accept"},
    {"refresh-calendars", cmd_refresh_cal, VM_CAL, "Reload calendars"},
};
const size_t n_cal_commands = ARRAY_LEN(cal_commands);
