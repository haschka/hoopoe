/* net.h - TCP connections with optional TLS (OpenSSL) */
#ifndef HOOPOE_NET_H
#define HOOPOE_NET_H

#include <stddef.h>

typedef enum { TLS_NONE = 0, TLS_STARTTLS, TLS_IMPLICIT } tls_mode;

typedef struct {
    const char *ca_file;   /* NULL: system default trust store */
    const char *cert_file; /* optional client certificate (PEM) */
    const char *key_file;  /* optional client key (PEM) */
    int verify;            /* verify peer certificate + hostname */
} tls_opts;

typedef struct net_conn net_conn;

/* connect via TCP (IPv4/IPv6). timeout_s applies to connect and I/O. */
net_conn *net_connect(const char *host, int port, int timeout_s, char **err);
/* upgrade an existing connection to TLS (used for implicit TLS too) */
int net_start_tls(net_conn *c, const char *host, const tls_opts *o, char **err);
int net_is_tls(net_conn *c);
const char *net_tls_info(net_conn *c); /* e.g. "TLSv1.3 TLS_AES_256_GCM_SHA384" */

int net_write(net_conn *c, const void *buf, size_t len);
int net_puts(net_conn *c, const char *s);
/* read a line, stripping CRLF; returns malloc'd string or NULL on error/EOF.
 * *len receives the length (lines may contain NUL bytes in theory). */
char *net_readline(net_conn *c, size_t *len);
int net_read_exact(net_conn *c, char *buf, size_t n);
/* 1 if data is available within timeout_ms, 0 on timeout, -1 on error */
int net_wait_readable(net_conn *c, int timeout_ms);
/* without blocking: 1 if a complete line can be read, 0 if not yet, -1 if
 * the connection failed. Reads what has arrived into the buffer. */
int net_line_ready(net_conn *c);
void net_close(net_conn *c);

#endif
