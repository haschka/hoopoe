/* cal.h - calendars: iCalendar (libical), local vdir storage, CalDAV,
 * and iTIP (RFC 5546) meeting invitations. */
#ifndef HOOPOE_CAL_H
#define HOOPOE_CAL_H

#include <stddef.h>
#include <time.h>

enum { PS_NEEDS_ACTION = 0, PS_ACCEPTED, PS_DECLINED, PS_TENTATIVE, PS_DELEGATED,
       PS_UNKNOWN };

typedef struct {
    char *email; /* without "mailto:" */
    char *name;  /* CN or NULL */
    int partstat; /* PS_* */
    int rsvp;
} cal_attendee;

typedef struct cal_event {
    char *uid;
    char *summary;
    char *location;
    char *description;
    time_t start, end;  /* absolute times; for all-day events local midnight */
    int allday;
    char *organizer;    /* email, NULL if none */
    char *organizer_name;
    cal_attendee *att;
    size_t natt;
    int sequence;
    char *status;       /* "CONFIRMED", "TENTATIVE", "CANCELLED" or NULL */
    char *rrule;        /* RRULE text if recurring, else NULL */
    char *join_url;     /* online meeting link (Teams, Meet, Zoom...), or NULL */
    char *comment;      /* note of a reply (COMMENT, Google's X-RESPONSE-COMMENT) */
    /* storage */
    int cal;            /* index into calstore.cals */
    char *href;         /* CalDAV href (absolute path) or local file path */
    char *etag;         /* CalDAV ETag or NULL */
    char *ics;          /* full VCALENDAR text as stored */
    /* RECURRENCE-ID overrides of a recurring event, parsed from the same
     * VCALENDAR (owned, freed by cal_event_free; storage fields copied) */
    struct cal_event **ovr;
    size_t novr;
} cal_event;

typedef struct {
    time_t start, end;  /* this occurrence */
    cal_event *ev;
} cal_instance;

enum { CAL_LOCAL = 0, CAL_CALDAV, CAL_FILE /* one .ics file holding all events */ };

typedef struct {
    char *name;
    int type;          /* CAL_* */
    char *path;        /* local: directory of .ics files (vdir); file: the .ics file */
    char *url;         /* caldav: calendar collection URL */
    char *user, *pass;
    char *oauth_token; /* bearer token, optional */
    int verify;        /* TLS verification for caldav */
    char *ca_file;
    int is_default;    /* new events and accepted invites go here */
    int readonly;
    int color;         /* terminal colour index 0-15, -1 default */
    cal_event **ev;
    size_t nev;
    char *error;       /* last load error or NULL */
} calendar_t;

typedef struct {
    calendar_t *cals;
    size_t ncals;
    time_t loaded_from, loaded_to; /* range of the last load */
} calstore;

/* (re)load events of one calendar overlapping [from, to). Local calendars
 * ignore the range. Returns 0 or -1 with *err set. */
int cal_load(calstore *cs, size_t idx, time_t from, time_t to, char **err);
/* load all calendars; returns number of failures, errors in cals[i].error */
int cal_load_all(calstore *cs, time_t from, time_t to);
void cal_store_free(calstore *cs);
calendar_t *cal_default(calstore *cs);

/* expanded occurrences overlapping [from, to), sorted by start time.
 * Recurring events (RRULE/RDATE/EXDATE) are expanded. */
size_t cal_instances(calstore *cs, time_t from, time_t to, cal_instance **out);

/* store an event (VCALENDAR text without METHOD) in calendar idx. If an
 * event with the same UID exists in that calendar it is replaced. The
 * in-memory event list is updated. */
int cal_put(calstore *cs, size_t idx, const char *ics, char **err);
int cal_delete(calstore *cs, cal_event *ev, char **err);
cal_event *cal_find_uid(calstore *cs, const char *uid);
/* like cal_find_uid, but when the event is not among the loaded ones the
 * CalDAV calendars are queried around [start, end] (an invitation may lie
 * outside the loaded range); a match is added to its calendar's events */
cal_event *cal_lookup_uid(calstore *cs, const char *uid, time_t start, time_t end);

/* parse the first VEVENT of a VCALENDAR text; NULL on failure */
cal_event *cal_event_parse(const char *ics);
void cal_event_free(cal_event *e);

/* create a new event as VCALENDAR text. If method is non-NULL (e.g.
 * "REQUEST") it is added and attendees receive RSVP=TRUE. A fresh UID
 * is generated when ev->uid is NULL. organizer may be NULL. */
char *cal_build(const cal_event *ev, const char *method);

/* ---- iTIP ------------------------------------------------------------ */
enum { ITIP_NONE = 0, ITIP_PUBLISH, ITIP_REQUEST, ITIP_REPLY, ITIP_CANCEL,
       ITIP_COUNTER, ITIP_REFRESH, ITIP_OTHER };

int itip_method(const char *ics);              /* ITIP_* */
const char *partstat_name(int ps);             /* "ACCEPTED" ... */
const char *partstat_label(int ps);            /* "Accepted" ... */
/* my participation status in an event, PS_UNKNOWN if not an attendee.
 * me is a list of my addresses (NULL terminated). */
int cal_my_partstat(const cal_event *e, char *const *me);

/* reply to a REQUEST: METHOD:REPLY calendar with only my ATTENDEE */
char *itip_reply(const char *request_ics, const char *my_email, int partstat);
/* copy of the request suitable for storage: METHOD removed, my PARTSTAT
 * set (attendee matched against my_email) */
char *itip_for_storage(const char *request_ics, const char *my_email, int partstat);
/* organizer side: apply a REPLY to the stored event; returns new ics */
char *itip_apply_reply(const char *stored_ics, const char *reply_ics);
/* METHOD:CANCEL for an event we organise */
char *itip_cancel(const char *stored_ics);

/* human readable multi-line description of an event */
char *cal_event_describe(const cal_event *e);
/* the same without the description */
char *cal_event_describe_brief(const cal_event *e);

/* parse dates for the UI: "2026-12-24", "24.12.2026", "12/24", "+3", "today",
 * "tomorrow", "mon".."sun" relative to base; returns local midnight or -1 */
time_t cal_parse_date(const char *s, time_t base);
/* "14:30", "1430", "9" -> seconds after midnight, -1 on error */
int cal_parse_time(const char *s);
/* "90", "1h", "1h30", "45m" -> seconds, -1 on error */
int cal_parse_duration(const char *s);

#endif
