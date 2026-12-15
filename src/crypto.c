/* crypto.c - OpenPGP and S/MIME via GPGME */
#include "config.h"
#include "crypto.h"

#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>

static char *(*pass_cb)(const char *hint, int bad);

void crypto_set_passphrase_cb(char *(*cb)(const char *hint, int bad))
{
    pass_cb = cb;
}

const char *crypto_proto_name(int proto)
{
    return proto == CRYPTO_SMIME ? "S/MIME" : "OpenPGP";
}

void crypto_result_free(crypto_result *r)
{
    if (!r) return;
    free(r->status);
    memset(r, 0, sizeof(*r));
}

static void status_add(crypto_result *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void status_add(crypto_result *r, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *line = xvasprintf(fmt, ap);
    va_end(ap);
    /* one status per line, styled by its first character: a key's user ID
     * with a newline in it must not be able to add a forged "+ Good" line */
    for (char *p = line; *p; p++)
        if ((unsigned char)*p < 32 || *p == 127) *p = ' ';
    char *n = r->status ? xasprintf("%s\n%s", r->status, line) : xstrdup(line);
    free(r->status);
    free(line);
    r->status = n;
}

#ifndef HAVE_GPGME

int crypto_available(void) { return 0; }

mime_msg *crypto_process(mime_msg *m, crypto_result *res)
{
    memset(res, 0, sizeof(*res));
    const char *t = m && m->root ? m->root->type : NULL;
    if (t && (!strcmp(t, "multipart/encrypted") || strstr(t, "pkcs7-mime"))) {
        res->flags = CR_ENCRYPTED;
        status_add(res, "! Encrypted message — hoopoe was built without GPGME");
    }
    return NULL;
}

char *crypto_inline(const char *text, crypto_result *res, int decrypt_mixed)
{
    (void)text;
    (void)res;
    (void)decrypt_mixed;
    return NULL;
}

int crypto_body_filter(void *ud, const char *hdr, const char *body, char **nhdr, char **nbody,
                       char **err)
{
    (void)ud; (void)hdr; (void)body; (void)nhdr; (void)nbody;
    *err = xstrdup("hoopoe was built without GPGME: cannot sign or encrypt");
    return -1;
}

char *crypto_missing_keys(const strlist *rcpts, int proto)
{
    (void)rcpts;
    (void)proto;
    return xstrdup("(no GPGME support)");
}

#else /* HAVE_GPGME */

#include <gpgme.h>

static int inited;
static int have_proto[2];

int crypto_available(void)
{
    if (!inited) {
        inited = 1;
        if (!gpgme_check_version(NULL)) return 0;
        gpgme_set_locale(NULL, LC_CTYPE, setlocale(LC_CTYPE, NULL));
        have_proto[CRYPTO_OPENPGP] = gpgme_engine_check_version(GPGME_PROTOCOL_OpenPGP) == 0;
        have_proto[CRYPTO_SMIME] = gpgme_engine_check_version(GPGME_PROTOCOL_CMS) == 0;
    }
    return have_proto[0] || have_proto[1];
}

static gpgme_error_t passphrase_cb(void *hook, const char *uid_hint, const char *info,
                                   int prev_bad, int fd)
{
    (void)hook;
    (void)info;
    char *pw = pass_cb ? pass_cb(uid_hint ? uid_hint : "secret key", prev_bad) : NULL;
    if (!pw) return gpg_error(GPG_ERR_CANCELED);
    gpgme_io_writen(fd, pw, strlen(pw));
    gpgme_io_writen(fd, "\n", 1);
    memset(pw, 0, strlen(pw));
    free(pw);
    return 0;
}

static gpgme_ctx_t new_ctx(int proto, int armor)
{
    if (!crypto_available() || !have_proto[proto]) return NULL;
    gpgme_ctx_t ctx;
    if (gpgme_new(&ctx)) return NULL;
    gpgme_set_protocol(ctx, proto == CRYPTO_SMIME ? GPGME_PROTOCOL_CMS : GPGME_PROTOCOL_OpenPGP);
    gpgme_set_armor(ctx, armor);
    gpgme_set_textmode(ctx, 0);
    /* gpgsm does not implement loopback pinentry: S/MIME passphrases are
     * always asked by gpg-agent's pinentry */
    if (pass_cb && proto == CRYPTO_OPENPGP) {
        gpgme_set_pinentry_mode(ctx, GPGME_PINENTRY_MODE_LOOPBACK);
        gpgme_set_passphrase_cb(ctx, passphrase_cb, NULL);
    }
    return ctx;
}

static char *data_take(gpgme_data_t d, size_t *len)
{
    size_t n = 0;
    char *mem = gpgme_data_release_and_get_mem(d, &n);
    char *r = xmalloc(n + 1);
    if (mem && n) memcpy(r, mem, n);
    r[n] = 0;
    if (mem) gpgme_free(mem);
    if (len) *len = n;
    return r;
}

/* "Name <email>" of the key with fingerprint fpr, or NULL */
static char *key_label(gpgme_ctx_t ctx, const char *fpr)
{
    if (!fpr) return NULL;
    gpgme_key_t key = NULL;
    if (gpgme_get_key(ctx, fpr, &key, 0) || !key) return NULL;
    char *r = NULL;
    /* S/MIME: the name is the CN of the subject DN in the first uid */
    char *cn = NULL;
    if (key->protocol == GPGME_PROTOCOL_CMS && key->uids && key->uids->uid) {
        const char *p = strstr(key->uids->uid, "CN=");
        if (p) {
            p += 3;
            size_t n = 0;
            while (p[n] && p[n] != ',' && p[n] != '/') n++;
            cn = xstrndup(p, n);
        }
    }
    for (gpgme_user_id_t u = key->uids; u && !r; u = u->next) {
        if (cn && !str_empty(u->email)) {
            const char *em = u->email;
            size_t el = strlen(em);
            r = (em[0] == '<' && el > 2) ? xasprintf("%s %s", cn, em) : xasprintf("%s <%s>", cn, em);
            break;
        }
        if (!str_empty(u->name) && !str_empty(u->email))
            r = xasprintf("%s <%s>", u->name, u->email);
        else if (!str_empty(u->email))
            r = xstrdup(u->email);
    }
    if (!r && key->uids && key->uids->uid) r = xstrdup(key->uids->uid);
    free(cn);
    gpgme_key_unref(key);
    return r;
}

static void summarize_verify(gpgme_ctx_t ctx, int proto, crypto_result *res)
{
    gpgme_verify_result_t vr = gpgme_op_verify_result(ctx);
    if (!vr || !vr->signatures) return;
    for (gpgme_signature_t s = vr->signatures; s; s = s->next) {
        res->flags |= CR_SIGNED;
        char *who = key_label(ctx, s->fpr);
        const char *fpr = s->fpr ? s->fpr : "?";
        size_t fl = strlen(fpr);
        const char *shortid = fl > 16 ? fpr + fl - 16 : fpr;
        gpg_err_code_t code = gpg_err_code(s->status);
        if (code == GPG_ERR_CERT_REVOKED || (s->summary & GPGME_SIGSUM_KEY_REVOKED)) {
            res->flags |= CR_SIG_BAD;
            status_add(res, "! %s signature by a REVOKED key%s%s", crypto_proto_name(proto),
                       who ? " claiming to be " : "", who ? who : "");
        } else if (code == GPG_ERR_BAD_SIGNATURE) {
            res->flags |= CR_SIG_BAD;
            status_add(res, "! BAD %s signature%s%s — the message was altered", crypto_proto_name(proto),
                       who ? " claiming to be from " : "", who ? who : "");
        } else if (code == GPG_ERR_NO_PUBKEY) {
            res->flags |= CR_SIG_UNKNOWN;
            status_add(res, "? %s signature by unknown key %s (import the key to verify)",
                       crypto_proto_name(proto), shortid);
        } else if (code == GPG_ERR_NO_ERROR && (s->summary & GPGME_SIGSUM_VALID)) {
            res->flags |= CR_SIG_GOOD;
            status_add(res, "+ Good %s signature from %s", crypto_proto_name(proto),
                       who ? who : shortid);
        } else if (code == GPG_ERR_NO_ERROR || code == GPG_ERR_KEY_EXPIRED ||
                   code == GPG_ERR_SIG_EXPIRED) {
            res->flags |= CR_SIG_GOOD | CR_SIG_UNKNOWN;
            const char *why = code == GPG_ERR_KEY_EXPIRED ? "key expired"
                              : code == GPG_ERR_SIG_EXPIRED ? "signature expired"
                              : (s->summary & GPGME_SIGSUM_CRL_MISSING) ? "no CRL available"
                              : "key not certified as trusted";
            status_add(res, "~ Correct %s signature from %s (%s)", crypto_proto_name(proto),
                       who ? who : shortid, why);
        } else {
            res->flags |= CR_SIG_UNKNOWN;
            status_add(res, "? %s signature could not be checked: %s", crypto_proto_name(proto),
                       gpgme_strerror(s->status));
        }
        free(who);
    }
}

/* ---- reading --------------------------------------------------------- */

/* content of the first part of a multipart body, exactly as transmitted */
static char *first_part_raw(const mime_part *p, size_t *len)
{
    if (!p->boundary || !p->body) return NULL;
    const char *s = p->body;
    size_t n = p->body_len;
    char *delim = xasprintf("--%s", p->boundary);
    size_t dl = strlen(delim);
    const char *start = NULL, *end = NULL;
    for (size_t i = 0; i + dl <= n; i++) {
        if ((i == 0 || s[i - 1] == '\n') && memcmp(s + i, delim, dl) == 0) {
            if (!start) {
                const char *nl = memchr(s + i, '\n', n - i);
                if (!nl) break;
                start = nl + 1;
                i = (size_t)(start - s) - 1;
            } else {
                end = s + i;
                /* the CRLF before the delimiter belongs to it */
                if (end > start && end[-1] == '\n') end--;
                if (end > start && end[-1] == '\r') end--;
                break;
            }
        }
    }
    free(delim);
    if (!start || !end || end < start) return NULL;
    /* canonicalise to CRLF line endings */
    strbuf b;
    sb_init(&b);
    for (const char *q = start; q < end; q++) {
        if (*q == '\n' && (q == start || q[-1] != '\r')) sb_addc(&b, '\r');
        sb_addc(&b, *q);
    }
    *len = b.len;
    return sb_steal(&b);
}

static const mime_part *child_of_type(const mime_part *p, const char *needle)
{
    for (size_t i = 0; i < p->nchild; i++)
        if (p->child[i]->type && strstr(p->child[i]->type, needle)) return p->child[i];
    return p->nchild > 1 ? p->child[1] : NULL;
}

static mime_msg *process_part(mime_part *p, crypto_result *res, int depth);

static mime_msg *parse_inner(const char *plain, size_t len, crypto_result *res, int depth)
{
    mime_msg *inner = mime_parse(plain, len);
    if (!inner) return NULL;
    mime_msg *deeper = depth < 3 ? process_part(inner->root, res, depth + 1) : NULL;
    if (deeper) {
        mime_free(inner);
        return deeper;
    }
    return inner;
}

static mime_msg *process_part(mime_part *p, crypto_result *res, int depth)
{
    if (!p || !p->type) return NULL;
    const char *ct = mime_part_header(p, "Content-Type");
    char *protocol = ct ? mime_param(ct, "protocol") : NULL;
    mime_msg *out = NULL;

    if (!strcmp(p->type, "multipart/encrypted")) {
        res->flags |= CR_ENCRYPTED;
        if (!depth) res->proto = CRYPTO_OPENPGP;
        const mime_part *cp = child_of_type(p, "octet-stream");
        gpgme_ctx_t ctx = cp ? new_ctx(CRYPTO_OPENPGP, 0) : NULL;
        if (!ctx) {
            status_add(res, "! Encrypted (OpenPGP) — GnuPG is not available");
        } else {
            size_t clen;
            unsigned char *cipher = mime_part_decode(cp, &clen);
            gpgme_data_t in, plain;
            gpgme_data_new_from_mem(&in, (const char *)cipher, clen, 0);
            gpgme_data_new(&plain);
            gpgme_error_t e = gpgme_op_decrypt_verify(ctx, in, plain);
            gpgme_data_release(in);
            free(cipher);
            size_t pl;
            char *pt = data_take(plain, &pl);
            if (e) {
                status_add(res, "! Encrypted (OpenPGP) — cannot decrypt: %s", gpgme_strerror(e));
            } else {
                res->flags |= CR_DECRYPTED;
                status_add(res, "* Encrypted (OpenPGP) — decrypted");
                summarize_verify(ctx, CRYPTO_OPENPGP, res);
                out = parse_inner(pt, pl, res, depth);
            }
            free(pt);
            gpgme_release(ctx);
        }
    } else if (strstr(p->type, "pkcs7-mime") ||
               (!strcmp(p->type, "application/octet-stream") && p->filename &&
                (str_istr(p->filename, ".p7m")))) {
        char *stype = ct ? mime_param(ct, "smime-type") : NULL;
        int opaque_signed = stype && str_ieq(stype, "signed-data");
        if (!depth) res->proto = CRYPTO_SMIME;
        gpgme_ctx_t ctx = new_ctx(CRYPTO_SMIME, 0);
        size_t dlen;
        unsigned char *der = mime_part_decode(p, &dlen);
        if (!ctx) {
            res->flags |= opaque_signed ? CR_SIGNED : CR_ENCRYPTED;
            status_add(res, "! S/MIME message — gpgsm is not available");
        } else {
            gpgme_data_t in, plain;
            gpgme_data_new_from_mem(&in, (const char *)der, dlen, 0);
            gpgme_data_new(&plain);
            gpgme_error_t e;
            if (opaque_signed) e = gpgme_op_verify(ctx, in, NULL, plain);
            else {
                res->flags |= CR_ENCRYPTED;
                e = gpgme_op_decrypt(ctx, in, plain);
            }
            gpgme_data_release(in);
            size_t pl;
            char *pt = data_take(plain, &pl);
            if (e) {
                status_add(res, "! S/MIME — cannot %s: %s", opaque_signed ? "verify" : "decrypt",
                           gpgme_strerror(e));
            } else {
                if (opaque_signed) summarize_verify(ctx, CRYPTO_SMIME, res);
                else {
                    res->flags |= CR_DECRYPTED;
                    status_add(res, "* Encrypted (S/MIME) — decrypted");
                }
                out = parse_inner(pt, pl, res, depth);
            }
            free(pt);
            gpgme_release(ctx);
        }
        free(der);
        free(stype);
    } else if (!strcmp(p->type, "multipart/signed") && p->nchild >= 2) {
        int proto = (protocol && strstr(protocol, "pkcs7")) ? CRYPTO_SMIME : CRYPTO_OPENPGP;
        if (!depth) res->proto = proto;
        size_t sl = 0;
        char *signed_raw = first_part_raw(p, &sl);
        const mime_part *sp = child_of_type(p, proto == CRYPTO_SMIME ? "pkcs7-signature" : "pgp-signature");
        gpgme_ctx_t ctx = new_ctx(proto, 0);
        if (!signed_raw || !sp) {
            res->flags |= CR_SIGNED | CR_SIG_UNKNOWN;
            status_add(res, "? Malformed signed message");
        } else if (!ctx) {
            res->flags |= CR_SIGNED | CR_SIG_UNKNOWN;
            status_add(res, "? Signed (%s) — cannot verify, engine not available", crypto_proto_name(proto));
        } else {
            size_t siglen;
            unsigned char *sig = mime_part_decode(sp, &siglen);
            gpgme_data_t dsig, dtext;
            gpgme_data_new_from_mem(&dsig, (const char *)sig, siglen, 0);
            gpgme_data_new_from_mem(&dtext, signed_raw, sl, 0);
            gpgme_error_t e = gpgme_op_verify(ctx, dsig, dtext, NULL);
            gpgme_data_release(dsig);
            gpgme_data_release(dtext);
            free(sig);
            if (e) {
                res->flags |= CR_SIGNED | CR_SIG_UNKNOWN;
                status_add(res, "? Signature could not be checked: %s", gpgme_strerror(e));
            } else {
                summarize_verify(ctx, proto, res);
            }
        }
        if (ctx) gpgme_release(ctx);
        if (signed_raw) out = parse_inner(signed_raw, sl, res, depth);
        free(signed_raw);
    }
    free(protocol);
    return out;
}

mime_msg *crypto_process(mime_msg *m, crypto_result *res)
{
    memset(res, 0, sizeof(*res));
    if (!m || !m->root) return NULL;
    return process_part(m->root, res, 0);
}

static const char *find_line(const char *s, const char *marker)
{
    for (const char *p = s; (p = strstr(p, marker)) != NULL; p++)
        if (p == s || p[-1] == '\n') return p;
    return NULL;
}

static int blank_text(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!isspace((unsigned char)s[i])) return 0;
    return 1;
}

char *crypto_inline(const char *text, crypto_result *res, int decrypt_mixed)
{
    if (!text) return NULL;
    const char *enc = find_line(text, "-----BEGIN PGP MESSAGE-----");
    const char *sig = find_line(text, "-----BEGIN PGP SIGNED MESSAGE-----");
    if (!enc && !sig) return NULL;
    int is_enc = enc && (!sig || enc < sig);
    const char *start = is_enc ? enc : sig;
    const char *endm = is_enc ? "-----END PGP MESSAGE-----" : "-----END PGP SIGNATURE-----";
    const char *end = strstr(start, endm);
    if (!end) return NULL;
    end += strlen(endm);
    int mixed = !blank_text(text, (size_t)(start - text)) || !blank_text(end, strlen(end));
    if (is_enc && mixed && !decrypt_mixed) {
        if (!res->proto) res->proto = CRYPTO_OPENPGP;
        status_add(res, "? Contains an encrypted PGP block among other text — not decrypted "
                        "(M-x decrypt-inline to decrypt it)");
        return NULL;
    }
    gpgme_ctx_t ctx = new_ctx(CRYPTO_OPENPGP, 0);
    if (!ctx) {
        status_add(res, "! Inline PGP — GnuPG is not available");
        return NULL;
    }
    gpgme_data_t in, plain;
    gpgme_data_new_from_mem(&in, start, (size_t)(end - start), 0);
    gpgme_data_new(&plain);
    gpgme_error_t e;
    if (is_enc) {
        res->flags |= CR_ENCRYPTED;
        e = gpgme_op_decrypt_verify(ctx, in, plain);
    } else {
        e = gpgme_op_verify(ctx, in, NULL, plain);
    }
    gpgme_data_release(in);
    size_t pl;
    char *pt = data_take(plain, &pl);
    char *result = NULL;
    if (e) {
        status_add(res, "! Inline PGP — %s: %s", is_enc ? "cannot decrypt" : "cannot verify",
                   gpgme_strerror(e));
    } else {
        if (is_enc) {
            res->flags |= CR_DECRYPTED;
            status_add(res, "* Encrypted (inline PGP) — decrypted");
        }
        summarize_verify(ctx, CRYPTO_OPENPGP, res);
        char *clean = utf8_sanitize(pt, pl);
        strbuf b;
        sb_init(&b);
        sb_addn(&b, text, (size_t)(start - text));
        if (mixed) {
            /* only the marked part is covered by the signature/encryption */
            status_add(res, "~ Only the text between the [-- markers --] is %s; "
                            "the text around it is not", is_enc ? "encrypted" : "signed");
            if (b.len && b.s[b.len - 1] != '\n') sb_addc(&b, '\n');
            sb_printf(&b, "[-- Begin %s text --]\n", is_enc ? "decrypted" : "signed");
        }
        sb_add(&b, clean);
        if (mixed) {
            if (b.len && b.s[b.len - 1] != '\n') sb_addc(&b, '\n');
            sb_printf(&b, "[-- End %s text --]", is_enc ? "decrypted" : "signed");
            if (*end && *end != '\n') sb_addc(&b, '\n');
        }
        sb_add(&b, end);
        free(clean);
        result = sb_steal(&b);
    }
    if (!res->proto) res->proto = CRYPTO_OPENPGP;
    free(pt);
    gpgme_release(ctx);
    return result;
}

/* ---- composing ------------------------------------------------------- */

static int key_usable(gpgme_key_t k, int for_sign)
{
    if (k->revoked || k->expired || k->disabled || k->invalid) return 0;
    return for_sign ? k->can_sign : k->can_encrypt;
}

static gpgme_key_t find_key(gpgme_ctx_t ctx, const char *who, int secret)
{
    if (str_empty(who)) return NULL;
    gpgme_key_t found = NULL;
    /* exact mailbox match first ("<addr>"), then the raw pattern
     * (fingerprint, key id) */
    char *pat = strchr(who, '@') && who[0] != '<' ? xasprintf("<%s>", who) : xstrdup(who);
    for (int pass = 0; pass < 2 && !found; pass++) {
        const char *p = pass == 0 ? pat : who;
        if (gpgme_op_keylist_start(ctx, p, secret)) continue;
        gpgme_key_t k;
        while (!found && gpgme_op_keylist_next(ctx, &k) == 0) {
            if (key_usable(k, secret)) found = k;
            else gpgme_key_unref(k);
        }
        gpgme_op_keylist_end(ctx);
    }
    free(pat);
    return found;
}

char *crypto_missing_keys(const strlist *rcpts, int proto)
{
    gpgme_ctx_t ctx = new_ctx(proto, 0);
    if (!ctx) return xasprintf("(%s engine not available)", crypto_proto_name(proto));
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < rcpts->n; i++) {
        gpgme_key_t k = find_key(ctx, rcpts->v[i], 0);
        if (k) gpgme_key_unref(k);
        else {
            if (b.len) sb_add(&b, ", ");
            sb_add(&b, rcpts->v[i]);
        }
    }
    gpgme_release(ctx);
    if (!b.len) {
        sb_free(&b);
        return NULL;
    }
    return sb_steal(&b);
}

static char *new_boundary(void)
{
    char *u = gen_uuid();
    char *b = xasprintf("=_hoopoe_%s", u);
    free(u);
    return b;
}

static char *micalg(gpgme_ctx_t ctx, int proto)
{
    gpgme_sign_result_t sr = gpgme_op_sign_result(ctx);
    const char *n = sr && sr->signatures ? gpgme_hash_algo_name(sr->signatures->hash_algo) : NULL;
    if (!n) n = "SHA256";
    char *low = str_lower(xstrdup(n));
    char *r;
    if (proto == CRYPTO_OPENPGP) {
        r = xasprintf("pgp-%s", low);
    } else {
        /* sha256 -> sha-256 */
        if (!strncmp(low, "sha", 3) && low[3] && low[3] != '-') r = xasprintf("sha-%s", low + 3);
        else r = xstrdup(low);
    }
    free(low);
    return r;
}

static int do_sign(gpgme_ctx_t ctx, int proto, const char *signer, const char *data, size_t len,
                   char **sig, size_t *siglen, char **alg, char **err)
{
    gpgme_key_t key = find_key(ctx, signer, 1);
    if (!key) {
        *err = xasprintf("no %s signing key for %s", crypto_proto_name(proto), signer ? signer : "?");
        return -1;
    }
    gpgme_signers_clear(ctx);
    gpgme_signers_add(ctx, key);
    gpgme_key_unref(key);
    gpgme_data_t in, out;
    gpgme_data_new_from_mem(&in, data, len, 0);
    gpgme_data_new(&out);
    gpgme_error_t e = gpgme_op_sign(ctx, in, out, GPGME_SIG_MODE_DETACH);
    gpgme_data_release(in);
    *sig = data_take(out, siglen);
    if (e) {
        *err = xasprintf("signing failed: %s", gpgme_strerror(e));
        free(*sig);
        *sig = NULL;
        return -1;
    }
    *alg = micalg(ctx, proto);
    return 0;
}

static gpgme_key_t *collect_keys(gpgme_ctx_t ctx, const crypto_req *rq, char **err)
{
    gpgme_key_t *keys = xcalloc(rq->rcpts.n + 2, sizeof(gpgme_key_t));
    size_t n = 0;
    strbuf missing;
    sb_init(&missing);
    for (size_t i = 0; i <= rq->rcpts.n; i++) {
        const char *a = i < rq->rcpts.n ? rq->rcpts.v[i] : rq->self;
        if (str_empty(a)) continue;
        gpgme_key_t k = find_key(ctx, a, 0);
        if (!k) {
            if (i == rq->rcpts.n) continue; /* own key is optional */
            if (missing.len) sb_add(&missing, ", ");
            sb_add(&missing, a);
            continue;
        }
        keys[n++] = k;
    }
    if (missing.len) {
        *err = xasprintf("no %s key for %s", crypto_proto_name(rq->proto), missing.s);
        for (size_t i = 0; i < n; i++) gpgme_key_unref(keys[i]);
        free(keys);
        sb_free(&missing);
        return NULL;
    }
    sb_free(&missing);
    return keys;
}

static void free_keys(gpgme_key_t *keys)
{
    for (size_t i = 0; keys && keys[i]; i++) gpgme_key_unref(keys[i]);
    free(keys);
}

/* multipart/signed wrapper around entity */
static void make_signed(int proto, const char *entity, const char *sig, size_t siglen,
                        const char *alg, char **nhdr, char **nbody)
{
    char *bd = new_boundary();
    strbuf b;
    sb_init(&b);
    sb_printf(&b, "--%s\r\n", bd);
    sb_add(&b, entity);
    sb_printf(&b, "\r\n--%s\r\n", bd);
    if (proto == CRYPTO_OPENPGP) {
        sb_add(&b, "Content-Type: application/pgp-signature; name=\"signature.asc\"\r\n"
                   "Content-Description: OpenPGP digital signature\r\n"
                   "Content-Disposition: attachment; filename=\"signature.asc\"\r\n\r\n");
        /* armored signature with CRLF */
        for (size_t i = 0; i < siglen; i++) {
            if (sig[i] == '\r') continue;
            if (sig[i] == '\n') sb_add(&b, "\r\n");
            else sb_addc(&b, sig[i]);
        }
    } else {
        sb_add(&b, "Content-Type: application/pkcs7-signature; name=\"smime.p7s\"\r\n"
                   "Content-Transfer-Encoding: base64\r\n"
                   "Content-Disposition: attachment; filename=\"smime.p7s\"\r\n"
                   "Content-Description: S/MIME Cryptographic Signature\r\n\r\n");
        char *b64 = base64_encode((const unsigned char *)sig, siglen, 1);
        sb_add(&b, b64);
        free(b64);
    }
    sb_printf(&b, "\r\n--%s--\r\n", bd);
    *nhdr = xasprintf("Content-Type: multipart/signed; micalg=%s;\r\n protocol=\"%s\";\r\n"
                      " boundary=\"%s\"\r\n", alg,
                      proto == CRYPTO_OPENPGP ? "application/pgp-signature"
                                              : "application/pkcs7-signature", bd);
    *nbody = sb_steal(&b);
    free(bd);
}

int crypto_body_filter(void *ud, const char *hdr, const char *body, char **nhdr, char **nbody,
                       char **err)
{
    crypto_req *rq = ud;
    *err = NULL;
    if (!rq->sign && !rq->encrypt) {
        *nhdr = xstrdup(hdr);
        *nbody = xstrdup(body);
        return 0;
    }
    int proto = rq->proto;
    char *entity = xasprintf("%s\r\n%s", hdr, body);
    const char *signer = !str_empty(rq->signer) ? rq->signer : rq->self;

    if (proto == CRYPTO_OPENPGP) {
        gpgme_ctx_t ctx = new_ctx(CRYPTO_OPENPGP, 1);
        if (!ctx) {
            *err = xstrdup("GnuPG (OpenPGP) is not available");
            free(entity);
            return -1;
        }
        if (!rq->encrypt) {
            char *sig = NULL, *alg = NULL;
            size_t sl;
            int r = do_sign(ctx, proto, signer, entity, strlen(entity), &sig, &sl, &alg, err);
            if (r == 0) make_signed(proto, entity, sig, sl, alg, nhdr, nbody);
            free(sig);
            free(alg);
            gpgme_release(ctx);
            free(entity);
            return r;
        }
        gpgme_key_t *keys = collect_keys(ctx, rq, err);
        if (!keys) {
            gpgme_release(ctx);
            free(entity);
            return -1;
        }
        if (rq->sign) {
            gpgme_key_t sk = find_key(ctx, signer, 1);
            if (!sk) {
                *err = xasprintf("no OpenPGP signing key for %s", signer ? signer : "?");
                free_keys(keys);
                gpgme_release(ctx);
                free(entity);
                return -1;
            }
            gpgme_signers_clear(ctx);
            gpgme_signers_add(ctx, sk);
            gpgme_key_unref(sk);
        }
        gpgme_data_t in, out;
        gpgme_data_new_from_mem(&in, entity, strlen(entity), 0);
        gpgme_data_new(&out);
        gpgme_error_t e = rq->sign
            ? gpgme_op_encrypt_sign(ctx, keys, GPGME_ENCRYPT_ALWAYS_TRUST, in, out)
            : gpgme_op_encrypt(ctx, keys, GPGME_ENCRYPT_ALWAYS_TRUST, in, out);
        gpgme_data_release(in);
        size_t cl;
        char *cipher = data_take(out, &cl);
        free_keys(keys);
        gpgme_release(ctx);
        free(entity);
        if (e) {
            *err = xasprintf("encryption failed: %s", gpgme_strerror(e));
            free(cipher);
            return -1;
        }
        char *bd = new_boundary();
        strbuf b;
        sb_init(&b);
        sb_printf(&b, "--%s\r\nContent-Type: application/pgp-encrypted\r\n"
                      "Content-Description: PGP/MIME version identification\r\n\r\nVersion: 1\r\n\r\n"
                      "--%s\r\nContent-Type: application/octet-stream; name=\"encrypted.asc\"\r\n"
                      "Content-Description: OpenPGP encrypted message\r\n"
                      "Content-Disposition: inline; filename=\"encrypted.asc\"\r\n\r\n", bd, bd);
        for (size_t i = 0; i < cl; i++) {
            if (cipher[i] == '\r') continue;
            if (cipher[i] == '\n') sb_add(&b, "\r\n");
            else sb_addc(&b, cipher[i]);
        }
        sb_printf(&b, "\r\n--%s--\r\n", bd);
        *nhdr = xasprintf("Content-Type: multipart/encrypted;\r\n protocol=\"application/pgp-encrypted\";\r\n"
                          " boundary=\"%s\"\r\n", bd);
        *nbody = sb_steal(&b);
        free(bd);
        free(cipher);
        return 0;
    }

    /* S/MIME */
    gpgme_ctx_t ctx = new_ctx(CRYPTO_SMIME, 0);
    if (!ctx) {
        *err = xstrdup("gpgsm (S/MIME) is not available");
        free(entity);
        return -1;
    }
    char *sh = NULL, *sb = NULL;
    if (rq->sign) {
        char *sig = NULL, *alg = NULL;
        size_t sl;
        if (do_sign(ctx, proto, signer, entity, strlen(entity), &sig, &sl, &alg, err) < 0) {
            gpgme_release(ctx);
            free(entity);
            return -1;
        }
        make_signed(proto, entity, sig, sl, alg, &sh, &sb);
        free(sig);
        free(alg);
        if (!rq->encrypt) {
            *nhdr = sh;
            *nbody = sb;
            gpgme_release(ctx);
            free(entity);
            return 0;
        }
        free(entity);
        entity = xasprintf("%s\r\n%s", sh, sb);
        free(sh);
        free(sb);
    }
    gpgme_key_t *keys = collect_keys(ctx, rq, err);
    if (!keys) {
        gpgme_release(ctx);
        free(entity);
        return -1;
    }
    gpgme_data_t in, out;
    gpgme_data_new_from_mem(&in, entity, strlen(entity), 0);
    gpgme_data_new(&out);
    gpgme_error_t e = gpgme_op_encrypt(ctx, keys, GPGME_ENCRYPT_ALWAYS_TRUST, in, out);
    gpgme_data_release(in);
    size_t cl;
    char *der = data_take(out, &cl);
    free_keys(keys);
    gpgme_release(ctx);
    free(entity);
    if (e) {
        *err = xasprintf("S/MIME encryption failed: %s", gpgme_strerror(e));
        free(der);
        return -1;
    }
    *nhdr = xstrdup("Content-Type: application/pkcs7-mime; smime-type=enveloped-data;\r\n"
                    " name=\"smime.p7m\"\r\nContent-Transfer-Encoding: base64\r\n"
                    "Content-Disposition: attachment; filename=\"smime.p7m\"\r\n"
                    "Content-Description: S/MIME Encrypted Message\r\n");
    *nbody = base64_encode((const unsigned char *)der, cl, 1);
    free(der);
    return 0;
}

#endif /* HAVE_GPGME */
