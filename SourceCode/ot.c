#include "ot.h"

int ot_transform(int type, int *pos, int done_type, int done_pos) {
    int p = *pos;
    switch (done_type) {
        case INSERT_OP:
            if (done_pos <= p) *pos = p + 1;
            return OT_KEEP;
        case DELETE_OP:
            if (done_pos < p) {
                *pos = p - 1;
                return OT_KEEP;
            }
            if (done_pos == p && type != INSERT_OP) return OT_DROP;
            return OT_KEEP;
        case UPDATE_OP:
            if (done_pos == p && type == UPDATE_OP) return OT_OVERWRITE;
            return OT_KEEP;
    }
    return OT_KEEP;
}
