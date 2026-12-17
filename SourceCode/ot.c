#include "ot.h"

static int is_char_op(int type) {
    return type == CHAR_INSERT_OP || type == CHAR_DELETE_OP;
}

int ot_transform_op(OtOp *op, const OtOp *done) {
    int p = op->line, q = done->line;
    switch (done->type) {
        case INSERT_OP:
            if (q <= p) op->line = p + 1;
            return OT_KEEP;
        case DELETE_OP:
            if (q < p) {
                op->line = p - 1;
                return OT_KEEP;
            }
            if (q == p && op->type != INSERT_OP) return OT_DROP;
            return OT_KEEP;
        case UPDATE_OP:
            if (q != p) return OT_KEEP;
            if (op->type == UPDATE_OP) return OT_OVERWRITE;
            if (is_char_op(op->type)) return OT_DROP;
            return OT_KEEP;
        case CHAR_INSERT_OP:
            if (q != p) return OT_KEEP;
            if (op->type == UPDATE_OP) return OT_OVERWRITE;
            if (is_char_op(op->type) && done->col <= op->col) op->col += done->len;
            return OT_KEEP;
        case CHAR_DELETE_OP:
            if (q != p) return OT_KEEP;
            if (op->type == UPDATE_OP) return OT_OVERWRITE;
            if (is_char_op(op->type)) {
                if (done->col < op->col) op->col--;
                else if (done->col == op->col && op->type == CHAR_DELETE_OP) return OT_DROP;
            }
            return OT_KEEP;
    }
    return OT_KEEP;
}

int ot_transform_remote(OtOp *remote, const OtOp *local) {
    int q = remote->line, p = local->line;
    switch (local->type) {
        case INSERT_OP:
            /* The server puts local below a line remote inserted at the same place. */
            if (remote->type == INSERT_OP ? q > p : q >= p) remote->line = q + 1;
            return OT_KEEP;
        case DELETE_OP:
            if (q > p) {
                remote->line = q - 1;
                return OT_KEEP;
            }
            if (q == p && remote->type != INSERT_OP) return OT_DROP;   /* line already gone here */
            return OT_KEEP;
        case UPDATE_OP:
            /* local replaces the line after remote: remote's change to it is overwritten.
             * A remote DEL still deletes it (the server drops local). */
            if (q == p && remote->type != INSERT_OP && remote->type != DELETE_OP) return OT_DROP;
            return OT_KEEP;
        case CHAR_INSERT_OP:
            /* Remote whole-line edits win over local character edits (the server
             * drops local), and line numbers don't change. */
            if (q != p || !is_char_op(remote->type)) return OT_KEEP;
            if (remote->type == CHAR_INSERT_OP ? remote->col > local->col : remote->col >= local->col)
                remote->col += local->len;
            return OT_KEEP;
        case CHAR_DELETE_OP:
            if (q != p || !is_char_op(remote->type)) return OT_KEEP;
            if (remote->col > local->col) remote->col--;
            else if (remote->col == local->col && remote->type == CHAR_DELETE_OP) return OT_DROP;
            return OT_KEEP;
    }
    return OT_KEEP;
}

int ot_transform(int type, int *pos, int done_type, int done_pos) {
    OtOp op = { type, *pos, 0, 0 };
    OtOp done = { done_type, done_pos, 0, 0 };
    int res = ot_transform_op(&op, &done);
    *pos = op.line;
    return res;
}
