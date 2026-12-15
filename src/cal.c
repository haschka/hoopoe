#include "config.h"
/* cal.c - calendars: iCalendar parsing/generation (libical), recurrence
 * expansion, local vdir storage, CalDAV glue and iTIP. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <limits.h>
#include <errno.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <libical/ical.h>

#include "cal.h"
#include "caldav.h"
#include "util.h"

#define DAY_SECS 86400
#define MAX_RECUR_ITER 200000

static void ical_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    icalerror_set_errors_are_fatal(0);
}

/* ---- small helpers ------------------------------------------------------- */

static time_t local_midnight(int y, int m, int d)
{
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = y - 1900;
    tm.tm_mon = m - 1;
    tm.tm_mday = d;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

/* local midnight `days` days after the local date of t */
static time_t add_days(time_t t, int days)
{
    struct tm tm;
    localtime_r(&t, &tm);
    return local_midnight(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday + days);
}

static char *addr_of(const char *v)
{
    if (!v) return NULL;
    while (isspace((unsigned char)*v)) v++;
    if (strncasecmp(v, "mailto:", 7) == 0) v += 7;
    char *s = xstrdup(v);
    str_trim(s);
    return s;
}

static char *ical_str(char *s) /* take a libical-allocated buffer */
{
    if (!s) return NULL;
    char *r = xstrdup(s);
    icalmemory_free_buffer(s);
    return r;
}

static char *comp_to_string(icalcomponent *c)
{
    return ical_str(icalcomponent_as_ical_string_r(c));
}

static icalcomponent *parse_ics(const char *ics)
{
    ical_init();
    if (str_empty(ics)) return NULL;
    return icalparser_parse_string(ics);
}

/* the VCALENDAR (or bare VEVENT) inside a parsed root */
static icalcomponent *find_vcal(icalcomponent *root)
{
    if (!root) return NULL;
    icalcomponent_kind k = icalcomponent_isa(root);
    if (k == ICAL_VCALENDAR_COMPONENT || k == ICAL_VEVENT_COMPONENT) return root;
    if (k == ICAL_XROOT_COMPONENT) {
        icalcomponent *c = icalcomponent_get_first_component(root, ICAL_VCALENDAR_COMPONENT);
        if (c) return c;
        return icalcomponent_get_first_component(root, ICAL_VEVENT_COMPONENT);
    }
    return NULL;
}

/* collect children of a kind (avoids libical's per-component iterator) */
static size_t children(icalcomponent *p, icalcomponent_kind k, icalcomponent ***out)
{
    size_t n = 0, cap = 0;
    icalcomponent **v = NULL;
    if (p) {
        for (icalcomponent *c = icalcomponent_get_first_component(p, k); c;
             c = icalcomponent_get_next_component(p, k)) {
            if (n == cap) {
                cap = cap ? cap * 2 : 8;
                v = xrealloc(v, cap * sizeof(*v));
            }
            v[n++] = c;
        }
    }
    *out = v;
    return n;
}

static size_t props(icalcomponent *c, icalproperty_kind k, icalproperty ***out)
{
    size_t n = 0, cap = 0;
    icalproperty **v = NULL;
    if (c) {
        for (icalproperty *p = icalcomponent_get_first_property(c, k); p;
             p = icalcomponent_get_next_property(c, k)) {
            if (n == cap) {
                cap = cap ? cap * 2 : 8;
                v = xrealloc(v, cap * sizeof(*v));
            }
            v[n++] = p;
        }
    }
    *out = v;
    return n;
}

static int has_rid(icalcomponent *ve)
{
    return icalcomponent_get_first_property(ve, ICAL_RECURRENCEID_PROPERTY) != NULL;
}

/* master VEVENT: first VEVENT without RECURRENCE-ID, else first VEVENT */
static icalcomponent *find_master(icalcomponent *vcal)
{
    if (!vcal) return NULL;
    if (icalcomponent_isa(vcal) == ICAL_VEVENT_COMPONENT) return vcal;
    icalcomponent **v, *res = NULL;
    size_t n = children(vcal, ICAL_VEVENT_COMPONENT, &v);
    for (size_t i = 0; i < n && !res; i++)
        if (!has_rid(v[i])) res = v[i];
    if (!res && n) res = v[0];
    free(v);
    return res;
}

static const char *ptext(icalcomponent *c, icalproperty_kind k)
{
    icalproperty *p = icalcomponent_get_first_property(c, k);
    if (!p) return NULL;
    icalvalue *v = icalproperty_get_value(p);
    if (!v) return NULL;
    if (icalvalue_isa(v) == ICAL_TEXT_VALUE) return icalvalue_get_text(v);
    return icalproperty_get_value_as_string(p);
}

static const char *param_cn(icalproperty *p)
{
    icalparameter *pa = icalproperty_get_first_parameter(p, ICAL_CN_PARAMETER);
    const char *s = pa ? icalparameter_get_cn(pa) : NULL;
    return str_empty(s) ? NULL : s;
}

static int ps_from_ical(icalparameter_partstat ps)
{
    switch (ps) {
    case ICAL_PARTSTAT_NEEDSACTION: return PS_NEEDS_ACTION;
    case ICAL_PARTSTAT_ACCEPTED: return PS_ACCEPTED;
    case ICAL_PARTSTAT_DECLINED: return PS_DECLINED;
    case ICAL_PARTSTAT_TENTATIVE: return PS_TENTATIVE;
    case ICAL_PARTSTAT_DELEGATED: return PS_DELEGATED;
    default: return PS_UNKNOWN;
    }
}

static icalparameter_partstat ps_to_ical(int ps)
{
    switch (ps) {
    case PS_ACCEPTED: return ICAL_PARTSTAT_ACCEPTED;
    case PS_DECLINED: return ICAL_PARTSTAT_DECLINED;
    case PS_TENTATIVE: return ICAL_PARTSTAT_TENTATIVE;
    case PS_DELEGATED: return ICAL_PARTSTAT_DELEGATED;
    default: return ICAL_PARTSTAT_NEEDSACTION;
    }
}

static int prop_partstat(icalproperty *p)
{
    icalparameter *pa = icalproperty_get_first_parameter(p, ICAL_PARTSTAT_PARAMETER);
    if (!pa) return PS_NEEDS_ACTION;
    return ps_from_ical(icalparameter_get_partstat(pa));
}

static void set_partstat(icalproperty *p, int ps)
{
    icalproperty_remove_parameter_by_kind(p, ICAL_PARTSTAT_PARAMETER);
    icalproperty_add_parameter(p, icalparameter_new_partstat(ps_to_ical(ps)));
}

/* ---- time zones ----------------------------------------------------------- */

static const struct { const char *win, *olson; } winzones[] = {
    {"W. Europe Standard Time", "Europe/Berlin"},
    {"Central Europe Standard Time", "Europe/Budapest"},
    {"Central European Standard Time", "Europe/Warsaw"},
    {"Romance Standard Time", "Europe/Paris"},
    {"GMT Standard Time", "Europe/London"},
    {"Greenwich Standard Time", "Atlantic/Reykjavik"},
    {"E. Europe Standard Time", "Europe/Chisinau"},
    {"FLE Standard Time", "Europe/Kiev"},
    {"GTB Standard Time", "Europe/Bucharest"},
    {"Russian Standard Time", "Europe/Moscow"},
    {"Pacific Standard Time", "America/Los_Angeles"},
    {"Eastern Standard Time", "America/New_York"},
    {"Central Standard Time", "America/Chicago"},
    {"Mountain Standard Time", "America/Denver"},
    {"US Mountain Standard Time", "America/Phoenix"},
    {"Alaskan Standard Time", "America/Anchorage"},
    {"Hawaiian Standard Time", "Pacific/Honolulu"},
    {"Atlantic Standard Time", "America/Halifax"},
    {"E. South America Standard Time", "America/Sao_Paulo"},
    {"Tokyo Standard Time", "Asia/Tokyo"},
    {"China Standard Time", "Asia/Shanghai"},
    {"India Standard Time", "Asia/Kolkata"},
    {"Singapore Standard Time", "Asia/Singapore"},
    {"AUS Eastern Standard Time", "Australia/Sydney"},
    {"New Zealand Standard Time", "Pacific/Auckland"},
    {"Israel Standard Time", "Asia/Jerusalem"},
    {"Turkey Standard Time", "Europe/Istanbul"},
    {"South Africa Standard Time", "Africa/Johannesburg"},
    /* Outlook display names */
    {"Amsterdam, Berlin", "Europe/Berlin"},
    {"Brussels, Copenhagen", "Europe/Paris"},
    {"Belgrade, Bratislava", "Europe/Budapest"},
    {"Sarajevo, Skopje", "Europe/Warsaw"},
    {"Dublin, Edinburgh", "Europe/London"},
    {"Pacific Time", "America/Los_Angeles"},
    {"Eastern Time", "America/New_York"},
    {"Central Time", "America/Chicago"},
    {"Mountain Time", "America/Denver"},
};

static icaltimezone *builtin_tz(const char *name)
{
    if (str_empty(name)) return NULL;
    if (str_ieq(name, "UTC") || str_ieq(name, "GMT") || str_ieq(name, "Z") ||
        str_ieq(name, "Etc/UTC") || str_ieq(name, "Etc/GMT") || str_ieq(name, "UCT") ||
        str_ieq(name, "Coordinated Universal Time") || str_ieq(name, "Universal"))
        return icaltimezone_get_utc_timezone();
    if (!strchr(name, '/')) return NULL; /* builtin zones are Area/Location */
    return icaltimezone_get_builtin_timezone(name);
}

static icaltimezone *lookup_tzid(icalcomponent *vcal, const char *tzid)
{
    if (str_empty(tzid)) return NULL;
    icaltimezone *z = NULL;
    if (vcal && icalcomponent_isa(vcal) == ICAL_VCALENDAR_COMPONENT)
        z = icalcomponent_get_timezone(vcal, tzid);
    if (z) return z;
    if ((z = builtin_tz(tzid))) return z;
    if (tzid[0] == '/' && (z = icaltimezone_get_builtin_timezone_from_tzid(tzid))) return z;
    for (size_t i = 0; i < ARRAY_LEN(winzones); i++) {
        if (str_ieq(tzid, winzones[i].win) || str_istr(tzid, winzones[i].win)) {
            if ((z = builtin_tz(winzones[i].olson))) return z;
        }
    }
    if (str_istr(tzid, "UTC") && !strpbrk(tzid, "+-")) return icaltimezone_get_utc_timezone();
    /* "/mozilla.org/20050126_1/Europe/Vienna", "/citadel.org/.../Europe/Vienna" */
    for (const char *p = strchr(tzid, '/'); p; p = strchr(p + 1, '/'))
        if ((z = builtin_tz(p + 1))) return z;
    logmsg("cal: unknown TZID '%s', using local time", tzid);
    return NULL;
}

typedef struct {
    struct icaltimetype t; /* wall clock, zone stripped */
    icaltimezone *z;       /* NULL: floating/local (or utc set) */
    int utc;
} ptime;

static int time_sane(struct icaltimetype t)
{
    if (t.year < 1000 || t.year > 9999 || t.month < 1 || t.month > 12 || t.day < 1 ||
        t.day > 31)
        return 0;
    if (!t.is_date && (t.hour < 0 || t.hour > 23 || t.minute < 0 || t.minute > 59 ||
                       t.second < 0 || t.second > 60))
        return 0;
    return 1;
}

static int get_ptime(icalcomponent *vcal, icalproperty *p, ptime *out)
{
    memset(out, 0, sizeof(*out));
    if (!p) return -1;
    icalvalue *v = icalproperty_get_value(p);
    if (!v) return -1;
    struct icaltimetype t;
    switch (icalvalue_isa(v)) {
    case ICAL_DATETIME_VALUE: t = icalvalue_get_datetime(v); break;
    case ICAL_DATE_VALUE: t = icalvalue_get_date(v); break;
    case ICAL_DATETIMEPERIOD_VALUE: {
        struct icaldatetimeperiodtype dp = icalvalue_get_datetimeperiod(v);
        t = !icaltime_is_null_time(dp.time) ? dp.time : dp.period.start;
        break;
    }
    case ICAL_PERIOD_VALUE: t = icalvalue_get_period(v).start; break;
    default: return -1;
    }
    if (icaltime_is_null_time(t) || !time_sane(t)) return -1;
    out->utc = icaltime_is_utc(t);
    t.zone = NULL;
    if (t.is_date) out->utc = 0;
    if (!t.is_date && !out->utc) {
        icalparameter *tzp = icalproperty_get_first_parameter(p, ICAL_TZID_PARAMETER);
        const char *tzid = tzp ? icalparameter_get_tzid(tzp) : NULL;
        if (tzid) {
            out->z = lookup_tzid(vcal, tzid);
            if (out->z == icaltimezone_get_utc_timezone()) {
                out->z = NULL;
                out->utc = 1;
            }
        }
    }
    out->t = t;
    return 0;
}

static time_t wall_to_t(struct icaltimetype t, icaltimezone *z, int utc)
{
    if (t.is_date) return local_midnight(t.year, t.month, t.day);
    t.zone = NULL;
    if (utc) return icaltime_as_timet_with_zone(t, icaltimezone_get_utc_timezone());
    if (z) return icaltime_as_timet_with_zone(t, z);
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = t.year - 1900;
    tm.tm_mon = t.month - 1;
    tm.tm_mday = t.day;
    tm.tm_hour = t.hour;
    tm.tm_min = t.minute;
    tm.tm_sec = t.second;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

static time_t ptime_to_t(const ptime *p)
{
    return wall_to_t(p->t, p->z, p->utc);
}

/* ---- parsing ---------------------------------------------------------------- */

/* the online meeting link: the properties Microsoft, Google and RFC 7986
 * define, else a link to a known meeting service in location or text */
static char *find_join_url(icalcomponent *ve, const char *loc, const char *desc)
{
    for (icalproperty *p = icalcomponent_get_first_property(ve, ICAL_X_PROPERTY); p;
         p = icalcomponent_get_next_property(ve, ICAL_X_PROPERTY)) {
        const char *n = icalproperty_get_x_name(p);
        if (!n || (strcasecmp(n, "X-MICROSOFT-SKYPETEAMSMEETINGURL") &&
                   strcasecmp(n, "X-GOOGLE-CONFERENCE") &&
                   strcasecmp(n, "X-MICROSOFT-ONLINEMEETINGEXTERNALLINK")))
            continue;
        const char *v = icalproperty_get_value_as_string(p);
        if (v && !strncasecmp(v, "https://", 8)) return xstrdup(v);
    }
    for (icalproperty *p = icalcomponent_get_first_property(ve, ICAL_CONFERENCE_PROPERTY); p;
         p = icalcomponent_get_next_property(ve, ICAL_CONFERENCE_PROPERTY)) {
        const char *v = icalproperty_get_value_as_string(p);
        if (v && !strncasecmp(v, "https://", 8)) return xstrdup(v);
    }
    static const char *const hosts[] = {"teams.microsoft.com", "teams.live.com", "meet.google.com",
                                        "zoom.us/", "webex.com", "meet.jit.si", "whereby.com",
                                        "gotomeeting.com", "bigbluebutton", "/b/", NULL};
    const char *texts[] = {loc, desc};
    for (int t = 0; t < 2; t++)
        for (const char *p = texts[t]; p && (p = strstr(p, "https://")) != NULL; p += 8) {
            size_t n = strcspn(p, " \t\r\n<>\"')]");
            for (int h = 0; hosts[h]; h++) {
                const char *hit = strstr(p, hosts[h]);
                if (hit && hit < p + n && (h < 9 || t == 0)) return xstrndup(p, n);
            }
        }
    return NULL;
}

static void fill_event(cal_event *e, icalcomponent *vcal, icalcomponent *ve)
{
    icalproperty *p;
    e->uid = xstrdup(ptext(ve, ICAL_UID_PROPERTY));
    e->summary = xstrdup(ptext(ve, ICAL_SUMMARY_PROPERTY));
    e->location = xstrdup(ptext(ve, ICAL_LOCATION_PROPERTY));
    e->description = xstrdup(ptext(ve, ICAL_DESCRIPTION_PROPERTY));
    if (e->location && !*e->location) {
        free(e->location);
        e->location = NULL;
    }
    if (e->description && !*e->description) {
        free(e->description);
        e->description = NULL;
    }
    e->join_url = find_join_url(ve, e->location, e->description);
    const char *cm = ptext(ve, ICAL_COMMENT_PROPERTY);
    if (cm) {
        char *t = str_trim(xstrdup(cm));
        if (*t) e->comment = t;
        else free(t);
    }
    if ((p = icalcomponent_get_first_property(ve, ICAL_SEQUENCE_PROPERTY)))
        e->sequence = icalproperty_get_sequence(p);
    if ((p = icalcomponent_get_first_property(ve, ICAL_STATUS_PROPERTY))) {
        const char *s = icalproperty_get_value_as_string(p);
        if (!str_empty(s)) {
            e->status = xstrdup(s);
            for (char *c = e->status; *c; c++) *c = (char)toupper((unsigned char)*c);
        }
    }
    if ((p = icalcomponent_get_first_property(ve, ICAL_RRULE_PROPERTY)))
        e->rrule = ical_str(icalproperty_get_value_as_string_r(p));

    ptime ps, pe;
    int have_start = get_ptime(vcal, icalcomponent_get_first_property(ve, ICAL_DTSTART_PROPERTY), &ps) == 0;
    if (have_start) {
        e->allday = ps.t.is_date;
        e->start = ptime_to_t(&ps);
        if (get_ptime(vcal, icalcomponent_get_first_property(ve, ICAL_DTEND_PROPERTY), &pe) == 0) {
            e->end = ptime_to_t(&pe);
            if (e->allday && !pe.t.is_date) e->end = add_days(e->end, 0);
        } else if ((p = icalcomponent_get_first_property(ve, ICAL_DURATION_PROPERTY))) {
            struct icaldurationtype d = icalproperty_get_duration(p);
            if (e->allday) {
                int days = (int)(d.weeks * 7 + d.days);
                if (d.hours || d.minutes || d.seconds) days++;
                e->end = local_midnight(ps.t.year, ps.t.month, ps.t.day + days);
            } else {
                int secs = icaldurationtype_as_int(d);
                e->end = e->start + (secs > 0 ? secs : 0);
            }
        } else {
            e->end = e->allday ? add_days(e->start, 1) : e->start;
        }
        if (e->allday && e->end <= e->start) e->end = add_days(e->start, 1);
        if (e->end < e->start) e->end = e->start;
    }

    if ((p = icalcomponent_get_first_property(ve, ICAL_ORGANIZER_PROPERTY))) {
        e->organizer = addr_of(icalproperty_get_organizer(p));
        if (e->organizer && !*e->organizer) {
            free(e->organizer);
            e->organizer = NULL;
        }
        e->organizer_name = xstrdup(param_cn(p));
    }
    icalproperty **av;
    size_t na = props(ve, ICAL_ATTENDEE_PROPERTY, &av);
    if (na) {
        e->att = xcalloc(na, sizeof(cal_attendee));
        for (size_t i = 0; i < na; i++) {
            cal_attendee *a = &e->att[e->natt];
            a->email = addr_of(icalproperty_get_attendee(av[i]));
            if (!a->email) continue;
            a->name = xstrdup(param_cn(av[i]));
            a->partstat = prop_partstat(av[i]);
            icalparameter *rp = icalproperty_get_first_parameter(av[i], ICAL_RSVP_PARAMETER);
            a->rsvp = rp && icalparameter_get_rsvp(rp) == ICAL_RSVP_TRUE;
            if (!e->comment)
                for (icalparameter *xp = icalproperty_get_first_parameter(av[i], ICAL_X_PARAMETER);
                     xp; xp = icalproperty_get_next_parameter(av[i], ICAL_X_PARAMETER)) {
                    const char *xn = icalparameter_get_xname(xp);
                    const char *xv = icalparameter_get_xvalue(xp);
                    if (xn && xv && !strcasecmp(xn, "X-RESPONSE-COMMENT") && *xv) {
                        e->comment = xstrdup(xv);
                        break;
                    }
                }
            e->natt++;
        }
    }
    free(av);
}

cal_event *cal_event_parse(const char *ics)
{
    icalcomponent *root = parse_ics(ics);
    icalcomponent *vcal = find_vcal(root);
    icalcomponent *ve = find_master(vcal);
    if (!ve) {
        if (root) icalcomponent_free(root);
        return NULL;
    }
    cal_event *e = xcalloc(1, sizeof(*e));
    fill_event(e, vcal, ve);
    e->ics = xstrdup(ics);
    if (vcal != ve && !has_rid(ve) && e->uid) {
        icalcomponent **v;
        size_t n = children(vcal, ICAL_VEVENT_COMPONENT, &v);
        for (size_t i = 0; i < n; i++) {
            if (v[i] == ve || !has_rid(v[i])) continue;
            if (!str_ieq(ptext(v[i], ICAL_UID_PROPERTY), e->uid) &&
                ptext(v[i], ICAL_UID_PROPERTY))
                continue;
            cal_event *o = xcalloc(1, sizeof(*o));
            fill_event(o, vcal, v[i]);
            free(o->uid);
            o->uid = xstrdup(e->uid);
            o->ics = xstrdup(ics);
            e->ovr = xrealloc(e->ovr, (e->novr + 1) * sizeof(*e->ovr));
            e->ovr[e->novr++] = o;
        }
        free(v);
    }
    icalcomponent_free(root);
    return e;
}

void cal_event_free(cal_event *e)
{
    if (!e) return;
    free(e->uid);
    free(e->summary);
    free(e->location);
    free(e->description);
    free(e->organizer);
    free(e->organizer_name);
    for (size_t i = 0; i < e->natt; i++) {
        free(e->att[i].email);
        free(e->att[i].name);
    }
    free(e->att);
    free(e->status);
    free(e->rrule);
    free(e->join_url);
    free(e->comment);
    free(e->href);
    free(e->etag);
    free(e->ics);
    for (size_t i = 0; i < e->novr; i++) cal_event_free(e->ovr[i]);
    free(e->ovr);
    free(e);
}

static void set_storage(cal_event *e, int cal, const char *href, const char *etag)
{
    e->cal = cal;
    str_replace(&e->href, href);
    str_replace(&e->etag, etag);
    for (size_t i = 0; i < e->novr; i++) set_storage(e->ovr[i], cal, href, etag);
}

/* ---- building ---------------------------------------------------------------- */

static struct icaltimetype utc_time(time_t t)
{
    return icaltime_from_timet_with_zone(t, 0, icaltimezone_get_utc_timezone());
}

static struct icaltimetype local_date(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    struct icaltimetype d = icaltime_null_date();
    d.year = tm.tm_year + 1900;
    d.month = tm.tm_mon + 1;
    d.day = tm.tm_mday;
    d.is_date = 1;
    return d;
}

static icalcomponent *new_vcal(const char *method)
{
    icalcomponent *c = icalcomponent_new(ICAL_VCALENDAR_COMPONENT);
    icalcomponent_add_property(c, icalproperty_new_prodid("-//hoopoe//hoopoe 0.1//EN"));
    icalcomponent_add_property(c, icalproperty_new_version("2.0"));
    if (!str_empty(method)) {
        icalproperty_method m = icalproperty_string_to_method(method);
        if (m != ICAL_METHOD_NONE && m != ICAL_METHOD_X)
            icalcomponent_add_property(c, icalproperty_new_method(m));
    }
    return c;
}

static icalproperty *new_cal_address(int organizer, const char *email, const char *name)
{
    char *v = xasprintf("mailto:%s", email ? email : "");
    icalproperty *p = organizer ? icalproperty_new_organizer(v) : icalproperty_new_attendee(v);
    free(v);
    if (!str_empty(name)) icalproperty_add_parameter(p, icalparameter_new_cn(name));
    return p;
}

/* ---- the local time zone as a VTIMEZONE ----------------------------------
 *
 * Timed events are written in local time with a TZID, so that recurring
 * events keep their wall clock time across daylight saving changes. The
 * VTIMEZONE is a compact one with yearly rules (like Google Calendar and
 * Thunderbird send), derived from the C library's view of the zone;
 * Outlook, Gmail and Apple Calendar all accept that form. */

/* Olson name of the local zone, or NULL */
static const char *local_tzname(void)
{
    static char name[128];
    static int done;
    if (done) return name[0] ? name : NULL;
    done = 1;
    const char *tz = getenv("TZ");
    if (tz && *tz == ':') tz++;
    if (tz && strchr(tz, '/') && tz[0] != '/') {
        snprintf(name, sizeof(name), "%s", tz);
        return name;
    }
    char buf[PATH_MAX];
    const char *path = tz && tz[0] == '/' ? tz : "/etc/localtime";
    ssize_t n = readlink(path, buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        const char *z = strstr(buf, "zoneinfo/");
        if (z) {
            snprintf(name, sizeof(name), "%s", z + 9);
            return name;
        }
    }
    char *t = read_file("/etc/timezone", NULL);
    if (t) {
        snprintf(name, sizeof(name), "%s", str_trim(t));
        free(t);
        if (strchr(name, '/')) return name;
    }
    name[0] = 0;
    return NULL;
}

static int days_in_month(int y, int m)
{
    static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2 && ((y % 4 == 0 && y % 100) || y % 400 == 0)) return 29;
    return d[m - 1];
}

/* day of month of the n-th (or last: n = -1) weekday wd in month m of year y */
static int nth_weekday(int y, int m, int wd, int n)
{
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = y - 1900;
    t.tm_mon = m - 1;
    t.tm_mday = 1;
    t.tm_hour = 12;
    timegm(&t);
    int first = 1 + (wd - t.tm_wday + 7) % 7;
    if (n > 0) return first + 7 * (n - 1);
    int d = first;
    while (d + 7 <= days_in_month(y, m)) d += 7;
    return d;
}

static void add_offset_prop(icalcomponent *c, int from, int secs)
{
    icalcomponent_add_property(c, from ? icalproperty_new_tzoffsetfrom(secs)
                                       : icalproperty_new_tzoffsetto(secs));
}

/* VTIMEZONE for the local zone (rules of the year of t); NULL if unknown */
static icalcomponent *local_vtimezone(time_t t, const char **tzid)
{
    const char *name = local_tzname();
    if (!name) return NULL;
    struct tm lt;
    localtime_r(&t, &lt);
    int year = lt.tm_year + 1900;
    struct tm a;
    memset(&a, 0, sizeof(a));
    a.tm_year = year - 1900;
    a.tm_mon = 0;
    a.tm_mday = 1;
    time_t from = timegm(&a);
    struct tm prev;
    localtime_r(&from, &prev);
    icalcomponent *vtz = icalcomponent_new(ICAL_VTIMEZONE_COMPONENT);
    icalcomponent_add_property(vtz, icalproperty_new_tzid(name));
    icalcomponent_add_property(vtz, icalproperty_new_x(name));
    icalproperty_set_x_name(icalcomponent_get_first_property(vtz, ICAL_X_PROPERTY),
                            "X-LIC-LOCATION");
    int found = 0;
    for (time_t h = from + 3600; h < from + 366 * 86400L; h += 3600) {
        struct tm cur;
        localtime_r(&h, &cur);
        if (cur.tm_gmtoff == prev.tm_gmtoff) {
            prev = cur;
            continue;
        }
        /* a change of offset at the instant h: wall time in the old offset */
        time_t wall = h + prev.tm_gmtoff;
        struct tm w;
        gmtime_r(&wall, &w);
        int m = w.tm_mon + 1;
        int n = w.tm_mday + 7 > days_in_month(w.tm_year + 1900, m) ? -1 : (w.tm_mday - 1) / 7 + 1;
        icalcomponent *obs = icalcomponent_new(cur.tm_isdst ? ICAL_XDAYLIGHT_COMPONENT
                                                            : ICAL_XSTANDARD_COMPONENT);
        /* the rule starts in 1970, so that every date is covered */
        struct icaltimetype ds = icaltime_null_time();
        ds.year = 1970;
        ds.month = m;
        ds.day = nth_weekday(1970, m, w.tm_wday, n);
        ds.hour = w.tm_hour;
        ds.minute = w.tm_min;
        icalcomponent_add_property(obs, icalproperty_new_dtstart(ds));
        add_offset_prop(obs, 1, (int)prev.tm_gmtoff);
        add_offset_prop(obs, 0, (int)cur.tm_gmtoff);
        if (cur.tm_zone) icalcomponent_add_property(obs, icalproperty_new_tzname(cur.tm_zone));
        static const char *const wdn[] = {"SU", "MO", "TU", "WE", "TH", "FR", "SA"};
        char rr[64];
        snprintf(rr, sizeof(rr), "FREQ=YEARLY;BYMONTH=%d;BYDAY=%d%s", m, n, wdn[w.tm_wday]);
        icalcomponent_add_property(obs, icalproperty_new_rrule(icalrecurrencetype_from_string(rr)));
        icalcomponent_add_component(vtz, obs);
        found++;
        prev = cur;
    }
    if (!found) {
        /* no daylight saving: one observance */
        icalcomponent *obs = icalcomponent_new(ICAL_XSTANDARD_COMPONENT);
        struct icaltimetype ds = icaltime_null_time();
        ds.year = 1970;
        ds.month = 1;
        ds.day = 1;
        icalcomponent_add_property(obs, icalproperty_new_dtstart(ds));
        add_offset_prop(obs, 1, (int)lt.tm_gmtoff);
        add_offset_prop(obs, 0, (int)lt.tm_gmtoff);
        if (lt.tm_zone) icalcomponent_add_property(obs, icalproperty_new_tzname(lt.tm_zone));
        icalcomponent_add_component(vtz, obs);
    } else if (found != 2) {
        /* irregular transitions: rules cannot describe them, use UTC */
        icalcomponent_free(vtz);
        return NULL;
    }
    *tzid = name;
    return vtz;
}

/* wall clock time of t in the local zone, tagged with tzid */
static icalproperty *local_time_prop(int end, time_t t, const char *tzid)
{
    struct tm tm;
    localtime_r(&t, &tm);
    struct icaltimetype it = icaltime_null_time();
    it.year = tm.tm_year + 1900;
    it.month = tm.tm_mon + 1;
    it.day = tm.tm_mday;
    it.hour = tm.tm_hour;
    it.minute = tm.tm_min;
    it.second = tm.tm_sec;
    icalproperty *p = end ? icalproperty_new_dtend(it) : icalproperty_new_dtstart(it);
    icalproperty_add_parameter(p, icalparameter_new_tzid(tzid));
    return p;
}

char *cal_build(const cal_event *ev, const char *method)
{
    ical_init();
    icalcomponent *cal = new_vcal(method);
    icalcomponent *ve = icalcomponent_new(ICAL_VEVENT_COMPONENT);
    char *uid = ev->uid ? xstrdup(ev->uid) : NULL;
    if (str_empty(uid)) {
        free(uid);
        char *u = gen_uuid();
        uid = xasprintf("%s@hoopoe", u);
        free(u);
    }
    icalcomponent_add_property(ve, icalproperty_new_uid(uid));
    free(uid);
    icalcomponent_add_property(ve, icalproperty_new_dtstamp(utc_time(time(NULL))));
    if (ev->allday) {
        time_t end = ev->end > ev->start ? ev->end : add_days(ev->start, 1);
        struct icaltimetype ds = local_date(ev->start), de = local_date(end);
        if (icaltime_compare_date_only(de, ds) <= 0) de = local_date(add_days(ev->start, 1));
        icalcomponent_add_property(ve, icalproperty_new_dtstart(ds));
        icalcomponent_add_property(ve, icalproperty_new_dtend(de));
    } else {
        time_t end = ev->end >= ev->start ? ev->end : ev->start;
        const char *tzid = NULL;
        icalcomponent *vtz = local_vtimezone(ev->start, &tzid);
        if (vtz) {
            icalcomponent_add_component(cal, vtz);
            icalcomponent_add_property(ve, local_time_prop(0, ev->start, tzid));
            icalcomponent_add_property(ve, local_time_prop(1, end, tzid));
        } else {
            icalcomponent_add_property(ve, icalproperty_new_dtstart(utc_time(ev->start)));
            icalcomponent_add_property(ve, icalproperty_new_dtend(utc_time(end)));
        }
    }
    if (!str_empty(ev->summary)) icalcomponent_add_property(ve, icalproperty_new_summary(ev->summary));
    if (!str_empty(ev->location)) icalcomponent_add_property(ve, icalproperty_new_location(ev->location));
    if (!str_empty(ev->description))
        icalcomponent_add_property(ve, icalproperty_new_description(ev->description));
    icalcomponent_add_property(ve, icalproperty_new_sequence(ev->sequence));
    if (!str_empty(ev->status)) {
        icalproperty_status st = icalproperty_string_to_status(ev->status);
        if (st != ICAL_STATUS_NONE && st != ICAL_STATUS_X)
            icalcomponent_add_property(ve, icalproperty_new_status(st));
    }
    if (!str_empty(ev->organizer))
        icalcomponent_add_property(ve, new_cal_address(1, ev->organizer, ev->organizer_name));
    int request = method && str_ieq(method, "REQUEST");
    for (size_t i = 0; i < ev->natt; i++) {
        const cal_attendee *a = &ev->att[i];
        if (str_empty(a->email)) continue;
        icalproperty *p = new_cal_address(0, a->email, a->name);
        icalproperty_add_parameter(p, icalparameter_new_role(ICAL_ROLE_REQPARTICIPANT));
        icalproperty_add_parameter(p, icalparameter_new_partstat(ps_to_ical(a->partstat)));
        int is_org = ev->organizer && str_ieq(ev->organizer, a->email);
        if ((request && !is_org) || (a->rsvp && !is_org))
            icalproperty_add_parameter(p, icalparameter_new_rsvp(ICAL_RSVP_TRUE));
        icalcomponent_add_property(ve, p);
    }
    if (!str_empty(ev->rrule)) {
        const char *r = ev->rrule;
        if (strncasecmp(r, "RRULE:", 6) == 0) r += 6;
        struct icalrecurrencetype rt = icalrecurrencetype_from_string(r);
        if (rt.freq != ICAL_NO_RECURRENCE)
            icalcomponent_add_property(ve, icalproperty_new_rrule(rt));
        else
            logmsg("cal: ignoring invalid RRULE '%s'", ev->rrule);
    }
    icalcomponent_add_component(cal, ve);
    char *s = comp_to_string(cal);
    icalcomponent_free(cal);
    return s;
}

/* ---- recurrence expansion ------------------------------------------------- */

typedef struct {
    cal_instance *v;
    size_t n, cap;
} instvec;

static void iv_push(instvec *iv, time_t s, time_t e, cal_event *ev)
{
    if (iv->n == iv->cap) {
        iv->cap = iv->cap ? iv->cap * 2 : 64;
        iv->v = xrealloc(iv->v, iv->cap * sizeof(*iv->v));
    }
    iv->v[iv->n].start = s;
    iv->v[iv->n].end = e;
    iv->v[iv->n].ev = ev;
    iv->n++;
}

static int overlaps(time_t s, time_t e, time_t from, time_t to)
{
    if (e < s) e = s;
    if (s >= to) return 0;
    if (e > from) return 1;
    return e == s && s >= from;
}

typedef struct {
    time_t t;
    int is_date;
} tmark;

static int tmatch(time_t occ, const tmark *m)
{
    return m->is_date ? day_start(occ) == m->t : occ == m->t;
}

static int cmp_time(const void *a, const void *b)
{
    time_t x = *(const time_t *)a, y = *(const time_t *)b;
    return x < y ? -1 : x > y;
}

static void tpush(time_t **v, size_t *n, size_t *cap, time_t t)
{
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 32;
        *v = xrealloc(*v, *cap * sizeof(**v));
    }
    (*v)[(*n)++] = t;
}

static void expand_event(cal_event *e, time_t from, time_t to, instvec *iv)
{
    icalcomponent *root = parse_ics(e->ics);
    icalcomponent *vcal = find_vcal(root);
    icalcomponent *ve = find_master(vcal);
    ptime ps;
    if (!ve || has_rid(ve) ||
        get_ptime(vcal, icalcomponent_get_first_property(ve, ICAL_DTSTART_PROPERTY), &ps) < 0) {
        if (overlaps(e->start, e->end, from, to)) iv_push(iv, e->start, e->end, e);
        if (root) icalcomponent_free(root);
        return;
    }
    int allday = ps.t.is_date;
    time_t t0 = ptime_to_t(&ps);
    time_t dur = e->end - e->start;
    if (dur < 0) dur = 0;
    int ndays = allday ? (int)((dur + DAY_SECS / 2) / DAY_SECS) : 0;
    if (allday && ndays < 1) ndays = 1;
#define OCC_END(t) (allday ? add_days((t), ndays) : (t) + dur)

    time_t *cand = NULL;
    size_t nc = 0, cc = 0;
    if (overlaps(t0, OCC_END(t0), from, to)) tpush(&cand, &nc, &cc, t0);

    icalproperty **pv;
    size_t np = props(ve, ICAL_RRULE_PROPERTY, &pv);
    for (size_t i = 0; i < np; i++) {
        struct icalrecurrencetype r = icalproperty_get_rrule(pv[i]);
        if (r.freq == ICAL_NO_RECURRENCE) continue;
        int has_until = 0;
        time_t until_t = 0;
        if (!icaltime_is_null_time(r.until)) {
            has_until = 1;
            if (r.until.is_date)
                until_t = local_midnight(r.until.year, r.until.month, r.until.day + 1) - 1;
            else if (icaltime_is_utc(r.until))
                until_t = wall_to_t(r.until, NULL, 1);
            else
                until_t = wall_to_t(r.until, ps.z, ps.utc);
            r.until = icaltime_null_time();
        }
        struct icaltimetype dt = ps.t;
        dt.zone = ps.utc ? icaltimezone_get_utc_timezone() : NULL;
        icalrecur_iterator *it = icalrecur_iterator_new(r, dt);
        if (!it) continue;
        for (int k = 0; k < MAX_RECUR_ITER; k++) {
            struct icaltimetype o = icalrecur_iterator_next(it);
            if (icaltime_is_null_time(o)) break;
            o.is_date = allday;
            time_t ot = wall_to_t(o, ps.z, ps.utc);
            if (has_until && ot > until_t) break;
            if (ot >= to) break;
            if (overlaps(ot, OCC_END(ot), from, to)) tpush(&cand, &nc, &cc, ot);
        }
        icalrecur_iterator_free(it);
    }
    free(pv);

    np = props(ve, ICAL_RDATE_PROPERTY, &pv);
    for (size_t i = 0; i < np; i++) {
        ptime pr;
        if (get_ptime(vcal, pv[i], &pr) < 0) continue;
        time_t rt = ptime_to_t(&pr);
        if (overlaps(rt, OCC_END(rt), from, to)) tpush(&cand, &nc, &cc, rt);
    }
    free(pv);

    /* exclusions: EXDATE and overridden instances */
    tmark *ex = NULL;
    size_t nex = 0;
    np = props(ve, ICAL_EXDATE_PROPERTY, &pv);
    ex = xcalloc(np + e->novr + 1, sizeof(*ex));
    for (size_t i = 0; i < np; i++) {
        ptime px;
        if (get_ptime(vcal, pv[i], &px) < 0) continue;
        ex[nex].t = ptime_to_t(&px);
        ex[nex].is_date = px.t.is_date && !allday;
        nex++;
    }
    free(pv);

    if (vcal != ve && e->novr) {
        icalcomponent **v;
        size_t n = children(vcal, ICAL_VEVENT_COMPONENT, &v);
        size_t k = 0;
        for (size_t i = 0; i < n && k < e->novr; i++) {
            if (v[i] == ve || !has_rid(v[i])) continue;
            const char *u = ptext(v[i], ICAL_UID_PROPERTY);
            if (u && !str_ieq(u, e->uid)) continue;
            cal_event *o = e->ovr[k++];
            ptime pr;
            if (get_ptime(vcal, icalcomponent_get_first_property(v[i], ICAL_RECURRENCEID_PROPERTY),
                          &pr) == 0) {
                ex[nex].t = ptime_to_t(&pr);
                ex[nex].is_date = pr.t.is_date && !allday;
                nex++;
            }
            if (overlaps(o->start, o->end, from, to)) iv_push(iv, o->start, o->end, o);
        }
        free(v);
    }

    if (nc > 1) qsort(cand, nc, sizeof(*cand), cmp_time);
    for (size_t i = 0; i < nc; i++) {
        if (i > 0 && cand[i] == cand[i - 1]) continue;
        int skip = 0;
        for (size_t j = 0; j < nex && !skip; j++) skip = tmatch(cand[i], &ex[j]);
        if (!skip) iv_push(iv, cand[i], OCC_END(cand[i]), e);
    }
#undef OCC_END
    free(ex);
    free(cand);
    icalcomponent_free(root);
}

static int is_recurring(const cal_event *e)
{
    return e->rrule || e->novr ||
           (e->ics && (strstr(e->ics, "\nRDATE") || strstr(e->ics, "\nrdate")));
}

static int cmp_inst(const void *a, const void *b)
{
    const cal_instance *x = a, *y = b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    if (x->ev->allday != y->ev->allday) return x->ev->allday ? -1 : 1;
    if (x->end != y->end) return x->end < y->end ? -1 : 1;
    const char *sx = x->ev->summary ? x->ev->summary : "";
    const char *sy = y->ev->summary ? y->ev->summary : "";
    return strcmp(sx, sy);
}

size_t cal_instances(calstore *cs, time_t from, time_t to, cal_instance **out)
{
    instvec iv = {NULL, 0, 0};
    for (size_t c = 0; c < cs->ncals; c++) {
        calendar_t *cal = &cs->cals[c];
        for (size_t i = 0; i < cal->nev; i++) {
            cal_event *e = cal->ev[i];
            if (!e) continue;
            if (is_recurring(e))
                expand_event(e, from, to, &iv);
            else if (overlaps(e->start, e->end, from, to))
                iv_push(&iv, e->start, e->end, e);
        }
    }
    if (iv.n > 1) qsort(iv.v, iv.n, sizeof(*iv.v), cmp_inst);
    *out = iv.v;
    return iv.n;
}

/* ---- storage ------------------------------------------------------------------ */

static char *sanitize_uid(const char *uid)
{
    strbuf b;
    sb_init(&b);
    for (const char *p = uid ? uid : ""; *p && b.len < 150; p++) {
        unsigned char c = (unsigned char)*p;
        sb_addc(&b, (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '@') ? (char)c : '_');
    }
    if (b.len == 0 || b.s[0] == '.') {
        char *u = gen_uuid();
        sb_add(&b, u);
        free(u);
    }
    return sb_steal(&b);
}

static void free_events(calendar_t *cal)
{
    for (size_t i = 0; i < cal->nev; i++) cal_event_free(cal->ev[i]);
    free(cal->ev);
    cal->ev = NULL;
    cal->nev = 0;
}

static void ev_append(calendar_t *cal, cal_event *e)
{
    cal->ev = xrealloc(cal->ev, (cal->nev + 1) * sizeof(*cal->ev));
    cal->ev[cal->nev++] = e;
}

static int load_local(calendar_t *cal, int idx, char **err)
{
    if (str_empty(cal->path)) {
        *err = xasprintf("calendar %s: no path configured", cal->name ? cal->name : "?");
        return -1;
    }
    char *dir = expand_home(cal->path);
    if (mkdir_p(dir, 0700) < 0) {
        *err = xasprintf("cannot create %s: %s", dir, strerror(errno));
        free(dir);
        return -1;
    }
    DIR *d = opendir(dir);
    if (!d) {
        *err = xasprintf("cannot open %s: %s", dir, strerror(errno));
        free(dir);
        return -1;
    }
    cal_event **v = NULL;
    size_t n = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        const char *nm = de->d_name;
        size_t l = strlen(nm);
        if (nm[0] == '.' || l < 5 || strcasecmp(nm + l - 4, ".ics") != 0) continue;
        char *path = xasprintf("%s/%s", dir, nm);
        struct stat st;
        if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
            free(path);
            continue;
        }
        char *data = read_file(path, NULL);
        cal_event *e = data ? cal_event_parse(data) : NULL;
        if (!e) {
            logmsg("cal: cannot parse %s", path);
        } else {
            set_storage(e, idx, path, NULL);
            v = xrealloc(v, (n + 1) * sizeof(*v));
            v[n++] = e;
        }
        free(data);
        free(path);
    }
    closedir(d);
    free(dir);
    free_events(cal);
    cal->ev = v;
    cal->nev = n;
    return 0;
}

/* ---- single .ics file calendars ------------------------------------------------ */

static void add_std_props(icalcomponent *vcal)
{
    icalcomponent_add_property(vcal, icalproperty_new_prodid("-//hoopoe//hoopoe 0.1//EN"));
    icalcomponent_add_property(vcal, icalproperty_new_version("2.0"));
}

static int load_file(calendar_t *cal, int idx, char **err)
{
    if (str_empty(cal->path)) {
        *err = xasprintf("calendar %s: no file configured", cal->name ? cal->name : "?");
        return -1;
    }
    char *path = expand_home(cal->path);
    char *data = read_file(path, NULL);
    if (!data) {
        if (errno != ENOENT) {
            *err = xasprintf("cannot read %s: %s", path, strerror(errno));
            free(path);
            return -1;
        }
        /* a missing file is an empty calendar; it is created on first save */
        free_events(cal);
        free(path);
        return 0;
    }
    icalcomponent *root = parse_ics(data);
    free(data);
    icalcomponent *vcal = find_vcal(root);
    if (!vcal) {
        if (root) icalcomponent_free(root);
        *err = xasprintf("%s is not an iCalendar file", path);
        free(path);
        return -1;
    }
    /* group VEVENTs by UID (master + RECURRENCE-ID overrides) */
    typedef struct { const char *uid; icalcomponent **ev; size_t n; } group;
    group *g = NULL;
    size_t ng = 0;
    for (icalcomponent *c = icalcomponent_get_first_component(vcal, ICAL_VEVENT_COMPONENT); c;
         c = icalcomponent_get_next_component(vcal, ICAL_VEVENT_COMPONENT)) {
        const char *uid = icalcomponent_get_uid(c);
        size_t k;
        for (k = 0; k < ng; k++)
            if (uid && g[k].uid && !strcmp(uid, g[k].uid)) break;
        if (k == ng || !uid) {
            g = xrealloc(g, (ng + 1) * sizeof(group));
            g[ng].uid = uid;
            g[ng].ev = NULL;
            g[ng].n = 0;
            k = ng++;
        }
        g[k].ev = xrealloc(g[k].ev, (g[k].n + 1) * sizeof(icalcomponent *));
        g[k].ev[g[k].n++] = c;
    }
    cal_event **v = NULL;
    size_t n = 0;
    for (size_t k = 0; k < ng; k++) {
        icalcomponent *one = icalcomponent_new_vcalendar();
        add_std_props(one);
        for (icalcomponent *tz = icalcomponent_get_first_component(vcal, ICAL_VTIMEZONE_COMPONENT);
             tz; tz = icalcomponent_get_next_component(vcal, ICAL_VTIMEZONE_COMPONENT))
            icalcomponent_add_component(one, icalcomponent_new_clone(tz));
        for (size_t i = 0; i < g[k].n; i++)
            icalcomponent_add_component(one, icalcomponent_new_clone(g[k].ev[i]));
        char *txt = icalcomponent_as_ical_string_r(one);
        icalcomponent_free(one);
        cal_event *e = txt ? cal_event_parse(txt) : NULL;
        if (e) {
            set_storage(e, idx, path, NULL);
            v = xrealloc(v, (n + 1) * sizeof(*v));
            v[n++] = e;
        }
        free(txt);
        free(g[k].ev);
    }
    free(g);
    icalcomponent_free(root);
    free_events(cal);
    cal->ev = v;
    cal->nev = n;
    free(path);
    return 0;
}

/* write events (NULL entries skipped) to the calendar file atomically */
static int save_file(calendar_t *cal, cal_event **ev, size_t n, char **err)
{
    char *path = expand_home(cal->path);
    char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        *slash = 0;
        mkdir_p(path, 0700);
        *slash = '/';
    }
    icalcomponent *out = icalcomponent_new_vcalendar();
    add_std_props(out);
    strlist tzids;
    sl_init(&tzids);
    for (size_t i = 0; i < n; i++) {
        if (!ev[i] || !ev[i]->ics) continue;
        icalcomponent *root = parse_ics(ev[i]->ics);
        icalcomponent *vcal = find_vcal(root);
        for (icalcomponent *c = vcal ? icalcomponent_get_first_component(vcal, ICAL_ANY_COMPONENT) : NULL;
             c; c = icalcomponent_get_next_component(vcal, ICAL_ANY_COMPONENT)) {
            icalcomponent_kind k = icalcomponent_isa(c);
            if (k == ICAL_VTIMEZONE_COMPONENT) {
                icalproperty *tp = icalcomponent_get_first_property(c, ICAL_TZID_PROPERTY);
                const char *tzid = tp ? icalproperty_get_tzid(tp) : NULL;
                if (!tzid || sl_contains_ci(&tzids, tzid)) continue;
                sl_push(&tzids, tzid);
                icalcomponent_add_component(out, icalcomponent_new_clone(c));
            } else if (k == ICAL_VEVENT_COMPONENT) {
                icalcomponent_add_component(out, icalcomponent_new_clone(c));
            }
        }
        if (root) icalcomponent_free(root);
    }
    sl_free(&tzids);
    char *txt = icalcomponent_as_ical_string_r(out);
    icalcomponent_free(out);
    int rc = 0;
    if (!txt || write_file(path, txt, strlen(txt)) < 0) {
        *err = xasprintf("cannot write %s: %s", path, strerror(errno));
        rc = -1;
    }
    free(txt);
    free(path);
    return rc;
}

static int load_caldav(calendar_t *cal, int idx, time_t from, time_t to, char **err)
{
    caldav_obj *o;
    size_t n;
    if (caldav_fetch(cal, from, to, &o, &n, err) < 0) return -1;
    cal_event **v = n ? xcalloc(n, sizeof(*v)) : NULL;
    size_t nv = 0;
    for (size_t i = 0; i < n; i++) {
        cal_event *e = cal_event_parse(o[i].data);
        if (!e) {
            logmsg("cal: cannot parse CalDAV object %s", o[i].href);
            continue;
        }
        set_storage(e, idx, o[i].href, o[i].etag);
        v[nv++] = e;
    }
    caldav_objs_free(o, n);
    free_events(cal);
    cal->ev = v;
    cal->nev = nv;
    return 0;
}

int cal_load(calstore *cs, size_t idx, time_t from, time_t to, char **err)
{
    char *dummy = NULL;
    if (!err) err = &dummy;
    *err = NULL;
    if (idx >= cs->ncals) {
        *err = xstrdup("no such calendar");
        free(dummy);
        return -1;
    }
    calendar_t *cal = &cs->cals[idx];
    int rc = cal->type == CAL_CALDAV ? load_caldav(cal, (int)idx, from, to, err)
             : cal->type == CAL_FILE ? load_file(cal, (int)idx, err)
                                     : load_local(cal, (int)idx, err);
    if (rc < 0 && !*err) *err = xstrdup("calendar load failed");
    if (err == &dummy) free(dummy);
    return rc;
}

int cal_load_all(calstore *cs, time_t from, time_t to)
{
    int fails = 0;
    for (size_t i = 0; i < cs->ncals; i++) {
        char *err = NULL;
        if (cal_load(cs, i, from, to, &err) < 0) {
            fails++;
            free(cs->cals[i].error);
            cs->cals[i].error = err ? err : xstrdup("load failed");
            logmsg("cal: %s: %s", cs->cals[i].name ? cs->cals[i].name : "?",
                   cs->cals[i].error);
        } else {
            free(cs->cals[i].error);
            cs->cals[i].error = NULL;
            free(err);
        }
    }
    cs->loaded_from = from;
    cs->loaded_to = to;
    return fails;
}

void cal_store_free(calstore *cs)
{
    if (!cs) return;
    for (size_t i = 0; i < cs->ncals; i++) {
        calendar_t *c = &cs->cals[i];
        free(c->name);
        free(c->path);
        free(c->url);
        free(c->user);
        free(c->pass);
        free(c->oauth_token);
        free(c->ca_file);
        free(c->error);
        free_events(c);
    }
    free(cs->cals);
    cs->cals = NULL;
    cs->ncals = 0;
}

calendar_t *cal_default(calstore *cs)
{
    for (size_t i = 0; i < cs->ncals; i++)
        if (cs->cals[i].is_default) return &cs->cals[i];
    for (size_t i = 0; i < cs->ncals; i++)
        if (!cs->cals[i].readonly) return &cs->cals[i];
    return NULL;
}

cal_event *cal_find_uid(calstore *cs, const char *uid)
{
    if (str_empty(uid)) return NULL;
    for (size_t c = 0; c < cs->ncals; c++)
        for (size_t i = 0; i < cs->cals[c].nev; i++)
            if (cs->cals[c].ev[i]->uid && strcmp(cs->cals[c].ev[i]->uid, uid) == 0)
                return cs->cals[c].ev[i];
    return NULL;
}

cal_event *cal_lookup_uid(calstore *cs, const char *uid, time_t start, time_t end)
{
    cal_event *found = cal_find_uid(cs, uid);
    if (found || str_empty(uid) || !start) return found;
    if (end < start) end = start;
    time_t from = start - 2 * 86400, to = end + 2 * 86400;
    for (size_t c = 0; c < cs->ncals && !found; c++) {
        calendar_t *cal = &cs->cals[c];
        if (cal->type != CAL_CALDAV) continue;
        caldav_obj *o;
        size_t n;
        char *err = NULL;
        if (caldav_fetch(cal, from, to, &o, &n, &err) < 0) {
            logmsg("cal: lookup of %s in %s failed: %s", uid, cal->name ? cal->name : "?",
                   err ? err : "?");
            free(err);
            continue;
        }
        logmsg("cal: lookup of %s in %s: %zu objects between %ld and %ld", uid,
               cal->name ? cal->name : "?", n, (long)from, (long)to);
        for (size_t i = 0; i < n && !found; i++) {
            cal_event *e = cal_event_parse(o[i].data);
            if (!e) continue;
            logmsg("cal:   %s uid=%s summary=%s", o[i].href, e->uid ? e->uid : "-",
                   e->summary ? e->summary : "-");
            if (e->uid && strcmp(e->uid, uid) == 0) {
                set_storage(e, (int)c, o[i].href, o[i].etag);
                ev_append(cal, e);
                found = e;
            } else {
                cal_event_free(e);
            }
        }
        caldav_objs_free(o, n);
    }
    return found;
}

static cal_event *find_in_cal(calendar_t *cal, const char *uid)
{
    for (size_t i = 0; i < cal->nev; i++)
        if (cal->ev[i]->uid && strcmp(cal->ev[i]->uid, uid) == 0) return cal->ev[i];
    return NULL;
}

int cal_put(calstore *cs, size_t idx, const char *ics, char **err)
{
    char *dummy = NULL;
    if (!err) err = &dummy;
    *err = NULL;
    int rc = -1;
    if (idx >= cs->ncals) {
        *err = xstrdup("no such calendar");
        goto out;
    }
    calendar_t *cal = &cs->cals[idx];
    if (cal->readonly) {
        *err = xasprintf("calendar %s is read-only", cal->name ? cal->name : "?");
        goto out;
    }
    cal_event *e = cal_event_parse(ics);
    if (!e) {
        *err = xstrdup("invalid calendar data (no VEVENT)");
        goto out;
    }
    if (str_empty(e->uid)) {
        *err = xstrdup("event has no UID");
        cal_event_free(e);
        goto out;
    }
    cal_event *old = find_in_cal(cal, e->uid);
    char *name = sanitize_uid(e->uid);

    if (cal->type == CAL_CALDAV) {
        char *href = NULL, *etag = NULL;
        if (caldav_put(cal, old ? old->href : NULL, name, old ? old->etag : NULL, ics,
                       &href, &etag, err) != 0) {
            free(name);
            cal_event_free(e);
            goto out;
        }
        set_storage(e, (int)idx, href, etag);
        free(href);
        free(etag);
    } else if (cal->type == CAL_FILE) {
        char *path = expand_home(cal->path);
        set_storage(e, (int)idx, path, NULL);
        free(path);
        cal_event **list = xcalloc(cal->nev + 1, sizeof(*list));
        size_t nl = 0;
        for (size_t i = 0; i < cal->nev; i++) list[nl++] = cal->ev[i] == old ? e : cal->ev[i];
        if (!old) list[nl++] = e;
        int sr = save_file(cal, list, nl, err);
        free(list);
        if (sr < 0) {
            free(name);
            cal_event_free(e);
            goto out;
        }
    } else {
        char *path = NULL;
        if (old && old->href) {
            path = xstrdup(old->href);
        } else {
            if (str_empty(cal->path)) {
                *err = xstrdup("calendar has no path configured");
                free(name);
                cal_event_free(e);
                goto out;
            }
            char *dir = expand_home(cal->path);
            if (mkdir_p(dir, 0700) < 0) {
                *err = xasprintf("cannot create %s: %s", dir, strerror(errno));
                free(dir);
                free(name);
                cal_event_free(e);
                goto out;
            }
            path = xasprintf("%s/%s.ics", dir, name);
            for (int k = 2; access(path, F_OK) == 0 && k < 1000; k++) {
                free(path);
                path = xasprintf("%s/%s-%d.ics", dir, name, k);
            }
            free(dir);
        }
        if (write_file(path, ics, strlen(ics)) < 0) {
            *err = xasprintf("cannot write %s: %s", path, strerror(errno));
            free(path);
            free(name);
            cal_event_free(e);
            goto out;
        }
        set_storage(e, (int)idx, path, NULL);
        free(path);
    }
    free(name);
    if (old) {
        /* update in place so pointers held by the caller stay valid */
        cal_event tmp = *old;
        *old = *e;
        *e = tmp;
        cal_event_free(e);
    } else {
        ev_append(cal, e);
    }
    rc = 0;
out:
    if (err == &dummy) free(dummy);
    return rc;
}

int cal_delete(calstore *cs, cal_event *ev, char **err)
{
    char *dummy = NULL;
    if (!err) err = &dummy;
    *err = NULL;
    int rc = -1;
    if (!ev || ev->cal < 0 || (size_t)ev->cal >= cs->ncals) {
        *err = xstrdup("event is not stored in a calendar");
        goto out;
    }
    calendar_t *cal = &cs->cals[ev->cal];
    if (cal->readonly) {
        *err = xasprintf("calendar %s is read-only", cal->name ? cal->name : "?");
        goto out;
    }
    if (cal->type == CAL_CALDAV) {
        if (caldav_delete(cal, ev->href, ev->etag, err) != 0) goto out;
    } else if (cal->type == CAL_FILE) {
        cal_event **list = xcalloc(cal->nev + 1, sizeof(*list));
        for (size_t i = 0; i < cal->nev; i++) {
            cal_event *m = cal->ev[i];
            int hit = m == ev;
            for (size_t k = 0; k < m->novr && !hit; k++) hit = m->ovr[k] == ev;
            list[i] = hit ? NULL : m;
        }
        int sr = save_file(cal, list, cal->nev, err);
        free(list);
        if (sr < 0) goto out;
    } else {
        if (str_empty(ev->href)) {
            *err = xstrdup("event has no file");
            goto out;
        }
        if (unlink(ev->href) < 0 && errno != ENOENT) {
            *err = xasprintf("cannot delete %s: %s", ev->href, strerror(errno));
            goto out;
        }
    }
    /* remove from the in-memory list (ev may be an override of a master) */
    for (size_t i = 0; i < cal->nev; i++) {
        cal_event *m = cal->ev[i];
        int hit = m == ev;
        for (size_t k = 0; k < m->novr && !hit; k++) hit = m->ovr[k] == ev;
        if (hit) {
            memmove(&cal->ev[i], &cal->ev[i + 1], (cal->nev - i - 1) * sizeof(*cal->ev));
            cal->nev--;
            cal_event_free(m);
            break;
        }
    }
    rc = 0;
out:
    if (err == &dummy) free(dummy);
    return rc;
}

/* ---- iTIP ------------------------------------------------------------------------- */

int itip_method(const char *ics)
{
    icalcomponent *root = parse_ics(ics);
    icalcomponent *vcal = find_vcal(root);
    int res = ITIP_NONE;
    icalproperty *p = vcal ? icalcomponent_get_first_property(vcal, ICAL_METHOD_PROPERTY) : NULL;
    if (p) {
        switch (icalproperty_get_method(p)) {
        case ICAL_METHOD_PUBLISH: res = ITIP_PUBLISH; break;
        case ICAL_METHOD_REQUEST: res = ITIP_REQUEST; break;
        case ICAL_METHOD_REPLY: res = ITIP_REPLY; break;
        case ICAL_METHOD_CANCEL: res = ITIP_CANCEL; break;
        case ICAL_METHOD_COUNTER: res = ITIP_COUNTER; break;
        case ICAL_METHOD_REFRESH: res = ITIP_REFRESH; break;
        case ICAL_METHOD_NONE: res = ITIP_NONE; break;
        default: res = ITIP_OTHER; break;
        }
    }
    if (root) icalcomponent_free(root);
    return res;
}

const char *partstat_name(int ps)
{
    static const char *n[] = {"NEEDS-ACTION", "ACCEPTED", "DECLINED", "TENTATIVE", "DELEGATED"};
    return (ps >= 0 && ps < (int)ARRAY_LEN(n)) ? n[ps] : "NEEDS-ACTION";
}

const char *partstat_label(int ps)
{
    static const char *n[] = {"Needs action", "Accepted", "Declined", "Tentative", "Delegated"};
    return (ps >= 0 && ps < (int)ARRAY_LEN(n)) ? n[ps] : "Unknown";
}

int cal_my_partstat(const cal_event *e, char *const *me)
{
    if (!e || !me) return PS_UNKNOWN;
    for (size_t i = 0; i < e->natt; i++)
        for (char *const *m = me; *m; m++)
            if (str_ieq(e->att[i].email, *m)) return e->att[i].partstat;
    return PS_UNKNOWN;
}

static icalproperty *find_attendee(icalcomponent *ve, const char *email)
{
    if (str_empty(email)) return NULL;
    icalproperty **v, *res = NULL;
    size_t n = props(ve, ICAL_ATTENDEE_PROPERTY, &v);
    for (size_t i = 0; i < n && !res; i++) {
        char *a = addr_of(icalproperty_get_attendee(v[i]));
        if (str_ieq(a, email)) res = v[i];
        free(a);
    }
    free(v);
    return res;
}

static void copy_props(icalcomponent *dst, icalcomponent *src, icalproperty_kind k)
{
    icalproperty **v;
    size_t n = props(src, k, &v);
    for (size_t i = 0; i < n; i++) icalcomponent_add_property(dst, icalproperty_new_clone(v[i]));
    free(v);
}

static void remove_props(icalcomponent *c, icalproperty_kind k)
{
    icalproperty **v;
    size_t n = props(c, k, &v);
    for (size_t i = 0; i < n; i++) {
        icalcomponent_remove_property(c, v[i]);
        icalproperty_free(v[i]);
    }
    free(v);
}

/* add clones of the VTIMEZONEs referenced by ve's date properties */
static void copy_used_tz(icalcomponent *dst, icalcomponent *srccal, icalcomponent *ve)
{
    if (!srccal || icalcomponent_isa(srccal) != ICAL_VCALENDAR_COMPONENT) return;
    static const icalproperty_kind kinds[] = {ICAL_DTSTART_PROPERTY, ICAL_DTEND_PROPERTY,
                                               ICAL_RECURRENCEID_PROPERTY};
    strlist ids;
    sl_init(&ids);
    for (size_t i = 0; i < ARRAY_LEN(kinds); i++) {
        icalproperty *p = icalcomponent_get_first_property(ve, kinds[i]);
        icalparameter *tp = p ? icalproperty_get_first_parameter(p, ICAL_TZID_PARAMETER) : NULL;
        const char *id = tp ? icalparameter_get_tzid(tp) : NULL;
        if (!str_empty(id) && !sl_contains_ci(&ids, id)) sl_push(&ids, id);
    }
    if (ids.n) {
        icalcomponent **v;
        size_t n = children(srccal, ICAL_VTIMEZONE_COMPONENT, &v);
        for (size_t i = 0; i < n; i++) {
            const char *id = ptext(v[i], ICAL_TZID_PROPERTY);
            if (id && sl_contains_ci(&ids, id))
                icalcomponent_add_component(dst, icalcomponent_new_clone(v[i]));
        }
        free(v);
    }
    sl_free(&ids);
}

char *itip_reply(const char *request_ics, const char *my_email, int partstat)
{
    icalcomponent *root = parse_ics(request_ics);
    icalcomponent *vcal = find_vcal(root);
    icalcomponent *ve = find_master(vcal);
    if (!ve) {
        if (root) icalcomponent_free(root);
        return NULL;
    }
    icalcomponent_strip_errors(ve);
    icalcomponent *out = new_vcal("REPLY");
    copy_used_tz(out, vcal, ve);
    icalcomponent *nv = icalcomponent_new(ICAL_VEVENT_COMPONENT);
    copy_props(nv, ve, ICAL_UID_PROPERTY);
    copy_props(nv, ve, ICAL_SEQUENCE_PROPERTY);
    icalcomponent_add_property(nv, icalproperty_new_dtstamp(utc_time(time(NULL))));
    copy_props(nv, ve, ICAL_DTSTART_PROPERTY);
    copy_props(nv, ve, ICAL_DTEND_PROPERTY);
    copy_props(nv, ve, ICAL_DURATION_PROPERTY);
    copy_props(nv, ve, ICAL_RECURRENCEID_PROPERTY);
    copy_props(nv, ve, ICAL_SUMMARY_PROPERTY);
    copy_props(nv, ve, ICAL_ORGANIZER_PROPERTY);
    icalproperty *mine = find_attendee(ve, my_email);
    icalproperty *a;
    if (mine) {
        a = icalproperty_new_clone(mine);
        icalproperty_remove_parameter_by_kind(a, ICAL_RSVP_PARAMETER);
    } else {
        a = new_cal_address(0, my_email, NULL);
    }
    set_partstat(a, partstat);
    icalcomponent_add_property(nv, a);
    icalcomponent_add_component(out, nv);
    char *s = comp_to_string(out);
    icalcomponent_free(out);
    icalcomponent_free(root);
    return s;
}

char *itip_for_storage(const char *request_ics, const char *my_email, int partstat)
{
    icalcomponent *root = parse_ics(request_ics);
    icalcomponent *vcal = find_vcal(root);
    if (!vcal || !find_master(vcal)) {
        if (root) icalcomponent_free(root);
        return NULL;
    }
    icalcomponent *c;
    if (icalcomponent_isa(vcal) == ICAL_VEVENT_COMPONENT) {
        c = new_vcal(NULL);
        icalcomponent_add_component(c, icalcomponent_new_clone(vcal));
    } else {
        c = icalcomponent_new_clone(vcal);
    }
    icalcomponent_free(root);
    icalcomponent_strip_errors(c);
    remove_props(c, ICAL_METHOD_PROPERTY);
    icalcomponent **v;
    size_t n = children(c, ICAL_VEVENT_COMPONENT, &v);
    for (size_t i = 0; i < n; i++) {
        icalproperty *a = find_attendee(v[i], my_email);
        if (a) {
            icalproperty_remove_parameter_by_kind(a, ICAL_RSVP_PARAMETER);
            set_partstat(a, partstat);
        } else if (!str_empty(my_email) &&
                   icalcomponent_get_first_property(v[i], ICAL_ORGANIZER_PROPERTY)) {
            a = new_cal_address(0, my_email, NULL);
            set_partstat(a, partstat);
            icalcomponent_add_property(v[i], a);
        }
    }
    free(v);
    char *s = comp_to_string(c);
    icalcomponent_free(c);
    return s;
}

char *itip_apply_reply(const char *stored_ics, const char *reply_ics)
{
    icalcomponent *rroot = parse_ics(reply_ics);
    icalcomponent *rcal = find_vcal(rroot);
    icalcomponent *rve = find_master(rcal);
    icalproperty *ra = rve ? icalcomponent_get_first_property(rve, ICAL_ATTENDEE_PROPERTY) : NULL;
    if (!ra) {
        if (rroot) icalcomponent_free(rroot);
        return NULL;
    }
    icalcomponent *sroot = parse_ics(stored_ics);
    icalcomponent *scal = find_vcal(sroot);
    if (!scal || !find_master(scal)) {
        icalcomponent_free(rroot);
        if (sroot) icalcomponent_free(sroot);
        return NULL;
    }
    icalcomponent *c;
    if (icalcomponent_isa(scal) == ICAL_VEVENT_COMPONENT) {
        c = new_vcal(NULL);
        icalcomponent_add_component(c, icalcomponent_new_clone(scal));
    } else {
        c = icalcomponent_new_clone(scal);
    }
    icalcomponent_free(sroot);
    icalcomponent_strip_errors(c);

    char *email = addr_of(icalproperty_get_attendee(ra));
    int ps = prop_partstat(ra);
    ptime rrid;
    int has_rrid = get_ptime(rcal, icalcomponent_get_first_property(rve, ICAL_RECURRENCEID_PROPERTY),
                             &rrid) == 0;
    time_t rrid_t = has_rrid ? ptime_to_t(&rrid) : 0;

    icalcomponent **v;
    size_t n = children(c, ICAL_VEVENT_COMPONENT, &v);
    for (size_t i = 0; i < n; i++) {
        /* a reply for one occurrence only touches that override; a reply
         * for the series applies to the master and all overrides */
        if (has_rrid) {
            ptime srid;
            if (get_ptime(c, icalcomponent_get_first_property(v[i], ICAL_RECURRENCEID_PROPERTY),
                          &srid) < 0 || ptime_to_t(&srid) != rrid_t)
                continue;
        }
        icalproperty *a = find_attendee(v[i], email);
        if (a) {
            icalproperty_remove_parameter_by_kind(a, ICAL_RSVP_PARAMETER);
            set_partstat(a, ps);
        } else if (!str_empty(email)) {
            a = new_cal_address(0, email, param_cn(ra));
            set_partstat(a, ps);
            icalcomponent_add_property(v[i], a);
        }
    }
    free(v);
    free(email);
    char *s = comp_to_string(c);
    icalcomponent_free(c);
    icalcomponent_free(rroot);
    return s;
}

char *itip_cancel(const char *stored_ics)
{
    icalcomponent *root = parse_ics(stored_ics);
    icalcomponent *vcal = find_vcal(root);
    icalcomponent *ve = find_master(vcal);
    if (!ve) {
        if (root) icalcomponent_free(root);
        return NULL;
    }
    icalcomponent_strip_errors(ve);
    icalcomponent *out = new_vcal("CANCEL");
    copy_used_tz(out, vcal, ve);
    icalcomponent *nv = icalcomponent_new(ICAL_VEVENT_COMPONENT);
    copy_props(nv, ve, ICAL_UID_PROPERTY);
    icalproperty *sp = icalcomponent_get_first_property(ve, ICAL_SEQUENCE_PROPERTY);
    int seq = sp ? icalproperty_get_sequence(sp) : 0;
    icalcomponent_add_property(nv, icalproperty_new_sequence(seq + 1));
    icalcomponent_add_property(nv, icalproperty_new_dtstamp(utc_time(time(NULL))));
    copy_props(nv, ve, ICAL_DTSTART_PROPERTY);
    copy_props(nv, ve, ICAL_DTEND_PROPERTY);
    copy_props(nv, ve, ICAL_RECURRENCEID_PROPERTY);
    copy_props(nv, ve, ICAL_SUMMARY_PROPERTY);
    copy_props(nv, ve, ICAL_LOCATION_PROPERTY);
    icalcomponent_add_property(nv, icalproperty_new_status(ICAL_STATUS_CANCELLED));
    copy_props(nv, ve, ICAL_ORGANIZER_PROPERTY);
    copy_props(nv, ve, ICAL_ATTENDEE_PROPERTY);
    icalcomponent_add_component(out, nv);
    char *s = comp_to_string(out);
    icalcomponent_free(out);
    icalcomponent_free(root);
    return s;
}

/* ---- description --------------------------------------------------------------- */

static const char *wd_short[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *wd_long[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday",
                                "Friday", "Saturday"};
static const char *mon_short[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

static const char *ordinal(int n)
{
    static char buf[16];
    if (n == -1) return "last";
    if (n == -2) return "second to last";
    const char *suf = "th";
    if (n % 100 < 11 || n % 100 > 13) {
        if (n % 10 == 1) suf = "st";
        else if (n % 10 == 2) suf = "nd";
        else if (n % 10 == 3) suf = "rd";
    }
    snprintf(buf, sizeof(buf), "%d%s", n, suf);
    return buf;
}

static int arr_len(const short *a, int max)
{
    int n = 0;
    while (n < max && a[n] != ICAL_RECURRENCE_ARRAY_MAX) n++;
    return n;
}

static char *describe_rrule(const char *rr)
{
    ical_init();
    struct icalrecurrencetype r = icalrecurrencetype_from_string(rr);
    if (r.freq == ICAL_NO_RECURRENCE) return xasprintf("RRULE:%s", rr);
    int nday = arr_len(r.by_day, ICAL_BY_DAY_SIZE);
    int nmday = arr_len(r.by_month_day, ICAL_BY_MONTHDAY_SIZE);
    int nmon = arr_len(r.by_month, ICAL_BY_MONTH_SIZE);
    int complex = arr_len(r.by_second, ICAL_BY_SECOND_SIZE) ||
                  arr_len(r.by_minute, ICAL_BY_MINUTE_SIZE) ||
                  arr_len(r.by_hour, ICAL_BY_HOUR_SIZE) ||
                  arr_len(r.by_year_day, ICAL_BY_YEARDAY_SIZE) ||
                  arr_len(r.by_week_no, ICAL_BY_WEEKNO_SIZE) ||
                  arr_len(r.by_set_pos, ICAL_BY_SETPOS_SIZE);
    const char *unit;
    switch (r.freq) {
    case ICAL_DAILY_RECURRENCE: unit = "day"; break;
    case ICAL_WEEKLY_RECURRENCE: unit = "week"; break;
    case ICAL_MONTHLY_RECURRENCE: unit = "month"; break;
    case ICAL_YEARLY_RECURRENCE: unit = "year"; break;
    default: complex = 1; unit = ""; break;
    }
    if (r.freq == ICAL_DAILY_RECURRENCE && (nmday || nmon)) complex = 1;
    if (r.freq == ICAL_WEEKLY_RECURRENCE && (nmday || nmon)) complex = 1;
    if (r.freq == ICAL_MONTHLY_RECURRENCE && (nmon || nmday > 1 || (nmday && nday))) complex = 1;
    if (r.freq == ICAL_YEARLY_RECURRENCE && (nmon > 1 || nmday > 1 || nday)) complex = 1;
    if (complex) return xasprintf("RRULE:%s", rr);

    strbuf b;
    sb_init(&b);
    if (r.interval > 1) sb_printf(&b, "Every %d %ss", r.interval, unit);
    else sb_printf(&b, "Every %s", unit);
    if (nday) {
        if (r.freq == ICAL_DAILY_RECURRENCE || r.freq == ICAL_WEEKLY_RECURRENCE) {
            sb_add(&b, " on ");
            for (int i = 0; i < nday; i++) {
                int wd = (int)icalrecurrencetype_day_day_of_week(r.by_day[i]) - 1;
                if (wd < 0 || wd > 6) continue;
                if (i) sb_add(&b, ", ");
                sb_add(&b, wd_short[wd]);
            }
        } else { /* monthly */
            sb_add(&b, " on the ");
            for (int i = 0; i < nday; i++) {
                int wd = (int)icalrecurrencetype_day_day_of_week(r.by_day[i]) - 1;
                int pos = icalrecurrencetype_day_position(r.by_day[i]);
                if (wd < 0 || wd > 6) continue;
                if (i) sb_add(&b, ", ");
                if (pos) sb_printf(&b, "%s ", ordinal(pos));
                sb_add(&b, wd_long[wd]);
            }
        }
    }
    if (r.freq == ICAL_MONTHLY_RECURRENCE && nmday) {
        if (r.by_month_day[0] == -1) sb_add(&b, " on the last day");
        else sb_printf(&b, " on the %s", ordinal(r.by_month_day[0]));
    }
    if (r.freq == ICAL_YEARLY_RECURRENCE && nmon && nmday && r.by_month[0] >= 1 &&
        r.by_month[0] <= 12)
        sb_printf(&b, " on %s %d", mon_short[r.by_month[0] - 1], r.by_month_day[0]);
    if (r.count > 0) sb_printf(&b, ", %d time%s", r.count, r.count == 1 ? "" : "s");
    if (!icaltime_is_null_time(r.until)) {
        if (r.until.is_date) {
            sb_printf(&b, " until %04d-%02d-%02d", r.until.year, r.until.month, r.until.day);
        } else {
            time_t t = wall_to_t(r.until, NULL, icaltime_is_utc(r.until));
            char buf[32];
            struct tm tm;
            localtime_r(&t, &tm);
            strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
            sb_printf(&b, " until %s", buf);
        }
    }
    return sb_steal(&b);
}

static const char *ps_word(int ps)
{
    switch (ps) {
    case PS_ACCEPTED: return "accepted";
    case PS_DECLINED: return "declined";
    case PS_TENTATIVE: return "tentative";
    case PS_NEEDS_ACTION: return "no reply yet";
    case PS_DELEGATED: return "delegated";
    default: return NULL;
    }
}

static void add_person(strbuf *b, const char *name, const char *email)
{
    if (!str_empty(name) && !str_ieq(name, email)) sb_printf(b, "%s <%s>", name, email ? email : "");
    else sb_add(b, email ? email : "");
}

static char *describe(const cal_event *e, int with_desc)
{
    strbuf b;
    sb_init(&b);
    if (!e) return sb_steal(&b);
    sb_add(&b, str_empty(e->summary) ? "(no title)" : e->summary);
    sb_addc(&b, '\n');
    if (e->status && !str_ieq(e->status, "CONFIRMED"))
        sb_printf(&b, "Status:    %s\n", e->status);

    char d1[64], d2[64], z[16];
    struct tm ts, te;
    localtime_r(&e->start, &ts);
    sb_add(&b, "When:      ");
    if (e->allday) {
        time_t last = add_days(e->end, -1);
        if (last < e->start) last = e->start;
        localtime_r(&last, &te);
        strftime(d1, sizeof(d1), "%a %Y-%m-%d", &ts);
        strftime(d2, sizeof(d2), "%a %Y-%m-%d", &te);
        if (ts.tm_year == te.tm_year && ts.tm_yday == te.tm_yday) {
            sb_printf(&b, "All day %s", d1);
        } else {
            int days = (int)((e->end - e->start + DAY_SECS / 2) / DAY_SECS);
            sb_printf(&b, "All day %s \xe2\x80\x93 %s (%d days)", d1, d2, days);
        }
    } else {
        localtime_r(&e->end, &te);
        strftime(d1, sizeof(d1), "%a %Y-%m-%d %H:%M", &ts);
        strftime(z, sizeof(z), "%Z", &ts);
        if (e->end == e->start) {
            sb_printf(&b, "%s (%s)", d1, z);
        } else if (ts.tm_year == te.tm_year && ts.tm_yday == te.tm_yday) {
            strftime(d2, sizeof(d2), "%H:%M", &te);
            sb_printf(&b, "%s\xe2\x80\x93%s (%s)", d1, d2, z);
        } else {
            strftime(d2, sizeof(d2), "%a %Y-%m-%d %H:%M", &te);
            sb_printf(&b, "%s \xe2\x80\x93 %s (%s)", d1, d2, z);
        }
    }
    sb_addc(&b, '\n');
    if (e->rrule) {
        char *r = describe_rrule(e->rrule);
        sb_printf(&b, "Repeats:   %s\n", r);
        free(r);
    }
    if (!str_empty(e->location)) sb_printf(&b, "Where:     %s\n", e->location);
    if (e->join_url && (!e->location || !strstr(e->location, e->join_url)))
        sb_printf(&b, "Join:      %s\n", e->join_url);
    if (e->comment) sb_printf(&b, "Comment:   %s\n", e->comment);
    if (e->organizer) {
        sb_add(&b, "Organizer: ");
        add_person(&b, e->organizer_name, e->organizer);
        sb_addc(&b, '\n');
    }
    if (e->natt) {
        sb_add(&b, "Attendees:\n");
        for (size_t i = 0; i < e->natt; i++) {
            sb_add(&b, "  ");
            add_person(&b, e->att[i].name, e->att[i].email);
            if (e->organizer && str_ieq(e->organizer, e->att[i].email)) sb_add(&b, " (organizer)");
            const char *w = ps_word(e->att[i].partstat);
            if (w) sb_printf(&b, ", %s", w);
            sb_addc(&b, '\n');
        }
    }
    if (with_desc && !str_empty(e->description)) {
        /* Google Calendar fences its boilerplate with "-::~:~::~:~..." */
        const char *d = e->description;
        const char *fence = strstr(d, "-::~:~::~");
        size_t n = fence ? (size_t)(fence - d) : strlen(d);
        while (n && (d[n - 1] == '\n' || d[n - 1] == ' ')) n--;
        if (n) {
            sb_addc(&b, '\n');
            sb_addn(&b, d, n);
            sb_addc(&b, '\n');
        }
    }
    return sb_steal(&b);
}

char *cal_event_describe(const cal_event *e) { return describe(e, 1); }
char *cal_event_describe_brief(const cal_event *e) { return describe(e, 0); }

/* ---- date / time parsing for the UI ------------------------------------------- */

static time_t mkdate(int y, int m, int d)
{
    if (m < 1 || m > 12 || d < 1 || d > 31 || y < 1900 || y > 9999) return -1;
    time_t t = local_midnight(y, m, d);
    struct tm tm;
    localtime_r(&t, &tm);
    if (tm.tm_mday != d || tm.tm_mon != m - 1) return -1; /* e.g. 31.02. */
    return t;
}

static int all_digits(const char *s)
{
    if (!*s) return 0;
    for (; *s; s++)
        if (!isdigit((unsigned char)*s)) return 0;
    return 1;
}

time_t cal_parse_date(const char *s, time_t base)
{
    if (!s) return -1;
    char buf[64];
    while (isspace((unsigned char)*s)) s++;
    size_t l = strlen(s);
    while (l > 0 && isspace((unsigned char)s[l - 1])) l--;
    if (l == 0 || l >= sizeof(buf)) return -1;
    for (size_t i = 0; i < l; i++) buf[i] = (char)tolower((unsigned char)s[i]);
    buf[l] = 0;

    time_t bt = base ? base : time(NULL);
    struct tm b;
    localtime_r(&bt, &b);
    int by = b.tm_year + 1900, bm = b.tm_mon + 1, bd = b.tm_mday;

    if (!strcmp(buf, "today") || !strcmp(buf, "heute") || !strcmp(buf, "now"))
        return local_midnight(by, bm, bd);
    if (!strcmp(buf, "tomorrow") || !strcmp(buf, "morgen") || !strcmp(buf, "tmrw"))
        return local_midnight(by, bm, bd + 1);
    if (!strcmp(buf, "yesterday") || !strcmp(buf, "gestern"))
        return local_midnight(by, bm, bd - 1);
    if (!strcmp(buf, "\xc3\xbc" "bermorgen") || !strcmp(buf, "uebermorgen"))
        return local_midnight(by, bm, bd + 2);

    if ((buf[0] == '+' || buf[0] == '-') && isdigit((unsigned char)buf[1])) {
        char *end;
        long n = strtol(buf + 1, &end, 10);
        if (n > 100000) return -1;
        long mult = 1;
        if (*end == 'd' || *end == 't') end++;
        else if (*end == 'w') { mult = 7; end++; }
        if (*end) return -1;
        n *= mult;
        return local_midnight(by, bm, bd + (int)(buf[0] == '-' ? -n : n));
    }

    static const char *de_days[] = {"sonntag", "montag", "dienstag", "mittwoch",
                                    "donnerstag", "freitag", "samstag"};
    for (int i = 0; i < 7; i++) {
        size_t ln = strlen(wd_long[i]);
        int hit = 0;
        if (l >= 3 && l <= ln && strncasecmp(buf, wd_long[i], l) == 0) hit = 1;
        if (!strcmp(buf, de_days[i])) hit = 1;
        if (hit) {
            int diff = (i - b.tm_wday + 7) % 7;
            return local_midnight(by, bm, bd + diff);
        }
    }

    int y, m, d, n = 0;
    if (l == 8 && all_digits(buf)) {
        if (sscanf(buf, "%4d%2d%2d", &y, &m, &d) == 3) return mkdate(y, m, d);
        return -1;
    }
    if (sscanf(buf, "%d-%d-%d%n", &y, &m, &d, &n) == 3 && (size_t)n == l && y >= 1000)
        return mkdate(y, m, d);
    n = 0;
    if (sscanf(buf, "%d.%d.%d%n", &d, &m, &y, &n) == 3 && (size_t)n == l && buf[l - 1] != '.') {
        if (y < 100) y += 2000;
        return mkdate(y, m, d);
    }
    n = 0;
    if (sscanf(buf, "%d.%d%n", &d, &m, &n) == 2 &&
        ((size_t)n == l || ((size_t)n == l - 1 && buf[l - 1] == '.')))
        return mkdate(by, m, d);
    n = 0;
    if (sscanf(buf, "%d/%d/%d%n", &m, &d, &y, &n) == 3 && (size_t)n == l) {
        if (y < 100) y += 2000;
        return mkdate(y, m, d);
    }
    n = 0;
    if (sscanf(buf, "%d/%d%n", &m, &d, &n) == 2 && (size_t)n == l) return mkdate(by, m, d);
    return -1;
}

int cal_parse_time(const char *s)
{
    if (!s) return -1;
    char buf[32];
    while (isspace((unsigned char)*s)) s++;
    size_t l = 0;
    for (; *s && l < sizeof(buf) - 1; s++)
        if (!isspace((unsigned char)*s)) buf[l++] = (char)tolower((unsigned char)*s);
    if (*s) return -1;
    buf[l] = 0;
    if (l == 0) return -1;
    if (!strcmp(buf, "noon") || !strcmp(buf, "mittag")) return 12 * 3600;
    if (!strcmp(buf, "midnight")) return 0;

    int ampm = 0; /* 1 am, 2 pm */
    if (l >= 2 && (!strcmp(buf + l - 2, "am") || !strcmp(buf + l - 2, "pm"))) {
        ampm = buf[l - 2] == 'a' ? 1 : 2;
        buf[l -= 2] = 0;
    } else if (l >= 1 && (buf[l - 1] == 'a' || buf[l - 1] == 'p')) {
        ampm = buf[l - 1] == 'a' ? 1 : 2;
        buf[--l] = 0;
    } else if (l >= 1 && buf[l - 1] == 'h') {
        buf[--l] = 0;
    }
    if (l == 0) return -1;
    int h = -1, m = 0;
    char *sep = strpbrk(buf, ":.h");
    if (sep) {
        *sep = 0;
        if (!all_digits(buf) || strlen(buf) > 2 || !all_digits(sep + 1) || strlen(sep + 1) != 2)
            return -1;
        h = atoi(buf);
        m = atoi(sep + 1);
    } else {
        if (!all_digits(buf)) return -1;
        if (l <= 2) h = atoi(buf);
        else if (l <= 4) {
            int v = atoi(buf);
            h = v / 100;
            m = v % 100;
        } else return -1;
    }
    if (ampm) {
        if (h < 1 || h > 12) return -1;
        if (ampm == 1 && h == 12) h = 0;
        else if (ampm == 2 && h != 12) h += 12;
    }
    if (h < 0 || h > 23 || m < 0 || m > 59) return -1;
    return h * 3600 + m * 60;
}

int cal_parse_duration(const char *s)
{
    if (!s) return -1;
    char buf[32];
    size_t l = 0;
    for (; *s && l < sizeof(buf) - 1; s++)
        if (!isspace((unsigned char)*s)) buf[l++] = (char)tolower((unsigned char)*s);
    if (*s) return -1;
    buf[l] = 0;
    if (l == 0) return -1;
    if (all_digits(buf)) {
        long v = strtol(buf, NULL, 10);
        return v > 100000 ? -1 : (int)v * 60;
    }
    char *colon = strchr(buf, ':');
    if (colon) {
        *colon = 0;
        if (!all_digits(buf) || !all_digits(colon + 1) || strlen(colon + 1) != 2) return -1;
        int h = atoi(buf), m = atoi(colon + 1);
        if (h > 10000 || m > 59) return -1;
        return h * 3600 + m * 60;
    }
    long total = 0;
    const char *p = buf;
    char last = 0;
    while (*p) {
        if (!isdigit((unsigned char)*p)) return -1;
        char *end;
        long v = strtol(p, &end, 10);
        if (v > 100000) return -1;
        p = end;
        char u = *p;
        if (u == 0) {
            /* bare trailing number: minutes after hours ("1h30") */
            if (last != 'h') return -1;
            total += v * 60;
            break;
        }
        long mult;
        if (u == 'd' || u == 't') mult = DAY_SECS;
        else if (u == 'h') mult = 3600;
        else if (u == 'm') mult = 60;
        else if (u == 's') mult = 1;
        else return -1;
        p++;
        if (u == 'm' && !strncmp(p, "in", 2)) p += 2;
        total += v * mult;
        last = u;
        if (total > 365L * DAY_SECS) return -1;
    }
    return (int)total;
}
