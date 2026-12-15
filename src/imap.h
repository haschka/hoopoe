/* imap.h - IMAP4rev1 client (RFC 3501) with TLS, STARTTLS and SASL
 *
 * All functions are blocking. Functions returning int return 0 on
 * success and -1 on failure; imap_error() then describes the failure.
 * The client transparently reconnects (and re-selects the current
 * folder) once if the connection was dropped by the server.
 */
#ifndef HOOPOE_IMAP_H
#define HOOPOE_IMAP_H

#include <stddef.h>
#include <time.h>
#include "net.h"

/* message flags */
#define MF_SEEN     0x01
#define MF_ANSWERED 0x02
#define MF_FLAGGED  0x04
#define MF_DELETED  0x08
#define MF_DRAFT    0x10
#define MF_FORWARDED 0x20 /* $Forwarded keyword */

/* special-use folders (RFC 6154) */
enum { FOLDER_NORMAL = 0, FOLDER_INBOX, FOLDER_SENT, FOLDER_DRAFTS, FOLDER_TRASH,
       FOLDER_JUNK, FOLDER_ARCHIVE };

typedef struct {
    char *name;    /* raw (modified UTF-7) mailbox name used on the wire */
    char *display; /* UTF-8 decoded name */
    char delim;    /* hierarchy delimiter, 0 if none */
    int noselect;
    int special;   /* FOLDER_* */
    int unseen;    /* -1 if unknown */
    int total;     /* -1 if unknown */
} imap_folder;

typedef struct {
    unsigned uid;
    unsigned flags;     /* MF_* */
    time_t date;        /* Date: header, falls back to INTERNALDATE */
    size_t size;        /* RFC822.SIZE */
    char *from;         /* decoded UTF-8 full From header */
    char *from_name;    /* display name, or address if no name */
    char *to;           /* decoded */
    char *cc;           /* decoded */
    char *subject;      /* decoded */
    char *message_id;
    char *in_reply_to;
    char *references;
    char *content_type; /* lowercase type/subtype of the top-level part */
    int has_attach;     /* has real attachments (from BODYSTRUCTURE) */
    int has_cal;        /* contains calendar data (an invitation) */
} imap_msg;

typedef enum { IMAP_AUTH_AUTO = 0, IMAP_AUTH_PLAIN, IMAP_AUTH_LOGIN, IMAP_AUTH_CRAM_MD5,
               IMAP_AUTH_SCRAM_SHA1, IMAP_AUTH_SCRAM_SHA256, IMAP_AUTH_XOAUTH2,
               IMAP_AUTH_OAUTHBEARER, IMAP_AUTH_EXTERNAL } imap_auth;

typedef struct {
    char *host;
    int port;          /* 0: 993 for implicit TLS, 143 otherwise */
    tls_mode tls;
    tls_opts tlso;
    char *user;
    char *pass;        /* password (or NULL) */
    char *oauth_token; /* bearer token for XOAUTH2/OAUTHBEARER (or NULL) */
    imap_auth auth;
    int timeout;       /* seconds, 0: 60 */
} imap_params;

typedef struct imap imap_t;

/* connect and authenticate; the params are copied. On failure returns
 * NULL and sets *err (malloc'd). */
imap_t *imap_open(const imap_params *p, char **err);
void imap_close(imap_t *im);
const char *imap_error(imap_t *im);
int imap_has_cap(imap_t *im, const char *cap);
const char *imap_tls_info(imap_t *im);

/* LIST "" "*" plus special-use detection; does not fill unseen/total */
int imap_list(imap_t *im, imap_folder **out, size_t *n);
/* STATUS (MESSAGES UNSEEN) */
int imap_status(imap_t *im, imap_folder *f);
void imap_folders_free(imap_folder *f, size_t n);

/* SELECT (or EXAMINE if readonly). name is the raw wire name. */
int imap_select(imap_t *im, const char *name, int readonly, unsigned *exists);
const char *imap_selected(imap_t *im); /* raw name or NULL */
/* 1 if name is the selected folder and it was opened read-write (SELECT) */
int imap_selected_rw(imap_t *im, const char *name);
/* return and clear the pending change flag (see imap_noop) without a
 * round trip, e.g. right after loading a folder from scratch */
int imap_take_changed(imap_t *im);

/* UID FETCH <uidset> (UID FLAGS INTERNALDATE RFC822.SIZE
 *   BODY.PEEK[HEADER.FIELDS (...)]) for the selected folder.
 * uidset e.g. "1:*". Results are appended in server order. */
int imap_fetch_headers(imap_t *im, const char *uidset, imap_msg **out, size_t *n);
/* called by imap_fetch_headers for each message received (done counts from
 * 1 per fetch); fn NULL switches it off */
typedef void (*imap_progress_fn)(void *ud, size_t done);
void imap_set_progress(imap_t *im, imap_progress_fn fn, void *ud);
/* fetch the full raw message (BODY.PEEK[]); does not set \Seen */
int imap_fetch_message(imap_t *im, unsigned uid, char **raw, size_t *len);
/* refresh flags: calls cb for each (uid, flags) pair */
int imap_fetch_flags(imap_t *im, const char *uidset,
                     void (*cb)(unsigned uid, unsigned flags, void *ud), void *ud);
void imap_msg_free(imap_msg *m); /* frees members, not m itself */
void imap_msgs_free(imap_msg *m, size_t n);

/* UID STORE <uidset> +FLAGS/-FLAGS (...) */
int imap_store_flags(imap_t *im, const char *uidset, unsigned flags, int add);
int imap_copy(imap_t *im, const char *uidset, const char *dest);
/* UID MOVE if supported, else COPY + \Deleted + UID EXPUNGE/EXPUNGE */
int imap_move(imap_t *im, const char *uidset, const char *dest);
int imap_expunge(imap_t *im);
int imap_append(imap_t *im, const char *folder, const char *msg, size_t len,
                unsigned flags);
int imap_create(imap_t *im, const char *folder);
/* UID SEARCH CHARSET UTF-8 <criteria>; criteria is raw IMAP syntax, use
 * imap_quote() to quote user strings */
int imap_search(imap_t *im, const char *criteria, unsigned **uids, size_t *n);
/* NOOP. *changed is set to 1 if EXISTS/EXPUNGE/FETCH updates arrived */
int imap_noop(imap_t *im, int *changed);

/* IDLE (RFC 2177) on the selected folder. While idling, any other imap_*
 * call first ends the IDLE automatically (DONE). imap_idle_poll() reads
 * pending notifications without blocking; *changed is set when new or
 * expunged messages or flag changes were announced (call imap_noop() to
 * consume the change flag). The server may end IDLE on its own, so check
 * imap_idling(); RFC 2177 asks clients to re-issue IDLE every 29 minutes. */
int imap_idle_start(imap_t *im);
int imap_idle_poll(imap_t *im, int *changed);
int imap_idle_done(imap_t *im);
int imap_idling(imap_t *im);
time_t imap_idle_since(imap_t *im);

/* quote a string as an IMAP quoted string (or literal8-safe form) */
char *imap_quote(const char *s);
char *imap_utf7_decode(const char *s);
char *imap_utf7_encode(const char *s);
/* build a compact uid set "1:3,7" from a sorted or unsorted list */
char *imap_uidset(const unsigned *uids, size_t n);

#endif
