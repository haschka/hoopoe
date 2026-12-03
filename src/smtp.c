/* smtp.c - message submission via libcurl (SMTP, SMTPS, STARTTLS) */
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <curl/curl.h>

#include "mime.h"
#include "smtp.h"
#include "util.h"

typedef struct {
    const char *data;
    size_t len, off;
} upload_ctx;

static size_t read_cb(char *buf, size_t size, size_t nmemb, void *ud)
{
    upload_ctx *u = ud;
    size_t room = size * nmemb;
    size_t left = u->len - u->off;
    size_t n = left < room ? left : room;
    if (n) {
        memcpy(buf, u->data + u->off, n);
        u->off += n;
    }
    return n;
}

static void curl_init_once(void)
{
    static int done;
    if (!done) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        done = 1;
    }
}

/* "Name <a@b>" / "a@b" -> "<a@b>" (bare address in angle brackets) */
static char *envelope_addr(const char *s)
{
    mail_addr *a = NULL;
    size_t n = addr_parse(s, &a);
    char *r;
    if (n && !str_empty(a[0].email)) {
        r = xasprintf("<%s>", a[0].email);
    } else {
        char *t = xstrdup(s ? s : "");
        str_trim(t);
        r = xasprintf("<%s>", t);
        free(t);
    }
    addr_free(a, n);
    return r;
}

static const char *login_option(const char *auth)
{
    static const struct { const char *name, *opt; } map[] = {
        {"plain", "AUTH=PLAIN"},           {"login", "AUTH=LOGIN"},
        {"cram-md5", "AUTH=CRAM-MD5"},     {"xoauth2", "AUTH=XOAUTH2"},
        {"oauthbearer", "AUTH=OAUTHBEARER"}, {"external", "AUTH=EXTERNAL"},
        {"digest-md5", "AUTH=DIGEST-MD5"}, {"ntlm", "AUTH=NTLM"},
        {"gssapi", "AUTH=GSSAPI"},
    };
    if (str_empty(auth) || str_ieq(auth, "auto")) return NULL;
    for (size_t i = 0; i < ARRAY_LEN(map); i++)
        if (str_ieq(auth, map[i].name)) return map[i].opt;
    return NULL;
}

int smtp_send(const smtp_params *p, const char *from_addr, const strlist *rcpts,
              const char *msg, size_t len, char **err)
{
    if (err) *err = NULL;
    if (!p || str_empty(p->host)) {
        if (err) *err = xstrdup("SMTP: no server configured");
        return -1;
    }
    if (!rcpts || rcpts->n == 0) {
        if (err) *err = xstrdup("SMTP: no recipients");
        return -1;
    }
    curl_init_once();
    CURL *c = curl_easy_init();
    if (!c) {
        if (err) *err = xstrdup("SMTP: curl initialisation failed");
        return -1;
    }

    int port = p->port > 0 ? p->port : (p->tls == TLS_IMPLICIT ? 465 : 587);
    const char *host = p->host;
    int v6 = strchr(host, ':') && host[0] != '[';
    char *url = xasprintf("%s://%s%s%s:%d", p->tls == TLS_IMPLICIT ? "smtps" : "smtp",
                          v6 ? "[" : "", host, v6 ? "]" : "", port);
    char errbuf[CURL_ERROR_SIZE];
    errbuf[0] = 0;
    int timeout = p->timeout > 0 ? p->timeout : 60;

    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, (long)timeout);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, (long)timeout);

    if (p->tls == TLS_STARTTLS)
        curl_easy_setopt(c, CURLOPT_USE_SSL, (long)CURLUSESSL_ALL);
    else if (p->tls == TLS_NONE)
        curl_easy_setopt(c, CURLOPT_USE_SSL, (long)CURLUSESSL_NONE);
    if (p->tls != TLS_NONE) {
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, p->tlso.verify ? 1L : 0L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, p->tlso.verify ? 2L : 0L);
        if (!str_empty(p->tlso.ca_file)) curl_easy_setopt(c, CURLOPT_CAINFO, p->tlso.ca_file);
        if (!str_empty(p->tlso.cert_file)) {
            curl_easy_setopt(c, CURLOPT_SSLCERT, p->tlso.cert_file);
            curl_easy_setopt(c, CURLOPT_SSLCERTTYPE, "PEM");
        }
        if (!str_empty(p->tlso.key_file)) {
            curl_easy_setopt(c, CURLOPT_SSLKEY, p->tlso.key_file);
            curl_easy_setopt(c, CURLOPT_SSLKEYTYPE, "PEM");
        }
    }

    /* authentication */
    const char *lo = login_option(p->auth);
    if (str_ieq(p->auth, "none")) {
        /* unauthenticated submission (trusted relay) */
    } else if (!str_empty(p->user)) {
        curl_easy_setopt(c, CURLOPT_USERNAME, p->user);
        if (!str_empty(p->oauth_token)) {
            curl_easy_setopt(c, CURLOPT_XOAUTH2_BEARER, p->oauth_token);
        } else if (p->pass) {
            curl_easy_setopt(c, CURLOPT_PASSWORD, p->pass);
        }
        if (lo) curl_easy_setopt(c, CURLOPT_LOGIN_OPTIONS, lo);
        curl_easy_setopt(c, CURLOPT_SASL_IR, 1L);
    } else if (!str_empty(p->oauth_token)) {
        curl_easy_setopt(c, CURLOPT_XOAUTH2_BEARER, p->oauth_token);
        if (lo) curl_easy_setopt(c, CURLOPT_LOGIN_OPTIONS, lo);
    } else if (lo && str_ieq(p->auth, "external")) {
        curl_easy_setopt(c, CURLOPT_LOGIN_OPTIONS, lo);
    }

    /* envelope */
    char *mfrom = envelope_addr(from_addr);
    curl_easy_setopt(c, CURLOPT_MAIL_FROM, mfrom);
    struct curl_slist *rl = NULL;
    for (size_t i = 0; i < rcpts->n; i++) {
        if (str_empty(rcpts->v[i])) continue;
        mail_addr *a = NULL;
        size_t n = addr_parse(rcpts->v[i], &a);
        if (n == 0) {
            char *r = envelope_addr(rcpts->v[i]);
            rl = curl_slist_append(rl, r);
            free(r);
        }
        for (size_t k = 0; k < n; k++) {
            if (str_empty(a[k].email)) continue;
            char *r = xasprintf("<%s>", a[k].email);
            rl = curl_slist_append(rl, r);
            free(r);
        }
        addr_free(a, n);
    }
    curl_easy_setopt(c, CURLOPT_MAIL_RCPT, rl);

    upload_ctx up = {msg ? msg : "", msg ? len : 0, 0};
    curl_easy_setopt(c, CURLOPT_READFUNCTION, read_cb);
    curl_easy_setopt(c, CURLOPT_READDATA, &up);
    curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, (curl_off_t)up.len);

    CURLcode rc = curl_easy_perform(c);
    int ret = 0;
    if (rc != CURLE_OK) {
        long code = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        const char *msgtxt = errbuf[0] ? errbuf : curl_easy_strerror(rc);
        if (err) {
            if (code > 0)
                *err = xasprintf("SMTP %s:%d: %s (server response %ld)", host, port, msgtxt, code);
            else
                *err = xasprintf("SMTP %s:%d: %s", host, port, msgtxt);
        }
        logmsg("smtp: send failed: %s (curl %d, response %ld)", msgtxt, (int)rc, code);
        ret = -1;
    } else {
        logmsg("smtp: message (%zu bytes) sent via %s", up.len, url);
    }

    curl_slist_free_all(rl);
    free(mfrom);
    free(url);
    curl_easy_cleanup(c);
    return ret;
}
