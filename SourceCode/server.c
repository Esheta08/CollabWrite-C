/* The server program: startup, accepting connections, and one thread per client. */

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "server.h"
#include "storage.h"

#ifndef DICT_FILE
#define DICT_FILE "words.txt"
#endif

#ifndef DB_FILE
#define DB_FILE "collabwrite.db"
#endif

static const char *g_dict_path = DICT_FILE;
static const char *g_db_path = DB_FILE;
static volatile sig_atomic_t g_running = 1;
SSL_CTX *g_tls;

/* How long a new connection has to set up encryption. */
#define HANDSHAKE_MS 10000

static void *client_thread(void *arg) {
    Client *c = (Client*)arg;

    if (g_tls && tls_accept(&c->conn, g_tls, HANDSHAKE_MS) < 0) {
        printf("[SERVER] No encrypted connection with %s: %s\n", c->addr, tls_error());
        fflush(stdout);
        remove_client(c);
        finish_client(c, 0);
        return NULL;
    }

    int rc = pthread_create(&c->writer, NULL, writer_thread, c);
    if (rc) {
        fprintf(stderr, "[SERVER] Could not start writer thread: %s\n", strerror(rc));
        remove_client(c);
        finish_client(c, 0);
        return NULL;
    }

    /* Everyone starts in the default document. */
    const char *err = "error";
    Document *d = get_document(DEFAULT_DOC, DOC_OPEN_OR_CREATE, NULL, &err);
    if (!d) {
        replyf(c, "ERR %s\n", err);
        remove_client(c);
        finish_client(c, 1);
        return NULL;
    }
    replyf(c, "WELCOME %s\n", c->user);
    join_document(c, d);

    /* TCP is a byte stream: one recv() can hold half a command or several.
     * Accumulate bytes and only run complete '\n'-terminated lines. */
    char acc[BUFSIZE];
    size_t len = 0;
    int skipping = 0;   /* discarding the rest of an over-long line */
    ssize_t n;

    while ((n = conn_recv(&c->conn, acc + len, sizeof(acc) - 1 - len)) > 0) {
        len += (size_t)n;
        size_t start = 0;
        char *nl;
        while ((nl = memchr(acc + start, '\n', len - start)) != NULL) {
            *nl = '\0';
            size_t cmd_len = (size_t)(nl - (acc + start));
            if (skipping) skipping = 0;
            else handle_command(c, acc + start);
            password_wipe(acc + start, cmd_len);      /* it may have held a password */
            start = (size_t)(nl - acc) + 1;
        }
        memmove(acc, acc + start, len - start);
        len -= start;

        if (len == sizeof(acc) - 1) {   /* buffer full and still no newline */
            if (!skipping) replyf(c, "ERR line too long (max %d bytes)\n", BUFSIZE - 2);
            skipping = 1;
            len = 0;
        }
    }

    pthread_mutex_lock(&clients_mutex);
    int told = c->replaced || c->access == ACCESS_NONE;    /* the room knows already */
    pthread_mutex_unlock(&clients_mutex);
    if (!told) broadcast_docf(c->doc, c, "LEAVE %s\n", c->user);
    remove_client(c);
    finish_client(c, 1);
    return NULL;
}

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void usage(const char *prog) {
    fprintf(stderr, "Usage: %s [-w words.txt] [-d collabwrite.db] [-c cert.pem -k key.pem | -P]\n"
                    "       %s [-d collabwrite.db] -r <user>   replace a forgotten password and exit\n"
                    "  -c, -k  certificate and key for encryption (default: next to the database,\n"
                    "          created the first time)\n"
                    "  -P      don't encrypt connections (passwords and text travel as they are)\n",
            prog, prog);
    exit(2);
}

/* path with its ".db" ending (if any) replaced by suffix. */
static char *next_to_db(const char *suffix) {
    size_t n = strlen(g_db_path);
    if (n > 3 && strcmp(g_db_path + n - 3, ".db") == 0) n -= 3;
    char *p = malloc(n + strlen(suffix) + 1);
    if (!p) exit(1);
    memcpy(p, g_db_path, n);
    strcpy(p + n, suffix);
    return p;
}

int main(int argc, char **argv) {
    int opt;
    const char *reset_user = NULL, *cert_path = NULL, *key_path = NULL;
    int plain = 0;
    while ((opt = getopt(argc, argv, "w:d:r:c:k:Ph")) != -1) {
        switch (opt) {
            case 'w': g_dict_path = optarg; break;
            case 'd': g_db_path = optarg; break;
            case 'r': reset_user = optarg; break;
            case 'c': cert_path = optarg; break;
            case 'k': key_path = optarg; break;
            case 'P': plain = 1; break;
            default:  usage(argv[0]);
        }
    }
    if (optind != argc || (plain && (cert_path || key_path)) || (!cert_path != !key_path)) usage(argv[0]);

    /* Writing to a client that has disconnected raises SIGPIPE, which would
     * kill the whole server. Ignore it and handle the send() error instead. */
    signal(SIGPIPE, SIG_IGN);

    /* Ctrl+C / kill: stop accepting and shut down cleanly.
     * No SA_RESTART, so accept() returns EINTR and the loop can exit. */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (storage_open(g_db_path) < 0) {
        fprintf(stderr, "[SERVER] Could not open database %s\n", g_db_path);
        return 1;
    }
    if (reset_user) {
        /* Not just removed: whoever registered the name next would get
         * everything that is shared with or belongs to it. */
        PasswordHash pw;
        char new_password[PASSWORD_RANDOM_LEN + 1];
        int found = storage_get_password(reset_user, &pw);
        int ok = found == 1 && password_random(new_password) == 0 && password_make(new_password, &pw) == 0 &&
                 storage_set_password(reset_user, &pw) == 0;
        storage_close();
        if (ok) printf("New password for '%s': %s\nThey can change it with PASSWD.\n", reset_user, new_password);
        else if (found == 0) fprintf(stderr, "'%s' has no password.\n", reset_user);
        else fprintf(stderr, "Could not change the password of '%s'.\n", reset_user);
        return ok ? 0 : 1;
    }
    printf("[SERVER] Using database %s\n", g_db_path);

    const char *err = "error";
    if (!get_document(DEFAULT_DOC, DOC_OPEN_OR_CREATE, NULL, &err)) {
        fprintf(stderr, "[SERVER] Could not load document '%s': %s\n", DEFAULT_DOC, err);
        return 1;
    }

    if (plain) {
        printf("[SERVER] Not encrypting connections (-P)\n");
    } else {
        char *cert = cert_path ? NULL : next_to_db("-cert.pem"), *key = key_path ? NULL : next_to_db("-key.pem");
        g_tls = tls_server_context(cert_path ? cert_path : cert, key_path ? key_path : key);
        free(cert);
        free(key);
        if (!g_tls) return 1;
    }

    trie_init();
    load_dictionary(g_dict_path);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); exit(1); }

    int one = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) { perror("bind"); exit(1); }
    if (listen(server_fd, 16) < 0) { perror("listen"); exit(1); }

    printf("[SERVER] Listening on port %d (Ctrl+C to stop)\n", PORT);
    fflush(stdout);

    /* Worker threads block SIGINT/SIGTERM so only the main thread handles them. */
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);

    while (g_running) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int csock = accept(server_fd, (struct sockaddr*)&caddr, &clen);
        if (csock < 0) {
            if (errno != EINTR) perror("accept");
            continue;
        }
        char peer[64];
        snprintf(peer, sizeof(peer), "%s:%d", inet_ntoa(caddr.sin_addr), ntohs(caddr.sin_port));

        Client *c = add_client(csock, peer);
        if (!c) {
            const char *full = "ERR server full\n";
            if (!g_tls) send_all(csock, full, strlen(full));   /* an encrypted client couldn't read it */
            close(csock);
            continue;
        }
        printf("[SERVER] Client connected: %s\n", peer);
        fflush(stdout);

        pthread_t tid;
        pthread_sigmask(SIG_BLOCK, &block, &old);
        int rc = pthread_create(&tid, NULL, client_thread, c);
        pthread_sigmask(SIG_SETMASK, &old, NULL);
        if (rc) {
            fprintf(stderr, "[SERVER] Could not start client thread: %s\n", strerror(rc));
            remove_client(c);
            finish_client(c, 0);
            continue;
        }
        pthread_detach(tid);
    }

    printf("\n[SERVER] Shutting down.\n");
    close(server_fd);

    /* Wake every client thread so their connections close. */
    pthread_mutex_lock(&clients_mutex);
    for (Client *c = clients; c; c = c->next) shutdown(c->sock, SHUT_RDWR);
    pthread_mutex_unlock(&clients_mutex);

    /* Every edit was committed as it happened; closing just checkpoints the
     * write-ahead log. A client thread still mid-command gets a storage error.
     * Documents are not freed because detached threads may still be finishing;
     * the OS reclaims them on exit. Undo histories are saved as they are
     * now, so they need no catching up when next loaded. */
    undo_save_all();
    storage_close();
    return 0;
}
