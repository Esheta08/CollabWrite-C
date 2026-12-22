/*
 * Used by tests/integration/test_sync_bots.py: a headless client using
 * doc_sync over a real connection.
 *
 *   sync_bot <name> <document> <edits> <seed>            random edits
 *   sync_bot <name> <document> <edits> <seed> type <c>   types the character c
 *       into line 0 at its own cursor, which it moves around now and then
 *       (and keeps on the same text when others type before it)
 *   sync_bot <name> <document> <edits> <seed> write <c>  the same on any line,
 *       also pressing Enter (SPLIT) and Backspace at the start of a line (JOIN)
 *
 * With BOT_PORT set it connects to that port, and reconnects whenever the
 * connection is lost, as the editor does; it goes on editing meanwhile.
 * With BOT_TLS set it encrypts its connection (and trusts any server key).
 *
 * Edits as fast as it can, waits until all its edits are acknowledged, prints
 * "DONE" and keeps listening; when stdin closes it prints its copy of the
 * document and exits.
 */
#include "doc_sync.h"
#include "network.h"
#include "tls.h"
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static DocSync d;
static int sock = -1;
static Conn cn;
static SSL_CTX *tls;
static char in[1 << 16];
static size_t inlen;
static int resyncs, dropped, loads, splits, joins, reconnects, lost, silent;
static const char *name, *docn, *bot_port;
static int cline, cursor;          /* typist modes: the cursor's line and column */

static void sendl(const char *s) { conn_send_all(&cn, s, strlen(s)); }

/* A connection can die without either end being told. Like the editor, ask
 * something regularly and give up on a server that stays silent. */
#define ASK_MS 500
#define SILENCE_MS 2500
static long last_heard, last_asked;

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static void hang_up(void) {
    conn_close(&cn);
    sock = -1;
    inlen = 0;
    sync_disconnected(&d);
}

static int dial(void) {
    last_heard = last_asked = now_ms();
    sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)(bot_port ? atoi(bot_port) : PORT));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(sock, (struct sockaddr *)&a, sizeof a) == 0) {
        conn_attach(&cn, sock);
        if (!tls || tls_client_handshake(&cn, tls, 5000) == 0) return 0;
        fprintf(stderr, "handshake: %s\n", tls_error());
        conn_close(&cn);
        sock = -1;
        return -1;
    }
    close(sock);
    sock = -1;
    return -1;
}

static void reconnect(void) {
    if (dial() < 0) return;                /* tried again by the next pump() */
    char b[256];
    snprintf(b, sizeof b, "SESSION s-%s\nLOGIN %s\nOPEN %s\nRESUME\n", name, name, docn);
    sendl(b);
    reconnects++;
}

static void take(ssize_t r);

static int pump(int ms) {
    if (sock < 0) {
        poll(NULL, 0, 5);
        reconnect();
        return 0;
    }
    if (bot_port && loads >= 2) {
        long now = now_ms();
        if (now - last_heard > SILENCE_MS) { silent++; hang_up(); return 0; }
        if (now - last_asked > ASK_MS) { last_asked = now; sendl("WHO\n"); }
    }
    struct pollfd f = { sock, POLLIN, 0 };
    if (poll(&f, 1, ms) <= 0) return 0;
    /* Read until nothing is left: encrypted data can wait inside OpenSSL,
     * where poll() doesn't see it. */
    for (;;) {
        ssize_t r = conn_recv_nowait(&cn, in + inlen, sizeof(in) - 1 - inlen);
        if (r == CONN_AGAIN) return 1;
        if (r <= 0 && bot_port && loads >= 2) {
            hang_up();
            return 0;
        }
        if (r <= 0) { fprintf(stderr, "disconnected\n"); exit(2); }
        last_heard = now_ms();
        take(r);
    }
}

/* Handle the r bytes just read into in. */
static void take(ssize_t r) {
    inlen += (size_t)r;
    size_t st = 0;
    char *nl;
    while ((nl = memchr(in + st, '\n', inlen - st))) {
        *nl = 0;
        SyncEvent ev = sync_handle_line(&d, in + st);
        if (ev.kind == SYNC_EV_RESYNC) { resyncs++; sendl("GET\n"); }
        if (ev.kind == SYNC_EV_DROPPED) dropped++;
        if (ev.kind == SYNC_EV_LOADED) { loads++; lost += ev.dropped; }
        if (ev.kind == SYNC_EV_REMOTE) sync_move_cursor(&ev, &cline, &cursor);
        st = (size_t)(nl - in) + 1;
    }
    memmove(in, in + st, inlen - st);
    inlen -= st;
}

static void flush_out(void) {
    char *o = sync_take_outgoing(&d);
    if (o) { sendl(o); free(o); }
}

static void random_edit(const char *name, int i) {
    char t[64];
    snprintf(t, sizeof t, "%s-%d %s", name, i, (rand() % 3) ? "" : "  indented");
    int r = rand() % 100, n = d.n;
    if (n > 0 && r < 40) {                          /* typing in one of the first lines */
        int line = rand() % (n < 3 ? n : 3), len = (int)strlen(d.lines[line]);
        if (len > 0 && (r < 12 || len > 60)) sync_delete_char(&d, line, rand() % len);
        else sync_insert_text(&d, line, rand() % (len + 1), r % 2 ? "xy" : "z");
    }
    else if (n > 0 && r < 48) {                     /* Enter in one of the first lines */
        int line = rand() % (n < 3 ? n : 3);
        sync_split_line(&d, line, rand() % ((int)strlen(d.lines[line]) + 1));
    }
    else if (n > 1 && r < 54) sync_join_lines(&d, rand() % (n - 1 < 3 ? n - 1 : 3));
    else if (n == 0 || r < 65) sync_local(&d, INSERT_OP, rand() % (n + 1), t);
    else if (r < 78) sync_local(&d, DELETE_OP, rand() % n, NULL);
    else if (r < 97) sync_local(&d, UPDATE_OP, rand() % n, t);
    else sendl(rand() % 2 ? "UNDO\n" : "REDO\n");
}

static void type_char(char c, int write) {
    if (d.n == 0) return;
    if (write && rand() % 12 == 0) cline = rand() % d.n;
    if (cline >= d.n) cline = d.n - 1;
    int len = (int)strlen(d.lines[cline]);
    if (cursor > len || rand() % 8 == 0) cursor = rand() % (len + 1);
    int r = rand() % 100;
    if (write && r < 10) {                          /* Enter */
        if (sync_split_line(&d, cline, cursor) == 0) { splits++; cline++; cursor = 0; }
        return;
    }
    if (write && r < 16 && cline > 0) {             /* Backspace at the start of the line */
        int plen = (int)strlen(d.lines[cline - 1]);
        if (sync_join_lines(&d, cline - 1) == 0) { joins++; cline--; cursor = plen; }
        return;
    }
    char s[2] = { c, 0 };
    if (sync_insert_text(&d, cline, cursor, s) == 0) cursor++;
}

int main(int argc, char **argv) {
    if (argc < 5) return 1;
    name = argv[1];
    docn = argv[2];
    bot_port = getenv("BOT_PORT");
    int nops = atoi(argv[3]);
    srand((unsigned)atoi(argv[4]));
    int write = argc >= 7 && strcmp(argv[5], "write") == 0;
    char typist = (argc >= 7 && (write || strcmp(argv[5], "type") == 0)) ? argv[6][0] : 0;

    signal(SIGPIPE, SIG_IGN);
    conn_init(&cn);
    if (getenv("BOT_TLS") && !(tls = tls_client_context())) return 1;
    if (dial() < 0) { perror("connect"); return 1; }
    sync_init(&d);
    sync_follow_cursor(&d, &cline, &cursor);
    char b[256];
    snprintf(b, sizeof b, "SESSION s-%s\nLOGIN %s\nOPEN %s\n", name, name, docn);
    sendl(b);
    while (loads < 2) pump(100);       /* 'default' on connect, then our document */

    for (int i = 0; i < nops; i++) {
        if (typist) type_char(typist, write);
        else random_edit(name, i);
        flush_out();
        pump(rand() % 3);
        if (bot_port) poll(NULL, 0, 3);     /* slow enough to be cut off while typing */
    }
    while (sync_busy(&d) || d.offline || d.load_next_doc) { flush_out(); pump(50); }
    printf("DONE\n");
    fflush(stdout);

    for (;;) {                         /* keep in step until told to stop */
        struct pollfd f[2] = { { sock, POLLIN, 0 }, { 0, POLLIN, 0 } };
        poll(f, 2, sock < 0 ? 5 : 100);
        if (sock < 0 || bot_port || f[0].revents) pump(0);
        if (f[1].revents) { char c; if (read(0, &c, 1) <= 0) break; }
    }
    while (d.offline || d.load_next_doc) pump(50);
    printf("REV %ld LINES %d RESYNCS %d DROPPED %d SPLITS %d JOINS %d RECONNECTS %d LOST %d SILENT %d\n", d.rev, d.n, resyncs, dropped,
           splits, joins, reconnects, lost, silent);
    for (int i = 0; i < d.n; i++) printf("%s\n", d.lines[i]);
    sync_free(&d);
    conn_close(&cn);
    return 0;
}
