#include "ot.h"

static int is_char_op(int type) {
    return type == CHAR_INSERT_OP || type == CHAR_DELETE_OP;
}

static int is_line_break_op(int type) {
    return type == SPLIT_OP || type == JOIN_OP;
}

/* Move op's place (line, col) past a split of line q at column c. A place
 * exactly at c is the first character of the new line, or, for an insert
 * there, goes after the break only if the break comes first (break_first). */
static void past_split(OtOp *op, int q, int c, int break_first) {
    if (op->line > q) {
        op->line++;
    } else if (op->line == q && (op->col > c || (op->col == c && (break_first || op->type == CHAR_DELETE_OP)))) {
        op->line = q + 1;
        op->col -= c;
    }
}

/* Move op's place past the join of lines q and q + 1 (line q was m long). */
static void past_join(OtOp *op, int q, int m) {
    if (op->line == q + 1) {
        op->line = q;
        op->col += m;
    } else if (op->line > q + 1) {
        op->line--;
    }
}

/*
 * Server rule when op or done is a SPLIT or JOIN. A SPLIT is an inserted
 * line-break, a JOIN a deleted one, so they move like CINS and CDEL do.
 */
static int transform_line_break(OtOp *op, const OtOp *done) {
    int p = op->line, q = done->line;
    switch (done->type) {
        case SPLIT_OP:
            switch (op->type) {
                case INSERT_OP:
                    if (p > q) op->line++;
                    return OT_KEEP;
                case DELETE_OP:
                case UPDATE_OP:
                    if (p == q) return OT_DROP;
                    if (p > q) op->line++;
                    return OT_KEEP;
                case JOIN_OP:          /* its line's end is now the new line's end */
                    if (p == q) {
                        op->line = q + 1;
                        op->col -= done->col;
                    } else if (p > q) {
                        op->line++;
                    }
                    return OT_KEEP;
                default:
                    past_split(op, q, done->col, 1);
                    return OT_KEEP;
            }
        case JOIN_OP:
            switch (op->type) {
                case INSERT_OP:        /* between the two lines: after the joined one */
                    if (p > q + 1) op->line--;
                    return OT_KEEP;
                case DELETE_OP:
                case UPDATE_OP:
                    if (p == q || p == q + 1) return OT_DROP;
                    if (p > q + 1) op->line--;
                    return OT_KEEP;
                case JOIN_OP:
                    if (p == q) return OT_DROP;      /* already joined */
                    if (p == q + 1) {
                        op->line = q;
                        op->col += done->col;
                    } else if (p > q + 1) {
                        op->line--;
                    }
                    return OT_KEEP;
                default:
                    past_join(op, q, done->col);
                    return OT_KEEP;
            }
    }
    /* op is a SPLIT or JOIN, done is a line or character edit. */
    if (op->type == SPLIT_OP) {
        if ((done->type == UPDATE_OP || done->type == DELETE_OP) && q == p) return OT_DROP;
        if (done->type == INSERT_OP && q <= p) op->line++;
        if (done->type == DELETE_OP && q < p) op->line--;
        if (q == p && done->type == CHAR_INSERT_OP && done->col <= op->col) op->col += done->len;
        if (q == p && done->type == CHAR_DELETE_OP && done->col < op->col) op->col--;
        return OT_KEEP;
    }
    /* JOIN of lines p and p + 1 */
    switch (done->type) {
        case INSERT_OP:
            if (q == p + 1) return OT_DROP;           /* the lines are no longer next to each other */
            if (q <= p) op->line++;
            return OT_KEEP;
        case DELETE_OP:
            if (q == p || q == p + 1) return OT_DROP;
            if (q < p) op->line--;
            return OT_KEEP;
        case UPDATE_OP:
            return (q == p || q == p + 1) ? OT_DROP : OT_KEEP;
        case CHAR_INSERT_OP:
            if (q == p) op->col += done->len;
            return OT_KEEP;
        case CHAR_DELETE_OP:
            if (q == p) op->col--;
            return OT_KEEP;
    }
    return OT_KEEP;
}

/* Client rule (mirror of the above) when remote or local is a SPLIT or JOIN. */
static int remote_line_break(OtOp *remote, const OtOp *local) {
    int q = remote->line, p = local->line;
    switch (local->type) {
        case SPLIT_OP:
            switch (remote->type) {
                case INSERT_OP:
                    if (q > p) remote->line++;
                    return OT_KEEP;
                case DELETE_OP:
                case UPDATE_OP:
                    if (q == p) return OT_RESYNC;     /* the server drops local */
                    if (q > p) remote->line++;
                    return OT_KEEP;
                case JOIN_OP:
                    if (q == p) {
                        remote->line = p + 1;
                        remote->col -= local->col;
                    } else if (q > p) {
                        remote->line++;
                    }
                    return OT_KEEP;
                default:
                    past_split(remote, p, local->col, 0);
                    return OT_KEEP;
            }
        case JOIN_OP:
            switch (remote->type) {
                case INSERT_OP:
                    if (q == p + 1) return OT_RESYNC;
                    if (q > p + 1) remote->line--;
                    return OT_KEEP;
                case DELETE_OP:
                case UPDATE_OP:
                    if (q == p || q == p + 1) return OT_RESYNC;
                    if (q > p + 1) remote->line--;
                    return OT_KEEP;
                case JOIN_OP:
                    if (q == p) return OT_DROP;      /* both joined the same lines */
                    if (q == p + 1) {
                        remote->line = p;
                        remote->col += local->col;
                    } else if (q > p + 1) {
                        remote->line--;
                    }
                    return OT_KEEP;
                default:
                    past_join(remote, p, local->col);
                    return OT_KEEP;
            }
    }
    /* remote is a SPLIT or JOIN, local a line or character edit. */
    int first = remote->line, last = remote->line + (remote->type == JOIN_OP ? 1 : 0);
    switch (local->type) {
        case INSERT_OP:
            if (remote->type == JOIN_OP && p == q + 1) return OT_RESYNC;
            if (q >= p) remote->line++;
            return OT_KEEP;
        case DELETE_OP:
            if (p >= first && p <= last) return OT_RESYNC;
            if (q > p) remote->line--;
            return OT_KEEP;
        case UPDATE_OP:
            return (p >= first && p <= last) ? OT_RESYNC : OT_KEEP;
        case CHAR_INSERT_OP:
            if (p != q) return OT_KEEP;
            if (remote->type == JOIN_OP || remote->col > local->col) remote->col += local->len;
            return OT_KEEP;
        case CHAR_DELETE_OP:
            if (p != q) return OT_KEEP;
            if (remote->type == JOIN_OP || remote->col > local->col) remote->col--;
            return OT_KEEP;
    }
    return OT_KEEP;
}

int ot_transform_op(OtOp *op, const OtOp *done) {
    if (is_line_break_op(op->type) || is_line_break_op(done->type)) return transform_line_break(op, done);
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
    if (is_line_break_op(remote->type) || is_line_break_op(local->type)) return remote_line_break(remote, local);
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
