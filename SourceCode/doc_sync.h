#ifndef DOC_SYNC_H
#define DOC_SYNC_H

/*
 * Client side of collaborative editing: a local copy of the document that
 * stays in step with the server while the user keeps typing.
 *
 *   - Local edits are applied to the local copy at once and queued.
 *   - Exactly one queued edit is "in flight" at a time, sent as
 *     "@<rev> INS|DEL|UPD|... ..." where rev is the newest server revision this
 *     copy has seen. The server answers with ACK (applied) or
 *     "CONFLICT dropped" (not applied), and only then is the next one sent.
 *   - A change from another user (APPLY) was applied by the server *before*
 *     our in-flight and queued edits. So it is adjusted to fit after them
 *     (the mirror image of the server's rules in ot.h) and our queued edits
 *     are adjusted to fit after it, exactly as the server will adjust them.
 * Every copy therefore ends up with the same text as the server.
 *
 * Reloading (after the connection was lost, or when a change can't be made to
 * fit) keeps the edits the server has not applied. `base` is the text exactly
 * as the server had it at `rev`. Comparing it with the newly received text
 * shows what others changed meanwhile, as a list of edits; our unsent edits are
 * adjusted to fit after those like after any other remote change, and sent.
 *
 * No networking or screen code here: feed it lines from the server with
 * sync_handle_line(), send what sync_take_outgoing() returns.
 */

#include "ot.h"              /* INSERT_OP ... CHAR_DELETE_OP, SPLIT_OP, JOIN_OP */

#define SYNC_MAX_FAILURES 5  /* refusals in a row before giving up on unsent edits */
#define SYNC_NOOP (-1)       /* an edit cancelled by someone else's change */

typedef struct {
    int type;                /* INSERT_OP ... JOIN_OP, or SYNC_NOOP */
    int pos;                 /* line */
    int col;                 /* CINS/CDEL/SPLIT: column; JOIN: length of line pos */
    char *text;              /* INS/UPD: the line; CINS: the inserted text */
} SyncOp;

typedef struct {
    char **lines;
    int n, cap;
} SyncText;

typedef enum {
    SYNC_LOAD_NONE,          /* a DOC block is not for us (the user's own GET) */
    SYNC_LOAD_REPLACE,       /* the next DOC block replaces everything (OPENED) */
    SYNC_LOAD_MERGE          /* ... is merged with our unsent edits */
} SyncLoad;

typedef struct {
    union {                  /* the local copy: s->lines is s->text.lines */
        SyncText text;
        struct { char **lines; int n, cap; };
    };
    SyncText base;           /* the server's text at rev: without our unsent edits */
    long rev;                /* newest server revision included in lines */
    int loaded;              /* a document has been received */
    int offline;             /* connection lost: between sync_disconnected() and RESUME */
    int failures;            /* unexpected "CONFLICT dropped" since the last ACK */
    int given_up;            /* unsent edits discarded because of that */
    int *cursor_line, *cursor_col;   /* see sync_follow_cursor() */

    int has_inflight;        /* sent, waiting for ACK or CONFLICT dropped */
    SyncOp inflight;
    SyncOp *pending;         /* not sent yet, oldest first */
    int npending, cap_pending;

    /* Receiving a "DOC <n> rev <r>" block. */
    SyncLoad load_next_doc;
    int doc_skip;            /* lines still to ignore of a DOC block while offline */
    int doc_expect;          /* lines still to read, or -1 */
    long doc_rev;
    char **doc_lines;
    int doc_n;
} DocSync;

void sync_init(DocSync *s);
void sync_free(DocSync *s);

/* Replace the document (and drop any queued edits). Takes copies. */
void sync_load(DocSync *s, long rev, char **lines, int n);

/* Apply a local edit and queue it for the server. Edits to the same line are
 * combined while they wait. Each returns 0, or -1 if the position is invalid
 * (or no document is loaded yet). */

/* A whole-line edit: INSERT_OP, DELETE_OP or UPDATE_OP (text NULL for DELETE_OP). */
int sync_local(DocSync *s, int type, int pos, const char *text);

/* Insert text into line `line` at column `col`. Others typing on the same
 * line at the same time keep their changes too. */
int sync_insert_text(DocSync *s, int line, int col, const char *text);

/* Delete the character at column `col` of line `line`. */
int sync_delete_char(DocSync *s, int line, int col);

/* Break line `line` at column `col`: the rest becomes a new line after it
 * (Enter). Text others type on either side stays on its side. */
int sync_split_line(DocSync *s, int line, int col);

/* Append line `line` + 1 to line `line` (Backspace at the start of a line). */
int sync_join_lines(DocSync *s, int line);

/* If nothing is in flight and something is queued, start sending the next
 * edit: returns a malloc'd "@rev ...\n" line for the server (caller frees and
 * sends it). Otherwise NULL. */
char *sync_take_outgoing(DocSync *s);

/* True while edits are queued or in flight. */
int sync_busy(const DocSync *s);

/* True if local edits are accepted: also while offline or merging, but not
 * before a document is loaded or while another one is being opened. */
int sync_editable(const DocSync *s);

/*
 * We may not edit this document any more: forget unsent edits (the server
 * refuses them) and take its text as it is. Returns 1 if the caller must send
 * GET for that, 0 if a DOC block is on its way already.
 */
int sync_discard(DocSync *s);

/* Reloading moves text around; keep this cursor on the same character. */
void sync_follow_cursor(DocSync *s, int *line, int *col);

/*
 * The connection was lost. Local edits are still accepted, but nothing is sent
 * and server lines are ignored until "RESUME <rev>" arrives on a new
 * connection. That says which of this session's edits were applied; the DOC
 * block after it is merged with the others.
 * The caller sends SESSION <id>, reopens the document and sends RESUME.
 */
void sync_disconnected(DocSync *s);

/* What a server line meant for the local copy. */
typedef enum {
    SYNC_EV_NONE,        /* not a document line; the caller may show it */
    SYNC_EV_CONSUMED,    /* handled, nothing for the caller to do */
    SYNC_EV_LOADED,      /* a new document was loaded */
    SYNC_EV_REMOTE,      /* someone else changed the text: see type/pos */
    SYNC_EV_ACKED,       /* our in-flight edit was applied */
    SYNC_EV_DROPPED,     /* our in-flight edit was not applied (message has why) */
    SYNC_EV_RESYNC       /* out of step: send GET (its DOC block will be merged) */
} SyncEventKind;

typedef struct {
    SyncEventKind kind;
    int type, pos;       /* SYNC_EV_REMOTE: the change as made to the local copy
                            (type SYNC_NOOP if it turned out to change nothing) */
    int col, len;        /* CINS/CDEL/SPLIT: column; CINS: number of characters;
                            JOIN: col is where line pos + 1 now starts in line pos */
    const char *user;    /* SYNC_EV_REMOTE: who made it (points into the line) */
    int merged;          /* SYNC_EV_LOADED: merged, not replaced */
    int dropped;         /* SYNC_EV_LOADED: unsent edits that could not be kept */
} SyncEvent;

/* Keep a cursor on the same character after a SYNC_EV_REMOTE change. Text
 * inserted right at the cursor goes before it. */
void sync_move_cursor(const SyncEvent *ev, int *line, int *col);

/* Feed one line received from the server (without its '\n'). The line may be
 * modified. */
SyncEvent sync_handle_line(DocSync *s, char *line);

#endif
