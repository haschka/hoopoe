/* net.c - TCP connections with optional TLS (OpenSSL) */
#include "config.h"
#include "net.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#define NET_BUFSZ 16384

struct net_conn {
    int fd;
    int timeout_s;
    SSL_CTX *ctx;
    SSL *ssl;
    char *tlsinfo;
    char buf[NET_BUFSZ];
    size_t rpos, rlen;
};

static void set_err(char **err, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void set_err(char **err, const char *fmt, ...)
{
    if (!err) return;
    va_list ap;
    va_start(ap, fmt);
    char *m = xvasprintf(fmt, ap);
    va_end(ap);
    free(*err);
    *err = m;
}

static long elapsed_ms(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (long)(t1.tv_sec - t0->tv_sec) * 1000 + (t1.tv_nsec - t0->tv_nsec) / 1000000;
}

/* non-blocking connect with timeout; returns 0 or an errno value */
static int connect_timeout(int fd, const struct sockaddr *sa, socklen_t salen, int timeout_ms)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return errno;
    int r = connect(fd, sa, salen);
    if (r < 0 && errno != EINPROGRESS && errno != EINTR) return errno;
    if (r < 0) {
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (;;) {
            long left = timeout_ms - elapsed_ms(&t0);
            if (left <= 0) return ETIMEDOUT;
            struct pollfd pfd = {.fd = fd, .events = POLLOUT};
            int pr = poll(&pfd, 1, (int)left);
            if (pr < 0) {
                if (errno == EINTR) continue;
                return errno;
            }
            if (pr == 0) return ETIMEDOUT;
            int soerr = 0;
            socklen_t sl = sizeof(soerr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0) return errno;
            if (soerr) return soerr;
            break;
        }
    }
    if (fcntl(fd, F_SETFL, fl) < 0) return errno;
    return 0;
}

net_conn *net_connect(const char *host, int port, int timeout_s, char **err)
{
    if (timeout_s <= 0) timeout_s = 60;
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_ADDRCONFIG;
    int gr = getaddrinfo(host, portstr, &hints, &res);
    if (gr == EAI_BADFLAGS || (gr != 0 && gr != EAI_SYSTEM && gr != EAI_NONAME &&
                               gr != EAI_AGAIN && gr != EAI_FAIL)) {
        hints.ai_flags = 0;
        gr = getaddrinfo(host, portstr, &hints, &res);
    }
    if (gr != 0) {
        set_err(err, "cannot resolve %s: %s", host,
                gr == EAI_SYSTEM ? strerror(errno) : gai_strerror(gr));
        return NULL;
    }
    int fd = -1, lasterr = 0;
    char addrbuf[INET6_ADDRSTRLEN] = "";
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            lasterr = errno;
            continue;
        }
        int e = connect_timeout(fd, ai->ai_addr, ai->ai_addrlen, timeout_s * 1000);
        if (e == 0) break;
        lasterr = e;
        if (ai->ai_family == AF_INET)
            inet_ntop(AF_INET, &((struct sockaddr_in *)ai->ai_addr)->sin_addr, addrbuf,
                      sizeof(addrbuf));
        else if (ai->ai_family == AF_INET6)
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)ai->ai_addr)->sin6_addr, addrbuf,
                      sizeof(addrbuf));
        logmsg("net: connect to %s [%s]:%d failed: %s", host, addrbuf, port, strerror(e));
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        set_err(err, "cannot connect to %s:%d: %s", host, port,
                lasterr ? strerror(lasterr) : "no usable address");
        return NULL;
    }
    struct timeval tv = {.tv_sec = timeout_s, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#if defined(TCP_KEEPIDLE) && defined(TCP_KEEPINTVL) && defined(TCP_KEEPCNT)
    /* notice a silently dropped connection (NAT timeout, suspend, network
     * change) within ~2 minutes rather than the system default of hours:
     * an IMAP IDLE connection otherwise looks alive while nothing arrives */
    int kidle = 60, kintvl = 15, kcnt = 4;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &kidle, sizeof(kidle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &kintvl, sizeof(kintvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &kcnt, sizeof(kcnt));
#endif
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    net_conn *c = xcalloc(1, sizeof(*c));
    c->fd = fd;
    c->timeout_s = timeout_s;
    logmsg("net: connected to %s:%d", host, port);
    return c;
}

/* collect the OpenSSL error queue into one string */
static char *ssl_errors(void)
{
    strbuf b;
    sb_init(&b);
    unsigned long e;
    char tmp[256];
    while ((e = ERR_get_error()) != 0) {
        ERR_error_string_n(e, tmp, sizeof(tmp));
        if (b.len) sb_add(&b, "; ");
        sb_add(&b, tmp);
    }
    if (!b.len) sb_add(&b, "unknown TLS error");
    return sb_steal(&b);
}

static int is_ip_literal(const char *host)
{
    unsigned char tmp[sizeof(struct in6_addr)];
    return inet_pton(AF_INET, host, tmp) == 1 || inet_pton(AF_INET6, host, tmp) == 1;
}

int net_start_tls(net_conn *c, const char *host, const tls_opts *o, char **err)
{
    tls_opts defo = {NULL, NULL, NULL, 1};
    if (!o) o = &defo;
    if (c->ssl) return 0;
    /* drop anything buffered before the handshake (STARTTLS injection) */
    c->rpos = c->rlen = 0;
    ERR_clear_error();

    c->ctx = SSL_CTX_new(TLS_client_method());
    if (!c->ctx) goto ssl_fail;
    SSL_CTX_set_min_proto_version(c->ctx, TLS1_2_VERSION);
    SSL_CTX_set_mode(c->ctx, SSL_MODE_AUTO_RETRY);
    if (o->verify) {
        SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, NULL);
        if (!str_empty(o->ca_file)) {
            if (SSL_CTX_load_verify_locations(c->ctx, o->ca_file, NULL) != 1) {
                char *e = ssl_errors();
                set_err(err, "cannot load CA file %s: %s", o->ca_file, e);
                free(e);
                return -1;
            }
        } else if (SSL_CTX_set_default_verify_paths(c->ctx) != 1) {
            goto ssl_fail;
        }
    } else {
        SSL_CTX_set_verify(c->ctx, SSL_VERIFY_NONE, NULL);
    }
    if (!str_empty(o->cert_file)) {
        const char *key = str_empty(o->key_file) ? o->cert_file : o->key_file;
        if (SSL_CTX_use_certificate_chain_file(c->ctx, o->cert_file) != 1) {
            char *e = ssl_errors();
            set_err(err, "cannot load client certificate %s: %s", o->cert_file, e);
            free(e);
            return -1;
        }
        if (SSL_CTX_use_PrivateKey_file(c->ctx, key, SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_check_private_key(c->ctx) != 1) {
            char *e = ssl_errors();
            set_err(err, "cannot load client key %s: %s", key, e);
            free(e);
            return -1;
        }
    }

    c->ssl = SSL_new(c->ctx);
    if (!c->ssl) goto ssl_fail;
    if (SSL_set_fd(c->ssl, c->fd) != 1) goto ssl_fail;
    if (host && *host) {
        if (!is_ip_literal(host)) SSL_set_tlsext_host_name(c->ssl, host);
        if (o->verify) {
            SSL_set_hostflags(c->ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
            if (SSL_set1_host(c->ssl, host) != 1) goto ssl_fail;
        }
    }
    int r;
    while ((r = SSL_connect(c->ssl)) != 1) {
        int se = SSL_get_error(c->ssl, r);
        if ((se == SSL_ERROR_WANT_READ || se == SSL_ERROR_WANT_WRITE) && errno == EINTR) continue;
        long vr = SSL_get_verify_result(c->ssl);
        if (o->verify && vr != X509_V_OK) {
            ERR_clear_error();
            set_err(err, "TLS certificate verification failed for %s: %s", host ? host : "?",
                    X509_verify_cert_error_string(vr));
        } else if (se == SSL_ERROR_SYSCALL && ERR_peek_error() == 0) {
            set_err(err, "TLS handshake with %s failed: %s", host ? host : "?",
                    errno == EAGAIN || errno == EWOULDBLOCK ? "timeout"
                    : errno ? strerror(errno) : "connection closed by peer");
        } else {
            char *e = ssl_errors();
            set_err(err, "TLS handshake with %s failed: %s", host ? host : "?", e);
            free(e);
        }
        SSL_free(c->ssl);
        c->ssl = NULL;
        SSL_CTX_free(c->ctx);
        c->ctx = NULL;
        return -1;
    }
    free(c->tlsinfo);
    c->tlsinfo = xasprintf("%s %s", SSL_get_version(c->ssl), SSL_get_cipher_name(c->ssl));
    logmsg("net: TLS established with %s: %s%s", host ? host : "?", c->tlsinfo,
           o->verify ? "" : " (certificate NOT verified)");
    return 0;

ssl_fail : {
    char *e = ssl_errors();
    set_err(err, "TLS setup failed: %s", e);
    free(e);
    if (c->ssl) SSL_free(c->ssl);
    c->ssl = NULL;
    if (c->ctx) SSL_CTX_free(c->ctx);
    c->ctx = NULL;
    return -1;
}
}

int net_is_tls(net_conn *c) { return c && c->ssl != NULL; }

const char *net_tls_info(net_conn *c) { return c && c->ssl ? c->tlsinfo : NULL; }

int net_write(net_conn *c, const void *buf, size_t len)
{
    if (!c || c->fd < 0) return -1;
    const char *p = buf;
    while (len > 0) {
        if (c->ssl) {
            size_t chunk = len > (1u << 30) ? (1u << 30) : len;
            int r = SSL_write(c->ssl, p, (int)chunk);
            if (r <= 0) {
                int se = SSL_get_error(c->ssl, r);
                if ((se == SSL_ERROR_WANT_WRITE || se == SSL_ERROR_WANT_READ) && errno == EINTR)
                    continue;
                ERR_clear_error();
                logmsg("net: TLS write failed (%d)", se);
                return -1;
            }
            p += r;
            len -= (size_t)r;
        } else {
            ssize_t r = send(c->fd, p, len, MSG_NOSIGNAL);
            if (r < 0) {
                if (errno == EINTR) continue;
                logmsg("net: write failed: %s", strerror(errno));
                return -1;
            }
            p += r;
            len -= (size_t)r;
        }
    }
    return 0;
}

int net_puts(net_conn *c, const char *s) { return net_write(c, s, strlen(s)); }

/* refill the internal buffer; returns bytes read, 0 on EOF, -1 on error */
static int fill(net_conn *c)
{
    if (c->fd < 0) return -1;
    c->rpos = c->rlen = 0;
    for (;;) {
        if (c->ssl) {
            int r = SSL_read(c->ssl, c->buf, sizeof(c->buf));
            if (r > 0) {
                c->rlen = (size_t)r;
                return r;
            }
            int se = SSL_get_error(c->ssl, r);
            if (se == SSL_ERROR_ZERO_RETURN) return 0;
            if ((se == SSL_ERROR_WANT_READ || se == SSL_ERROR_WANT_WRITE) && errno == EINTR)
                continue;
            if (se == SSL_ERROR_SYSCALL && ERR_peek_error() == 0 && errno == 0) {
                return 0; /* unexpected EOF */
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                logmsg("net: read timeout");
            else
                logmsg("net: TLS read failed (%d)", se);
            ERR_clear_error();
            return -1;
        } else {
            ssize_t r = recv(c->fd, c->buf, sizeof(c->buf), 0);
            if (r > 0) {
                c->rlen = (size_t)r;
                return (int)r;
            }
            if (r == 0) return 0;
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                logmsg("net: read timeout");
            else
                logmsg("net: read failed: %s", strerror(errno));
            return -1;
        }
    }
}

/* read what has arrived without waiting, appending to the buffer;
 * 1 if something was read, 0 if nothing is there yet, -1 on error/EOF */
static int fill_nowait(net_conn *c)
{
    if (c->rpos > 0) { /* make room at the end */
        memmove(c->buf, c->buf + c->rpos, c->rlen - c->rpos);
        c->rlen -= c->rpos;
        c->rpos = 0;
    }
    size_t room = sizeof(c->buf) - c->rlen;
    if (!room) return 0;
    if (c->ssl) {
        int fl = fcntl(c->fd, F_GETFL);
        if (fl < 0) return -1;
        fcntl(c->fd, F_SETFL, fl | O_NONBLOCK);
        errno = 0;
        int r = SSL_read(c->ssl, c->buf + c->rlen, (int)room);
        int se = r > 0 ? SSL_ERROR_NONE : SSL_get_error(c->ssl, r);
        int e = errno;
        fcntl(c->fd, F_SETFL, fl);
        if (r > 0) {
            c->rlen += (size_t)r;
            return 1;
        }
        /* no complete application data yet (or only a TLS record such as
         * a session ticket): not an error */
        if (se == SSL_ERROR_WANT_READ || se == SSL_ERROR_WANT_WRITE) {
            ERR_clear_error();
            return 0;
        }
        if (se == SSL_ERROR_SYSCALL && (e == EAGAIN || e == EWOULDBLOCK || e == EINTR)) {
            ERR_clear_error();
            return 0;
        }
        ERR_clear_error();
        return -1;
    }
    ssize_t r = recv(c->fd, c->buf + c->rlen, room, MSG_DONTWAIT);
    if (r > 0) {
        c->rlen += (size_t)r;
        return 1;
    }
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    return -1;
}

int net_line_ready(net_conn *c)
{
    if (!c || c->fd < 0) return -1;
    for (;;) {
        if (c->rpos < c->rlen && memchr(c->buf + c->rpos, '\n', c->rlen - c->rpos)) return 1;
        /* a line longer than the buffer: data is flowing, a blocking read
         * will not stall */
        if (c->rpos == 0 && c->rlen == sizeof(c->buf)) return 1;
        int readable = c->ssl && SSL_pending(c->ssl) > 0;
        if (!readable) {
            struct pollfd pfd = {.fd = c->fd, .events = POLLIN};
            int pr = poll(&pfd, 1, 0);
            if (pr < 0) return errno == EINTR ? 0 : -1;
            if (pr == 0) return 0;
            if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
        }
        int r = fill_nowait(c);
        if (r < 0) return -1;
        if (r == 0) return 0;
    }
}

char *net_readline(net_conn *c, size_t *len)
{
    if (!c) return NULL;
    strbuf b;
    sb_init(&b);
    for (;;) {
        if (c->rpos >= c->rlen) {
            errno = 0;
            int r = fill(c);
            if (r <= 0) {
                if (r == 0) logmsg("net: connection closed by peer");
                sb_free(&b);
                return NULL;
            }
        }
        char *start = c->buf + c->rpos;
        size_t avail = c->rlen - c->rpos;
        char *nl = memchr(start, '\n', avail);
        if (nl) {
            sb_addn(&b, start, (size_t)(nl - start));
            c->rpos += (size_t)(nl - start) + 1;
            break;
        }
        sb_addn(&b, start, avail);
        c->rpos = c->rlen;
    }
    if (b.len && b.s[b.len - 1] == '\r') b.s[--b.len] = 0;
    if (len) *len = b.len;
    return sb_steal(&b);
}

int net_read_exact(net_conn *c, char *buf, size_t n)
{
    if (!c) return -1;
    while (n > 0) {
        if (c->rpos < c->rlen) {
            size_t k = c->rlen - c->rpos;
            if (k > n) k = n;
            memcpy(buf, c->buf + c->rpos, k);
            c->rpos += k;
            buf += k;
            n -= k;
            continue;
        }
        errno = 0;
        int r = fill(c);
        if (r <= 0) {
            if (r == 0) logmsg("net: connection closed by peer");
            return -1;
        }
    }
    return 0;
}

int net_wait_readable(net_conn *c, int timeout_ms)
{
    if (!c || c->fd < 0) return -1;
    if (c->rpos < c->rlen) return 1;
    if (c->ssl && SSL_pending(c->ssl) > 0) return 1;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        long left = timeout_ms < 0 ? -1 : timeout_ms - elapsed_ms(&t0);
        if (timeout_ms >= 0 && left < 0) left = 0;
        struct pollfd pfd = {.fd = c->fd, .events = POLLIN};
        int r = poll(&pfd, 1, (int)left);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return 0;
        if (pfd.revents & (POLLIN | POLLHUP)) return 1;
        if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
        return 1;
    }
}

void net_close(net_conn *c)
{
    if (!c) return;
    if (c->ssl) {
        /* best effort close_notify; do not wait for the peer's */
        SSL_set_quiet_shutdown(c->ssl, 0);
        if (c->fd >= 0) {
            struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
            setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            SSL_shutdown(c->ssl);
        }
        SSL_free(c->ssl);
        ERR_clear_error();
    }
    if (c->ctx) SSL_CTX_free(c->ctx);
    if (c->fd >= 0) close(c->fd);
    free(c->tlsinfo);
    free(c);
}
