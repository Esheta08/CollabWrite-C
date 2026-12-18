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
 * Edits as fast as it can, waits until all its edits are acknowledged, prints
 * "DONE" and keeps listening; when stdin closes it prints its copy of the
 * document and exits.
 */
#include "doc_sync.h"
#include "network.h"
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static DocSync d;
static int sock;
static char in[1 << 16];
static size_t inlen;
static int resyncs, dropped, loads, splits, joins;
static int cline, cursor;          /* typist modes: the cursor's line and column */

static void sendl(const char *s) { send_all(sock, s, strlen(s)); }

static int pump(int ms) {
    struct pollfd f = { sock, POLLIN, 0 };
    if (poll(&f, 1, ms) <= 0) return 0;
    ssize_t r = recv(sock, in + inlen, sizeof(in) - 1 - inlen, 0);
    if (r <= 0) { fprintf(stderr, "disconnected\n"); exit(2); }
    inlen += (size_t)r;
    size_t st = 0;
    char *nl;
    while ((nl = memchr(in + st, '\n', inlen - st))) {
        *nl = 0;
        SyncEvent ev = sync_handle_line(&d, in + st);
        if (ev.kind == SYNC_EV_RESYNC) { resyncs++; sendl("GET\n"); }
        if (ev.kind == SYNC_EV_DROPPED) dropped++;
        if (ev.kind == SYNC_EV_LOADED) loads++;
        if (ev.kind == SYNC_EV_REMOTE) {                  /* like the editor's cursor */
            if (ev.pos == cline && ev.type == CHAR_INSERT_OP && ev.col <= cursor) cursor += ev.len;
            if (ev.pos == cline && ev.type == CHAR_DELETE_OP && ev.col < cursor) cursor--;
            if (ev.pos == cline && ev.type == SPLIT_OP && ev.col <= cursor) {
                cline++;
                cursor -= ev.col;
            } else if (ev.type == SPLIT_OP && ev.pos < cline) {
                cline++;
            } else if (ev.type == JOIN_OP && ev.pos + 1 == cline) {
                cline--;
                cursor += ev.col;
            } else if (ev.type == JOIN_OP && ev.pos + 1 < cline) {
                cline--;
            }
        }
        st = (size_t)(nl - in) + 1;
    }
    memmove(in, in + st, inlen - st);
    inlen -= st;
    return 1;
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
    const char *name = argv[1], *docn = argv[2];
    int nops = atoi(argv[3]);
    srand((unsigned)atoi(argv[4]));
    int write = argc >= 7 && strcmp(argv[5], "write") == 0;
    char typist = (argc >= 7 && (write || strcmp(argv[5], "type") == 0)) ? argv[6][0] : 0;

    signal(SIGPIPE, SIG_IGN);
    sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons(PORT);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(sock, (struct sockaddr *)&a, sizeof a) < 0) { perror("connect"); return 1; }
    sync_init(&d);
    char b[256];
    snprintf(b, sizeof b, "LOGIN %s\nOPEN %s\n", name, docn);
    sendl(b);
    while (loads < 2) pump(100);       /* 'default' on connect, then our document */

    for (int i = 0; i < nops; i++) {
        if (typist) type_char(typist, write);
        else random_edit(name, i);
        flush_out();
        pump(rand() % 3);
    }
    while (sync_busy(&d)) { flush_out(); pump(50); }
    printf("DONE\n");
    fflush(stdout);

    for (;;) {                         /* keep in step until told to stop */
        struct pollfd f[2] = { { sock, POLLIN, 0 }, { 0, POLLIN, 0 } };
        poll(f, 2, 100);
        if (f[0].revents) pump(0);
        if (f[1].revents) { char c; if (read(0, &c, 1) <= 0) break; }
    }
    printf("REV %ld LINES %d RESYNCS %d DROPPED %d SPLITS %d JOINS %d\n", d.rev, d.n, resyncs, dropped,
           splits, joins);
    for (int i = 0; i < d.n; i++) printf("%s\n", d.lines[i]);
    sync_free(&d);
    close(sock);
    return 0;
}
