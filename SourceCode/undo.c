/*
 * Each user's own undo and redo, per document.
 *
 * Every change a user makes adds an entry to their undo list: the change that
 * would undo it (deleting a line they inserted, putting back characters they
 * deleted, ...). Other people keep editing meanwhile, so every change applied
 * to the document moves the entries' positions on, with the same rules the
 * server uses for edits that arrive late (ot.h). An entry whose text has gone
 * (its line was deleted, say) is dropped.
 *
 * UNDO first checks that the text is still what the entry expects, then
 * applies it like any other change, and moves it to the redo list as the
 * opposite change. If someone has changed that text since, it is not undone:
 * the user is told, and the entry is left out so that the next UNDO goes on
 * with the one before. A new change of the user's own clears their redo list.
 *
 * Typing a word, or deleting a run of characters with Backspace or Delete,
 * makes one entry, so it is undone in one go. Undoing typing deletes the
 * characters one by one (CDEL), so that other people's editors can merge it
 * with what they are typing.
 *
 * Histories are saved in the undo_entries table (except for automatic guest
 * names) and loaded with the document. Each row's position is right as of the
 * revision saved with it; changes since are applied to it when it is loaded.
 * At shutdown every row is saved as it is then.
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server.h"
#include "storage.h"

/* guestN names are given out again after a restart: theirs aren't kept. */
static int is_guest_name(const char *user) {
    if (strncmp(user, "guest", 5) != 0 || !user[5]) return 0;
    for (const char *p = user + 5; *p; p++)
        if (!isdigit((unsigned char)*p)) return 0;
    return 1;
}

static int is_char_type(int type) {
    return type == CHAR_INSERT_OP || type == CHAR_DELETE_OP;
}

static char *dup_or_null(const char *s) {
    return s ? strdup(s) : NULL;
}

static void free_entry(UndoEntry *e) {
    if (!e) return;
    free(e->text);
    free(e->expect);
    free(e);
}

static History *find_history(Document *d, const char *user, int create) {
    for (History *h = d->histories; h; h = h->next)
        if (strcmp(h->user, user) == 0) return h;
    if (!create) return NULL;
    History *h = calloc(1, sizeof(History));
    if (!h) return NULL;
    snprintf(h->user, sizeof(h->user), "%s", user);
    h->next = d->histories;
    d->histories = h;
    return h;
}

static void save_entry(Document *d, const History *h, const UndoEntry *e, int redo) {
    if (is_guest_name(h->user)) return;
    StoredUndo u = { e->seq, h->user, redo, e->op.type, e->op.line, e->op.col, e->n, e->text, e->expect, d->rev };
    storage_undo_put(d->id, &u);
}

static void unsave_entry(Document *d, const History *h, const UndoEntry *e) {
    if (!is_guest_name(h->user)) storage_undo_delete(d->id, e->seq);
}

static void drop_list(Document *d, History *h, UndoEntry **list) {
    while (*list) {
        UndoEntry *e = *list;
        *list = e->next;
        unsave_entry(d, h, e);
        free_entry(e);
    }
}

/* Push e as the newest undo entry, forgetting the oldest beyond UNDO_MAX. */
static void push_undo(Document *d, History *h, UndoEntry *e) {
    e->next = h->undo;
    h->undo = e;
    h->n_undo++;
    save_entry(d, h, e, 0);
    if (h->n_undo <= UNDO_MAX) return;
    UndoEntry **p = &h->undo;
    while ((*p)->next) p = &(*p)->next;
    unsave_entry(d, h, *p);
    free_entry(*p);
    *p = NULL;
    h->n_undo--;
}

static UndoEntry *new_entry(Document *d, int type, int line, int col) {
    UndoEntry *e = calloc(1, sizeof(UndoEntry));
    if (!e) return NULL;
    e->op.type = type;
    e->op.line = line;
    e->op.col = col;
    e->seq = ++d->undo_seq;
    return e;
}

/* Add text to the end (or, with at_start, the beginning) of e->text. */
static int extend_text(UndoEntry *e, const char *text, size_t add, int at_start) {
    size_t len = strlen(e->text);
    char *t = malloc(len + add + 1);
    if (!t) return -1;
    if (at_start) {
        memcpy(t, text, add);
        memcpy(t + add, e->text, len + 1);
    } else {
        memcpy(t, e->text, len);
        memcpy(t + len, text, add);
        t[len + add] = '\0';
    }
    free(e->text);
    e->text = t;
    return 0;
}

enum { RUN_NONE, RUN_TYPING, RUN_DELETING };

void undo_record(Document *d, Client *c, const OtOp *op, const char *old_line, const char *text) {
    History *h = find_history(d, c->user, 1);
    if (!h) return;
    drop_list(d, h, &h->redo);                 /* a new change of their own ends redoing */

    UndoEntry *top = h->undo;
    int type = op->type;
    if (!old_line && (type == DELETE_OP || type == UPDATE_OP || type == CHAR_DELETE_OP)) return;
    /* Typing on: the characters join the word being typed, unless they start a new one. */
    if (type == CHAR_INSERT_OP && h->run == RUN_TYPING && top && top->op.type == CHAR_DELETE_OP &&
        top->op.line == op->line && top->op.col + top->n == op->col) {
        size_t len = strlen(top->text);
        int new_word = text[0] == ' ' && len > 0 && top->text[len - 1] != ' ';
        if (!new_word && extend_text(top, text, (size_t)op->len, 0) == 0) {
            top->n += op->len;
            save_entry(d, h, top, 0);
            return;
        }
    }
    /* Deleting on with Backspace (the character before) or Delete (the one after). The
     * entry has already moved past this deletion, so compare where it was before. */
    if (type == CHAR_DELETE_OP && h->run == RUN_DELETING && top && top->op.type == CHAR_INSERT_OP &&
        top->op.line == op->line && top->op.col == op->col) {
        int backspace = top->n == op->col + 1, del = top->n == op->col;   /* n: its column before */
        if ((backspace || del) && extend_text(top, old_line + op->col, 1, backspace) == 0) {
            top->op.len++;
            top->n = op->col;
            save_entry(d, h, top, 0);
            return;
        }
    }

    UndoEntry *e = NULL;
    switch (type) {
        case INSERT_OP:                         /* undone by deleting the line */
            if ((e = new_entry(d, DELETE_OP, op->line, 0))) e->text = dup_or_null(text);
            break;
        case DELETE_OP:                         /* by inserting it again */
            if ((e = new_entry(d, INSERT_OP, op->line, 0))) e->text = dup_or_null(old_line);
            break;
        case UPDATE_OP:                         /* by writing the old text back */
            if ((e = new_entry(d, UPDATE_OP, op->line, 0))) {
                e->text = dup_or_null(old_line);
                e->expect = dup_or_null(text);
            }
            break;
        case CHAR_INSERT_OP:                    /* by deleting the characters */
            if ((e = new_entry(d, CHAR_DELETE_OP, op->line, op->col))) {
                e->n = op->len;
                e->text = dup_or_null(text);
            }
            break;
        case CHAR_DELETE_OP:                    /* by inserting the character again */
            if ((e = new_entry(d, CHAR_INSERT_OP, op->line, op->col))) {
                e->op.len = 1;
                e->n = op->col;                 /* where it was, for deleting on (above) */
                e->text = malloc(2);
                if (e->text) {
                    e->text[0] = old_line[op->col];
                    e->text[1] = '\0';
                }
            }
            break;
        case SPLIT_OP:                          /* by joining the lines again */
            e = new_entry(d, JOIN_OP, op->line, op->col);
            break;
        case JOIN_OP:                           /* by splitting them again */
            e = new_entry(d, SPLIT_OP, op->line, op->col);
            break;
    }
    if (!e) return;
    if ((type == INSERT_OP || type == DELETE_OP || type == UPDATE_OP || is_char_type(type)) && !e->text) {
        free_entry(e);
        return;
    }
    if (type == UPDATE_OP && !e->expect) {
        free_entry(e);
        return;
    }
    push_undo(d, h, e);
    h->run = type == CHAR_INSERT_OP ? RUN_TYPING : type == CHAR_DELETE_OP ? RUN_DELETING : RUN_NONE;
}

/*
 * Move entry e past the change done: 1 to keep it, 0 if what it changes is
 * gone. Edits arriving late are dropped when someone changed the same text
 * (ot.c); an undo entry is kept then, so that UNDO can say why it can't be done.
 */
static int move_entry(OtOp *e, const char *e_text, const OtOp *done, const char *done_text) {
    if (e->line == done->line && is_char_type(e->type)) {
        if (done->type == UPDATE_OP) return 1;
        if (e->type == CHAR_DELETE_OP && done->col == e->col) {
            if (done->type == CHAR_DELETE_OP) return 1;
            /* Characters put back at the start of a word typed earlier (undoing
             * Delete presses within it) are part of the word again. */
            if (done->type == CHAR_INSERT_OP && done_text && e_text &&
                strncmp(done_text, e_text, (size_t)done->len) == 0 && strlen(e_text) >= (size_t)done->len)
                return 1;
        }
    }
    return ot_transform_op(e, done) != OT_DROP;
}

void undo_transform(Document *d, const OtOp *done, const char *text) {
    for (History *h = d->histories; h; h = h->next) {
        for (int redo = 0; redo <= 1; redo++) {
            UndoEntry **p = redo ? &h->redo : &h->undo;
            while (*p) {
                UndoEntry *e = *p;
                if (move_entry(&e->op, e->text, done, text)) {
                    p = &e->next;
                    continue;
                }
                *p = e->next;                  /* what it would change is gone */
                if (!redo) {
                    h->n_undo--;
                    h->run = RUN_NONE;
                }
                unsave_entry(d, h, e);
                free_entry(e);
            }
        }
    }
}

/* NULL if e can be applied to the text as it is now, else why not. */
static const char *cannot_apply(Document *d, const UndoEntry *e) {
    int n = d->buf->line_count, line = e->op.line;
    const char *t = line >= 0 && line < n ? getLine(d->buf, line) : NULL;
    switch (e->op.type) {
        case INSERT_OP:
            return line >= 0 && line <= n ? NULL : "the place it goes is gone";
        case DELETE_OP:
            return t && strcmp(t, e->text) == 0 ? NULL : "that line has been changed since";
        case UPDATE_OP:
            return t && strcmp(t, e->expect) == 0 ? NULL : "that line has been changed since";
        case CHAR_INSERT_OP:
        case SPLIT_OP:
            return t && e->op.col >= 0 && e->op.col <= (int)strlen(t) ? NULL : "that line has been changed since";
        case CHAR_DELETE_OP:
            return t && e->op.col >= 0 && e->op.col + e->n <= (int)strlen(t) &&
                   memcmp(t + e->op.col, e->text, (size_t)e->n) == 0 ? NULL : "that text has been changed since";
        case JOIN_OP:
            return t && line + 1 < n && (int)strlen(t) == e->op.col ? NULL : "those lines have been changed since";
    }
    return "it can't be undone";
}

/* Apply e as a change by c. 0, or -1 if it could not be saved: then e still
 * describes what is left to do. */
static int apply_entry(Document *d, Client *c, UndoEntry *e, const char *source) {
    if (e->op.type != CHAR_DELETE_OP) {
        OtOp op = e->op;
        if (op.type == CHAR_INSERT_OP) op.len = (int)strlen(e->text);
        return commit_change(d, c, NULL, source, &op, e->text, 0, NULL) < 0 ? -1 : 0;
    }
    while (e->n > 0) {                          /* one character at a time */
        OtOp op = { CHAR_DELETE_OP, e->op.line, e->op.col, 0 };
        if (commit_change(d, c, NULL, source, &op, NULL, 0, NULL) < 0) return -1;
        memmove(e->text, e->text + 1, strlen(e->text));
        e->n--;
    }
    return 0;
}

/* The change that does the opposite of e (just applied), at the same place. */
static UndoEntry *opposite(Document *d, const UndoEntry *e, const char *text) {
    static const int opp[] = {
        [INSERT_OP] = DELETE_OP, [DELETE_OP] = INSERT_OP, [UPDATE_OP] = UPDATE_OP,
        [CHAR_INSERT_OP] = CHAR_DELETE_OP, [CHAR_DELETE_OP] = CHAR_INSERT_OP,
        [SPLIT_OP] = JOIN_OP, [JOIN_OP] = SPLIT_OP,
    };
    UndoEntry *r = new_entry(d, opp[e->op.type], e->op.line, e->op.col);
    if (!r) return NULL;
    if (e->op.type == UPDATE_OP) {
        r->text = dup_or_null(e->expect);
        r->expect = dup_or_null(e->text);
        if (!r->text || !r->expect) goto fail;
    } else if (e->op.type != SPLIT_OP && e->op.type != JOIN_OP) {
        if (!(r->text = dup_or_null(text))) goto fail;
        if (r->op.type == CHAR_DELETE_OP) r->n = (int)strlen(text);
        if (r->op.type == CHAR_INSERT_OP) r->op.len = (int)strlen(text);
    }
    return r;
fail:
    free_entry(r);
    return NULL;
}

void undo_redo_command(Client *c, int is_undo) {
    const char *what = is_undo ? "undo" : "redo";
    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    if (c->replaced || !require_access(c, ACCESS_EDIT)) {
        pthread_mutex_unlock(&d->lock);
        return;
    }
    History *h = find_history(d, c->user, 0);
    UndoEntry **list = h ? (is_undo ? &h->undo : &h->redo) : NULL;
    if (!list || !*list) {
        pthread_mutex_unlock(&d->lock);
        replyf(c, "ERR nothing to %s\n", what);
        return;
    }
    UndoEntry *e = *list;
    *list = e->next;
    if (is_undo) h->n_undo--;
    h->run = RUN_NONE;

    const char *why = cannot_apply(d, e);
    if (why) {
        unsave_entry(d, h, e);
        free_entry(e);
        pthread_mutex_unlock(&d->lock);
        replyf(c, "ERR can't %s your last change: %s. It is left out; %s again for the one before.\n",
               what, why, is_undo ? "UNDO" : "REDO");
        return;
    }
    /* The text it takes away or puts back, for its opposite. */
    char *text = e->op.type == CHAR_DELETE_OP || e->op.type == DELETE_OP || e->op.type == INSERT_OP ||
                 e->op.type == CHAR_INSERT_OP ? dup_or_null(e->text) : NULL;
    if (apply_entry(d, c, e, what) < 0) {
        e->next = *list;                       /* try again later */
        *list = e;
        if (is_undo) h->n_undo++;
        save_entry(d, h, e, !is_undo);
        free(text);
        pthread_mutex_unlock(&d->lock);
        replyf(c, "ERR could not save %s\n", what);
        return;
    }
    UndoEntry *r = opposite(d, e, text);
    free(text);
    unsave_entry(d, h, e);
    free_entry(e);
    if (r && is_undo) {
        r->next = h->redo;
        h->redo = r;
        save_entry(d, h, r, 1);
    } else if (r) {
        push_undo(d, h, r);
    }
    pthread_mutex_unlock(&d->lock);
}

void undo_clear(Document *d) {
    while (d->histories) {
        History *h = d->histories;
        d->histories = h->next;
        for (UndoEntry *e = h->undo, *next; e; e = next) next = e->next, free_entry(e);
        for (UndoEntry *e = h->redo, *next; e; e = next) next = e->next, free_entry(e);
        free(h);
    }
    storage_undo_clear(d->id);
}

/* ---------- saving and loading ---------- */

typedef struct {
    StoredUndo *rows;
    int n, cap;
} Rows;

static void add_row(void *arg, const StoredUndo *u) {
    Rows *r = arg;
    if (r->n == r->cap) {
        int cap = r->cap ? r->cap * 2 : 64;
        StoredUndo *more = realloc(r->rows, sizeof(StoredUndo) * (size_t)cap);
        if (!more) return;
        r->rows = more;
        r->cap = cap;
    }
    StoredUndo *s = &r->rows[r->n];
    *s = *u;
    s->user = strdup(u->user);
    s->text = dup_or_null(u->text);
    s->expect = dup_or_null(u->expect);
    if (s->user) r->n++;
}

typedef struct {
    long rev;
    OtOp op;
} Change;

typedef struct {
    Change *list;
    int n, cap;
} Changes;

static void add_change(void *arg, long rev, int type, int pos, const char *old_text, const char *new_text) {
    Changes *c = arg;
    if (type < 0) return;
    if (c->n == c->cap) {
        int cap = c->cap ? c->cap * 2 : 256;
        Change *more = realloc(c->list, sizeof(Change) * (size_t)cap);
        if (!more) return;
        c->list = more;
        c->cap = cap;
    }
    OtOp op = { type, pos, 0, 0 };
    if (type == SPLIT_OP && new_text) op.col = (int)strlen(new_text);
    if (type == JOIN_OP && old_text) op.col = (int)strlen(old_text);
    c->list[c->n++] = (Change){ rev, op };
}

/* Collect every non-guest entry of d as rows, as they are now. */
static int collect_rows(Document *d, Rows *out) {
    out->rows = NULL;
    out->n = out->cap = 0;
    for (History *h = d->histories; h; h = h->next) {
        if (is_guest_name(h->user)) continue;
        for (int redo = 0; redo <= 1; redo++)
            for (UndoEntry *e = redo ? h->redo : h->undo; e; e = e->next) {
                StoredUndo u = { e->seq, h->user, redo, e->op.type, e->op.line, e->op.col, e->n, e->text, e->expect, d->rev };
                if (out->n == out->cap) {
                    int cap = out->cap ? out->cap * 2 : 64;
                    StoredUndo *more = realloc(out->rows, sizeof(StoredUndo) * (size_t)cap);
                    if (!more) return -1;
                    out->rows = more;
                    out->cap = cap;
                }
                out->rows[out->n++] = u;
            }
    }
    return 0;
}

void undo_load(Document *d) {
    Rows rows = { NULL, 0, 0 };
    Changes changes = { NULL, 0, 0 };
    if (storage_undo_load(d->id, add_row, &rows) < 0 || rows.n == 0) goto done;

    long oldest = d->rev;
    for (int i = 0; i < rows.n; i++)
        if (rows.rows[i].rev < oldest) oldest = rows.rows[i].rev;
    if (oldest < d->rev && storage_changes_since(d->id, oldest, add_change, &changes) < 0) goto done;

    int moved = 0;
    for (int i = 0; i < rows.n; i++) {          /* oldest first: each becomes the newest */
        StoredUndo *u = &rows.rows[i];
        if (u->seq > d->undo_seq) d->undo_seq = u->seq;
        UndoEntry *e = calloc(1, sizeof(UndoEntry));
        History *h = e ? find_history(d, u->user, 1) : NULL;
        if (!h) {
            free(e);
            continue;
        }
        e->op = (OtOp){ u->type, u->line, u->col, u->type == CHAR_INSERT_OP ? (u->text ? (int)strlen(u->text) : 0) : 0 };
        e->n = u->n;
        e->seq = u->seq;
        e->text = (char *)u->text;
        e->expect = (char *)u->expect;
        u->text = u->expect = NULL;
        /* Bring it up to date. Changes within a line are stored as whole-line
         * updates, so a character-level entry may end up in the wrong column:
         * the check before undoing catches that. */
        int dropped = 0;
        for (int k = 0; k < changes.n && !dropped; k++) {
            const Change *ch = &changes.list[k];
            if (ch->rev <= u->rev) continue;
            moved = 1;
            if (!move_entry(&e->op, e->text, &ch->op, NULL)) dropped = 1;
        }
        if (dropped) {
            free_entry(e);
            continue;
        }
        UndoEntry **list = u->redo ? &h->redo : &h->undo;
        e->next = *list;
        *list = e;
        if (!u->redo) h->n_undo++;
    }
    if (moved) {                                /* save them as they are now */
        Rows now;
        if (collect_rows(d, &now) == 0) storage_undo_replace(d->id, now.rows, now.n);
        free(now.rows);
    }
done:
    for (int i = 0; i < rows.n; i++) {
        free((char *)rows.rows[i].user);
        free((char *)rows.rows[i].text);
        free((char *)rows.rows[i].expect);
    }
    free(rows.rows);
    free(changes.list);
}

static void save_document(Document *d) {
    pthread_mutex_lock(&d->lock);
    Rows now;
    if (collect_rows(d, &now) == 0) storage_undo_replace(d->id, now.rows, now.n);
    free(now.rows);
    pthread_mutex_unlock(&d->lock);
}

void undo_save_all(void) {
    for_each_document(save_document);
}
