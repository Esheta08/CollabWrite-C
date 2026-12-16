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

static int valid_pos(const DocSync *s, int type, int pos) {
    return pos >= 0 && pos < s->n + (type == INSERT_OP ? 1 : 0);
}

static void apply(DocSync *s, int type, int pos, const char *text) {
    switch (type) {
        case INSERT_OP: lines_insert(s, pos, text); break;
        case DELETE_OP: lines_delete(s, pos); break;
        case UPDATE_OP: lines_update(s, pos, text); break;
    }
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

int sync_local(DocSync *s, int type, int pos, const char *text) {
    if (!s->loaded || s->load_next_doc || !valid_pos(s, type, pos)) return -1;
    apply(s, type, pos, text);

    /* While waiting to be sent, a later change to the same line replaces the
     * earlier one: typing a word becomes one UPD, not one per letter. */
    if (type == UPDATE_OP && s->npending > 0) {
        SyncOp *last = &s->pending[s->npending - 1];
        if (last->pos == pos && (last->type == UPDATE_OP || last->type == INSERT_OP)) {
            free(last->text);
            last->text = xstrdup(text);
            return 0;
        }
    }
    if (s->npending == s->cap_pending) {
        s->cap_pending = s->cap_pending ? s->cap_pending * 2 : 16;
        s->pending = xrealloc(s->pending, sizeof(SyncOp) * (size_t)s->cap_pending);
    }
    SyncOp *op = &s->pending[s->npending++];
    op->type = type;
    op->pos = pos;
    op->text = (type == DELETE_OP) ? NULL : xstrdup(text);
    return 0;
}

char *sync_take_outgoing(DocSync *s) {
    if (s->has_inflight || s->npending == 0 || s->load_next_doc) return NULL;
    s->inflight = s->pending[0];
    s->has_inflight = 1;
    memmove(s->pending, s->pending + 1, sizeof(SyncOp) * (size_t)(s->npending - 1));
    s->npending--;

    const SyncOp *op = &s->inflight;
    const char *name = op->type == INSERT_OP ? "INS" : op->type == DELETE_OP ? "DEL" : "UPD";
    const char *text = op->text ? op->text : "";
    size_t size = strlen(text) + 64;
    char *msg = malloc(size);
    if (!msg) return NULL;
    if (op->type == DELETE_OP) snprintf(msg, size, "@%ld %s %d\n", s->rev, name, op->pos);
    else snprintf(msg, size, "@%ld %s %d %s\n", s->rev, name, op->pos, text);
    return msg;
}

/* ---------- changes from other users ---------- */

/*
 * The server applied remote change R before our local edit L, but our copy
 * already has L. Adjust R so that applying it after L gives the same text the
 * server ends up with when it adjusts L after R (ot_transform). This mirrors
 * ot.h rule by rule; a cancelled R becomes SYNC_NOOP.
 */
static void remote_after_local(int *rtype, int *rpos, int ltype, int lpos) {
    int q = *rpos;
    switch (*rtype) {
        case INSERT_OP:
            /* Server: L moves below R when R inserted at or above it. */
            if (ltype == INSERT_OP && q > lpos) *rpos = q + 1;
            else if (ltype == DELETE_OP && q > lpos) *rpos = q - 1;
            break;
        case DELETE_OP:
            if (ltype == INSERT_OP) {
                if (q >= lpos) *rpos = q + 1;
            } else if (ltype == DELETE_OP) {
                if (q == lpos) *rtype = SYNC_NOOP;      /* both deleted the same line */
                else if (q > lpos) *rpos = q - 1;
            }
            /* L = UPD of the same line: the server drops L, the line still goes. */
            break;
        case UPDATE_OP:
            if (ltype == INSERT_OP) {
                if (q >= lpos) *rpos = q + 1;
            } else if (ltype == DELETE_OP) {
                if (q == lpos) *rtype = SYNC_NOOP;      /* our delete wins */
                else if (q > lpos) *rpos = q - 1;
            } else if (ltype == UPDATE_OP && q == lpos) {
                *rtype = SYNC_NOOP;                     /* our update is applied last */
            }
            break;
    }
}

/* Returns 0, or -1 if the change doesn't fit the local copy (out of step). */
static int remote_change(DocSync *s, long rev, int type, int pos, const char *text, SyncEvent *ev) {
    if (rev != s->rev + 1) return -1;

    /* Adjust R past our in-flight edit, then each queued edit in order, and
     * adjust each of those as the server will (it applies R first). */
    int rtype = type, rpos = pos;
    int nchain = s->npending + (s->has_inflight ? 1 : 0);
    for (int i = 0; i < nchain && rtype != SYNC_NOOP; i++) {
        SyncOp *L = (s->has_inflight && i == 0) ? &s->inflight : &s->pending[i - (s->has_inflight ? 1 : 0)];
        if (L->type == SYNC_NOOP) continue;
        int nt = rtype, np = rpos;
        remote_after_local(&nt, &np, L->type, L->pos);
        if (ot_transform(L->type, &L->pos, rtype, rpos) == OT_DROP) {
            L->type = SYNC_NOOP;       /* the server will drop it too */
            free_op(L);
        }
        rtype = nt;
        rpos = np;
    }

    /* Queued edits that were cancelled will never be sent. */
    int k = 0;
    for (int i = 0; i < s->npending; i++) {
        if (s->pending[i].type == SYNC_NOOP) free_op(&s->pending[i]);
        else s->pending[k++] = s->pending[i];
    }
    s->npending = k;

    if (rtype != SYNC_NOOP) {
        if (!valid_pos(s, rtype, rpos)) return -1;
        apply(s, rtype, rpos, text);
    }
    s->rev = rev;
    ev->kind = SYNC_EV_REMOTE;
    ev->type = rtype;
    ev->pos = rpos;
    return 0;
}

/* ---------- server messages ---------- */

static int op_from_name(const char *name) {
    if (strcmp(name, "INS") == 0) return INSERT_OP;
    if (strcmp(name, "DEL") == 0) return DELETE_OP;
    if (strcmp(name, "UPD") == 0) return UPDATE_OP;
    return SYNC_NOOP;
}

static SyncEvent resync(DocSync *s) {
    SyncEvent ev = { SYNC_EV_RESYNC, SYNC_NOOP, 0, NULL };
    clear_queue(s);
    sync_expect_reload(s);
    return ev;
}

SyncEvent sync_handle_line(DocSync *s, char *line) {
    SyncEvent ev = { SYNC_EV_NONE, SYNC_NOOP, 0, NULL };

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
        /* APPLY <rev> <user> <op> <pos>[ <text>] */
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
        int pos = (int)strtol(sp + 1, &end, 10);
        const char *text = (*end == ' ') ? end + 1 : "";
        if (type == SYNC_NOOP || remote_change(s, rev, type, pos, text, &ev) < 0) return resync(s);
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
