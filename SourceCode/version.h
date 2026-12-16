#ifndef VERSION_H
#define VERSION_H

#include "text_buffer.h"

typedef struct VersionNode {
    int id;
    char *snapshot;
    struct VersionNode *parent;
    struct VersionNode *first_child;
    struct VersionNode *next_sibling;
} VersionNode;

typedef struct VersionTree {
    VersionNode *root;
    VersionNode *current;   /* version the document was last snapshotted from / restored to */
    int next_id;
} VersionTree;

void vtree_init(VersionTree *vt);
/* Snapshot the buffer as a child of vt->current, so restoring an old version and
 * snapshotting again creates a branch. */
VersionNode* vtree_snapshot(VersionTree *vt, TextBuffer *tb);
void vtree_free(VersionNode *node);
void print_versions(VersionNode *node, int depth);
VersionNode* vtree_find(VersionNode *node, int id);
int vtree_restore(VersionTree *vt, TextBuffer *tb, int id);

#endif
