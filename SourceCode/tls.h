#ifndef TLS_H
#define TLS_H

/* Connections that are encrypted with TLS, or plain TCP (the -P option).
 *
 * A Conn may be used by two threads at once, one reading and one writing (as
 * the server does): every TLS call is made holding conn->lock, and the socket
 * never blocks, so a reader waiting for data does not hold up a writer.
 *
 * Servers are trusted the way SSH trusts them: the first time a client meets a
 * server it remembers the fingerprint of the server's key; after that it
 * refuses a server at the same address with a different key. */

#include <pthread.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;

typedef struct Conn {
    int fd;                 /* -1 when not connected */
    SSL *ssl;               /* NULL for a plain connection */
    pthread_mutex_t lock;
    int send_timeout_ms;    /* give up on a send that can't go on this long; 0: wait */
} Conn;

/* "SHA256:" and 64 hex digits */
#define TLS_FINGERPRINT_LEN 71

void conn_init(Conn *c);
/* Takes fd (made non-blocking) as a plain connection. */
void conn_attach(Conn *c, int fd);
/* Free the TLS state and close the socket. No other thread may be using c. */
void conn_close(Conn *c);

/* Wait for data: > 0 bytes read, 0 when the other end closed, -1 on an error. */
ssize_t conn_recv(Conn *c, void *buf, size_t len);
/* As conn_recv, but returns CONN_AGAIN when nothing has arrived yet. */
#define CONN_AGAIN (-2)
ssize_t conn_recv_nowait(Conn *c, void *buf, size_t len);
/* Send all of buf. 0, or -1 on an error or after send_timeout_ms without progress. */
int conn_send_all(Conn *c, const void *buf, size_t len);

/* ---- server ---- */

/* Load cert_path and key_path, first creating a self-signed certificate there
 * if neither file exists. Prints the key's fingerprint. NULL on failure. */
SSL_CTX *tls_server_context(const char *cert_path, const char *key_path);
/* Wait (up to timeout_ms) for the client to start TLS on c and finish the
 * handshake. Tells a client that is not using TLS how to connect. 0, or -1. */
int tls_accept(Conn *c, SSL_CTX *ctx, int timeout_ms);

/* ---- clients ---- */

SSL_CTX *tls_client_context(void);
/* Start TLS on c's connected socket; then call tls_handshake_step until it
 * stops returning 0. */
int tls_client_start(Conn *c, SSL_CTX *ctx);
/* 1 done, 0 not yet (*want_write says what to wait for), -1 failed. */
int tls_handshake_step(Conn *c, int *want_write);
/* tls_client_start and the whole handshake, waiting up to timeout_ms. 0, or -1. */
int tls_client_handshake(Conn *c, SSL_CTX *ctx, int timeout_ms);

/* Whether the server's key is the one remembered for host:port in
 * ~/.collabwrite/known_servers (or $COLLABWRITE_KNOWN_SERVERS). */
enum { TRUST_KNOWN, TRUST_NEW, TRUST_CHANGED, TRUST_ERROR };
/* Fills fingerprint (TLS_FINGERPRINT_LEN + 1 bytes); a new server is
 * remembered. On TRUST_CHANGED, file gets the path of the file to edit. */
int tls_check_server(Conn *c, const char *host, int port, char *fingerprint, char *file, size_t file_size);

/* Why the last TLS call failed, for messages. */
const char *tls_error(void);

#endif
