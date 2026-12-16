#ifndef DIFF_H
#define DIFF_H

/*
 * Line-based diff using the longest common subsequence (LCS) of lines,
 * the same idea the Unix `diff` tool is built on.
 */

/* Split text into lines on '\n' (a trailing '\n' does not start an extra line).
 * Returns an array of *n malloc'd strings (free with free_lines), or NULL on error. */
char **split_lines(const char *text, int *n);
void free_lines(char **lines, int n);

#define DIFF_SAME '='
#define DIFF_DEL  '-'   /* line only in a (old) */
#define DIFF_ADD  '+'   /* line only in b (new) */

typedef struct {
    char op;        /* DIFF_SAME, DIFF_DEL or DIFF_ADD */
    int a_index;    /* line number in a (DIFF_SAME, DIFF_DEL), else -1 */
    int b_index;    /* line number in b (DIFF_SAME, DIFF_ADD), else -1 */
} DiffItem;

/*
 * Compute a shortest edit script turning a[0..n) into b[0..m).
 * On success returns 0 and a malloc'd array of *count items in document order.
 * Returns -1 if out of memory, or if the changed region is too large for the
 * O(n*m) table (more than DIFF_MAX_CELLS cells after skipping the common
 * beginning and end).
 */
#define DIFF_MAX_CELLS 4000000L
int diff_lines(char **a, int n, char **b, int m, DiffItem **items, int *count);

#endif
