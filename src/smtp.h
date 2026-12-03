/* smtp.h - message submission via libcurl (SMTP, SMTPS, STARTTLS) */
#ifndef HOOPOE_SMTP_H
#define HOOPOE_SMTP_H

#include <stddef.h>
#include "net.h"
#include "util.h"

typedef struct {
    char *host;
    int port;          /* 0: 465 for implicit TLS, 587 otherwise */
    tls_mode tls;
    tls_opts tlso;
    char *user;        /* NULL: no authentication */
    char *pass;
    char *oauth_token; /* bearer token: XOAUTH2/OAUTHBEARER */
    char *auth;        /* NULL/"auto", "plain", "login", "cram-md5",
                          "xoauth2", "oauthbearer", "external" */
    int timeout;       /* seconds, 0: 60 */
} smtp_params;

/* send msg (CRLF RFC 5322 message) to the envelope recipients */
int smtp_send(const smtp_params *p, const char *from_addr, const strlist *rcpts,
              const char *msg, size_t len, char **err);

#endif
