/* Changing a document: the edit commands, UNDO and REDO. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "editoperation.h"
#include "ot.h"
#include "server.h"
#include "storage.h"

/* Keep everyone's cursor on the same line of text when lines are inserted or
 * deleted above it, and put the editor's own cursor on the line they changed
 * (after a SPLIT, on the new line, as Enter does).
 * Caller holds d->lock (and has applied the change, so line_count is current). */
static void move_cursors(Document *d, Client *editor, int type, int pos) {
    int last = d->buf->line_count > 0 ? d->buf->line_count - 1 : 0;
    pthread_mutex_lock(&clients_mutex);
    for (Client *c = clients; c; c = c->next) {
        if (c->doc != d) continue;
        if (c == editor) c->cursor = type == SPLIT_OP ? pos + 1 : pos;
        else if (type == INSERT_OP && c->cursor >= pos) c->cursor++;
        else if (type == DELETE_OP && c->cursor > pos) c->cursor--;
        else if (type == SPLIT_OP && c->cursor > pos) c->cursor++;
        else if (type == JOIN_OP && c->cursor > pos) c->cursor--;
        if (c->cursor > last) c->cursor = last;
    }
    pthread_mutex_unlock(&clients_mutex);
}

static const char *op_name(int type) {
    switch (type) {
        case INSERT_OP:      return "INS";
        case DELETE_OP:      return "DEL";
        case UPDATE_OP:      return "UPD";
        case CHAR_INSERT_OP: return "CINS";
        case CHAR_DELETE_OP: return "CDEL";
        case SPLIT_OP:       return "SPLIT";
        default:             return "JOIN";
    }
}

/* Edits whose messages carry a column after the line: CINS, CDEL, SPLIT, JOIN. */
static int has_col(int type) {
    return type == CHAR_INSERT_OP || type == CHAR_DELETE_OP || type == SPLIT_OP || type == JOIN_OP;
}

/* The OtOp for a change as it is stored (see storage_record_edit). */
static OtOp stored_op(int type, int pos, const char *old_text, const char *new_text) {
    OtOp op = { type, pos, 0, 0 };
    if (type == SPLIT_OP) op.col = (int)strlen(new_text);
    if (type == JOIN_OP) op.col = (int)strlen(old_text);
    return op;
}

/* Tell the room about the change that produced revision rev, and remember it
 * so later edits based on older revisions can be adjusted. Caller holds d->lock.
 * text is the line for INS/UPD and the inserted text for CINS.
 * SPLIT and JOIN are sent with their column: "SPLIT <line> <col>" and
 * "JOIN <line> <col>", col being the length of line <line> before the join.
 * With ack set (an @rev edit), the author gets "ACK <rev> <op> <line> [<col>]"
 * instead of the APPLY: a client keeping its own copy has already applied its
 * edit, and this way every APPLY it receives is a change it has not applied yet. */
static void announce_op(Document *d, Client *by, long rev, const OtOp *op, const char *text, int ack) {
    Client *skip = ack ? by : NULL;
    const char *name = op_name(op->type);
    switch (op->type) {
        case INSERT_OP:
        case UPDATE_OP:
            broadcast_docf(d, skip, "APPLY %ld %s %s %d %s\n", rev, by->user, name, op->line, text);
            break;
        case DELETE_OP:
            broadcast_docf(d, skip, "APPLY %ld %s DEL %d\n", rev, by->user, op->line);
            break;
        case CHAR_INSERT_OP:
            broadcast_docf(d, skip, "APPLY %ld %s CINS %d %d %s\n", rev, by->user, op->line, op->col, text);
            break;
        default:
            broadcast_docf(d, skip, "APPLY %ld %s %s %d %d\n", rev, by->user, name, op->line, op->col);
            break;
    }
    if (ack) {
        if (has_col(op->type))
            replyf(by, "ACK %ld %s %d %d\n", rev, name, op->line, op->col);
        else
            replyf(by, "ACK %ld %s %d\n", rev, name, op->line);
    }
    OpRecord *r = &d->recent[rev % OT_WINDOW];
    r->type = op->type;
    r->pos = op->line;
    r->col = op->col;
    r->len = op->len;
    snprintf(r->user, sizeof(r->user), "%s", by->user);
    move_cursors(d, by, op->type, op->line);
}

/* A change as stored (used by UNDO, REDO and RESTORE). */
void announce(Document *d, Client *by, long rev, int type, int pos,
                     const char *old_text, const char *new_text) {
    OtOp op = stored_op(type, pos, old_text, new_text);
    announce_op(d, by, rev, &op, new_text, 0);
}

/* Why an @rev edit was dropped, from the kind of change that made it impossible. */
static const char *drop_reason(int done_type) {
    switch (done_type) {
        case DELETE_OP:      return "that line was deleted";
        case UPDATE_OP:      return "that line was replaced";
        case CHAR_DELETE_OP: return "that character was already deleted";
        case SPLIT_OP:       return "that line was split";
        case JOIN_OP:        return "those lines were joined";
        case INSERT_OP:      return "a line was inserted between them";
        default:             return "it no longer applies";
    }
}

/*
 * INS / DEL / UPD (whole lines), CINS / CDEL (within a line) and SPLIT / JOIN
 * (break a line in two, or join a line to the next).
 *
 * base_rev is the revision the client's position refers to, or -1 to mean
 * "the current text". If other changes happened after base_rev, the position
 * is adjusted for each of them in order (see ot.h).
 *
 * The edit is saved to SQLite first; only if that succeeds is it applied in
 * memory and broadcast, so memory and disk never disagree. CINS and CDEL are
 * saved, and kept in the undo history, as an update of the whole line.
 */
void edit_command(Client *c, int type, char *args, const char *usage, long base_rev) {
    OtOp op = { type, 0, 0, 0 };
    int is_char = (type == CHAR_INSERT_OP || type == CHAR_DELETE_OP);
    int takes_col = is_char || type == SPLIT_OP;     /* JOIN's column is worked out here */
    int no_text = type == CHAR_DELETE_OP || type == SPLIT_OP || type == JOIN_OP;
    if (parse_edit_pos(&args, &op.line) < 0 || (takes_col && parse_edit_pos(&args, &op.col) < 0) ||
        (type == CHAR_INSERT_OP && *args == '\0') || (no_text && *args != '\0')) {
        replyf(c, "ERR usage: %s\n", usage);
        return;
    }
    if (type == CHAR_INSERT_OP) op.len = (int)strlen(args);

    /* How the client named the position, for messages. */
    char where[32];
    if (takes_col) snprintf(where, sizeof(where), "%d %d", op.line, op.col);
    else snprintf(where, sizeof(where), "%d", op.line);
    const char *what = op_name(type);

    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);

    if (c->replaced) {          /* its editor has reconnected and will send this again */
        pthread_mutex_unlock(&d->lock);
        return;
    }

    if (!may(c, ACCESS_EDIT)) {
        if (base_rev >= 0) replyf(c, "CONFLICT dropped %s %s @%ld: you can't edit this document\n", what, where, base_rev);
        else require_access(c, ACCESS_EDIT);
        pthread_mutex_unlock(&d->lock);
        return;
    }

    /* An @rev edit that is not applied always gets a "CONFLICT dropped" reply
     * (never a plain ERR), sent under the lock so it reaches the client in
     * order with the APPLY messages around it. */
    char overwrote[USER_NAME_MAX + 1] = "";
    long overwrote_rev = 0;
    if (base_rev >= 0) {
        long oldest = d->load_rev > d->rev - OT_WINDOW ? d->load_rev : d->rev - OT_WINDOW;
        if (base_rev > d->rev || base_rev < oldest) {
            if (base_rev > d->rev)
                replyf(c, "CONFLICT dropped %s %s @%ld: revision %ld is newer than the document (rev %ld)\n",
                       what, where, base_rev, base_rev, d->rev);
            else
                replyf(c, "CONFLICT dropped %s %s @%ld: revision %ld is too old (oldest usable is %ld); "
                       "send GET to resync\n", what, where, base_rev, base_rev, oldest);
            pthread_mutex_unlock(&d->lock);
            return;
        }
        for (long r = base_rev + 1; r <= d->rev; r++) {
            const OpRecord *rec = &d->recent[r % OT_WINDOW];
            OtOp done = { rec->type, rec->pos, rec->col, rec->len };
            int res = ot_transform_op(&op, &done);
            if (res == OT_DROP) {
                replyf(c, "CONFLICT dropped %s %s @%ld: %s by %s at rev %ld\n",
                       what, where, base_rev, drop_reason(rec->type), rec->user, r);
                pthread_mutex_unlock(&d->lock);
                return;
            }
            if (res == OT_OVERWRITE) {
                snprintf(overwrote, sizeof(overwrote), "%s", rec->user);
                overwrote_rev = r;
            }
        }
    }

    /* Check the (adjusted) position against the current text. */
    int pos = op.line;
    int valid = pos < d->buf->line_count + (type == INSERT_OP ? 1 : 0) - (type == JOIN_OP ? 1 : 0);
    const char *old_text = (valid && type != INSERT_OP) ? getLine(d->buf, pos) : NULL;
    if (valid && takes_col) {
        int len = (int)strlen(old_text);
        valid = type == CHAR_DELETE_OP ? op.col < len : op.col <= len;
    }
    if (!valid) {
        if (base_rev >= 0)
            replyf(c, "CONFLICT dropped %s %s @%ld: invalid position\n", what, where, base_rev);
        else
            replyf(c, "ERR invalid position %s\n", where);
        pthread_mutex_unlock(&d->lock);
        return;
    }

    /* The line's new text (for SPLIT, the part it keeps; for JOIN, both lines). */
    char *spliced = NULL;
    const char *new_text = (type == DELETE_OP) ? NULL : args;
    if (is_char || type == SPLIT_OP || type == JOIN_OP) {
        size_t len = strlen(old_text), add = 0;
        if (type == CHAR_INSERT_OP) add = (size_t)op.len;
        if (type == JOIN_OP) add = strlen(getLine(d->buf, pos + 1));
        spliced = malloc(len + add + 1);
        if (!spliced) {
            if (base_rev >= 0) replyf(c, "CONFLICT dropped %s %s @%ld: out of memory\n", what, where, base_rev);
            else replyf(c, "ERR out of memory\n");
            pthread_mutex_unlock(&d->lock);
            return;
        }
        if (type == SPLIT_OP) {
            memcpy(spliced, old_text, (size_t)op.col);
            spliced[op.col] = '\0';
        } else if (type == JOIN_OP) {
            op.col = (int)len;
            memcpy(spliced, old_text, len);
            memcpy(spliced + len, getLine(d->buf, pos + 1), add + 1);
        } else if (type == CHAR_INSERT_OP) {
            memcpy(spliced, old_text, (size_t)op.col);
            memcpy(spliced + op.col, args, add);
            memcpy(spliced + op.col + add, old_text + op.col, len - (size_t)op.col + 1);
        } else {
            memcpy(spliced, old_text, (size_t)op.col);
            memcpy(spliced + op.col, old_text + op.col + 1, len - (size_t)op.col);
        }
        new_text = spliced;
    }

    int stored_type = is_char ? UPDATE_OP : type;
    long rev = storage_record_edit(d->id, c->user, base_rev >= 0 && c->session[0] ? c->session : NULL,
                                   "edit", stored_type, pos, old_text, new_text);
    if (rev < 0) {
        if (base_rev >= 0)
            replyf(c, "CONFLICT dropped %s %s @%ld: could not save edit\n", what, where, base_rev);
        else
            replyf(c, "ERR could not save edit\n");
        pthread_mutex_unlock(&d->lock);
        free(spliced);
        return;
    }
    d->rev = rev;
    switch (stored_type) {
        case INSERT_OP: insertLine(d->buf, pos, new_text); break;
        case DELETE_OP: deleteLine(d->buf, pos); break;
        case UPDATE_OP: updateLine(d->buf, pos, new_text); break;
        case SPLIT_OP:  splitLine(d->buf, pos, op.col); break;
        case JOIN_OP:   joinLines(d->buf, pos); break;
    }
    announce_op(d, c, rev, &op, type == CHAR_INSERT_OP ? args : new_text, base_rev >= 0);
    int open_to_all = d->everyone >= ACCESS_READ;
    pthread_mutex_unlock(&d->lock);

    if (overwrote[0])
        replyf(c, "CONFLICT overwrote line %d @%ld: it was also changed by %s at rev %ld\n",
               pos, base_rev, overwrote, overwrote_rev);
    /* Learn words only from whole lines: a CINS is usually part of a word
     * still being typed, and would put fragments into the dictionary.
     * SPLIT and JOIN only move text that is already there. Words of a private
     * document stay there: suggestions are shown to everyone. */
    if (open_to_all && (type == INSERT_OP || type == UPDATE_OP)) learn_words(new_text);
    free(spliced);
}

/* UNDO / REDO: work out the change it makes, save it, then apply it. */
void undo_redo_command(Client *c, int is_undo) {
    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    if (c->replaced || !require_access(c, ACCESS_EDIT)) {
        pthread_mutex_unlock(&d->lock);
        return;
    }
    const EditOperation *op = is_undo ? peekUndo(d->buf) : peekRedo(d->buf);
    if (!op) {
        pthread_mutex_unlock(&d->lock);
        replyf(c, "ERR nothing to %s\n", is_undo ? "undo" : "redo");
        return;
    }

    /* Redo repeats the operation; undo applies its inverse. */
    int type = op->type;
    const char *old_text = op->oldText, *new_text = op->newText;
    if (is_undo) {
        switch (op->type) {
            case INSERT_OP: type = DELETE_OP; old_text = op->newText; new_text = NULL; break;
            case DELETE_OP: type = INSERT_OP; old_text = NULL; new_text = op->oldText; break;
            case UPDATE_OP: old_text = op->newText; new_text = op->oldText; break;
            /* A split is undone by joining the lines again, and the other way round. */
            case SPLIT_OP:  type = JOIN_OP;  old_text = op->newText; new_text = op->oldText; break;
            case JOIN_OP:   type = SPLIT_OP; old_text = op->newText; new_text = op->oldText; break;
        }
    }

    long rev = storage_record_edit(d->id, c->user, NULL, is_undo ? "undo" : "redo",
                                   type, op->position, old_text, new_text);
    if (rev < 0) {
        pthread_mutex_unlock(&d->lock);
        replyf(c, "ERR could not save %s\n", is_undo ? "undo" : "redo");
        return;
    }
    d->rev = rev;
    /* op only moves between the undo and redo stacks, so its text stays valid. */
    if (is_undo) undo(d->buf);
    else redo(d->buf);
    announce(d, c, rev, type, op->position, old_text, new_text);
    pthread_mutex_unlock(&d->lock);
}
