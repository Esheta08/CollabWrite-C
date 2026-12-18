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
 * No networking or screen code here: feed it lines from the server with
 * sync_handle_line(), send what sync_take_outgoing() returns.
 */

#include "ot.h"              /* INSERT_OP ... CHAR_DELETE_OP, SPLIT_OP, JOIN_OP */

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
    long rev;                /* newest server revision included in lines */
    int loaded;              /* a document has been received */

    int has_inflight;        /* sent, waiting for ACK or CONFLICT dropped */
    SyncOp inflight;
    SyncOp *pending;         /* not sent yet, oldest first */
    int npending, cap_pending;

    /* Receiving a "DOC <n> rev <r>" block. */
    int load_next_doc;       /* the next DOC block replaces the document */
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

/* Ask for the next DOC block to replace the document (after sending GET). */
void sync_expect_reload(DocSync *s);

/* What a server line meant for the local copy. */
typedef enum {
    SYNC_EV_NONE,        /* not a document line; the caller may show it */
    SYNC_EV_CONSUMED,    /* handled, nothing for the caller to do */
    SYNC_EV_LOADED,      /* a new document was loaded */
    SYNC_EV_REMOTE,      /* someone else changed the text: see type/pos */
    SYNC_EV_ACKED,       /* our in-flight edit was applied */
    SYNC_EV_DROPPED,     /* our in-flight edit was not applied (message has why) */
    SYNC_EV_RESYNC       /* out of step: send GET (sync_expect_reload was called) */
} SyncEventKind;

typedef struct {
    SyncEventKind kind;
    int type, pos;       /* SYNC_EV_REMOTE: the change as made to the local copy
                            (type SYNC_NOOP if it turned out to change nothing) */
    int col, len;        /* CINS/CDEL/SPLIT: column; CINS: number of characters;
                            JOIN: col is where line pos + 1 now starts in line pos */
    const char *user;    /* SYNC_EV_REMOTE: who made it (points into the line) */
} SyncEvent;

/* Feed one line received from the server (without its '\n'). The line may be
 * modified. */
SyncEvent sync_handle_line(DocSync *s, char *line);

#endif
