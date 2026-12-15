/* crypto.h - OpenPGP (PGP/MIME, inline PGP) and S/MIME via GPGME
 *
 * Reading: crypto_process() decrypts multipart/encrypted and
 * application/pkcs7-mime messages and verifies multipart/signed (RFC 3156,
 * RFC 8551). Writing: crypto_body_filter() is a compose_t body filter that
 * signs and/or encrypts the finished MIME body.
 */
#ifndef HOOPOE_CRYPTO_H
#define HOOPOE_CRYPTO_H

#include "mime.h"
#include "util.h"

enum { CRYPTO_OPENPGP = 0, CRYPTO_SMIME };

/* status flags of a processed message */
#define CR_ENCRYPTED   0x01 /* message was encrypted */
#define CR_DECRYPTED   0x02 /* ... and decryption worked */
#define CR_SIGNED      0x04 /* message carries a signature */
#define CR_SIG_GOOD    0x08 /* valid signature from a trusted/known key */
#define CR_SIG_BAD     0x10 /* signature does not match */
#define CR_SIG_UNKNOWN 0x20 /* key missing / untrusted / expired */

typedef struct {
    unsigned flags;
    int proto;        /* CRYPTO_* of the outermost layer */
    char *status;     /* one or more human-readable lines ("\n" separated) */
} crypto_result;

int crypto_available(void);
const char *crypto_proto_name(int proto);

/* passphrase entry: "loopback" asks through this callback (hint describes
 * the key, bad is set when the previous attempt failed); returns malloc'd
 * passphrase or NULL to cancel. If not set, gpg-agent's pinentry is used. */
void crypto_set_passphrase_cb(char *(*cb)(const char *hint, int bad));

/* If m is encrypted or signed (at the top level), returns the inner message
 * to display (decrypted / signed content), else NULL. res is always
 * filled (flags 0 when nothing was done). */
mime_msg *crypto_process(mime_msg *m, crypto_result *res);

/* inline PGP in a text body: decrypts a -----BEGIN PGP MESSAGE----- block
 * or verifies clear-signed text. Returns new text or NULL if nothing was
 * done; flags/status are merged into res. When there is other text around
 * the block, the processed part is set off by marker lines, and an
 * encrypted block is only decrypted if decrypt_mixed is set (an attacker
 * could embed an intercepted block in a message of their own and have the
 * plaintext quoted back in the reply). */
char *crypto_inline(const char *text, crypto_result *res, int decrypt_mixed);

void crypto_result_free(crypto_result *r);

/* ---- composing ------------------------------------------------------- */
typedef struct {
    int sign, encrypt;
    int proto;          /* CRYPTO_* */
    char *signer;       /* key id / fingerprint / address for signing */
    strlist rcpts;      /* recipient addresses */
    char *self;         /* own address, also encrypted to (encrypt_to_self) */
} crypto_req;

/* compose_t.body_filter implementation; ud is a crypto_req* */
int crypto_body_filter(void *ud, const char *hdr, const char *body, char **nhdr,
                       char **nbody, char **err);
/* addresses among rcpts without a usable encryption key (NULL if all ok) */
char *crypto_missing_keys(const strlist *rcpts, int proto);

#endif
