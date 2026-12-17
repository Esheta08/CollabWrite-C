/* Used by tests/integration/test_sync_bots.py.
 * Usage: sync_bot <name> <document> <edits> <seed>
 * Headless client using doc_sync over a real connection. Edits randomly and
 * fast, then prints "DONE" and keeps listening; when stdin closes it prints
 * its copy of the document and exits. */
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
static DocSync d; static int sock; static char in[1 << 16]; static size_t inlen; static int resyncs, dropped, loads;
static void sendl(const char *s) { send_all(sock, s, strlen(s)); }
static int pump(int ms) {
    struct pollfd f = { sock, POLLIN, 0 };
    if (poll(&f, 1, ms) <= 0) return 0;
    ssize_t r = recv(sock, in + inlen, sizeof(in) - 1 - inlen, 0);
    if (r <= 0) { fprintf(stderr, "disconnected\n"); exit(2); }
    inlen += r; size_t st = 0; char *nl;
    while ((nl = memchr(in + st, '\n', inlen - st))) {
        *nl = 0; SyncEvent ev = sync_handle_line(&d, in + st);
        if (ev.kind == SYNC_EV_RESYNC) { resyncs++; sendl("GET\n"); }
        if (ev.kind == SYNC_EV_DROPPED) dropped++;
        if (ev.kind == SYNC_EV_LOADED) loads++;
        st = nl - in + 1;
    }
    memmove(in, in + st, inlen - st); inlen -= st; return 1;
}
static void flush_out(void) { char *o = sync_take_outgoing(&d); if (o) { sendl(o); free(o); } }
int main(int argc, char **argv) {
    if (argc < 5) return 1;
    const char *name = argv[1], *docn = argv[2]; int nops = atoi(argv[3]); srand(atoi(argv[4]));
    signal(SIGPIPE, SIG_IGN);
    sock = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = { 0 }; a.sin_family = AF_INET; a.sin_port = htons(PORT);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(sock, (struct sockaddr *)&a, sizeof a) < 0) { perror("connect"); return 1; }
    sync_init(&d); char b[256];
    snprintf(b, sizeof b, "LOGIN %s\nOPEN %s\n", name, docn); sendl(b);
    while (loads < 2) pump(100);       /* 'default' on connect, then our document */
    for (int i = 0; i < nops; i++) {
        char t[64]; snprintf(t, sizeof t, "%s-%d %s", name, i, (rand() % 3) ? "" : "  indented");
        int r = rand() % 100, n = d.n;
        if (n == 0 || r < 40) sync_local(&d, INSERT_OP, rand() % (n + 1), t);
        else if (r < 60) sync_local(&d, DELETE_OP, rand() % n, NULL);
        else if (r < 97) sync_local(&d, UPDATE_OP, rand() % n, t);
        else sendl(rand() % 2 ? "UNDO\n" : "REDO\n");
        flush_out(); pump(rand() % 3);
    }
    while (sync_busy(&d)) { flush_out(); pump(50); }
    printf("DONE\n"); fflush(stdout);
    for (;;) {                         /* keep in step until told to stop */
        struct pollfd f[2] = { { sock, POLLIN, 0 }, { 0, POLLIN, 0 } };
        poll(f, 2, 100);
        if (f[0].revents) pump(0);
        if (f[1].revents) { char c; if (read(0, &c, 1) <= 0) break; }
    }
    printf("REV %ld LINES %d RESYNCS %d DROPPED %d\n", d.rev, d.n, resyncs, dropped);
    for (int i = 0; i < d.n; i++) printf("%s\n", d.lines[i]);
    sync_free(&d);
    close(sock);
    return 0;
}
