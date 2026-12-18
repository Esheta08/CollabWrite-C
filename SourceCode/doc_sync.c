#include "doc_sync.h"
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

/* ---------- the local copy ---------- */

static void lines_insert(DocSync *s, int pos, const char *text) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 64;
        s->lines = xrealloc(s->lines, sizeof(char *) * (size_t)s->cap);
    }
    memmove(s->lines + pos + 1, s->lines + pos, sizeof(char *) * (size_t)(s->n - pos));
    s->lines[pos] = xstrdup(text);
    s->n++;
}

static void lines_delete(DocSync *s, int pos) {
    free(s->lines[pos]);
    memmove(s->lines + pos, s->lines + pos + 1, sizeof(char *) * (size_t)(s->n - pos - 1));
    s->n--;
}

static void lines_update(DocSync *s, int pos, const char *text) {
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

static int valid_op(const DocSync *s, int type, int pos, int col) {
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
static void apply(DocSync *s, int type, int pos, int col, const char *text) {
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
    for (int i = 0; i < s->n; i++) free(s->lines[i]);
    free(s->lines);
    clear_doc_block(s);
    memset(s, 0, sizeof(*s));
}

void sync_load(DocSync *s, long rev, char **lines, int n) {
    clear_queue(s);
    for (int i = 0; i < s->n; i++) free(s->lines[i]);
    s->n = 0;
    for (int i = 0; i < n; i++) lines_insert(s, i, lines[i]);
    s->rev = rev;
    s->loaded = 1;
    s->load_next_doc = 0;
}

void sync_expect_reload(DocSync *s) {
    s->load_next_doc = 1;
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

static int local_edit(DocSync *s, int type, int pos, int col, const char *text) {
    if (!s->loaded || s->load_next_doc) return -1;
    if (type == JOIN_OP && pos >= 0 && pos < s->n) col = (int)strlen(s->lines[pos]);
    if (!valid_op(s, type, pos, col)) return -1;
    if (type == CHAR_INSERT_OP && (!text || !*text)) return -1;
    apply(s, type, pos, col, text);
    if (combine_with_last(s, type, pos, col, text)) return 0;

    if (s->npending == s->cap_pending) {
        s->cap_pending = s->cap_pending ? s->cap_pending * 2 : 16;
        s->pending = xrealloc(s->pending, sizeof(SyncOp) * (size_t)s->cap_pending);
    }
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
    if (s->has_inflight || s->npending == 0 || s->load_next_doc) return NULL;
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
 * The server applied remote change R before our in-flight and queued edits,
 * but our copy already has them. Adjust R past each of them in order
 * (ot_transform_remote), and adjust each of them as the server will when it
 * applies them after R (ot_transform_op): the same rules, so every copy ends
 * up with the same text. Returns 0, or -1 if the change doesn't fit the local
 * copy (out of step), or can't be made to fit with one edit (OT_RESYNC).
 */
static int remote_change(DocSync *s, long rev, int type, int pos, int col, const char *text, SyncEvent *ev) {
    if (rev != s->rev + 1) return -1;

    OtOp r = as_ot(type, pos, col, text);
    int cancelled = 0;
    int nchain = s->npending + (s->has_inflight ? 1 : 0);
    for (int i = 0; i < nchain && !cancelled; i++) {
        SyncOp *L = (s->has_inflight && i == 0) ? &s->inflight : &s->pending[i - (s->has_inflight ? 1 : 0)];
        if (L->type == SYNC_NOOP) continue;
        OtOp local = as_ot(L->type, L->pos, L->col, L->text);
        OtOp before = r;
        int res = ot_transform_remote(&r, &local);
        if (res == OT_RESYNC) return -1;
        if (res == OT_DROP) cancelled = 1;
        if (ot_transform_op(&local, &before) == OT_DROP) {
            L->type = SYNC_NOOP;       /* the server will drop it too */
            free_op(L);
        } else {
            L->pos = local.line;
            L->col = local.col;
        }
    }

    /* Queued edits that were cancelled will never be sent. */
    int k = 0;
    for (int i = 0; i < s->npending; i++) {
        if (s->pending[i].type == SYNC_NOOP) free_op(&s->pending[i]);
        else s->pending[k++] = s->pending[i];
    }
    s->npending = k;

    if (!cancelled) {
        if (!valid_op(s, r.type, r.line, r.col)) return -1;
        apply(s, r.type, r.line, r.col, text);
    }
    s->rev = rev;
    ev->kind = SYNC_EV_REMOTE;
    ev->type = cancelled ? SYNC_NOOP : r.type;
    ev->pos = r.line;
    ev->col = r.col;
    ev->len = r.len;
    return 0;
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

static SyncEvent resync(DocSync *s) {
    SyncEvent ev = { SYNC_EV_RESYNC, SYNC_NOOP, 0, 0, 0, NULL };
    clear_queue(s);
    sync_expect_reload(s);
    return ev;
}

SyncEvent sync_handle_line(DocSync *s, char *line) {
    SyncEvent ev = { SYNC_EV_NONE, SYNC_NOOP, 0, 0, 0, NULL };

    /* Lines of a DOC block we are loading. */
    if (s->doc_expect > 0) {
        s->doc_lines = xrealloc(s->doc_lines, sizeof(char *) * (size_t)(s->doc_n + 1));
        s->doc_lines[s->doc_n++] = xstrdup(line);
        if (--s->doc_expect == 0) {
            sync_load(s, s->doc_rev, s->doc_lines, s->doc_n);
            clear_doc_block(s);
            ev.kind = SYNC_EV_LOADED;
        } else {
            ev.kind = SYNC_EV_CONSUMED;
        }
        return ev;
    }

    if (strncmp(line, "OPENED ", 7) == 0) {
        sync_expect_reload(s);          /* its DOC block follows */
        return ev;                      /* caller may read the name */
    }

    int n;
    long rev;
    if (sscanf(line, "DOC %d rev %ld", &n, &rev) == 2) {
        if (!s->load_next_doc) return ev;   /* someone's GET: not ours to load */
        s->doc_rev = rev;
        s->doc_n = 0;
        if (n == 0) {
            sync_load(s, rev, NULL, 0);
            ev.kind = SYNC_EV_LOADED;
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
        if (!s->has_inflight || s->load_next_doc) return ev;
        rev = strtol(line + 4, NULL, 10);
        if (rev != s->rev + 1) return resync(s);
        s->rev = rev;
        free_op(&s->inflight);
        s->has_inflight = 0;
        ev.kind = SYNC_EV_ACKED;
        return ev;
    }

    if (strncmp(line, "CONFLICT dropped ", 17) == 0) {
        if (!s->has_inflight) return ev;
        /* Expected only when someone deleted the line first, in which case
         * that APPLY already cancelled our edit here too. Any other drop means
         * our copy has an edit the server doesn't: reload. */
        int expected = (s->inflight.type == SYNC_NOOP);
        free_op(&s->inflight);
        s->has_inflight = 0;
        if (!expected) return resync(s);
        ev.kind = SYNC_EV_DROPPED;
        return ev;
    }
    return ev;
}
