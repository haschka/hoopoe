/* caldav.h - minimal CalDAV client (RFC 4791) on libcurl + libxml2.
 * Internal to cal.c. */
#ifndef HOOPOE_CALDAV_H
#define HOOPOE_CALDAV_H

#include <stddef.h>
#include <time.h>
#include "cal.h"

typedef struct {
    char *href;  /* as returned by the server (usually an absolute path) */
    char *etag;  /* or NULL */
    char *data;  /* calendar object (VCALENDAR text) */
} caldav_obj;

/* fetch calendar objects with VEVENTs overlapping [from, to) (no range
 * filter when to <= from). Performs collection discovery on first use and
 * may replace cal->url with the resolved calendar collection URL.
 * Returns 0 or -1 with *err set. */
int caldav_fetch(calendar_t *cal, time_t from, time_t to,
                 caldav_obj **objs, size_t *n, char **err);
void caldav_objs_free(caldav_obj *objs, size_t n);

/* PUT a calendar object. href NULL creates <collection>/<name>.ics with
 * If-None-Match: *, otherwise the existing resource is replaced (If-Match
 * etag when etag is non-NULL). *out_href receives the resource href,
 * *out_etag the new ETag (NULL when the server did not send one).
 * Returns 0, -1 on error, -2 on a precondition (ETag) conflict. */
int caldav_put(calendar_t *cal, const char *href, const char *name,
               const char *etag, const char *ics,
               char **out_href, char **out_etag, char **err);

/* DELETE a resource (If-Match etag when non-NULL). A 404 counts as
 * success. Returns 0, -1 on error, -2 on conflict. */
int caldav_delete(calendar_t *cal, const char *href, const char *etag, char **err);

#endif
