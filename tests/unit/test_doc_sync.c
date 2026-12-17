/* Simulated server (real ot_transform, same rules as server.c) + NC clients
 * (real doc_sync). Random interleavings; at the end all copies must match. */
#include "doc_sync.h"
#include "ot.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NC 4
#define QMAX 20000
typedef struct { char *m[QMAX]; int h, t; } Q;
static void qpush(Q *q, const char *s) { if (q->t >= QMAX) { printf("queue overflow\n"); exit(1); } q->m[q->t++] = strdup(s); }
static char *qpop(Q *q) { return q->h < q->t ? q->m[q->h++] : NULL; }
static int qlen(Q *q) { return q->t - q->h; }

static char *S[4096]; static int Sn; static long Srev;
static int Htype[100000], Hpos[100000]; static char Huser[100000][8];
static Q c2s[NC], s2c[NC];
static DocSync cl[NC];
static int resyncs, drops, acks, remotes;

static void s_apply(int type, int pos, const char *text) {
    if (type == INSERT_OP) { memmove(S + pos + 1, S + pos, sizeof(char*) * (Sn - pos)); S[pos] = strdup(text); Sn++; }
    else if (type == DELETE_OP) { free(S[pos]); memmove(S + pos, S + pos + 1, sizeof(char*) * (Sn - pos - 1)); Sn--; }
    else { free(S[pos]); S[pos] = strdup(text); }
}
static const char *nm(int t) { return t == INSERT_OP ? "INS" : t == DELETE_OP ? "DEL" : "UPD"; }
static void broadcast(int except, int type, int pos, const char *text, const char *user) {
    char buf[256];
    if (type == DELETE_OP) snprintf(buf, sizeof buf, "APPLY %ld %s DEL %d", Srev, user, pos);
    else snprintf(buf, sizeof buf, "APPLY %ld %s %s %d %s", Srev, user, nm(type), pos, text);
    for (int c = 0; c < NC; c++) if (c != except) qpush(&s2c[c], buf);
}
static void s_change(int type, int pos, const char *text, const char *user, int sender) {
    s_apply(type, pos, text); Srev++;
    Htype[Srev] = type; Hpos[Srev] = pos; snprintf(Huser[Srev], 8, "%s", user);
    broadcast(sender, type, pos, text, user);
    if (sender >= 0) { char b[64]; snprintf(b, sizeof b, "ACK %ld %s %d", Srev, nm(type), pos); qpush(&s2c[sender], b); }
}
static void s_send_doc(int c, int opened) {
    char b[64];
    if (opened) qpush(&s2c[c], "OPENED fuzz rev 0");
    snprintf(b, sizeof b, "DOC %d rev %ld", Sn, Srev); qpush(&s2c[c], b);
    for (int i = 0; i < Sn; i++) qpush(&s2c[c], S[i]);
}
static void s_process(int c) {
    char *m = qpop(&c2s[c]); if (!m) return;
    if (strcmp(m, "GET") == 0) { s_send_doc(c, 0); free(m); return; }
    long base; char op[4]; int pos, off = 0;
    if (sscanf(m, "@%ld %3s %d%n", &base, op, &pos, &off) != 3) { printf("bad msg %s\n", m); exit(1); }
    const char *text = m[off] == ' ' ? m + off + 1 : "";
    int type = strcmp(op, "INS") == 0 ? INSERT_OP : strcmp(op, "DEL") == 0 ? DELETE_OP : UPDATE_OP;
    char user[8]; snprintf(user, sizeof user, "c%d", c);
    for (long r = base + 1; r <= Srev; r++) {
        if (ot_transform(type, &pos, Htype[r], Hpos[r]) == OT_DROP) {
            char b[128]; snprintf(b, sizeof b, "CONFLICT dropped %s: that line was deleted by %s at rev %ld", op, Huser[r], r);
            qpush(&s2c[c], b); drops++; free(m); return;
        }
    }
    if (pos < 0 || pos >= Sn + (type == INSERT_OP)) {
        qpush(&s2c[c], "CONFLICT dropped: invalid position"); free(m); return;
    }
    s_change(type, pos, text, user, c);
    free(m);
}
static void c_consume(int c) {
    char *m = qpop(&s2c[c]); if (!m) return;
    SyncEvent ev = sync_handle_line(&cl[c], m);
    if (ev.kind == SYNC_EV_RESYNC) { resyncs++; qpush(&c2s[c], "GET"); }
    if (ev.kind == SYNC_EV_ACKED) acks++;
    if (ev.kind == SYNC_EV_REMOTE) remotes++;
    free(m);
}
static void c_send(int c) { char *o = sync_take_outgoing(&cl[c]); if (o) { o[strlen(o) - 1] = 0; qpush(&c2s[c], o); free(o); } }
static int counter;
static void c_edit(int c) {
    DocSync *d = &cl[c]; if (!d->loaded || d->load_next_doc) return;
    char text[32]; snprintf(text, sizeof text, "c%d_%d", c, counter++);
    int r = rand() % 10, n = d->n;
    if (n == 0 || r < 4) sync_local(d, INSERT_OP, rand() % (n + 1), text);
    else if (r < 6) sync_local(d, DELETE_OP, rand() % n, NULL);
    else sync_local(d, UPDATE_OP, rand() % n, text);
}
static void s_spontaneous(void) {   /* e.g. someone's UNDO / RESTORE: applied at current positions */
    char text[32]; snprintf(text, sizeof text, "srv_%d", counter++);
    int r = rand() % 3;
    if (Sn == 0 || r == 0) s_change(INSERT_OP, rand() % (Sn + 1), text, "srv", -1);
    else if (r == 1) s_change(DELETE_OP, rand() % Sn, NULL, "srv", -1);
    else s_change(UPDATE_OP, rand() % Sn, text, "srv", -1);
}
int main(int argc, char **argv) {
    int trials = argc > 1 ? atoi(argv[1]) : 1000, bad = 0;
    for (int t = 0; t < trials; t++) {
        srand(t + 1);
        for (int i = 0; i < Sn; i++) free(S[i]);
        Sn = 0;
        Srev = 0;
        /* Starting text: in the document before any client connects, so no messages. */
        int initial = rand() % 5;
        for (int i = 0; i < initial; i++) s_apply(INSERT_OP, i, "init");
        for (int c = 0; c < NC; c++) { c2s[c].h = c2s[c].t = 0; s2c[c].h = s2c[c].t = 0; sync_init(&cl[c]); s_send_doc(c, 1); }
        int steps = 50 + rand() % 400;
        for (int s = 0; s < steps; s++) {
            int r = rand() % 100, c = rand() % NC;
            if (r < 35) c_edit(c); else if (r < 55) c_send(c);
            else if (r < 78) s_process(c); else if (r < 96) c_consume(c); else s_spontaneous();
        }
        for (int guard = 0; guard < 100000; guard++) {   /* let everything settle */
            int active = 0;
            for (int c = 0; c < NC; c++) {
                c_send(c);
                while (qlen(&c2s[c])) { s_process(c); active = 1; }
                while (qlen(&s2c[c])) { c_consume(c); active = 1; }
                if (sync_busy(&cl[c])) active = 1;
            }
            if (!active) break;
        }
        for (int c = 0; c < NC; c++) {
            int same = cl[c].n == Sn && cl[c].rev == Srev;
            for (int i = 0; same && i < Sn; i++) same = strcmp(cl[c].lines[i], S[i]) == 0;
            if (!same) { if (bad < 5) printf("trial %d: client %d differs (n=%d vs %d, rev %ld vs %ld)\n", t, c, cl[c].n, Sn, cl[c].rev, Srev); bad++; }
            sync_free(&cl[c]);
        }
        for (int c = 0; c < NC; c++) {
            for (int i = c2s[c].h; i < c2s[c].t; i++) free(c2s[c].m[i]);
            for (int i = s2c[c].h; i < s2c[c].t; i++) free(s2c[c].m[i]);
        }
    }
    for (int i = 0; i < Sn; i++) free(S[i]);
    printf("%d trials: %d acked edits, %d remote changes applied, %d dropped, %d resyncs, %d mismatches\n", trials, acks, remotes, drops, resyncs, bad);
    return bad != 0 || resyncs != 0;
}
