#include "config.h"
/* caldav.c - minimal CalDAV client: calendar-query REPORT, PROPFIND
 * fallback and discovery, PUT and DELETE. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <curl/curl.h>
#include <libxml/parser.h>
#include <libxml/tree.h>

#include "caldav.h"
#include "util.h"

#define NS_DAV "DAV:"
#define NS_CAL "urn:ietf:params:xml:ns:caldav"

static const char PF_DISCOVER[] =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<D:propfind xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">\n"
    " <D:prop>\n"
    "  <D:resourcetype/>\n"
    "  <D:displayname/>\n"
    "  <D:current-user-principal/>\n"
    "  <C:calendar-home-set/>\n"
    "  <C:supported-calendar-component-set/>\n"
    " </D:prop>\n"
    "</D:propfind>\n";

static const char PF_LIST[] =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<D:propfind xmlns:D=\"DAV:\">\n"
    " <D:prop>\n"
    "  <D:resourcetype/>\n"
    "  <D:getetag/>\n"
    "  <D:getcontenttype/>\n"
    " </D:prop>\n"
    "</D:propfind>\n";

static strlist verified_urls; /* collection URLs known to be calendars */

static void dav_global_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    xmlInitParser();
    sl_init(&verified_urls);
}

/* ---- HTTP ---------------------------------------------------------------- */

typedef struct {
    CURL *h;
    calendar_t *cal;
    char errbuf[CURL_ERROR_SIZE];
} dav_ctx;

typedef struct {
    long status;
    strbuf body;
    char *etag;
} dav_resp;

static void resp_free(dav_resp *r)
{
    sb_free(&r->body);
    free(r->etag);
    r->etag = NULL;
}

static size_t write_cb(char *p, size_t sz, size_t n, void *ud)
{
    sb_addn((strbuf *)ud, p, sz * n);
    return sz * n;
}

static size_t header_cb(char *p, size_t sz, size_t n, void *ud)
{
    dav_resp *r = ud;
    size_t len = sz * n;
    if (len >= 5 && strncmp(p, "HTTP/", 5) == 0) {
        /* new response (redirect or auth round trip) */
        free(r->etag);
        r->etag = NULL;
    } else if (len > 5 && strncasecmp(p, "ETag:", 5) == 0) {
        char *v = xstrndup(p + 5, len - 5);
        str_trim(v);
        free(r->etag);
        r->etag = NULL;
        if (*v) r->etag = v;
        else free(v);
    }
    return len;
}

static int ctx_open(dav_ctx *c, calendar_t *cal, char **err)
{
    dav_global_init();
    memset(c, 0, sizeof(*c));
    c->cal = cal;
    if (str_empty(cal->url)) {
        *err = xasprintf("calendar %s: no CalDAV URL configured", cal->name ? cal->name : "?");
        return -1;
    }
    c->h = curl_easy_init();
    if (!c->h) {
        *err = xstrdup("curl_easy_init failed");
        return -1;
    }
    return 0;
}

static void ctx_close(dav_ctx *c)
{
    if (c->h) curl_easy_cleanup(c->h);
    c->h = NULL;
}

/* perform a request; returns 0 when an HTTP response was received (any
 * status, in r->status) or -1 on transport errors with *err set. */
static int dav_request(dav_ctx *c, const char *method, const char *url,
                       const char *depth, const char *ctype, const char *body,
                       const char *extra_hdr, dav_resp *r, char **err)
{
    calendar_t *cal = c->cal;
    struct curl_slist *hl = NULL;
    char *tmp;

    memset(r, 0, sizeof(*r));
    sb_init(&r->body);
    curl_easy_reset(c->h);

    if (depth) {
        tmp = xasprintf("Depth: %s", depth);
        hl = curl_slist_append(hl, tmp);
        free(tmp);
    }
    if (ctype) {
        tmp = xasprintf("Content-Type: %s", ctype);
        hl = curl_slist_append(hl, tmp);
        free(tmp);
    }
    if (extra_hdr) hl = curl_slist_append(hl, extra_hdr);
    hl = curl_slist_append(hl, "Expect:");

    CURL *h = c->h;
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "hoopoe/" PACKAGE_VERSION);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(h, CURLOPT_POSTREDIR, (long)CURL_REDIR_POST_ALL);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 300L);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, cal->verify ? 1L : 0L);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, cal->verify ? 2L : 0L);
    if (!str_empty(cal->ca_file)) {
        char *ca = expand_home(cal->ca_file);
        curl_easy_setopt(h, CURLOPT_CAINFO, ca); /* curl copies the string */
        free(ca);
    }
    if (!str_empty(cal->oauth_token)) {
        curl_easy_setopt(h, CURLOPT_HTTPAUTH, (long)CURLAUTH_BEARER);
        curl_easy_setopt(h, CURLOPT_XOAUTH2_BEARER, cal->oauth_token);
    } else if (!str_empty(cal->user)) {
        curl_easy_setopt(h, CURLOPT_HTTPAUTH, (long)CURLAUTH_ANY);
        curl_easy_setopt(h, CURLOPT_USERNAME, cal->user);
        curl_easy_setopt(h, CURLOPT_PASSWORD, cal->pass ? cal->pass : "");
    }
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, c->errbuf);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &r->body);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, r);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hl);
    if (strcmp(method, "GET") == 0)
        curl_easy_setopt(h, CURLOPT_HTTPGET, 1L);
    else
        curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
    if (body) {
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(body));
    }

    c->errbuf[0] = 0;
    CURLcode rc = curl_easy_perform(h);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, NULL);
    curl_slist_free_all(hl);
    if (rc != CURLE_OK) {
        *err = xasprintf("CalDAV %s %s: %s", method, url,
                         c->errbuf[0] ? c->errbuf : curl_easy_strerror(rc));
        resp_free(r);
        return -1;
    }
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &r->status);
    return 0;
}

static const char *status_text(long st)
{
    switch (st) {
    case 400: return "Bad Request";
    case 401: return "Unauthorized (check user/password)";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 412: return "Precondition Failed";
    case 415: return "Unsupported Media Type";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 507: return "Insufficient Storage";
    default: return "";
    }
}

static char *http_error(const char *method, const char *url, long st)
{
    const char *t = status_text(st);
    return xasprintf("CalDAV %s %s: HTTP %ld%s%s", method, url, st, *t ? " " : "", t);
}

/* ---- URLs ------------------------------------------------------------------ */

static char *resolve_url(const char *base, const char *href)
{
    if (str_empty(href)) return xstrdup(base);
    CURLU *u = curl_url();
    if (u) {
        char *out = NULL;
        if (curl_url_set(u, CURLUPART_URL, base, 0) == CURLUE_OK &&
            curl_url_set(u, CURLUPART_URL, href, 0) == CURLUE_OK &&
            curl_url_get(u, CURLUPART_URL, &out, 0) == CURLUE_OK && out) {
            char *r = xstrdup(out);
            curl_free(out);
            curl_url_cleanup(u);
            return r;
        }
        curl_url_cleanup(u);
    }
    /* manual fallback */
    if (str_istarts(href, "http://") || str_istarts(href, "https://")) return xstrdup(href);
    const char *p = strstr(base, "://");
    if (href[0] == '/') {
        if (!p) return xstrdup(href);
        const char *slash = strchr(p + 3, '/');
        size_t olen = slash ? (size_t)(slash - base) : strlen(base);
        return xasprintf("%.*s%s", (int)olen, base, href);
    }
    const char *last = strrchr(base, '/');
    if (last && (!p || last > p + 2))
        return xasprintf("%.*s%s", (int)(last - base + 1), base, href);
    return xasprintf("%s/%s", base, href);
}

/* path component of a URL (for hrefs), falls back to the URL */
static char *url_path(const char *url)
{
    CURLU *u = curl_url();
    char *res = NULL;
    if (u) {
        char *out = NULL;
        if (curl_url_set(u, CURLUPART_URL, url, 0) == CURLUE_OK &&
            curl_url_get(u, CURLUPART_PATH, &out, 0) == CURLUE_OK && out) {
            res = xstrdup(out);
            curl_free(out);
        }
        curl_url_cleanup(u);
    }
    return res ? res : xstrdup(url);
}

static int url_same(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    while (la > 0 && a[la - 1] == '/') la--;
    while (lb > 0 && b[lb - 1] == '/') lb--;
    return la == lb && strncmp(a, b, la) == 0;
}

static int ends_with_ci(const char *s, const char *suf)
{
    size_t ls = strlen(s), lf = strlen(suf);
    return ls >= lf && strcasecmp(s + ls - lf, suf) == 0;
}

/* ---- multistatus parsing --------------------------------------------------- */

typedef struct {
    char *href, *etag, *data, *ctype, *dispname, *principal, *home;
    int is_cal, is_coll;
    int vevent; /* -1 unknown, 0 no, 1 yes */
} dav_item;

static void items_free(dav_item *it, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        free(it[i].href);
        free(it[i].etag);
        free(it[i].data);
        free(it[i].ctype);
        free(it[i].dispname);
        free(it[i].principal);
        free(it[i].home);
    }
    free(it);
}

static int is_el(xmlNode *n, const char *ns, const char *name)
{
    return n && n->type == XML_ELEMENT_NODE && n->ns && n->ns->href &&
           strcmp((const char *)n->ns->href, ns) == 0 &&
           strcmp((const char *)n->name, name) == 0;
}

static char *node_text(xmlNode *n)
{
    xmlChar *c = xmlNodeGetContent(n);
    if (!c) return NULL;
    char *s = xstrdup((const char *)c);
    xmlFree(c);
    str_trim(s);
    return s;
}

static char *child_href(xmlNode *n)
{
    for (xmlNode *c = n->children; c; c = c->next)
        if (is_el(c, NS_DAV, "href")) return node_text(c);
    return NULL;
}

static int status_ok(xmlNode *st)
{
    char *t = node_text(st);
    int ok = 0;
    if (t) {
        const char *sp = strchr(t, ' ');
        ok = sp && sp[1] == '2';
        free(t);
    }
    return ok;
}

static void set_str(char **dst, char *s)
{
    free(*dst);
    *dst = s;
}

static void parse_prop(xmlNode *prop, dav_item *it)
{
    for (xmlNode *p = prop->children; p; p = p->next) {
        if (p->type != XML_ELEMENT_NODE) continue;
        if (is_el(p, NS_DAV, "getetag")) set_str(&it->etag, node_text(p));
        else if (is_el(p, NS_CAL, "calendar-data")) set_str(&it->data, node_text(p));
        else if (is_el(p, NS_DAV, "getcontenttype")) set_str(&it->ctype, node_text(p));
        else if (is_el(p, NS_DAV, "displayname")) set_str(&it->dispname, node_text(p));
        else if (is_el(p, NS_DAV, "current-user-principal")) set_str(&it->principal, child_href(p));
        else if (is_el(p, NS_CAL, "calendar-home-set")) set_str(&it->home, child_href(p));
        else if (is_el(p, NS_DAV, "resourcetype")) {
            for (xmlNode *r = p->children; r; r = r->next) {
                if (is_el(r, NS_DAV, "collection")) it->is_coll = 1;
                if (is_el(r, NS_CAL, "calendar")) it->is_cal = 1;
            }
        } else if (is_el(p, NS_CAL, "supported-calendar-component-set")) {
            int any = 0, ev = 0;
            for (xmlNode *r = p->children; r; r = r->next) {
                if (!is_el(r, NS_CAL, "comp")) continue;
                any = 1;
                xmlChar *nm = xmlGetProp(r, (const xmlChar *)"name");
                if (nm) {
                    if (strcasecmp((const char *)nm, "VEVENT") == 0) ev = 1;
                    xmlFree(nm);
                }
            }
            if (any) it->vevent = ev;
        }
    }
}

static int parse_multistatus(const char *body, size_t len, dav_item **out, size_t *nout)
{
    *out = NULL;
    *nout = 0;
    if (!body || len == 0 || len > 0x7fffffff) return -1;
    xmlDoc *doc = xmlReadMemory(body, (int)len, "multistatus.xml", NULL,
                                XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING |
                                XML_PARSE_NOCDATA | XML_PARSE_HUGE);
    if (!doc) return -1;
    xmlNode *root = xmlDocGetRootElement(doc);
    if (!is_el(root, NS_DAV, "multistatus")) {
        xmlFreeDoc(doc);
        return -1;
    }
    dav_item *v = NULL;
    size_t n = 0, cap = 0;
    for (xmlNode *r = root->children; r; r = r->next) {
        if (!is_el(r, NS_DAV, "response")) continue;
        dav_item it;
        memset(&it, 0, sizeof(it));
        it.vevent = -1;
        int bad = 0;
        for (xmlNode *c = r->children; c; c = c->next) {
            if (is_el(c, NS_DAV, "href") && !it.href) it.href = node_text(c);
            else if (is_el(c, NS_DAV, "status") && !status_ok(c)) bad = 1;
            else if (is_el(c, NS_DAV, "propstat")) {
                xmlNode *st = NULL, *prop = NULL;
                for (xmlNode *d = c->children; d; d = d->next) {
                    if (is_el(d, NS_DAV, "status")) st = d;
                    else if (is_el(d, NS_DAV, "prop")) prop = d;
                }
                if (prop && (!st || status_ok(st))) parse_prop(prop, &it);
            }
        }
        if (bad || str_empty(it.href)) {
            free(it.href); free(it.etag); free(it.data); free(it.ctype);
            free(it.dispname); free(it.principal); free(it.home);
            continue;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            v = xrealloc(v, cap * sizeof(*v));
        }
        v[n++] = it;
    }
    xmlFreeDoc(doc);
    *out = v;
    *nout = n;
    return 0;
}

/* PROPFIND; *st receives the status, items are parsed when it is 207 */
static int propfind(dav_ctx *c, const char *url, const char *depth, const char *body,
                    dav_item **items, size_t *n, long *st, char **err)
{
    dav_resp r;
    *items = NULL;
    *n = 0;
    if (dav_request(c, "PROPFIND", url, depth, "application/xml; charset=utf-8",
                    body, NULL, &r, err) < 0)
        return -1;
    *st = r.status;
    if (r.status == 207 && parse_multistatus(r.body.s, r.body.len, items, n) < 0) {
        logmsg("caldav: unparsable PROPFIND response from %s", url);
        *st = 0;
    }
    resp_free(&r);
    return 0;
}

/* ---- discovery ---------------------------------------------------------- */

static char *find_principal_prop(dav_ctx *c, const char *url, int want_home, char **err)
{
    dav_item *it;
    size_t n;
    long st = 0;
    char *res = NULL;
    if (propfind(c, url, "0", PF_DISCOVER, &it, &n, &st, err) < 0) return NULL;
    for (size_t i = 0; i < n && !res; i++) {
        const char *h = want_home ? it[i].home : it[i].principal;
        if (!str_empty(h)) res = resolve_url(url, h);
    }
    items_free(it, n);
    return res;
}

/* make sure cal->url points to a calendar collection, discovering it from
 * a server / principal / home URL when necessary. */
static int ensure_collection(dav_ctx *c, char **err)
{
    calendar_t *cal = c->cal;
    for (size_t i = 0; i < verified_urls.n; i++)
        if (strcmp(verified_urls.v[i], cal->url) == 0) return 0;

    dav_item *it;
    size_t n;
    long st = 0;
    if (propfind(c, cal->url, "0", PF_DISCOVER, &it, &n, &st, err) < 0) return -1;
    if (st == 401) {
        items_free(it, n);
        *err = http_error("PROPFIND", cal->url, st);
        return -1;
    }
    char *principal = NULL, *home = NULL;
    for (size_t i = 0; i < n; i++) {
        if (it[i].is_cal) {
            items_free(it, n);
            sl_push(&verified_urls, cal->url);
            return 0;
        }
        if (!home && !str_empty(it[i].home)) home = resolve_url(cal->url, it[i].home);
        if (!principal && !str_empty(it[i].principal))
            principal = resolve_url(cal->url, it[i].principal);
    }
    items_free(it, n);

    char *e2 = NULL;
    if (!home && !principal) {
        char *wk = resolve_url(cal->url, "/.well-known/caldav");
        principal = find_principal_prop(c, wk, 0, &e2);
        free(e2);
        e2 = NULL;
        free(wk);
    }
    if (!home && principal) {
        home = find_principal_prop(c, principal, 1, &e2);
        free(e2);
        e2 = NULL;
    }
    free(principal);
    if (!home) {
        /* nothing discovered: use the URL as is (the REPORT will tell);
         * don't repeat discovery on every load */
        if (st == 207) sl_push(&verified_urls, cal->url);
        return 0;
    }

    if (propfind(c, home, "1", PF_DISCOVER, &it, &n, &st, err) < 0) {
        free(home);
        return -1;
    }
    if (st != 207) {
        *err = http_error("PROPFIND", home, st);
        items_free(it, n);
        free(home);
        return -1;
    }
    ssize_t pick = -1;
    for (size_t i = 0; i < n; i++) {
        if (!it[i].is_cal || it[i].vevent == 0) continue;
        if (pick < 0) pick = (ssize_t)i;
        if (!str_empty(cal->name) && str_ieq(it[i].dispname, cal->name)) {
            pick = (ssize_t)i;
            break;
        }
    }
    if (pick < 0) {
        *err = xasprintf("CalDAV: no calendar collection with events found under %s", home);
        items_free(it, n);
        free(home);
        return -1;
    }
    char *full = resolve_url(home, it[pick].href);
    logmsg("caldav: %s resolved to calendar collection %s", cal->url, full);
    str_replace(&cal->url, full);
    sl_push(&verified_urls, full);
    free(full);
    items_free(it, n);
    free(home);
    return 0;
}

/* ---- public API ------------------------------------------------------------ */

static void objs_push(caldav_obj **v, size_t *n, size_t *cap, char *href, char *etag, char *data)
{
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 32;
        *v = xrealloc(*v, *cap * sizeof(**v));
    }
    (*v)[*n].href = href;
    (*v)[*n].etag = etag;
    (*v)[*n].data = data;
    (*n)++;
}

void caldav_objs_free(caldav_obj *objs, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        free(objs[i].href);
        free(objs[i].etag);
        free(objs[i].data);
    }
    free(objs);
}

static void fmt_utc(char *buf, size_t sz, time_t t)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(buf, sz, "%Y%m%dT%H%M%SZ", &tm);
}

/* fallback: PROPFIND Depth 1 + GET of every calendar object */
static int fetch_by_get(dav_ctx *c, caldav_obj **objs, size_t *nobj, char **err)
{
    const char *url = c->cal->url;
    dav_item *it;
    size_t n, cap = 0;
    long st = 0;
    if (propfind(c, url, "1", PF_LIST, &it, &n, &st, err) < 0) return -1;
    if (st != 207) {
        *err = http_error("PROPFIND", url, st);
        items_free(it, n);
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (it[i].is_coll) continue;
        char *full = resolve_url(url, it[i].href);
        if (url_same(full, url) ||
            !(ends_with_ci(it[i].href, ".ics") ||
              (it[i].ctype && str_istarts(it[i].ctype, "text/calendar")))) {
            free(full);
            continue;
        }
        dav_resp r;
        char *e = NULL;
        if (dav_request(c, "GET", full, NULL, NULL, NULL, NULL, &r, &e) < 0) {
            logmsg("caldav: %s", e);
            free(e);
            free(full);
            continue;
        }
        if (r.status == 200 && r.body.len > 0) {
            char *etag = r.etag ? xstrdup(r.etag) : xstrdup(it[i].etag);
            objs_push(objs, nobj, &cap, xstrdup(it[i].href), etag, sb_steal(&r.body));
        } else {
            logmsg("caldav: GET %s: HTTP %ld", full, r.status);
        }
        resp_free(&r);
        free(full);
    }
    items_free(it, n);
    return 0;
}

int caldav_fetch(calendar_t *cal, time_t from, time_t to,
                 caldav_obj **objs, size_t *n, char **err)
{
    dav_ctx c;
    *objs = NULL;
    *n = 0;
    if (ctx_open(&c, cal, err) < 0) return -1;
    if (ensure_collection(&c, err) < 0) {
        ctx_close(&c);
        return -1;
    }

    strbuf q;
    sb_init(&q);
    sb_add(&q, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
               "<C:calendar-query xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">\n"
               " <D:prop><D:getetag/><C:calendar-data/></D:prop>\n"
               " <C:filter>\n"
               "  <C:comp-filter name=\"VCALENDAR\">\n");
    if (to > from) {
        char a[32], b[32];
        fmt_utc(a, sizeof(a), from);
        fmt_utc(b, sizeof(b), to);
        sb_printf(&q, "   <C:comp-filter name=\"VEVENT\">\n"
                      "    <C:time-range start=\"%s\" end=\"%s\"/>\n"
                      "   </C:comp-filter>\n", a, b);
    } else {
        sb_add(&q, "   <C:comp-filter name=\"VEVENT\"/>\n");
    }
    sb_add(&q, "  </C:comp-filter>\n </C:filter>\n</C:calendar-query>\n");

    dav_resp r;
    int rc = dav_request(&c, "REPORT", cal->url, "1", "application/xml; charset=utf-8",
                         q.s, NULL, &r, err);
    sb_free(&q);
    if (rc < 0) {
        ctx_close(&c);
        return -1;
    }
    if (r.status == 207) {
        dav_item *it;
        size_t ni, cap = 0;
        if (parse_multistatus(r.body.s, r.body.len, &it, &ni) < 0) {
            *err = xasprintf("CalDAV REPORT %s: invalid multistatus response", cal->url);
            resp_free(&r);
            ctx_close(&c);
            return -1;
        }
        for (size_t i = 0; i < ni; i++) {
            if (str_empty(it[i].data)) continue;
            objs_push(objs, n, &cap, it[i].href, it[i].etag, it[i].data);
            it[i].href = it[i].etag = it[i].data = NULL;
        }
        items_free(it, ni);
        resp_free(&r);
        ctx_close(&c);
        return 0;
    }
    if (r.status == 401 || r.status == 403 || r.status < 400) {
        *err = http_error("REPORT", cal->url, r.status);
        resp_free(&r);
        ctx_close(&c);
        return -1;
    }
    logmsg("caldav: REPORT %s failed with HTTP %ld, falling back to PROPFIND/GET",
           cal->url, r.status);
    resp_free(&r);
    rc = fetch_by_get(&c, objs, n, err);
    ctx_close(&c);
    return rc;
}

int caldav_put(calendar_t *cal, const char *href, const char *name,
               const char *etag, const char *ics,
               char **out_href, char **out_etag, char **err)
{
    dav_ctx c;
    *out_href = NULL;
    *out_etag = NULL;
    if (ctx_open(&c, cal, err) < 0) return -1;
    char *url, *newhref;
    if (!href) {
        if (ensure_collection(&c, err) < 0) {
            ctx_close(&c);
            return -1;
        }
        size_t l = strlen(cal->url);
        url = xasprintf("%s%s%s.ics", cal->url, (l && cal->url[l - 1] == '/') ? "" : "/", name);
        newhref = url_path(url);
    } else {
        url = resolve_url(cal->url, href);
        newhref = xstrdup(href);
    }
    char *hdr = NULL;
    if (!str_empty(etag)) hdr = xasprintf("If-Match: %s", etag);
    else if (!href) hdr = xstrdup("If-None-Match: *");

    dav_resp r;
    int rc = dav_request(&c, "PUT", url, NULL, "text/calendar; charset=utf-8", ics, hdr, &r, err);
    free(hdr);
    if (rc == 0) {
        if (r.status >= 200 && r.status < 300) {
            *out_href = newhref;
            newhref = NULL;
            if (r.etag && strncmp(r.etag, "W/", 2) != 0) *out_etag = xstrdup(r.etag);
        } else if (r.status == 412) {
            *err = xasprintf("CalDAV conflict: %s was changed on the server (or already "
                             "exists); reload the calendar and try again", url);
            rc = -2;
        } else {
            *err = http_error("PUT", url, r.status);
            rc = -1;
        }
        resp_free(&r);
    }
    free(newhref);
    free(url);
    ctx_close(&c);
    return rc;
}

int caldav_delete(calendar_t *cal, const char *href, const char *etag, char **err)
{
    dav_ctx c;
    if (str_empty(href)) {
        *err = xstrdup("CalDAV DELETE: event has no href");
        return -1;
    }
    if (ctx_open(&c, cal, err) < 0) return -1;
    char *url = resolve_url(cal->url, href);
    char *hdr = str_empty(etag) ? NULL : xasprintf("If-Match: %s", etag);
    dav_resp r;
    int rc = dav_request(&c, "DELETE", url, NULL, NULL, NULL, hdr, &r, err);
    free(hdr);
    if (rc == 0) {
        if ((r.status >= 200 && r.status < 300) || r.status == 404 || r.status == 410) {
            rc = 0;
        } else if (r.status == 412) {
            *err = xasprintf("CalDAV conflict: %s was changed on the server; reload the "
                             "calendar and try again", url);
            rc = -2;
        } else {
            *err = http_error("DELETE", url, r.status);
            rc = -1;
        }
        resp_free(&r);
    }
    free(url);
    ctx_close(&c);
    return rc;
}
