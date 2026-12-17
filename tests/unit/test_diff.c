/* diff_lines: applying the edit script to a must give b, on 20000 random pairs. */
#include "diff.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Apply the edit script as DEL/INS at a moving position and check we get b. */
static int check(const char *ta, const char *tb, int show) {
    int n, m, cnt; char **a = split_lines(ta, &n), **b = split_lines(tb, &m); DiffItem *it;
    if (diff_lines(a, n, b, m, &it, &cnt)) { printf("diff failed\n"); return 0; }
    char *doc[256]; int len = 0; for (int i = 0; i < n; i++) doc[len++] = a[i];
    int k = 0;
    for (int x = 0; x < cnt; x++) {
        if (show) printf("%c %s\n", it[x].op, it[x].op == '+' ? b[it[x].b_index] : a[it[x].a_index]);
        if (it[x].op == '=') k++;
        else if (it[x].op == '-') { memmove(doc + k, doc + k + 1, sizeof(char*) * (len - k - 1)); len--; }
        else { memmove(doc + k + 1, doc + k, sizeof(char*) * (len - k)); doc[k++] = b[it[x].b_index]; len++; }
    }
    int ok = (len == m);
    for (int i = 0; ok && i < m; i++) ok = strcmp(doc[i], b[i]) == 0;
    free(it); free_lines(a, n); free_lines(b, m);
    if (!ok) printf("MISMATCH: [%s] -> [%s]\n", ta, tb);
    return ok;
}
int main(void) {
    int ok = check("a\nb\nc\nd\n", "a\nx\nc\nd\ne\n", 0);
    ok &= check("", "", 0); ok &= check("", "a\nb\n", 0); ok &= check("a\nb\n", "", 0);
    srand(42);
    for (int t = 0; t < 20000; t++) {
        char A[600] = "", B[600] = ""; int n = rand() % 12, m = rand() % 12;
        for (int i = 0; i < n; i++) { char l[8]; snprintf(l, sizeof l, "%c\n", 'a' + rand() % 4); strcat(A, l); }
        for (int i = 0; i < m; i++) { char l[8]; snprintf(l, sizeof l, "%c\n", 'a' + rand() % 4); strcat(B, l); }
        ok &= check(A, B, 0);
    }
    printf(ok ? "diff: all random cases OK\n" : "diff: FAILURES\n");
    return !ok;
}
