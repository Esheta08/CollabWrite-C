#include "diff.h"

#include <stdlib.h>
#include <string.h>

char **split_lines(const char *text, int *n) {
    int cap = 16, count = 0;
    char **lines = malloc(sizeof(char *) * (size_t)cap);
    if (!lines) return NULL;
    const char *p = text ? text : "";
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (count == cap) {
            cap *= 2;
            char **grown = realloc(lines, sizeof(char *) * (size_t)cap);
            if (!grown) { free_lines(lines, count); return NULL; }
            lines = grown;
        }
        char *line = malloc(len + 1);
        if (!line) { free_lines(lines, count); return NULL; }
        memcpy(line, p, len);
        line[len] = '\0';
        lines[count++] = line;
        if (!nl) break;
        p = nl + 1;
    }
    *n = count;
    return lines;
}

void free_lines(char **lines, int n) {
    if (!lines) return;
    for (int i = 0; i < n; i++) free(lines[i]);
    free(lines);
}

static void push(DiffItem *out, int *k, char op, int ai, int bi) {
    out[*k].op = op;
    out[*k].a_index = ai;
    out[*k].b_index = bi;
    (*k)++;
}

int diff_lines(char **a, int n, char **b, int m, DiffItem **items, int *count) {
    /* Lines shared at the start and end never need the table. */
    int pre = 0;
    while (pre < n && pre < m && strcmp(a[pre], b[pre]) == 0) pre++;
    int suf = 0;
    while (suf < n - pre && suf < m - pre && strcmp(a[n - 1 - suf], b[m - 1 - suf]) == 0) suf++;

    int an = n - pre - suf, bm = m - pre - suf;   /* size of the changed middle */
    if ((long)(an + 1) * (long)(bm + 1) > DIFF_MAX_CELLS) return -1;

    DiffItem *out = malloc(sizeof(DiffItem) * (size_t)(n + m + 1));
    if (!out) return -1;

    /* L[i][j] = length of the LCS of a_mid[i..] and b_mid[j..]. */
    int w = bm + 1;
    int *L = calloc((size_t)(an + 1) * (size_t)w, sizeof(int));
    if (!L) { free(out); return -1; }
    for (int i = an - 1; i >= 0; i--) {
        for (int j = bm - 1; j >= 0; j--) {
            if (strcmp(a[pre + i], b[pre + j]) == 0)
                L[i * w + j] = L[(i + 1) * w + j + 1] + 1;
            else
                L[i * w + j] = L[(i + 1) * w + j] > L[i * w + j + 1] ? L[(i + 1) * w + j] : L[i * w + j + 1];
        }
    }

    int k = 0;
    for (int i = 0; i < pre; i++) push(out, &k, DIFF_SAME, i, i);

    /* Walk the table: keep common lines, otherwise take the step that keeps the
     * longest LCS (deletions first, so a changed line reads as - then +). */
    int i = 0, j = 0;
    while (i < an || j < bm) {
        if (i < an && j < bm && strcmp(a[pre + i], b[pre + j]) == 0) {
            push(out, &k, DIFF_SAME, pre + i, pre + j);
            i++; j++;
        } else if (j == bm || (i < an && L[(i + 1) * w + j] >= L[i * w + j + 1])) {
            push(out, &k, DIFF_DEL, pre + i, -1);
            i++;
        } else {
            push(out, &k, DIFF_ADD, -1, pre + j);
            j++;
        }
    }

    for (int s = 0; s < suf; s++) push(out, &k, DIFF_SAME, n - suf + s, m - suf + s);

    free(L);
    *items = out;
    *count = k;
    return 0;
}
