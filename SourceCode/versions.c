/* Saved versions: SNAP, DIFF and RESTORE. */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diff.h"
#include "editoperation.h"
#include "server.h"
#include "storage.h"

#define LABEL_MAX 100

/* Version numbers may be written "3" or "v3". */
static int parse_vid(char **p, int *vid) {
    if (**p == 'v' || **p == 'V') (*p)++;
    if (!isdigit((unsigned char)**p) || parse_pos(p, vid) < 0 || *vid < 1) return -1;
    return 0;
}

/* SNAP [label]: save the current text as a new version. */
void snapshot_command(Client *c, const char *label) {
    if (strlen(label) > LABEL_MAX) {
        replyf(c, "ERR label too long (max %d characters)\n", LABEL_MAX);
        return;
    }
    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    if (!require_access(c, ACCESS_EDIT)) {
        pthread_mutex_unlock(&d->lock);
        return;
    }
    char *text = buffer_to_string(d->buf);
    int vid = text ? storage_snapshot(d->id, c->user, label, text, d->rev) : -1;
    if (vid > 0)
        broadcast_docf(d, NULL, "SNAPSHOT %s v%d%s%s\n", c->user, vid, *label ? " " : "", label);
    pthread_mutex_unlock(&d->lock);
    free(text);
    if (vid <= 0) replyf(c, "ERR could not save version\n");
}

/* Load a version's text, replying with an error if it can't. Caller frees. */
static char *load_version(Client *c, int vid) {
    char *text = NULL;
    int found = storage_get_version(c->doc->id, vid, &text);
    if (found == 0) replyf(c, "ERR no such version v%d (see VERSIONS)\n", vid);
    else if (found < 0) replyf(c, "ERR storage error\n");
    return found == 1 ? text : NULL;
}

/* DIFF <a> [b]: what changed from version a to version b (default: the
 * current text). Lines only in a start with '-', lines only in b with '+';
 * each carries its 0-based line number in that text. */
void diff_command(Client *c, char *args) {
    int va, vb = 0;
    if (parse_vid(&args, &va) < 0 || (*args && parse_vid(&args, &vb) < 0) || *args) {
        replyf(c, "ERR usage: DIFF <version> [version]\n");
        return;
    }
    char *ta = load_version(c, va), *tb = NULL;
    if (!ta) return;
    if (vb) {
        if (!(tb = load_version(c, vb))) { free(ta); return; }
    } else {
        pthread_mutex_lock(&c->doc->lock);
        tb = buffer_to_string(c->doc->buf);
        pthread_mutex_unlock(&c->doc->lock);
    }

    int n = 0, m = 0, count = 0;
    char **a = split_lines(ta, &n), **b = tb ? split_lines(tb, &m) : NULL;
    DiffItem *items = NULL;
    if (!a || !b || diff_lines(a, n, b, m, &items, &count) < 0) {
        replyf(c, "ERR documents too large to compare\n");
    } else {
        size_t size = 64;
        int adds = 0, dels = 0;
        for (int i = 0; i < count; i++) {
            if (items[i].op == DIFF_DEL) { size += strlen(a[items[i].a_index]) + 16; dels++; }
            if (items[i].op == DIFF_ADD) { size += strlen(b[items[i].b_index]) + 16; adds++; }
        }
        char *out = malloc(size);
        if (out) {
            char to[16];
            if (vb) snprintf(to, sizeof(to), "v%d", vb);
            else snprintf(to, sizeof(to), "current");
            size_t len = (size_t)snprintf(out, size, "DIFF v%d %s +%d -%d\n", va, to, adds, dels);
            for (int i = 0; i < count; i++) {
                if (items[i].op == DIFF_DEL)
                    len += (size_t)snprintf(out + len, size - len, "- %d %s\n", items[i].a_index, a[items[i].a_index]);
                else if (items[i].op == DIFF_ADD)
                    len += (size_t)snprintf(out + len, size - len, "+ %d %s\n", items[i].b_index, b[items[i].b_index]);
            }
            client_send(c, out, len);
            free(out);
        }
    }
    free(items);
    free_lines(a, n);
    free_lines(b, m);
    free(ta);
    free(tb);
}

/* RESTORE <v>: make the document's text equal to version v.
 * The change is made as ordinary line deletes and inserts (found with the
 * line diff), so every client updates through the usual APPLY messages.
 * The text being replaced is saved as a new version first, and undo history
 * is cleared: to go back, restore that saved version. */
void restore_command(Client *c, char *args) {
    int vid;
    if (parse_vid(&args, &vid) < 0 || *args) {
        replyf(c, "ERR usage: RESTORE <version>\n");
        return;
    }
    char *target = load_version(c, vid);
    if (!target) return;

    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    if (!require_access(c, ACCESS_EDIT)) {
        pthread_mutex_unlock(&d->lock);
        free(target);
        return;
    }
    char *current = buffer_to_string(d->buf);
    int n = 0, m = 0, count = 0;
    char **a = current ? split_lines(current, &n) : NULL;
    char **b = split_lines(target, &m);
    DiffItem *items = NULL;
    StorageEdit *edits = NULL;
    int n_edits = 0, saved = 0, ok = 0;
    long new_rev = d->rev;

    if (a && b && diff_lines(a, n, b, m, &items, &count) < 0) {
        /* Too big for the diff table: replace every line instead. */
        items = malloc(sizeof(DiffItem) * (size_t)(n + m + 1));
        count = 0;
        if (items) {
            for (int i = 0; i < n; i++) items[count++] = (DiffItem){ DIFF_DEL, i, -1 };
            for (int j = 0; j < m; j++) items[count++] = (DiffItem){ DIFF_ADD, -1, j };
        }
    }
    if (a && b && items && (edits = malloc(sizeof(StorageEdit) * (size_t)(count + 1)))) {
        /* Turn the diff into edits at the right positions as the text changes. */
        int k = 0;
        for (int i = 0; i < count; i++) {
            if (items[i].op == DIFF_SAME) k++;
            else if (items[i].op == DIFF_DEL)
                edits[n_edits++] = (StorageEdit){ DELETE_OP, k, a[items[i].a_index], NULL };
            else
                edits[n_edits++] = (StorageEdit){ INSERT_OP, k++, NULL, b[items[i].b_index] };
        }
        ok = storage_restore(d->id, c->user, vid, current, d->rev, edits, n_edits, &saved, &new_rev) == 0;
    }

    if (ok) {
        /* storage_restore numbered the edits d->rev + 1, d->rev + 2, ... */
        for (int i = 0; i < n_edits; i++) {
            if (edits[i].type == DELETE_OP) deleteLine(d->buf, edits[i].pos);
            else insertLine(d->buf, edits[i].pos, edits[i].new_text);
            announce(d, c, d->rev + 1 + i, edits[i].type, edits[i].pos, edits[i].old_text, edits[i].new_text);
        }
        if (n_edits > 0) undo_clear(d);         /* everyone's: the text has been replaced */
        d->rev = new_rev;
        if (saved)
            broadcast_docf(d, NULL, "RESTORED %s v%d rev %ld (previous text saved as v%d)\n",
                           c->user, vid, d->rev, saved);
        else
            broadcast_docf(d, NULL, "RESTORED %s v%d rev %ld (text already matched)\n",
                           c->user, vid, d->rev);
    }
    pthread_mutex_unlock(&d->lock);
    if (!ok) replyf(c, "ERR could not restore v%d\n", vid);

    free(edits);
    free(items);
    free_lines(a, n);
    free_lines(b, m);
    free(current);
    free(target);
}
