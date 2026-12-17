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
int main(void) {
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
    printf("200000 cases, %d drops, %d overwrites, %d failures\n", drops, overwrites, fails);
    return fails != 0;
}
