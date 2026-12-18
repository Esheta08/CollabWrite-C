/* Property test: a document is a list of unique line ids. Pick a document D,
 * an edit B made on D, and a chain of edits A1..Ak applied to D first.
 * Transform B through A1..Ak and apply it. Then:
 *   DEL/UPD: B must hit the same line id it targeted in D, or be dropped
 *            exactly when that line was deleted by some Ai.
 *   INS:     every line of D that was above B's position must still be above
 *            the new line, and every line at/below it must still be below. */
#include "ot.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MAXL 64
typedef struct { int v[MAXL]; int n; } Doc;
static int next_id = 1000;
static void apply(Doc *d, int type, int pos, int id) {
    if (type == INSERT_OP) { memmove(d->v + pos + 1, d->v + pos, sizeof(int) * (d->n - pos)); d->v[pos] = id; d->n++; }
    else if (type == DELETE_OP) { memmove(d->v + pos, d->v + pos + 1, sizeof(int) * (d->n - pos - 1)); d->n--; }
    else d->v[pos] = id;   /* update: line gets new content id */
}
static int find(Doc *d, int id) { for (int i = 0; i < d->n; i++) if (d->v[i] == id) return i; return -1; }
static int line_properties(void) {
    srand(1); int fails = 0, drops = 0, overwrites = 0;
    for (int t = 0; t < 200000; t++) {
        Doc D; D.n = rand() % 8; for (int i = 0; i < D.n; i++) D.v[i] = i + 1;
        int bt = rand() % 3; if (D.n == 0) bt = INSERT_OP;
        int bp = bt == INSERT_OP ? rand() % (D.n + 1) : rand() % D.n;
        int target = bt == INSERT_OP ? -1 : D.v[bp];
        Doc S = D; int k = rand() % 5; int ta[5], tp[5]; int target_deleted = 0, target_updated = 0;
        for (int i = 0; i < k; i++) {
            ta[i] = rand() % 3; if (S.n == 0) ta[i] = INSERT_OP;
            tp[i] = ta[i] == INSERT_OP ? rand() % (S.n + 1) : rand() % S.n;
            if (ta[i] == DELETE_OP && S.v[tp[i]] == target) target_deleted = 1;
            if (ta[i] == UPDATE_OP && S.v[tp[i]] == target) { target_updated = 1; target = next_id; }
            apply(&S, ta[i], tp[i], ta[i] == DELETE_OP ? 0 : next_id++);
            if (ta[i] == UPDATE_OP && target == next_id - 1) {} /* tracked above */
        }
        int p = bp, res = OT_KEEP, saw_over = 0;
        for (int i = 0; i < k && res != OT_DROP; i++) {
            res = ot_transform(bt, &p, ta[i], tp[i]);
            if (res == OT_OVERWRITE) saw_over = 1;
        }
        if (res == OT_DROP) { drops++; if (!target_deleted || bt == INSERT_OP) { fails++; printf("bad drop t=%d\n", t); } continue; }
        if (bt != INSERT_OP && target_deleted) { fails++; printf("missed drop t=%d\n", t); continue; }
        if (bt == INSERT_OP ? (p < 0 || p > S.n) : (p < 0 || p >= S.n)) { fails++; printf("out of range t=%d\n", t); continue; }
        if (bt != INSERT_OP) {
            if (S.v[p] != target) { fails++; printf("wrong line t=%d\n", t); }
            if (saw_over != (bt == UPDATE_OP && target_updated)) { fails++; printf("overwrite flag t=%d\n", t); }
            overwrites += saw_over;
        } else {
            apply(&S, INSERT_OP, p, -7);
            int at = find(&S, -7);
            for (int i = 0; i < D.n; i++) {
                int w = find(&S, D.v[i]); if (w < 0) continue;
                if ((i < bp && w > at) || (i >= bp && w < at)) { fails++; printf("insert order t=%d\n", t); break; }
            }
        }
    }
    printf("whole lines: 200000 cases, %d drops, %d overwrites, %d failures\n", drops, overwrites, fails);
    return fails;
}

/*
 * Character edits. Every line and every character has a unique id. Pick a
 * document D, a CINS or CDEL made on D, and a chain of random edits of all
 * five kinds applied to D first. After adjusting the edit with
 * ot_transform_op through the chain:
 *   - it is dropped exactly when what it refers to is gone: its line was
 *     deleted or replaced (UPD), or, for CDEL, its character was deleted;
 *   - CDEL removes exactly the character it meant;
 *   - CINS lands in the same line, after every surviving character that was
 *     before its column in D and before every one that was after it.
 */
#define CL 6
#define CC 48
typedef struct { int n, id[CL], len[CL], ch[CL][CC]; } Text;
static int fresh = 1;

static void text_apply(Text *t, const OtOp *op, int *inserted) {
    int p = op->line;
    switch (op->type) {
        case INSERT_OP:
        case UPDATE_OP:
            if (op->type == INSERT_OP) {
                memmove(t->id + p + 1, t->id + p, sizeof(int) * (size_t)(t->n - p));
                memmove(t->len + p + 1, t->len + p, sizeof(int) * (size_t)(t->n - p));
                memmove(t->ch + p + 1, t->ch + p, sizeof(t->ch[0]) * (size_t)(t->n - p));
                t->n++;
            }
            t->id[p] = fresh++;
            t->len[p] = rand() % 4;
            for (int i = 0; i < t->len[p]; i++) t->ch[p][i] = fresh++;
            break;
        case DELETE_OP:
            memmove(t->id + p, t->id + p + 1, sizeof(int) * (size_t)(t->n - p - 1));
            memmove(t->len + p, t->len + p + 1, sizeof(int) * (size_t)(t->n - p - 1));
            memmove(t->ch + p, t->ch + p + 1, sizeof(t->ch[0]) * (size_t)(t->n - p - 1));
            t->n--;
            break;
        case CHAR_INSERT_OP:
            memmove(t->ch[p] + op->col + op->len, t->ch[p] + op->col, sizeof(int) * (size_t)(t->len[p] - op->col));
            for (int i = 0; i < op->len; i++) t->ch[p][op->col + i] = inserted ? inserted[i] : fresh++;
            t->len[p] += op->len;
            break;
        case CHAR_DELETE_OP:
            memmove(t->ch[p] + op->col, t->ch[p] + op->col + 1, sizeof(int) * (size_t)(t->len[p] - op->col - 1));
            t->len[p]--;
            break;
    }
}

static int random_edit(const Text *t, OtOp *op) {
    int r = rand() % 5;
    op->col = op->len = 0;
    if (t->n == 0 || (r == 0 && t->n < CL)) { op->type = INSERT_OP; op->line = rand() % (t->n + 1); return t->n < CL; }
    op->line = rand() % t->n;
    if (r == 1) { op->type = DELETE_OP; return 1; }
    if (r == 2) { op->type = UPDATE_OP; return 1; }
    int len = t->len[op->line];
    if (r == 3 || len == 0) {
        op->type = CHAR_INSERT_OP;
        op->col = rand() % (len + 1);
        op->len = 1 + rand() % 3;
        return len + op->len <= CC;
    }
    op->type = CHAR_DELETE_OP;
    op->col = rand() % len;
    return 1;
}

static int find_line(const Text *t, int id) {
    for (int i = 0; i < t->n; i++) if (t->id[i] == id) return i;
    return -1;
}
static int find_char(const Text *t, int line, int id) {
    for (int i = 0; i < t->len[line]; i++) if (t->ch[line][i] == id) return i;
    return -1;
}

static int char_properties(void) {
    srand(2);
    int fails = 0, drops = 0, kept = 0;
    for (int t = 0; t < 200000; t++) {
        Text D;
        D.n = 1 + rand() % 4;
        for (int i = 0; i < D.n; i++) {
            D.id[i] = fresh++;
            D.len[i] = rand() % 6;
            for (int k = 0; k < D.len[i]; k++) D.ch[i][k] = fresh++;
        }
        /* The edit made on D. */
        OtOp x = { 0, rand() % D.n, 0, 0 };
        int len = D.len[x.line];
        if (len > 0 && rand() % 2) { x.type = CHAR_DELETE_OP; x.col = rand() % len; }
        else { x.type = CHAR_INSERT_OP; x.col = rand() % (len + 1); x.len = 2; }
        int line_id = D.id[x.line], target = x.type == CHAR_DELETE_OP ? D.ch[x.line][x.col] : 0;
        int dline = x.line, dcol = x.col;

        /* Other edits applied first. */
        Text S = D;
        OtOp chain[6];
        int k = rand() % 6;
        for (int i = 0; i < k; i++) {
            if (!random_edit(&S, &chain[i])) { k = i; break; }
            text_apply(&S, &chain[i], NULL);
        }
        int res = OT_KEEP;
        for (int i = 0; i < k && res != OT_DROP; i++) res = ot_transform_op(&x, &chain[i]);

        int where = find_line(&S, line_id);
        int gone = where < 0 || (x.type == CHAR_DELETE_OP && find_char(&S, where, target) < 0);
        if (res == OT_DROP) {
            drops++;
            if (!gone) { fails++; if (fails < 5) printf("dropped but still there, case %d\n", t); }
            continue;
        }
        kept++;
        if (gone) { fails++; if (fails < 5) printf("not dropped though gone, case %d\n", t); continue; }
        if (x.line != where) { fails++; if (fails < 5) printf("wrong line, case %d\n", t); continue; }
        if (x.type == CHAR_DELETE_OP) {
            if (S.ch[where][x.col] != target) { fails++; if (fails < 5) printf("deleted wrong character, case %d\n", t); }
            continue;
        }
        if (x.col < 0 || x.col > S.len[where]) { fails++; if (fails < 5) printf("column out of range, case %d\n", t); continue; }
        int mine[2] = { -1, -2 };
        text_apply(&S, &x, mine);
        int at = find_char(&S, where, -1);
        for (int i = 0; i < D.len[dline]; i++) {
            int w = find_char(&S, where, D.ch[dline][i]);
            if (w < 0) continue;              /* deleted meanwhile */
            if ((i < dcol && w > at) || (i >= dcol && w < at)) {
                fails++;
                if (fails < 5) printf("inserted text in the wrong place, case %d\n", t);
                break;
            }
        }
    }
    printf("characters: 200000 cases, %d kept, %d drops, %d failures\n", kept, drops, fails);
    return fails;
}

/*
 * Convergence. A client has applied its edit L; the server applied R first.
 * The server applies L adjusted with ot_transform_op, the client applies R
 * adjusted with ot_transform_remote. Both must end with the same text, for
 * every pair of the seven kinds of edit. (OT_RESYNC is allowed only where a
 * SPLIT or JOIN meets a whole-line edit of the same lines.) A JOIN's column
 * must still be the length of its first line wherever it is applied.
 */
#define ML 12
#define MC 40
typedef struct { int n, len[ML], ch[ML][MC]; } Lines;

/* The text an INS, UPD or CINS made with this tag carries. */
static int content_len(const OtOp *o, int tag) {
    return o->type == CHAR_INSERT_OP ? o->len : tag % 3;
}

static int lines_apply(Lines *d, const OtOp *o, int tag) {
    int p = o->line, c = o->col, add = content_len(o, tag);
    switch (o->type) {
        case INSERT_OP:
            if (p < 0 || p > d->n || d->n == ML) return 0;
            memmove(d->len + p + 1, d->len + p, sizeof(int) * (size_t)(d->n - p));
            memmove(d->ch + p + 1, d->ch + p, sizeof(d->ch[0]) * (size_t)(d->n - p));
            d->n++;
            /* fall through: set its text */
        case UPDATE_OP:
            if (p < 0 || p >= d->n) return 0;
            d->len[p] = add;
            for (int i = 0; i < add; i++) d->ch[p][i] = tag * 100 + i;
            return 1;
        case DELETE_OP:
            if (p < 0 || p >= d->n) return 0;
            memmove(d->len + p, d->len + p + 1, sizeof(int) * (size_t)(d->n - p - 1));
            memmove(d->ch + p, d->ch + p + 1, sizeof(d->ch[0]) * (size_t)(d->n - p - 1));
            d->n--;
            return 1;
        case CHAR_INSERT_OP:
            if (p < 0 || p >= d->n || c < 0 || c > d->len[p] || d->len[p] + add > MC) return 0;
            memmove(d->ch[p] + c + add, d->ch[p] + c, sizeof(int) * (size_t)(d->len[p] - c));
            for (int i = 0; i < add; i++) d->ch[p][c + i] = tag * 100 + i;
            d->len[p] += add;
            return 1;
        case CHAR_DELETE_OP:
            if (p < 0 || p >= d->n || c < 0 || c >= d->len[p]) return 0;
            memmove(d->ch[p] + c, d->ch[p] + c + 1, sizeof(int) * (size_t)(d->len[p] - c - 1));
            d->len[p]--;
            return 1;
        case SPLIT_OP: {
            if (p < 0 || p >= d->n || c < 0 || c > d->len[p] || d->n == ML) return 0;
            int right[MC], rn = d->len[p] - c;
            memcpy(right, d->ch[p] + c, sizeof(int) * (size_t)rn);
            d->len[p] = c;
            memmove(d->len + p + 2, d->len + p + 1, sizeof(int) * (size_t)(d->n - p - 1));
            memmove(d->ch + p + 2, d->ch + p + 1, sizeof(d->ch[0]) * (size_t)(d->n - p - 1));
            d->n++;
            d->len[p + 1] = rn;
            memcpy(d->ch[p + 1], right, sizeof(int) * (size_t)rn);
            return 1;
        }
        case JOIN_OP:
            if (p < 0 || p + 1 >= d->n || c != d->len[p] || c + d->len[p + 1] > MC) return 0;
            memcpy(d->ch[p] + c, d->ch[p + 1], sizeof(int) * (size_t)d->len[p + 1]);
            d->len[p] += d->len[p + 1];
            memmove(d->len + p + 1, d->len + p + 2, sizeof(int) * (size_t)(d->n - p - 2));
            memmove(d->ch + p + 1, d->ch + p + 2, sizeof(d->ch[0]) * (size_t)(d->n - p - 2));
            d->n--;
            return 1;
    }
    return 0;
}

static const int KINDS[7] = { INSERT_OP, DELETE_OP, UPDATE_OP, CHAR_INSERT_OP, CHAR_DELETE_OP, SPLIT_OP, JOIN_OP };

/* A random edit that is valid on d (kinds: how many of KINDS to pick from). */
static OtOp lines_random_edit(const Lines *d, int kinds) {
    for (;;) {
        OtOp o = { KINDS[rand() % kinds], 0, 0, 0 };
        if (o.type == INSERT_OP) { o.line = rand() % (d->n + 1); return o; }
        if (d->n == 0) continue;
        o.line = rand() % d->n;
        int len = d->len[o.line];
        switch (o.type) {
            case CHAR_INSERT_OP: o.col = rand() % (len + 1); o.len = 1 + rand() % 2; return o;
            case CHAR_DELETE_OP: if (len == 0) continue; o.col = rand() % len; return o;
            case SPLIT_OP: o.col = rand() % (len + 1); return o;
            case JOIN_OP: if (o.line + 1 >= d->n) continue; o.col = len; return o;
            default: return o;
        }
    }
}

static int lines_equal(const Lines *a, const Lines *b) {
    if (a->n != b->n) return 0;
    for (int i = 0; i < a->n; i++)
        if (a->len[i] != b->len[i] || memcmp(a->ch[i], b->ch[i], sizeof(int) * (size_t)a->len[i])) return 0;
    return 1;
}

static int convergence(void) {
    srand(3);
    int fails = 0, resyncs = 0, cases = 500000;
    for (int t = 0; t < cases; t++) {
        Lines D = { 0 };
        D.n = 1 + rand() % 4;
        int id = 1;
        for (int i = 0; i < D.n; i++) {
            D.len[i] = rand() % 5;
            for (int k = 0; k < D.len[i]; k++) D.ch[i][k] = id++;
        }
        OtOp L = lines_random_edit(&D, 7), R = lines_random_edit(&D, 7);

        Lines S = D, C = D;               /* the server's copy and the client's */
        OtOp L2 = L, R2 = R;
        lines_apply(&S, &R, 2);
        int sres = ot_transform_op(&L2, &R);
        if (sres != OT_DROP && !lines_apply(&S, &L2, 1)) {
            fails++;
            if (fails < 5) printf("server: adjusted edit invalid, case %d (L %d R %d)\n", t, L.type, R.type);
            continue;
        }
        /* Dropped exactly when a SPLIT or JOIN meets a whole-line edit of
         * its lines (or of the same JOIN, or an INS between its lines). */
        int expect_drop = -1;                  /* -1: not checked here */
        const OtOp *sj = (L.type == SPLIT_OP || L.type == JOIN_OP) ? &L : (R.type == SPLIT_OP || R.type == JOIN_OP) ? &R : NULL;
        const OtOp *other = sj == &L ? &R : &L;
        if (sj && other->type <= UPDATE_OP) {
            int last = sj->line + (sj->type == JOIN_OP);
            if (other->type == INSERT_OP)
                expect_drop = L.type == JOIN_OP && R.line == L.line + 1;
            else
                expect_drop = other->line >= sj->line && other->line <= last;
        } else if (L.type == JOIN_OP && R.type == JOIN_OP) {
            expect_drop = L.line == R.line;
        }
        if (expect_drop >= 0 && expect_drop != (sres == OT_DROP)) {
            fails++;
            if (fails < 5) printf("%s, case %d (L %d %d, R %d %d)\n", expect_drop ? "not dropped" : "dropped",
                                  t, L.type, L.line, R.type, R.line);
        }
        /* An INS between two lines that get joined goes after the joined line. */
        if (L.type == INSERT_OP && R.type == JOIN_OP && L.line == R.line + 1 && L2.line != R.line + 1) {
            fails++;
            if (fails < 5) printf("INS between joined lines misplaced, case %d\n", t);
        }

        lines_apply(&C, &L, 1);
        int cres = ot_transform_remote(&R2, &L);
        if (cres == OT_RESYNC) {
            resyncs++;
            int structural = L.type == SPLIT_OP || L.type == JOIN_OP || R.type == SPLIT_OP || R.type == JOIN_OP;
            int whole = L.type <= UPDATE_OP || R.type <= UPDATE_OP;
            if (!structural || !whole) { fails++; if (fails < 5) printf("needless resync, case %d\n", t); }
            continue;
        }
        if (cres != OT_DROP && !lines_apply(&C, &R2, 2)) {
            fails++;
            if (fails < 5) printf("client: adjusted edit invalid, case %d (L %d R %d)\n", t, L.type, R.type);
            continue;
        }
        if (!lines_equal(&S, &C)) {
            fails++;
            if (fails < 5) printf("copies differ, case %d (L %d %d %d, R %d %d %d)\n", t,
                                  L.type, L.line, L.col, R.type, R.line, R.col);
        }
    }
    printf("convergence: %d cases, %d resyncs, %d failures\n", cases, resyncs, fails);
    return fails;
}

/*
 * Line breaks keep text in place. Read a document as one stream of
 * characters and line-breaks, each with an id. Pick an edit x of kind CINS,
 * CDEL, SPLIT or JOIN made on D, and a chain of such edits by others applied
 * first. After ot_transform_op through the chain:
 *   CDEL / JOIN: removes the same character / line-break, or is dropped
 *                exactly when that one is already gone;
 *   CINS / SPLIT: lands after every surviving token that was before it in D
 *                and before every one that was after it.
 */
typedef struct { int n, len[ML], ch[ML][MC], brk[ML]; } Stream;   /* brk[i]: break after line i */

static int stream_apply(Stream *d, const OtOp *o, int first_id) {
    int p = o->line, c = o->col;
    switch (o->type) {
        case CHAR_INSERT_OP:
            memmove(d->ch[p] + c + o->len, d->ch[p] + c, sizeof(int) * (size_t)(d->len[p] - c));
            for (int i = 0; i < o->len; i++) d->ch[p][c + i] = first_id + i;
            d->len[p] += o->len;
            return 1;
        case CHAR_DELETE_OP:
            memmove(d->ch[p] + c, d->ch[p] + c + 1, sizeof(int) * (size_t)(d->len[p] - c - 1));
            d->len[p]--;
            return 1;
        case SPLIT_OP: {
            int rn = d->len[p] - c, right[MC];
            memcpy(right, d->ch[p] + c, sizeof(int) * (size_t)rn);
            memmove(d->len + p + 2, d->len + p + 1, sizeof(int) * (size_t)(d->n - p - 1));
            memmove(d->ch + p + 2, d->ch + p + 1, sizeof(d->ch[0]) * (size_t)(d->n - p - 1));
            memmove(d->brk + p + 1, d->brk + p, sizeof(int) * (size_t)(d->n - p));
            d->n++;
            d->len[p] = c;
            d->len[p + 1] = rn;
            memcpy(d->ch[p + 1], right, sizeof(int) * (size_t)rn);
            d->brk[p] = first_id;
            return 1;
        }
        case JOIN_OP:
            memcpy(d->ch[p] + d->len[p], d->ch[p + 1], sizeof(int) * (size_t)d->len[p + 1]);
            d->len[p] += d->len[p + 1];
            memmove(d->len + p + 1, d->len + p + 2, sizeof(int) * (size_t)(d->n - p - 2));
            memmove(d->ch + p + 1, d->ch + p + 2, sizeof(d->ch[0]) * (size_t)(d->n - p - 2));
            memmove(d->brk + p, d->brk + p + 1, sizeof(int) * (size_t)(d->n - p - 1));
            d->n--;
            return 1;
    }
    return 0;
}

/* Flatten into tokens; returns the count. */
static int stream_tokens(const Stream *d, int *out) {
    int k = 0;
    for (int i = 0; i < d->n; i++) {
        for (int j = 0; j < d->len[i]; j++) out[k++] = d->ch[i][j];
        if (i + 1 < d->n) out[k++] = d->brk[i];
    }
    return k;
}

static int token_index(const int *tok, int n, int id) {
    for (int i = 0; i < n; i++) if (tok[i] == id) return i;
    return -1;
}

static int stream_properties(void) {
    srand(4);
    int fails = 0, drops = 0, cases = 200000, sid = 1;
    for (int t = 0; t < cases; t++) {
        Stream D;
        D.n = 1 + rand() % 4;
        for (int i = 0; i < D.n; i++) {
            D.len[i] = rand() % 5;
            for (int k = 0; k < D.len[i]; k++) D.ch[i][k] = sid++;
            D.brk[i] = sid++;
        }
        Lines shape = { D.n, { 0 }, { { 0 } } };
        for (int i = 0; i < D.n; i++) shape.len[i] = D.len[i];

        OtOp x;
        do x = lines_random_edit(&shape, 7); while (x.type <= UPDATE_OP);
        if (x.type == CHAR_INSERT_OP) x.len = 2;
        int target = x.type == CHAR_DELETE_OP ? D.ch[x.line][x.col] : x.type == JOIN_OP ? D.brk[x.line] : 0;
        int dtok[ML * (MC + 1)], dn = stream_tokens(&D, dtok);
        int before = x.col;               /* tokens of D before x's place */
        for (int i = 0; i < x.line; i++) before += D.len[i] + 1;

        Stream S = D;
        OtOp chain[5];
        int k = rand() % 6, res = OT_KEEP;
        for (int i = 0; i < k; i++) {
            Lines sh = { S.n, { 0 }, { { 0 } } };
            for (int j = 0; j < S.n; j++) sh.len[j] = S.len[j];
            do chain[i] = lines_random_edit(&sh, 7);
            while (chain[i].type <= UPDATE_OP || (chain[i].type == SPLIT_OP && S.n >= ML - 1));
            stream_apply(&S, &chain[i], sid);
            sid += 4;
        }
        for (int i = 0; i < k && res != OT_DROP; i++) res = ot_transform_op(&x, &chain[i]);

        int stok[ML * (MC + 1)], sn = stream_tokens(&S, stok);
        if (x.type == CHAR_DELETE_OP || x.type == JOIN_OP) {
            int gone = token_index(stok, sn, target) < 0;
            if (res == OT_DROP) {
                drops++;
                if (!gone) { fails++; if (fails < 5) printf("stream: dropped but still there, case %d\n", t); }
                continue;
            }
            if (gone) { fails++; if (fails < 5) printf("stream: not dropped though gone, case %d\n", t); continue; }
            int ok = x.line >= 0 && x.line < S.n &&
                     (x.type == CHAR_DELETE_OP ? x.col >= 0 && x.col < S.len[x.line] && S.ch[x.line][x.col] == target
                                               : x.line + 1 < S.n && S.brk[x.line] == target && x.col == S.len[x.line]);
            if (!ok) { fails++; if (fails < 5) printf("stream: removes the wrong token, case %d\n", t); }
            continue;
        }
        if (res == OT_DROP || x.line < 0 || x.line >= S.n || x.col < 0 || x.col > S.len[x.line]) {
            fails++;
            if (fails < 5) printf("stream: insert dropped or out of range, case %d\n", t);
            continue;
        }
        stream_apply(&S, &x, -100);
        sn = stream_tokens(&S, stok);
        int at = token_index(stok, sn, -100);
        for (int i = 0; i < dn; i++) {
            int w = token_index(stok, sn, dtok[i]);
            if (w < 0) continue;
            if ((i < before && w > at) || (i >= before && w < at)) {
                fails++;
                if (fails < 5) printf("stream: %s in the wrong place, case %d\n",
                                      x.type == SPLIT_OP ? "line-break" : "text", t);
                break;
            }
        }
    }
    printf("line-breaks: %d cases, %d drops, %d failures\n", cases, drops, fails);
    return fails;
}

int main(void) {
    int fails = line_properties() + char_properties() + convergence() + stream_properties();
    return fails != 0;
}
