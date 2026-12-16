#ifndef OT_H
#define OT_H

/*
 * Simplified Operational Transformation (OT) for whole-line edits.
 *
 * A client sends an edit together with the revision it was looking at. If
 * other edits were applied after that revision, the edit's position is out of
 * date. ot_transform() adjusts it for one such edit; the server calls it once
 * for every edit applied since the client's revision, oldest first.
 *
 * Rules (p = the incoming edit's line, q = the already-applied edit's line):
 *   applied INS at q <= p  -> p + 1   (a line appeared above, or at, p)
 *   applied DEL at q <  p  -> p - 1   (a line above p disappeared)
 *   applied DEL at q == p  -> an incoming DEL or UPD has lost its line: dropped.
 *                             An incoming INS still goes at p.
 *   applied UPD at q == p  -> an incoming UPD is still applied, overwriting the
 *                             other change (reported as a conflict).
 *                             An incoming DEL still deletes the line.
 * For two inserts at the same line, the one applied first ends up below.
 */

#include "editoperation.h"   /* INSERT_OP, DELETE_OP, UPDATE_OP */

#define OT_KEEP      0   /* apply at the adjusted position */
#define OT_DROP      1   /* the target line was deleted; do not apply */
#define OT_OVERWRITE 2   /* apply, but it replaces another user's change to the line */

int ot_transform(int type, int *pos, int done_type, int done_pos);

#endif
