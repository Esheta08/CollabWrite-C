/* Encrypted (TLS) and plain connections; see tls.h. */

#include "tls.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

/* The first byte of every TLS connection (a handshake record). */
#define TLS_HANDSHAKE_BYTE 0x16
/* While waiting for the socket, look again this often: the other thread may
 * have read what we were waiting for into the TLS buffers. */
#define RECHECK_MS 500

static __thread char last_error[200];

const char *tls_error(void) {
    return last_error[0] ? last_error : "connection closed";
}

/* Remember why a TLS call failed, and empty OpenSSL's error queue. */
static void note_error(const char *what) {
    unsigned long e = ERR_peek_last_error();
    if (e) {
        char reason[160];
        ERR_error_string_n(e, reason, sizeof(reason));
        const char *r = ERR_reason_error_string(e);
        snprintf(last_error, sizeof(last_error), "%s: %s", what, r ? r : reason);
    } else if (errno) {
        snprintf(last_error, sizeof(last_error), "%s: %s", what, strerror(errno));
    } else {
        snprintf(last_error, sizeof(last_error), "%s: connection closed", what);
    }
    ERR_clear_error();
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

/* Wait until fd can be read (or written). > 0 ready, 0 timed out, < 0 error. */
static int wait_fd(int fd, int for_write, int timeout_ms) {
    struct pollfd p = { fd, (short)(for_write ? POLLOUT : POLLIN), 0 };
    int r;
    do r = poll(&p, 1, timeout_ms);
    while (r < 0 && errno == EINTR);
    return r;
}

void conn_init(Conn *c) {
    c->fd = -1;
    c->ssl = NULL;
    c->send_timeout_ms = 0;
    pthread_mutex_init(&c->lock, NULL);
}

void conn_attach(Conn *c, int fd) {
    c->fd = fd;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

void conn_close(Conn *c) {
    pthread_mutex_lock(&c->lock);
    if (c->ssl) {
        SSL_shutdown(c->ssl);             /* say goodbye if it can go at once */
        SSL_free(c->ssl);
        c->ssl = NULL;
    }
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    ERR_clear_error();
    pthread_mutex_unlock(&c->lock);
}

/* One try at reading. */
static ssize_t recv_once(Conn *c, void *buf, size_t len, int *want_write) {
    *want_write = 0;
    if (!c->ssl) {
        ssize_t n = recv(c->fd, buf, len, 0);
        if (n >= 0) return n;
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? CONN_AGAIN : -1;
    }
    size_t got = 0;
    pthread_mutex_lock(&c->lock);
    ERR_clear_error();
    errno = 0;
    int ok = SSL_read_ex(c->ssl, buf, len, &got);
    int err = ok ? SSL_ERROR_NONE : SSL_get_error(c->ssl, 0);
    if (!ok && err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE && err != SSL_ERROR_ZERO_RETURN)
        note_error("receive");
    pthread_mutex_unlock(&c->lock);
    if (ok) return (ssize_t)got;
    switch (err) {
        case SSL_ERROR_WANT_READ: return CONN_AGAIN;
        case SSL_ERROR_WANT_WRITE: *want_write = 1; return CONN_AGAIN;
        case SSL_ERROR_ZERO_RETURN: return 0;       /* closed (also without TLS's goodbye) */
        default: return -1;
    }
}

ssize_t conn_recv_nowait(Conn *c, void *buf, size_t len) {
    int want_write;
    return recv_once(c, buf, len, &want_write);
}

ssize_t conn_recv(Conn *c, void *buf, size_t len) {
    for (;;) {
        int want_write;
        ssize_t n = recv_once(c, buf, len, &want_write);
        if (n != CONN_AGAIN) return n;
        if (wait_fd(c->fd, want_write, RECHECK_MS) < 0) return -1;
    }
}

int conn_send_all(Conn *c, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    long deadline = c->send_timeout_ms ? now_ms() + c->send_timeout_ms : 0;
    while (len > 0) {
        size_t sent = 0;
        int want_write = 1, again = 0;
        if (!c->ssl) {
            ssize_t n = send(c->fd, p, len, 0);
            if (n >= 0) sent = (size_t)n;
            else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) again = 1;
            else return -1;
        } else {
            pthread_mutex_lock(&c->lock);
            ERR_clear_error();
            errno = 0;
            int ok = SSL_write_ex(c->ssl, p, len, &sent);
            int err = ok ? SSL_ERROR_NONE : SSL_get_error(c->ssl, 0);
            if (!ok && err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) note_error("send");
            pthread_mutex_unlock(&c->lock);
            if (!ok) {
                if (err == SSL_ERROR_WANT_READ) want_write = 0;
                else if (err != SSL_ERROR_WANT_WRITE) return -1;
                again = 1;
            }
        }
        if (again) {
            int wait = RECHECK_MS;
            if (deadline) {
                long left = deadline - now_ms();
                if (left <= 0) return -1;
                if (left < wait) wait = (int)left;
            }
            if (wait_fd(c->fd, want_write, wait) < 0) return -1;
            continue;
        }
        p += sent;
        len -= sent;
        if (c->send_timeout_ms) deadline = now_ms() + c->send_timeout_ms;
    }
    return 0;
}

/* ---------- certificates and fingerprints ---------- */

static int fingerprint_of(const X509 *x, char *out) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    if (!x || !X509_pubkey_digest(x, EVP_sha256(), md, &n) || n != 32) return -1;
    int len = snprintf(out, TLS_FINGERPRINT_LEN + 1, "SHA256:");
    for (unsigned int i = 0; i < n; i++) len += snprintf(out + len, TLS_FINGERPRINT_LEN + 1 - (size_t)len, "%02x", md[i]);
    return 0;
}

/* Open path for writing; it must not exist yet. */
static FILE *create_file(const char *path, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "w");
    if (!f) close(fd);
    return f;
}

/* A new key (P-256) and a self-signed certificate for it, valid for ten years. */
static int make_certificate(const char *cert_path, const char *key_path) {
    int ok = 0;
    EVP_PKEY *key = EVP_EC_gen("P-256");
    X509 *x = X509_new();
    BIGNUM *serial = BN_new();
    X509_NAME *name = X509_NAME_new();
    FILE *kf = NULL, *cf = NULL;
    unsigned char s[16];
    if (!key || !x || !serial || RAND_bytes(s, sizeof(s)) != 1) goto done;
    s[0] &= 0x7f;                                       /* serial numbers are positive */
    if (!name || !X509_set_version(x, 2) || !BN_bin2bn(s, sizeof(s), serial) ||
        !BN_to_ASN1_INTEGER(serial, X509_get_serialNumber(x)) ||
        !X509_gmtime_adj(X509_getm_notBefore(x), 0) ||
        !X509_gmtime_adj(X509_getm_notAfter(x), 10L * 365 * 24 * 3600) ||
        !X509_set_pubkey(x, key) ||
        !X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)"CollabWrite server", -1, -1, 0) ||
        !X509_set_subject_name(x, name) || !X509_set_issuer_name(x, name) || !X509_sign(x, key, EVP_sha256()))
        goto done;
    kf = create_file(key_path, 0600);
    if (!kf) {
        fprintf(stderr, "[TLS] Could not create %s: %s\n", key_path, strerror(errno));
        goto done;
    }
    cf = create_file(cert_path, 0644);
    if (!cf) {
        fprintf(stderr, "[TLS] Could not create %s: %s\n", cert_path, strerror(errno));
        goto done;
    }
    ok = PEM_write_PrivateKey(kf, key, NULL, NULL, 0, NULL, NULL) && PEM_write_X509(cf, x);
done:
    if (kf && fclose(kf) != 0) ok = 0;
    if (cf && fclose(cf) != 0) ok = 0;
    if (!ok && kf) unlink(key_path);
    if (!ok && cf) unlink(cert_path);
    BN_free(serial);
    X509_NAME_free(name);
    X509_free(x);
    EVP_PKEY_free(key);
    ERR_clear_error();
    return ok ? 0 : -1;
}

static SSL_CTX *new_context(const SSL_METHOD *method) {
    SSL_CTX *ctx = SSL_CTX_new(method);
    if (!ctx) return NULL;
    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
    /* A connection that just stops counts as closed, as it does without TLS. */
    SSL_CTX_set_options(ctx, SSL_OP_IGNORE_UNEXPECTED_EOF);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    return ctx;
}

SSL_CTX *tls_server_context(const char *cert_path, const char *key_path) {
    int have_cert = access(cert_path, F_OK) == 0, have_key = access(key_path, F_OK) == 0;
    if (!have_cert && !have_key) {
        if (make_certificate(cert_path, key_path) < 0) {
            fprintf(stderr, "[TLS] Could not create a certificate\n");
            return NULL;
        }
        printf("[TLS] Created a certificate: %s (its key: %s)\n", cert_path, key_path);
    } else if (!have_cert || !have_key) {
        fprintf(stderr, "[TLS] %s is missing (the certificate and its key go together)\n",
                have_cert ? key_path : cert_path);
        return NULL;
    }
    SSL_CTX *ctx = new_context(TLS_server_method());
    char fp[TLS_FINGERPRINT_LEN + 1];
    if (!ctx || SSL_CTX_use_certificate_chain_file(ctx, cert_path) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, key_path, SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1 ||
        fingerprint_of(SSL_CTX_get0_certificate(ctx), fp) < 0) {
        note_error("certificate");
        fprintf(stderr, "[TLS] Could not use %s and %s (%s)\n", cert_path, key_path, last_error);
        SSL_CTX_free(ctx);
        return NULL;
    }
    /* No session tickets: nothing to resume, and nothing sent after the handshake. */
    SSL_CTX_set_num_tickets(ctx, 0);
    printf("[TLS] Encrypting connections. Key fingerprint: %s\n", fp);
    fflush(stdout);
    return ctx;
}

int tls_accept(Conn *c, SSL_CTX *ctx, int timeout_ms) {
    long deadline = now_ms() + timeout_ms;
    unsigned char first;
    ssize_t n;
    snprintf(last_error, sizeof(last_error), "nothing received");
    if (wait_fd(c->fd, 0, timeout_ms) <= 0) return -1;
    do n = recv(c->fd, &first, 1, MSG_PEEK);
    while (n < 0 && errno == EINTR);
    if (n != 1) return -1;
    if (first != TLS_HANDSHAKE_BYTE) {
        snprintf(last_error, sizeof(last_error), "the client is not encrypting");
        const char *msg = "ERR this server only takes encrypted connections "
                          "(a client started with -P can't connect to it)\n";
        (void)!send(c->fd, msg, strlen(msg), 0);
        return -1;
    }
    pthread_mutex_lock(&c->lock);
    c->ssl = SSL_new(ctx);
    int ok = c->ssl && SSL_set_fd(c->ssl, c->fd) == 1;
    pthread_mutex_unlock(&c->lock);
    if (!ok) return -1;
    for (;;) {
        pthread_mutex_lock(&c->lock);
        ERR_clear_error();
        int r = SSL_accept(c->ssl);
        int err = r == 1 ? SSL_ERROR_NONE : SSL_get_error(c->ssl, r);
        if (r != 1 && err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) note_error("handshake");
        pthread_mutex_unlock(&c->lock);
        if (r == 1) return 0;
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) return -1;
        long left = deadline - now_ms();
        if (left <= 0 || wait_fd(c->fd, err == SSL_ERROR_WANT_WRITE, (int)left) <= 0) return -1;
    }
}

/* ---------- clients ---------- */

SSL_CTX *tls_client_context(void) {
    SSL_CTX *ctx = new_context(TLS_client_method());
    /* Servers make their own certificates, so no authority vouches for them:
     * tls_check_server compares the key with the one seen before instead. */
    if (ctx) SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
    return ctx;
}

int tls_client_start(Conn *c, SSL_CTX *ctx) {
    pthread_mutex_lock(&c->lock);
    c->ssl = SSL_new(ctx);
    int ok = c->ssl && SSL_set_fd(c->ssl, c->fd) == 1;
    if (ok) SSL_set_connect_state(c->ssl);
    pthread_mutex_unlock(&c->lock);
    return ok ? 0 : -1;
}

int tls_handshake_step(Conn *c, int *want_write) {
    *want_write = 0;
    pthread_mutex_lock(&c->lock);
    ERR_clear_error();
    errno = 0;
    int r = SSL_do_handshake(c->ssl);
    int err = r == 1 ? SSL_ERROR_NONE : SSL_get_error(c->ssl, r);
    if (r != 1 && err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) note_error("handshake");
    pthread_mutex_unlock(&c->lock);
    if (r == 1) return 1;
    if (err == SSL_ERROR_WANT_READ) return 0;
    if (err == SSL_ERROR_WANT_WRITE) { *want_write = 1; return 0; }
    return -1;
}

int tls_client_handshake(Conn *c, SSL_CTX *ctx, int timeout_ms) {
    long deadline = now_ms() + timeout_ms;
    if (tls_client_start(c, ctx) < 0) return -1;
    for (;;) {
        int want_write, r = tls_handshake_step(c, &want_write);
        if (r != 0) return r > 0 ? 0 : -1;
        long left = deadline - now_ms();
        if (left <= 0 || wait_fd(c->fd, want_write, (int)left) <= 0) {
            snprintf(last_error, sizeof(last_error), "handshake: no answer from the server");
            return -1;
        }
    }
}

/* ~/.collabwrite/known_servers, creating the folder; or $COLLABWRITE_KNOWN_SERVERS. */
static int known_servers_path(char *path, size_t size) {
    const char *env = getenv("COLLABWRITE_KNOWN_SERVERS");
    if (env && *env) return snprintf(path, size, "%s", env) < (int)size ? 0 : -1;
    const char *home = getenv("HOME");
    if (!home || !*home) return -1;
    if (snprintf(path, size, "%s/.collabwrite", home) >= (int)size) return -1;
    mkdir(path, 0700);
    return snprintf(path, size, "%s/.collabwrite/known_servers", home) < (int)size ? 0 : -1;
}

int tls_check_server(Conn *c, const char *host, int port, char *fingerprint, char *file, size_t file_size) {
    pthread_mutex_lock(&c->lock);
    X509 *peer = c->ssl ? SSL_get1_peer_certificate(c->ssl) : NULL;
    pthread_mutex_unlock(&c->lock);
    int bad = fingerprint_of(peer, fingerprint) < 0;
    X509_free(peer);
    if (bad) return TRUST_ERROR;

    char path[1024], name[300], line[512];
    snprintf(name, sizeof(name), "%s:%d", host, port);
    if (known_servers_path(path, sizeof(path)) < 0) return TRUST_NEW;    /* can't remember it */
    if (file) snprintf(file, file_size, "%s", path);

    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            char who[300], fp[100];
            if (line[0] == '#' || sscanf(line, "%299s %99s", who, fp) != 2 || strcmp(who, name) != 0) continue;
            fclose(f);
            return strcmp(fp, fingerprint) == 0 ? TRUST_KNOWN : TRUST_CHANGED;
        }
        fclose(f);
    }
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0600);
    if (fd >= 0) {
        dprintf(fd, "%s %s\n", name, fingerprint);
        close(fd);
    }
    return TRUST_NEW;
}
