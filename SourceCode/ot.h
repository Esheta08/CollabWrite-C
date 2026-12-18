#ifndef OT_H
#define OT_H

/*
 * Simplified Operational Transformation (OT).
 *
 * A client sends an edit together with the revision it was looking at. If
 * other edits were applied after that revision, the edit's position is out of
 * date. ot_transform_op() adjusts it for one such edit; the server calls it
 * once for every edit applied since the client's revision, oldest first.
 *
 * Edits are whole-line, within one line, or split/join lines:
 *   INS p text      insert a line          DEL p       delete a line
 *   UPD p text      replace a line         CINS p c text  insert text at column c
 *   CDEL p c        delete the character at column c
 *   SPLIT p c       break line p at column c (Enter): its text from c on
 *                   becomes a new line p + 1
 *   JOIN p c        append line p + 1 to line p (Backspace at the start of a
 *                   line); c is the length of line p, where the two meet
 *
 * Rules for an incoming edit on line p after an applied edit on line q:
 *   applied INS at q <= p  -> p + 1   (a line appeared above, or at, p)
 *   applied DEL at q <  p  -> p - 1   (a line above p disappeared)
 *   applied DEL at q == p  -> an incoming INS still goes at p; anything else
 *                             has lost its line and is dropped.
 *   applied UPD at q == p  -> an incoming UPD is still applied, overwriting the
 *                             other change (reported as a conflict); CINS/CDEL
 *                             are dropped (the text they refer to was replaced);
 *                             INS and DEL are applied.
 *   applied CINS/CDEL on p -> an incoming UPD overwrites it (conflict); an
 *                             incoming CINS/CDEL on the same line has its column
 *                             adjusted, so both changes are kept:
 *       applied CINS at column k (n chars): incoming column c >= k -> c + n
 *       applied CDEL at column k:           incoming column c >  k -> c - 1
 *                                           incoming CDEL at c == k: dropped
 *                                           (that character is already gone)
 * SPLIT and JOIN follow the same rules as inserting or deleting a line-break
 * character, so text typed on either side of it moves with it:
 *   applied SPLIT p c: lines below p move down one; on line p, an incoming
 *                      CINS/CDEL/SPLIT at column >= c moves to line p + 1,
 *                      column - c. An incoming DEL or UPD of line p is
 *                      dropped (it now names only half of the text).
 *   applied JOIN p c:  line p + 1 becomes line p from column c on; lines
 *                      below move up one. An incoming DEL or UPD of either
 *                      line is dropped, as is the same JOIN again.
 *   an incoming SPLIT or JOIN is dropped if its line was deleted or replaced,
 *   and a JOIN also if a line was inserted between the two lines.
 * For two inserts at the same place, the one applied first comes first: its
 * line ends up above, its text before (a line-break counts as text).
 */

#include "editoperation.h"   /* INSERT_OP, DELETE_OP, UPDATE_OP, SPLIT_OP, JOIN_OP */

#define CHAR_INSERT_OP 3     /* insert text into a line at a column */
#define CHAR_DELETE_OP 4     /* delete one character of a line */

#define OT_KEEP      0   /* apply at the adjusted position */
#define OT_DROP      1   /* the text it refers to is gone; do not apply */
#define OT_OVERWRITE 2   /* apply, but it replaces another user's change to the line */
#define OT_RESYNC    3   /* ot_transform_remote only: no single edit can bring this
                            copy in line with the server; reload the document */

typedef struct {
    int type;   /* INSERT_OP ... CHAR_DELETE_OP, SPLIT_OP or JOIN_OP */
    int line;
    int col;    /* CINS/CDEL/SPLIT: column; JOIN: length of the first line */
    int len;    /* CHAR_INSERT_OP: number of characters inserted */
} OtOp;

/* Server side: adjust op, made without knowing about done, to apply after done. */
int ot_transform_op(OtOp *op, const OtOp *done);

/*
 * Client side, the mirror image: the server applied remote before local, but
 * this client has already applied local. Adjust remote so that applying it
 * after local gives the same text as the server (which applies remote, then
 * local adjusted with ot_transform_op). Returns OT_DROP if remote no longer
 * changes anything here (local replaces or already removed what it changed),
 * and OT_RESYNC in the rare cases where the server drops local because of
 * remote but undoing local here would take more than one edit (a SPLIT or
 * JOIN against a whole-line edit of the same lines).
 */
int ot_transform_remote(OtOp *remote, const OtOp *local);

/* Whole-line edits only (kept for callers that have no columns). */
int ot_transform(int type, int *pos, int done_type, int done_pos);

#endif
