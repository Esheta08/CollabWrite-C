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

int main(void) {
    int fails = line_properties() + char_properties();
    return fails != 0;
}
