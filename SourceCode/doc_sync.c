#include "doc_sync.h"
#include "diff.h"
#include "ot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *xstrdup(const char *s) {
    char *d = strdup(s ? s : "");
    if (!d) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    return d;
}

static void *xrealloc(void *p, size_t size) {
    void *q = realloc(p, size);
    if (!q) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    return q;
}

/* ---------- a copy of the text ---------- */

static void lines_insert(SyncText *s, int pos, const char *text) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 64;
        s->lines = xrealloc(s->lines, sizeof(char *) * (size_t)s->cap);
    }
    memmove(s->lines + pos + 1, s->lines + pos, sizeof(char *) * (size_t)(s->n - pos));
    s->lines[pos] = xstrdup(text);
    s->n++;
}

static void lines_delete(SyncText *s, int pos) {
    free(s->lines[pos]);
    memmove(s->lines + pos, s->lines + pos + 1, sizeof(char *) * (size_t)(s->n - pos - 1));
    s->n--;
}

static void lines_update(SyncText *s, int pos, const char *text) {
    free(s->lines[pos]);
    s->lines[pos] = xstrdup(text);
}

static int is_char_op(int type) {
    return type == CHAR_INSERT_OP || type == CHAR_DELETE_OP;
}

/* Edits whose message carries a column: CINS, CDEL, SPLIT and JOIN. */
static int has_col(int type) {
    return is_char_op(type) || type == SPLIT_OP || type == JOIN_OP;
}

static int valid_op(const SyncText *s, int type, int pos, int col) {
    if (pos < 0 || pos >= s->n + (type == INSERT_OP ? 1 : 0) - (type == JOIN_OP ? 1 : 0)) return 0;
    if (!has_col(type)) return 1;
    int len = (int)strlen(s->lines[pos]);
    if (type == JOIN_OP) return col == len;      /* where the two lines meet */
    return col >= 0 && (type == CHAR_DELETE_OP ? col < len : col <= len);
}

/* text with ins inserted at column col, or with the character at col removed (ins NULL). */
static char *splice(const char *text, int col, const char *ins) {
    size_t len = strlen(text), add = ins ? strlen(ins) : 0;
    char *out = xrealloc(NULL, len + add + 1);
    memcpy(out, text, (size_t)col);
    if (ins) {
        memcpy(out + col, ins, add);
        memcpy(out + col + add, text + col, len - (size_t)col + 1);
    } else {
        memcpy(out + col, text + col + 1, len - (size_t)col);
    }
    return out;
}

/* Apply an edit that valid_op() accepted. */
static void apply(SyncText *s, int type, int pos, int col, const char *text) {
    switch (type) {
        case INSERT_OP: lines_insert(s, pos, text); break;
        case DELETE_OP: lines_delete(s, pos); break;
        case UPDATE_OP: lines_update(s, pos, text); break;
        case CHAR_INSERT_OP:
        case CHAR_DELETE_OP: {
            char *line = splice(s->lines[pos], col, type == CHAR_INSERT_OP ? text : NULL);
            free(s->lines[pos]);
            s->lines[pos] = line;
            break;
        }
        case SPLIT_OP:
            lines_insert(s, pos + 1, s->lines[pos] + col);
            s->lines[pos][col] = '\0';
            break;
        case JOIN_OP: {
            char *line = splice(s->lines[pos], col, s->lines[pos + 1]);
            free(s->lines[pos]);
            s->lines[pos] = line;
            lines_delete(s, pos + 1);
            break;
        }
    }
}

static void lines_clear(SyncText *s) {
    for (int i = 0; i < s->n; i++) free(s->lines[i]);
    free(s->lines);
    s->lines = NULL;
    s->n = s->cap = 0;
}

static SyncText lines_copy(char **lines, int n) {
    SyncText t = { NULL, 0, 0 };
    for (int i = 0; i < n; i++) lines_insert(&t, i, lines[i]);
    return t;
}

static OtOp as_ot(int type, int pos, int col, const char *text) {
    OtOp op = { type, pos, col, type == CHAR_INSERT_OP ? (int)strlen(text) : 0 };
    return op;
}

static void free_op(SyncOp *op) {
    free(op->text);
    op->text = NULL;
}

static void clear_queue(DocSync *s) {
    if (s->has_inflight) free_op(&s->inflight);
    s->has_inflight = 0;
    for (int i = 0; i < s->npending; i++) free_op(&s->pending[i]);
    s->npending = 0;
}

static void clear_doc_block(DocSync *s) {
    for (int i = 0; i < s->doc_n; i++) free(s->doc_lines[i]);
    free(s->doc_lines);
    s->doc_lines = NULL;
    s->doc_n = 0;
    s->doc_expect = -1;
}

void sync_init(DocSync *s) {
    memset(s, 0, sizeof(*s));
    s->doc_expect = -1;
}

void sync_free(DocSync *s) {
    clear_queue(s);
    free(s->pending);
    lines_clear(&s->text);
    lines_clear(&s->base);
    clear_doc_block(s);
    memset(s, 0, sizeof(*s));
}

void sync_load(DocSync *s, long rev, char **lines, int n) {
    clear_queue(s);
    lines_clear(&s->text);
    lines_clear(&s->base);
    s->text = lines_copy(lines, n);
    s->base = lines_copy(lines, n);
    s->rev = rev;
    s->loaded = 1;
    s->failures = 0;
    s->load_next_doc = SYNC_LOAD_NONE;
}

int sync_editable(const DocSync *s) {
    return s->loaded && s->load_next_doc != SYNC_LOAD_REPLACE;
}

void sync_follow_cursor(DocSync *s, int *line, int *col) {
    s->cursor_line = line;
    s->cursor_col = col;
}

void sync_move_cursor(const SyncEvent *ev, int *line, int *col) {
    switch (ev->type) {
        case INSERT_OP:
            if (ev->pos <= *line) (*line)++;
            break;
        case DELETE_OP:
            if (ev->pos < *line) (*line)--;
            break;
        case CHAR_INSERT_OP:
            if (ev->pos == *line && ev->col <= *col) *col += ev->len;
            break;
        case CHAR_DELETE_OP:
            if (ev->pos == *line && ev->col < *col) (*col)--;
            break;
        case SPLIT_OP:            /* broken before the cursor: go to the new line */
            if (ev->pos == *line && ev->col <= *col) {
                (*line)++;
                *col -= ev->col;
            } else if (ev->pos < *line) {
                (*line)++;
            }
            break;
        case JOIN_OP:             /* joined onto the line above: go along */
            if (ev->pos + 1 == *line) *col += ev->col;
            if (ev->pos < *line) (*line)--;
            break;
    }
}

int sync_busy(const DocSync *s) {
    return s->has_inflight || s->npending > 0;
}

/* ---------- local edits ---------- */

/*
 * Waiting edits are combined with the last one when that gives the same text:
 * typing a word becomes one message, not one per letter. Only the last queued
 * edit is changed, never one already sent.
 */
static int combine_with_last(DocSync *s, int type, int pos, int col, const char *text) {
    if (s->npending == 0) return 0;
    SyncOp *last = &s->pending[s->npending - 1];
    if (last->pos != pos) return 0;

    /* A whole line still waiting to be sent (INS or UPD): edit its text. */
    if (last->type == INSERT_OP || last->type == UPDATE_OP) {
        char *t;
        if (type == UPDATE_OP) t = xstrdup(text);
        else if (type == CHAR_INSERT_OP) t = splice(last->text, col, text);
        else if (type == CHAR_DELETE_OP) t = splice(last->text, col, NULL);
        else return 0;
        free(last->text);
        last->text = t;
        return 1;
    }

    /* Text still waiting to be inserted: type into it, or delete from it. */
    if (last->type == CHAR_INSERT_OP) {
        int start = last->col, len = (int)strlen(last->text);
        if (type == CHAR_INSERT_OP && col >= start && col <= start + len) {
            char *t = splice(last->text, col - start, text);
            free(last->text);
            last->text = t;
            return 1;
        }
        if (type == CHAR_DELETE_OP && col >= start && col < start + len) {
            if (len == 1) {                 /* nothing left to insert */
                free_op(last);
                s->npending--;
            } else {
                char *t = splice(last->text, col - start, NULL);
                free(last->text);
                last->text = t;
            }
            return 1;
        }
    }
    return 0;
}

static void grow_pending(DocSync *s) {
    if (s->npending == s->cap_pending) {
        s->cap_pending = s->cap_pending ? s->cap_pending * 2 : 16;
        s->pending = xrealloc(s->pending, sizeof(SyncOp) * (size_t)s->cap_pending);
    }
}

static int local_edit(DocSync *s, int type, int pos, int col, const char *text) {
    if (!sync_editable(s)) return -1;
    if (type == JOIN_OP && pos >= 0 && pos < s->n) col = (int)strlen(s->lines[pos]);
    if (!valid_op(&s->text, type, pos, col)) return -1;
    if (type == CHAR_INSERT_OP && (!text || !*text)) return -1;
    apply(&s->text, type, pos, col, text);
    if (combine_with_last(s, type, pos, col, text)) return 0;

    grow_pending(s);
    SyncOp *op = &s->pending[s->npending++];
    op->type = type;
    op->pos = pos;
    op->col = col;
    op->text = (type == INSERT_OP || type == UPDATE_OP || type == CHAR_INSERT_OP) ? xstrdup(text) : NULL;
    return 0;
}

int sync_local(DocSync *s, int type, int pos, const char *text) {
    if (type != INSERT_OP && type != DELETE_OP && type != UPDATE_OP) return -1;
    return local_edit(s, type, pos, 0, text);
}

int sync_insert_text(DocSync *s, int line, int col, const char *text) {
    return local_edit(s, CHAR_INSERT_OP, line, col, text);
}

int sync_delete_char(DocSync *s, int line, int col) {
    return local_edit(s, CHAR_DELETE_OP, line, col, NULL);
}

int sync_split_line(DocSync *s, int line, int col) {
    return local_edit(s, SPLIT_OP, line, col, NULL);
}

int sync_join_lines(DocSync *s, int line) {
    return local_edit(s, JOIN_OP, line, 0, NULL);
}

char *sync_take_outgoing(DocSync *s) {
    if (s->offline || s->has_inflight || s->npending == 0 || s->load_next_doc) return NULL;
    s->inflight = s->pending[0];
    s->has_inflight = 1;
    memmove(s->pending, s->pending + 1, sizeof(SyncOp) * (size_t)(s->npending - 1));
    s->npending--;

    const SyncOp *op = &s->inflight;
    const char *text = op->text ? op->text : "";
    size_t size = strlen(text) + 64;
    char *msg = xrealloc(NULL, size);
    switch (op->type) {
        case INSERT_OP: snprintf(msg, size, "@%ld INS %d %s\n", s->rev, op->pos, text); break;
        case DELETE_OP: snprintf(msg, size, "@%ld DEL %d\n", s->rev, op->pos); break;
        case UPDATE_OP: snprintf(msg, size, "@%ld UPD %d %s\n", s->rev, op->pos, text); break;
        case CHAR_INSERT_OP: snprintf(msg, size, "@%ld CINS %d %d %s\n", s->rev, op->pos, op->col, text); break;
        case CHAR_DELETE_OP: snprintf(msg, size, "@%ld CDEL %d %d\n", s->rev, op->pos, op->col); break;
        case SPLIT_OP: snprintf(msg, size, "@%ld SPLIT %d %d\n", s->rev, op->pos, op->col); break;
        default: snprintf(msg, size, "@%ld JOIN %d\n", s->rev, op->pos); break;
    }
    return msg;
}

/* ---------- changes from other users ---------- */

/*
 * The server applied remote change r before our edits ops[0..n), but our copy
 * already has them. Adjust r past each of them in order (ot_transform_remote),
 * and adjust each of them as the server will when it applies them after r
 * (ot_transform_op): the same rules, so every copy ends up with the same text.
 * Returns OT_KEEP; OT_DROP if r no longer changes anything in our copy; or
 * OT_RESYNC, with the edits unchanged, if it can't be made to fit.
 */
static int cross(SyncOp **ops, int n, OtOp *r) {
    OtOp *local = xrealloc(NULL, sizeof(OtOp) * (size_t)(n + 1));
    int *drop = xrealloc(NULL, sizeof(int) * (size_t)(n + 1));
    int res = OT_KEEP, done = 0;
    for (; done < n && res == OT_KEEP; done++) {
        SyncOp *L = ops[done];
        drop[done] = 0;
        if (L->type == SYNC_NOOP) continue;
        local[done] = as_ot(L->type, L->pos, L->col, L->text);
        OtOp before = *r, ours = local[done];
        res = ot_transform_remote(r, &ours);
        if (res != OT_DROP && res != OT_RESYNC) res = OT_KEEP;
        drop[done] = ot_transform_op(&local[done], &before) == OT_DROP;
    }
    for (int i = 0; i < done && res != OT_RESYNC; i++) {
        if (ops[i]->type == SYNC_NOOP) continue;
        if (drop[i]) {
            ops[i]->type = SYNC_NOOP;      /* the server will drop it too */
            free_op(ops[i]);
        } else {
            ops[i]->pos = local[i].line;
            ops[i]->col = local[i].col;
        }
    }
    free(local);
    free(drop);
    return res;
}

/* Remove cancelled edits from a queue; returns how many are left. */
static int compact(SyncOp *q, int n) {
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (q[i].type == SYNC_NOOP) free_op(&q[i]);
        else q[k++] = q[i];
    }
    return k;
}

/* Returns 0, or -1 if the change doesn't fit (nothing has been changed then). */
static int remote_change(DocSync *s, long rev, int type, int pos, int col, const char *text, SyncEvent *ev) {
    if (rev != s->rev + 1 || !valid_op(&s->base, type, pos, col)) return -1;

    OtOp r = as_ot(type, pos, col, text);
    int n = 0;
    SyncOp **ours = xrealloc(NULL, sizeof(SyncOp *) * (size_t)(s->npending + 1));
    if (s->has_inflight) ours[n++] = &s->inflight;
    for (int i = 0; i < s->npending; i++) ours[n++] = &s->pending[i];
    int res = cross(ours, n, &r);
    free(ours);
    if (res == OT_RESYNC) return -1;

    /* Queued edits that were cancelled will never be sent. */
    s->npending = compact(s->pending, s->npending);
    apply(&s->base, type, pos, col, text);
    s->rev = rev;
    if (res == OT_KEEP) {
        if (!valid_op(&s->text, r.type, r.line, r.col)) return -1;
        apply(&s->text, r.type, r.line, r.col, text);
    }
    ev->kind = SYNC_EV_REMOTE;
    ev->type = res == OT_DROP ? SYNC_NOOP : r.type;
    ev->pos = r.line;
    ev->col = r.col;
    ev->len = r.len;
    return 0;
}

/* ---------- merging a reloaded document with unsent edits ---------- */

typedef struct { SyncOp *v; int n, cap; } OpList;

static void op_add(OpList *l, int type, int pos, int col, const char *text, size_t len) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 32;
        l->v = xrealloc(l->v, sizeof(SyncOp) * (size_t)l->cap);
    }
    SyncOp *op = &l->v[l->n++];
    op->type = type;
    op->pos = pos;
    op->col = col;
    op->text = NULL;
    if (text) {
        op->text = xrealloc(NULL, len + 1);
        memcpy(op->text, text, len);
        op->text[len] = '\0';
    }
}

static void ops_free(OpList *l) {
    for (int i = 0; i < l->n; i++) free_op(&l->v[i]);
    free(l->v);
    l->v = NULL;
    l->n = l->cap = 0;
}

/* Insert or delete a whole line of a text of n lines using only CINS, CDEL,
 * SPLIT and JOIN, which always fit with our own splits and joins. prev_len is
 * the length of line pos - 1. (The only line of a text becomes empty instead
 * of being deleted.) */
static void op_insert_line(OpList *l, int n, int pos, int prev_len, const char *text) {
    if (n == 0) {
        op_add(l, INSERT_OP, 0, 0, text, strlen(text));
        return;
    }
    if (pos < n) op_add(l, SPLIT_OP, pos, 0, NULL, 0);
    else op_add(l, SPLIT_OP, pos - 1, prev_len, NULL, 0);
    if (*text) op_add(l, CHAR_INSERT_OP, pos, 0, text, strlen(text));
}

static void op_delete_line(OpList *l, int n, int pos, int prev_len, const char *text) {
    for (size_t k = strlen(text); k > 0; k--) op_add(l, CHAR_DELETE_OP, pos, 0, NULL, 0);
    if (pos + 1 < n) op_add(l, JOIN_OP, pos, 0, NULL, 0);
    else if (pos > 0) op_add(l, JOIN_OP, pos - 1, prev_len, NULL, 0);
}

/* diff_lines, or if the texts are too different for it, "all of a replaced by
 * all of b" between their common beginning and end. */
static DiffItem *diff_or_replace(char **a, int n, char **b, int m, int *count) {
    DiffItem *items;
    if (diff_lines(a, n, b, m, &items, count) == 0) return items;
    items = xrealloc(NULL, sizeof(DiffItem) * (size_t)(n + m + 1));
    int k = 0, pre = 0, suf = 0;
    while (pre < n && pre < m && strcmp(a[pre], b[pre]) == 0) pre++;
    while (suf < n - pre && suf < m - pre && strcmp(a[n - 1 - suf], b[m - 1 - suf]) == 0) suf++;
    for (int i = 0; i < pre; i++) items[k++] = (DiffItem){ DIFF_SAME, i, i };
    for (int i = pre; i < n - suf; i++) items[k++] = (DiffItem){ DIFF_DEL, i, -1 };
    for (int j = pre; j < m - suf; j++) items[k++] = (DiffItem){ DIFF_ADD, -1, j };
    for (int i = 0; i < suf; i++) items[k++] = (DiffItem){ DIFF_SAME, n - suf + i, m - suf + i };
    *count = k;
    return items;
}

/* The characters of lines[0..n), with "\n" between lines, as one-character
 * strings for diff_lines. */
static char **characters(char **lines, int n, int *count) {
    static char one[256][2];
    size_t total = 0;
    for (int i = 0; i < n; i++) total += strlen(lines[i]) + 1;
    char **out = xrealloc(NULL, sizeof(char *) * (total + 1));
    int k = 0;
    for (int i = 0; i < n; i++) {
        for (const char *p = lines[i]; ; p++) {
            if (!*p && i + 1 == n) break;
            unsigned char c = *p ? (unsigned char)*p : '\n';
            one[c][0] = (char)c;
            out[k++] = one[c];
            if (!*p) break;
        }
    }
    *count = k;
    return out;
}

/* Edits that turn lines a[0..n) at line pos into b[0..m), by character. */
static void diff_characters(OpList *out, int pos, char **a, int n, char **b, int m) {
    int na, nb, count;
    char **ca = characters(a, n, &na), **cb = characters(b, m, &nb);
    DiffItem *items = diff_or_replace(ca, na, cb, nb, &count);
    int line = pos, col = 0;
    for (int i = 0; i < count; i++) {
        char c = items[i].op == DIFF_ADD ? *cb[items[i].b_index] : *ca[items[i].a_index];
        if (items[i].op == DIFF_DEL) {
            /* Everything before col is done, so a line-break here is at its line's end. */
            op_add(out, c == '\n' ? JOIN_OP : CHAR_DELETE_OP, line, col, NULL, 0);
            continue;
        }
        if (items[i].op == DIFF_ADD && c == '\n') {
            op_add(out, SPLIT_OP, line, col, NULL, 0);
        } else if (items[i].op == DIFF_ADD) {
            SyncOp *last = out->n ? &out->v[out->n - 1] : NULL;
            size_t len = last && last->type == CHAR_INSERT_OP ? strlen(last->text) : 0;
            if (len && last->pos == line && last->col + (int)len == col) {
                last->text = xrealloc(last->text, len + 2);
                last->text[len] = c;
                last->text[len + 1] = '\0';
            } else {
                op_add(out, CHAR_INSERT_OP, line, col, &c, 1);
            }
        }
        if (c == '\n') { line++; col = 0; }
        else col++;
    }
    free(items);
    free(ca);
    free(cb);
}

/* Edits that turn a into b. Added and deleted lines are INS and DEL, unless
 * fine is set. Changed lines are always compared by character. */
static OpList diff_texts(const SyncText *a, const SyncText *b, int fine) {
    OpList out = { NULL, 0, 0 };
    int count;
    DiffItem *items = diff_or_replace(a->lines, a->n, b->lines, b->n, &count);
    int i = 0, j = 0;            /* lines of a and b done; the text so far is b[0..j) + a[i..) */
    for (int k = 0; k < count; ) {
        if (items[k].op == DIFF_SAME) { i++; j++; k++; continue; }
        int na = 0, nb = 0;
        for (; k < count && items[k].op != DIFF_SAME; k++) {
            if (items[k].op == DIFF_DEL) na++;
            else nb++;
        }
        int prev = j > 0 ? (int)strlen(b->lines[j - 1]) : 0;
        if (na && nb) {
            diff_characters(&out, j, a->lines + i, na, b->lines + j, nb);
        } else if (nb) {
            for (int x = 0; x < nb; x++) {
                const char *text = b->lines[j + x];
                if (x > 0) prev = (int)strlen(b->lines[j + x - 1]);
                if (fine) op_insert_line(&out, j + x + a->n - i, j + x, prev, text);
                else op_add(&out, INSERT_OP, j + x, 0, text, strlen(text));
            }
        } else {
            for (int x = 0; x < na; x++) {
                if (fine) op_delete_line(&out, j + a->n - i - x, j, prev, a->lines[i + x]);
                else op_add(&out, DELETE_OP, j, 0, NULL, 0);
            }
        }
        i += na;
        j += nb;
    }
    free(items);
    return out;
}

/* Our unsent edits; with fine set, whole-line ones in terms of characters. */
static OpList copy_pending(const DocSync *s, int fine) {
    OpList out = { NULL, 0, 0 };
    SyncText t = lines_copy(s->base.lines, s->base.n);
    for (int i = 0; i < s->npending; i++) {
        const SyncOp *op = &s->pending[i];
        int from = out.n, p = op->pos;
        int prev = fine && p > 0 && p <= t.n ? (int)strlen(t.lines[p - 1]) : 0;
        if (fine && op->type == INSERT_OP) {
            op_insert_line(&out, t.n, p, prev, op->text);
        } else if (fine && op->type == DELETE_OP && p < t.n) {
            op_delete_line(&out, t.n, p, prev, t.lines[p]);
        } else if (fine && op->type == UPDATE_OP && p < t.n) {
            for (size_t k = strlen(t.lines[p]); k > 0; k--) op_add(&out, CHAR_DELETE_OP, p, 0, NULL, 0);
            if (*op->text) op_add(&out, CHAR_INSERT_OP, p, 0, op->text, strlen(op->text));
        } else {
            op_add(&out, op->type, p, op->col, op->text, op->text ? strlen(op->text) : 0);
        }
        for (int k = from; k < out.n; k++)
            if (valid_op(&t, out.v[k].type, out.v[k].pos, out.v[k].col))
                apply(&t, out.v[k].type, out.v[k].pos, out.v[k].col, out.v[k].text);
    }
    lines_clear(&t);
    return out;
}

/* How many of these edits add text. */
static int count_text(const SyncOp *q, int n) {
    int k = 0;
    for (int i = 0; i < n; i++)
        if (q[i].type == INSERT_OP || q[i].type == UPDATE_OP || q[i].type == CHAR_INSERT_OP) k++;
    return k;
}

/*
 * The server's text is now `theirs`, at revision rev; `base` plus our pending
 * edits is what we have. Make it `theirs` plus our pending edits.
 *
 * First with added and deleted lines as whole-line edits. If that clashes with
 * our own splits and joins, or would drop text we typed (on a line someone
 * deleted), again with everything in terms of characters: such text then ends
 * up where the line was, at the start of the next one. (Our deletions and joins
 * may still be cancelled, when someone else made the same ones.)
 * Returns 0, or -1 if neither worked.
 */
static int merge_document(DocSync *s, long rev, char **lines, int n) {
    for (int fine = 0; fine <= 1; fine++) {
        SyncText theirs = lines_copy(lines, n), target = theirs;
        OpList ours = copy_pending(s, fine);
        char *blank[1] = { "" };
        if (fine && n == 0 && s->base.n > 0) target = (SyncText){ blank, 1, 1 };
        OpList changes = diff_texts(&s->base, &target, fine);
        int text_before = count_text(ours.v, ours.n);
        SyncOp **ptr = xrealloc(NULL, sizeof(SyncOp *) * (size_t)(ours.n + 1));
        for (int i = 0; i < ours.n; i++) ptr[i] = &ours.v[i];

        int ok = 1, line = s->cursor_line ? *s->cursor_line : 0, col = s->cursor_col ? *s->cursor_col : 0;
        for (int i = 0; ok && i < changes.n; i++) {
            OtOp r = as_ot(changes.v[i].type, changes.v[i].pos, changes.v[i].col, changes.v[i].text);
            int res = cross(ptr, ours.n, &r);
            if (res == OT_RESYNC) ok = 0;
            if (res == OT_KEEP) {
                SyncEvent ev = { .kind = SYNC_EV_REMOTE, .type = r.type, .pos = r.line, .col = r.col, .len = r.len };
                sync_move_cursor(&ev, &line, &col);
            }
        }
        free(ptr);

        /* Our copy is the server's text with what is left of our edits on top. */
        SyncText mine = lines_copy(lines, n);
        ours.n = compact(ours.v, ours.n);
        if (count_text(ours.v, ours.n) < text_before) ok = 0;
        if (target.lines == blank && ours.n > 0) {       /* our edits need a line to go on */
            op_add(&ours, INSERT_OP, 0, 0, "", 0);
            SyncOp first = ours.v[ours.n - 1];
            memmove(ours.v + 1, ours.v, sizeof(SyncOp) * (size_t)(ours.n - 1));
            ours.v[0] = first;
        }
        for (int i = 0; ok && i < ours.n; i++) {
            const SyncOp *op = &ours.v[i];
            if (valid_op(&mine, op->type, op->pos, op->col)) apply(&mine, op->type, op->pos, op->col, op->text);
            else ok = 0;
        }
        ops_free(&changes);
        if (!ok) {
            lines_clear(&mine);
            lines_clear(&theirs);
            ops_free(&ours);
            continue;
        }
        for (int i = 0; i < s->npending; i++) free_op(&s->pending[i]);
        free(s->pending);
        s->pending = ours.v;
        s->npending = ours.n;
        s->cap_pending = ours.cap;
        lines_clear(&s->text);
        lines_clear(&s->base);
        s->text = mine;
        s->base = theirs;
        s->rev = rev;
        s->load_next_doc = SYNC_LOAD_NONE;
        if (s->cursor_line) *s->cursor_line = line;
        if (s->cursor_col) *s->cursor_col = col;
        return 0;
    }
    return -1;
}

/* The server applied our in-flight edit: it is part of its text now. */
static void inflight_applied(DocSync *s) {
    const SyncOp *op = &s->inflight;
    if (s->has_inflight && op->type != SYNC_NOOP && valid_op(&s->base, op->type, op->pos, op->col))
        apply(&s->base, op->type, op->pos, op->col, op->text);
    if (s->has_inflight) free_op(&s->inflight);
    s->has_inflight = 0;
}

/* It did not: put it back at the front of the queue (unless it was cancelled). */
static void inflight_not_applied(DocSync *s) {
    if (!s->has_inflight) return;
    s->has_inflight = 0;
    if (s->inflight.type == SYNC_NOOP) {
        free_op(&s->inflight);
        return;
    }
    grow_pending(s);
    memmove(s->pending + 1, s->pending, sizeof(SyncOp) * (size_t)s->npending);
    s->pending[0] = s->inflight;
    s->npending++;
}

void sync_disconnected(DocSync *s) {
    clear_doc_block(s);
    if (s->load_next_doc == SYNC_LOAD_REPLACE) {
        /* We were switching documents: our text and edits belong to the old
         * one and must not be merged into the new one. */
        clear_queue(s);
        s->loaded = 0;
    }
    s->doc_skip = 0;
    s->offline = 1;
}

int sync_discard(DocSync *s) {
    int ask = s->load_next_doc == SYNC_LOAD_NONE;
    clear_queue(s);
    s->load_next_doc = SYNC_LOAD_REPLACE;
    return ask;
}

static void load_document(DocSync *s, long rev, char **lines, int n, SyncEvent *ev) {
    ev->kind = SYNC_EV_LOADED;
    if (s->load_next_doc == SYNC_LOAD_MERGE && s->loaded) {
        int had = s->npending, ok = merge_document(s, rev, lines, n) == 0;
        ev->merged = 1;
        ev->dropped = s->given_up + (ok ? 0 : had);
        s->given_up = 0;
        if (ok) return;
    }
    sync_load(s, rev, lines, n);
}

/* ---------- server messages ---------- */

static int op_from_name(const char *name) {
    if (strcmp(name, "INS") == 0) return INSERT_OP;
    if (strcmp(name, "DEL") == 0) return DELETE_OP;
    if (strcmp(name, "UPD") == 0) return UPDATE_OP;
    if (strcmp(name, "CINS") == 0) return CHAR_INSERT_OP;
    if (strcmp(name, "CDEL") == 0) return CHAR_DELETE_OP;
    if (strcmp(name, "SPLIT") == 0) return SPLIT_OP;
    if (strcmp(name, "JOIN") == 0) return JOIN_OP;
    return SYNC_NOOP;
}

/* Our copy can't follow the server's any more: reload, keeping unsent edits. */
static SyncEvent resync(DocSync *s) {
    SyncEvent ev = { .kind = SYNC_EV_RESYNC, .type = SYNC_NOOP };
    s->load_next_doc = SYNC_LOAD_MERGE;
    return ev;
}

SyncEvent sync_handle_line(DocSync *s, char *line) {
    SyncEvent ev = { .kind = SYNC_EV_NONE, .type = SYNC_NOOP };
    int n;
    long rev;

    if (s->offline) {
        /* A new connection, before RESUME: the server greets us with documents
         * and perhaps changes that the coming DOC block will include. */
        if (s->doc_skip > 0) {
            s->doc_skip--;
            ev.kind = SYNC_EV_CONSUMED;
        } else if (sscanf(line, "DOC %d rev", &n) == 1) {
            s->doc_skip = n;
            ev.kind = SYNC_EV_CONSUMED;
        } else if (strncmp(line, "APPLY ", 6) == 0) {
            ev.kind = SYNC_EV_CONSUMED;
        } else if (sscanf(line, "RESUME %ld", &rev) == 1) {
            /* Every edit we had an ACK for is at or before s->rev, so a later
             * one can only be the edit that was in flight. */
            if (s->has_inflight && rev > s->rev) inflight_applied(s);
            else inflight_not_applied(s);
            s->offline = 0;
            s->load_next_doc = SYNC_LOAD_MERGE;
            ev.kind = SYNC_EV_CONSUMED;
        }
        return ev;
    }

    /* Lines of a DOC block we are loading. */
    if (s->doc_expect > 0) {
        s->doc_lines = xrealloc(s->doc_lines, sizeof(char *) * (size_t)(s->doc_n + 1));
        s->doc_lines[s->doc_n++] = xstrdup(line);
        if (--s->doc_expect == 0) {
            load_document(s, s->doc_rev, s->doc_lines, s->doc_n, &ev);
            clear_doc_block(s);
        } else {
            ev.kind = SYNC_EV_CONSUMED;
        }
        return ev;
    }

    if (strncmp(line, "OPENED ", 7) == 0) {
        s->load_next_doc = SYNC_LOAD_REPLACE;   /* its DOC block follows */
        return ev;                      /* caller may read the name */
    }

    if (sscanf(line, "DOC %d rev %ld", &n, &rev) == 2) {
        if (!s->load_next_doc) return ev;   /* someone's GET: not ours to load */
        /* The same if our edit is still unanswered: we send GET after it, so
         * its answer comes before our DOC block. */
        if (s->load_next_doc == SYNC_LOAD_MERGE && s->has_inflight) return ev;
        s->doc_rev = rev;
        s->doc_n = 0;
        if (n == 0) {
            load_document(s, rev, NULL, 0, &ev);
        } else {
            s->doc_expect = n;
            ev.kind = SYNC_EV_CONSUMED;
        }
        return ev;
    }

    if (strncmp(line, "APPLY ", 6) == 0) {
        /* APPLY <rev> <user> <op> <line>[ <col>][ <text>] */
        ev.kind = SYNC_EV_CONSUMED;
        if (!s->loaded || s->load_next_doc) return ev;   /* already in the coming DOC */
        char *p = line + 6, *end;
        rev = strtol(p, &end, 10);
        if (end == p || *end != ' ') return resync(s);
        char *user = end + 1;
        char *sp = strchr(user, ' ');
        if (!sp) return resync(s);
        *sp = '\0';
        char *opname = sp + 1;
        sp = strchr(opname, ' ');
        if (!sp) return resync(s);
        *sp = '\0';
        int type = op_from_name(opname);
        int pos = (int)strtol(sp + 1, &end, 10), col = 0;
        if (has_col(type)) {
            if (*end != ' ') return resync(s);
            p = end + 1;
            col = (int)strtol(p, &end, 10);
            if (end == p) return resync(s);
        }
        const char *text = (*end == ' ') ? end + 1 : "";
        if (type == SYNC_NOOP || remote_change(s, rev, type, pos, col, text, &ev) < 0) return resync(s);
        ev.user = user;
        return ev;
    }

    if (strncmp(line, "ACK ", 4) == 0) {
        ev.kind = SYNC_EV_CONSUMED;
        if (!s->has_inflight) return ev;
        s->failures = 0;
        inflight_applied(s);
        if (s->load_next_doc) return ev;         /* the coming DOC includes it */
        rev = strtol(line + 4, NULL, 10);
        if (rev != s->rev + 1) return resync(s);
        s->rev = rev;
        ev.kind = SYNC_EV_ACKED;
        return ev;
    }

    if (strncmp(line, "CONFLICT dropped ", 17) == 0) {
        if (!s->has_inflight) return ev;
        /* Expected only when someone deleted the line first, in which case
         * that APPLY already cancelled our edit here too. Any other drop means
         * our copy has an edit the server doesn't: reload and try it again,
         * unless the server keeps refusing. */
        int expected = (s->inflight.type == SYNC_NOOP), loading = s->load_next_doc;
        inflight_not_applied(s);
        if (expected) {
            ev.kind = loading ? SYNC_EV_CONSUMED : SYNC_EV_DROPPED;
            return ev;
        }
        if (++s->failures >= SYNC_MAX_FAILURES) {
            s->failures = 0;
            s->given_up = s->npending;
            clear_queue(s);
        }
        if (!loading) return resync(s);
        ev.kind = SYNC_EV_CONSUMED;
        return ev;
    }
    return ev;
}
