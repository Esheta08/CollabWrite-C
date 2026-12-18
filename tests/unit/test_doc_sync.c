/*
 * Fuzz test of doc_sync.c, the editor's local copy.
 *
 * A simulated server (same rules as server.c: ot_transform_op over the edits
 * since the client's revision, ACK to the sender, APPLY to everyone else) and
 * NC clients using the real doc_sync. Clients type, delete characters, split
 * and join lines, and insert, delete and replace lines, mostly on the same
 * few lines so they collide; the server also makes changes of its own (like
 * UNDO, or a plain client's edits). Messages are delivered in random
 * interleavings. When everything has settled, every client's copy must equal
 * the server's text.
 *
 * Run with and without connections being cut. A cut loses everything still on
 * its way in either direction; the client keeps editing offline, reconnects
 * and merges. With connections cut and nothing ever deleted, the server must
 * end up with every typed character exactly once: none lost, none doubled.
 *
 * Each of those runs twice: with every kind of edit (a SPLIT or JOIN meeting a whole-line
 * edit of the same lines makes a client reload, which is allowed), and with
 * only what the editor sends while typing (CINS, CDEL, SPLIT, JOIN), which
 * must never need a reload unless the connection was cut.
 */
#include "doc_sync.h"
#include "ot.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NC 4
#define QMAX 20000
#define HMAX 100000

typedef struct { char *m[QMAX]; int h, t; } Q;
static void qpush(Q *q, const char *s) {
    if (q->t >= QMAX) { printf("queue overflow\n"); exit(1); }
    q->m[q->t++] = strdup(s);
}
static char *qpop(Q *q) { return q->h < q->t ? q->m[q->h++] : NULL; }
static int qlen(Q *q) { return q->t - q->h; }

/* The server's document and the edits that made each revision. */
static char *S[4096];
static int Sn;
static long Srev;
static OtOp H[HMAX];
static Q c2s[NC], s2c[NC];
static DocSync cl[NC];
static int resyncs, drops, acks, remotes, char_edits, splits, joins;
static int cutting;              /* connections get cut */
static long last_rev[NC];        /* the revision of each client's newest edit */
static int cuts, offline_edits, merges, lost, typed;
static int typing_only;          /* only CINS, CDEL, SPLIT and JOIN */

static const char *nm(int t) {
    static const char *names[] = { "INS", "DEL", "UPD", "CINS", "CDEL", "SPLIT", "JOIN" };
    return names[t];
}
static int type_of(const char *name) {
    for (int t = 0; t <= JOIN_OP; t++) if (strcmp(name, nm(t)) == 0) return t;
    printf("bad op %s\n", name);
    exit(1);
}
static int is_char(int t) { return t == CHAR_INSERT_OP || t == CHAR_DELETE_OP; }

static int s_valid(const OtOp *op) {
    if (op->line < 0 || op->line >= Sn + (op->type == INSERT_OP) - (op->type == JOIN_OP)) return 0;
    if (!is_char(op->type) && op->type != SPLIT_OP) return 1;
    int len = (int)strlen(S[op->line]);
    return op->col >= 0 && (op->type == CHAR_DELETE_OP ? op->col < len : op->col <= len);
}

static void s_apply(const OtOp *op, const char *text) {
    int p = op->line;
    switch (op->type) {
        case INSERT_OP:
            memmove(S + p + 1, S + p, sizeof(char *) * (size_t)(Sn - p));
            S[p] = strdup(text);
            Sn++;
            break;
        case DELETE_OP:
            free(S[p]);
            memmove(S + p, S + p + 1, sizeof(char *) * (size_t)(Sn - p - 1));
            Sn--;
            break;
        case UPDATE_OP:
            free(S[p]);
            S[p] = strdup(text);
            break;
        case SPLIT_OP:
            memmove(S + p + 2, S + p + 1, sizeof(char *) * (size_t)(Sn - p - 1));
            S[p + 1] = strdup(S[p] + op->col);
            S[p][op->col] = '\0';
            Sn++;
            break;
        case JOIN_OP: {
            size_t a = strlen(S[p]), b = strlen(S[p + 1]);
            S[p] = realloc(S[p], a + b + 1);
            memcpy(S[p] + a, S[p + 1], b + 1);
            free(S[p + 1]);
            memmove(S + p + 1, S + p + 2, sizeof(char *) * (size_t)(Sn - p - 2));
            Sn--;
            break;
        }
        default: {
            size_t len = strlen(S[p]), add = op->type == CHAR_INSERT_OP ? strlen(text) : 0;
            char *t = malloc(len + add + 1);
            memcpy(t, S[p], (size_t)op->col);
            if (add) {
                memcpy(t + op->col, text, add);
                memcpy(t + op->col + add, S[p] + op->col, len - (size_t)op->col + 1);
            } else {
                memcpy(t + op->col, S[p] + op->col + 1, len - (size_t)op->col);
            }
            free(S[p]);
            S[p] = t;
        }
    }
}

/* Apply, record and announce a change (sender gets ACK; -1 = no sender). */
static void s_change(OtOp op, const char *text, const char *user, int sender) {
    if (op.type == CHAR_INSERT_OP) op.len = (int)strlen(text);
    s_apply(&op, text);
    Srev++;
    if (Srev >= HMAX) { printf("history overflow\n"); exit(1); }
    H[Srev] = op;
    char buf[512];
    switch (op.type) {
        case DELETE_OP: snprintf(buf, sizeof buf, "APPLY %ld %s DEL %d", Srev, user, op.line); break;
        case CHAR_INSERT_OP: snprintf(buf, sizeof buf, "APPLY %ld %s CINS %d %d %s", Srev, user, op.line, op.col, text); break;
        case CHAR_DELETE_OP:
        case SPLIT_OP:
        case JOIN_OP: snprintf(buf, sizeof buf, "APPLY %ld %s %s %d %d", Srev, user, nm(op.type), op.line, op.col); break;
        default: snprintf(buf, sizeof buf, "APPLY %ld %s %s %d %s", Srev, user, nm(op.type), op.line, text);
    }
    for (int c = 0; c < NC; c++) if (c != sender) qpush(&s2c[c], buf);
    if (sender >= 0) {
        snprintf(buf, sizeof buf, "ACK %ld %s %d", Srev, nm(op.type), op.line);
        qpush(&s2c[sender], buf);
    }
}

static void s_send_doc(int c, int opened) {
    char b[64];
    if (opened) qpush(&s2c[c], "OPENED fuzz rev 0");
    snprintf(b, sizeof b, "DOC %d rev %ld", Sn, Srev);
    qpush(&s2c[c], b);
    for (int i = 0; i < Sn; i++) qpush(&s2c[c], S[i]);
}

/* "@rev OP line [col] [text]" from client c, handled like server.c does. */
static void s_process(int c) {
    char *m = qpop(&c2s[c]);
    if (!m) return;
    if (strcmp(m, "GET") == 0) { s_send_doc(c, 0); free(m); return; }
    if (strcmp(m, "RESUME") == 0) {
        char b[64];
        snprintf(b, sizeof b, "RESUME %ld", last_rev[c]);
        qpush(&s2c[c], b);
        s_send_doc(c, 0);
        free(m);
        return;
    }
    long base;
    char name[8];
    int off = 0;
    OtOp op = { 0, 0, 0, 0 };
    if (sscanf(m, "@%ld %7s %d%n", &base, name, &op.line, &off) != 3) { printf("bad msg %s\n", m); exit(1); }
    op.type = type_of(name);
    const char *rest = m + off;
    if (is_char(op.type) || op.type == SPLIT_OP) {
        int off2 = 0;
        if (sscanf(rest, " %d%n", &op.col, &off2) != 1) { printf("bad msg %s\n", m); exit(1); }
        rest += off2;
    }
    const char *text = *rest == ' ' ? rest + 1 : "";
    if (op.type == CHAR_INSERT_OP) op.len = (int)strlen(text);
    for (long r = base + 1; r <= Srev; r++) {
        if (ot_transform_op(&op, &H[r]) == OT_DROP) {
            qpush(&s2c[c], "CONFLICT dropped edit: it no longer applies");
            drops++;
            free(m);
            return;
        }
    }
    if (!s_valid(&op)) {
        qpush(&s2c[c], "CONFLICT dropped edit: invalid position");
        free(m);
        return;
    }
    if (op.type == JOIN_OP) op.col = (int)strlen(S[op.line]);   /* worked out by the server */
    char user[8];
    snprintf(user, sizeof user, "c%d", c);
    s_change(op, text, user, c);
    last_rev[c] = Srev;
    free(m);
}

static void c_consume(int c) {
    char *m = qpop(&s2c[c]);
    if (!m) return;
    SyncEvent ev = sync_handle_line(&cl[c], m);
    if (ev.kind == SYNC_EV_RESYNC) { resyncs++; qpush(&c2s[c], "GET"); }
    if (ev.kind == SYNC_EV_ACKED) acks++;
    if (ev.kind == SYNC_EV_LOADED && ev.merged) { merges++; lost += ev.dropped; }
    if (ev.kind == SYNC_EV_REMOTE) remotes++;
    free(m);
}

static void c_send(int c) {
    char *o = sync_take_outgoing(&cl[c]);
    if (o) {
        o[strlen(o) - 1] = 0;
        qpush(&c2s[c], o);
        free(o);
    }
}

/* Cut client c's connection, or reconnect it. */
static void c_cut(int c) {
    char *m;
    if (!cl[c].offline) {
        while ((m = qpop(&c2s[c]))) free(m);
        while ((m = qpop(&s2c[c]))) free(m);
        sync_disconnected(&cl[c]);
        cuts++;
    } else if (qlen(&c2s[c]) == 0) {          /* not reconnecting yet */
        while ((m = qpop(&s2c[c]))) free(m);  /* sent while nobody was connected */
        s_send_doc(c, 1);                     /* the server's greeting, to be ignored */
        qpush(&c2s[c], "RESUME");
    }
}

static int counter;

/* A line to edit: usually one of the first three, so edits collide. */
static int pick_line(int n) {
    return (rand() % 4 && n > 0) ? rand() % (n < 3 ? n : 3) : rand() % (n > 0 ? n : 1);
}

static void c_edit(int c) {
    DocSync *d = &cl[c];
    if (!sync_editable(d)) return;
    if (d->offline) offline_edits++;
    char text[32];
    int r = rand() % 24, n = d->n;
    if (typing_only && r >= 17) r = rand() % 17;
    if (n > 0 && (r == 12 || r == 13 || r == 14)) {   /* Enter */
        int line = pick_line(n);
        if (sync_split_line(d, line, rand() % ((int)strlen(d->lines[line]) + 1)) == 0) splits++;
        return;
    }
    if (n > 1 && (r == 15 || r == 16)) {               /* Backspace at the start of a line */
        if (sync_join_lines(d, pick_line(n - 1)) == 0) joins++;
        return;
    }
    if (n > 0 && r < 17) {                        /* typing within a line */
        int line = pick_line(n), len = (int)strlen(d->lines[line]);
        if (len > 0 && (r < 4 || len > 40) && !(typing_only && cutting)) {
            sync_delete_char(d, line, rand() % len);
        } else {
            int k = 1 + rand() % 3;
            for (int i = 0; i < k; i++) text[i] = (char)('a' + c * 5 + rand() % 5);
            text[k] = '\0';
            if (sync_insert_text(d, line, rand() % (len + 1), text) == 0) typed += k;
        }
        char_edits++;
        return;
    }
    if (typing_only) return;
    snprintf(text, sizeof text, "c%d_%d", c, counter++);
    if (n == 0 || r < 20) sync_local(d, INSERT_OP, rand() % (n + 1), text);
    else if (r < 22) sync_local(d, DELETE_OP, pick_line(n), NULL);
    else sync_local(d, UPDATE_OP, pick_line(n), text);
}

/* Changes made at the server's current positions: someone's UNDO or RESTORE,
 * or a plain client that doesn't send @rev. */
static void s_spontaneous(void) {
    char text[32];
    snprintf(text, sizeof text, "srv_%d", counter++);
    int r = rand() % 7;
    if (typing_only) r = 3 + rand() % 4;
    OtOp op = { INSERT_OP, 0, 0, 0 };
    if (r == 5 && Sn > 0) {
        op.type = SPLIT_OP;
        op.line = pick_line(Sn);
        op.col = rand() % ((int)strlen(S[op.line]) + 1);
    } else if (r == 6 && Sn > 1) {
        op.type = JOIN_OP;
        op.line = pick_line(Sn - 1);
        op.col = (int)strlen(S[op.line]);
    } else if (Sn == 0 && typing_only) {
        return;
    } else if (Sn == 0 || r == 0) { op.line = rand() % (Sn + 1); }
    else if (r == 1) { op.type = DELETE_OP; op.line = rand() % Sn; }
    else if (r == 2) { op.type = UPDATE_OP; op.line = pick_line(Sn); }
    else {
        op.line = pick_line(Sn);
        int len = (int)strlen(S[op.line]);
        if (r == 3 || len == 0 || (typing_only && cutting)) {
            op.type = CHAR_INSERT_OP;
            op.col = rand() % (len + 1);
            strcpy(text, "Z");
            typed++;
        }
        else { op.type = CHAR_DELETE_OP; op.col = rand() % len; }
    }
    s_change(op, text, "srv", -1);
}

static int run(int trials) {
    int bad = 0;
    resyncs = drops = acks = remotes = char_edits = splits = joins = 0;
    cuts = offline_edits = merges = lost = 0;
    for (int t = 0; t < trials; t++) {
        srand(t + 1);
        for (int i = 0; i < Sn; i++) free(S[i]);
        Sn = 0;
        Srev = 0;
        /* Starting text: in the document before any client connects, so no messages. */
        int initial = typing_only ? 1 + rand() % 4 : rand() % 5;
        for (int i = 0; i < initial; i++) {
            OtOp op = { INSERT_OP, i, 0, 0 };
            s_apply(&op, "hello");
        }
        typed = 5 * initial;
        for (int c = 0; c < NC; c++) {
            c2s[c].h = c2s[c].t = 0;
            s2c[c].h = s2c[c].t = 0;
            sync_init(&cl[c]);
            last_rev[c] = 0;
            s_send_doc(c, 1);
        }
        int steps = 50 + rand() % 400;
        for (int s = 0; s < steps; s++) {
            int r = rand() % 100, c = rand() % NC;
            if (cutting && rand() % (cl[c].offline ? 12 : 25) == 0) c_cut(c);
            if (r < 35) c_edit(c);
            else if (r < 55) c_send(c);
            else if (r < 78) s_process(c);
            else if (r < 96) c_consume(c);
            else s_spontaneous();
        }
        for (int guard = 0; guard < 100000; guard++) {   /* let everything settle */
            int active = 0;
            for (int c = 0; c < NC; c++) {
                if (cl[c].offline && !qlen(&c2s[c])) { c_cut(c); active = 1; }
                c_send(c);
                while (qlen(&c2s[c])) { s_process(c); active = 1; }
                while (qlen(&s2c[c])) { c_consume(c); active = 1; }
                if (sync_busy(&cl[c])) active = 1;
            }
            if (!active) break;
        }
        int chars = 0;
        for (int i = 0; i < Sn; i++) chars += (int)strlen(S[i]);
        if (cutting && typing_only && chars != typed) {
            if (bad++ < 5) printf("trial %d: %d characters typed, %d in the document\n", t, typed, chars);
        }
        for (int c = 0; c < NC; c++) {
            int same = cl[c].n == Sn && cl[c].rev == Srev && cl[c].base.n == Sn && !sync_busy(&cl[c]);
            for (int i = 0; same && i < Sn; i++)
                same = strcmp(cl[c].lines[i], S[i]) == 0 && strcmp(cl[c].base.lines[i], S[i]) == 0;
            if (!same) {
                if (bad < 5) {
                    printf("trial %d: client %d differs (n=%d vs %d, rev %ld vs %ld)\n",
                           t, c, cl[c].n, Sn, cl[c].rev, Srev);
                    for (int i = 0; i < Sn || i < cl[c].n; i++)
                        printf("   server [%s]  client [%s]\n", i < Sn ? S[i] : "-", i < cl[c].n ? cl[c].lines[i] : "-");
                }
                bad++;
            }
            sync_free(&cl[c]);
        }
        for (int c = 0; c < NC; c++) {
            for (int i = c2s[c].h; i < c2s[c].t; i++) free(c2s[c].m[i]);
            for (int i = s2c[c].h; i < s2c[c].t; i++) free(s2c[c].m[i]);
        }
    }
    for (int i = 0; i < Sn; i++) free(S[i]);
    Sn = 0;
    printf("%s, %d trials: %d local character edits, %d splits, %d joins, %d acked edits, "
           "%d remote changes applied, %d dropped, %d resyncs, %d mismatches\n",
           typing_only ? "typing only" : "all edits", trials, char_edits, splits, joins, acks,
           remotes, drops, resyncs, bad);
    if (cutting)
        printf("    %d connections cut, %d edits made offline, %d merges, %d unsent edits dropped\n",
               cuts, offline_edits, merges, lost);
    return bad + (splits == 0) + (joins == 0);
}

/* A scripted case: the exact messages for SPLIT and JOIN, and remote edits
 * moving across a split and a join that are still in flight. */
static int basics(void) {
    int fails = 0;
#define EXPECT(cond, what) do { if (!(cond)) { printf("basics: %s\n", what); fails++; } } while (0)
    DocSync d;
    sync_init(&d);
    char *init[] = { "hello world", "second" };
    sync_load(&d, 5, init, 2);
    EXPECT(sync_split_line(&d, 0, 5) == 0 && d.n == 3 && !strcmp(d.lines[0], "hello") &&
           !strcmp(d.lines[1], " world"), "split applied locally");
    char *o = sync_take_outgoing(&d);
    EXPECT(o && !strcmp(o, "@5 SPLIT 0 5\n"), "split message");
    free(o);
    char m1[] = "APPLY 6 bob CINS 0 11 !";         /* bob typed at the end of the old line */
    SyncEvent ev = sync_handle_line(&d, m1);
    EXPECT(ev.kind == SYNC_EV_REMOTE && ev.pos == 1 && ev.col == 6 && !strcmp(d.lines[1], " world!"),
           "remote typing follows the split");
    char m2[] = "ACK 7 SPLIT 0 5";
    EXPECT(sync_handle_line(&d, m2).kind == SYNC_EV_ACKED, "split acknowledged");
    EXPECT(sync_join_lines(&d, 1) == 0 && d.n == 2 && !strcmp(d.lines[1], " world!second"), "join applied locally");
    o = sync_take_outgoing(&d);
    EXPECT(o && !strcmp(o, "@7 JOIN 1\n"), "join message");
    free(o);
    char m3[] = "APPLY 8 bob JOIN 0 5";            /* bob joined the two lines above ours */
    ev = sync_handle_line(&d, m3);
    EXPECT(ev.kind == SYNC_EV_REMOTE && ev.type == JOIN_OP && d.n == 1 && !strcmp(d.lines[0], "hello world!second"),
           "remote join applied");
    EXPECT(d.has_inflight && d.inflight.pos == 0 && d.inflight.col == 12, "our join now meets at column 12");
    sync_free(&d);
    printf("scripted split/join: %d failures\n", fails);
    return fails;
}

int main(int argc, char **argv) {
    int trials = argc > 1 ? atoi(argv[1]) : 1000;
    int bad = basics();
    typing_only = 0;
    bad += run(trials);
    typing_only = 1;
    bad += run(trials);
    bad += resyncs;                       /* typing never needs a reload */
    cutting = 1;
    typing_only = 0;
    bad += run(trials);
    typing_only = 1;
    bad += run(trials) + lost;            /* typing is never dropped */
    return bad != 0;
}
