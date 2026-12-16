#ifndef STORAGE_H
#define STORAGE_H

#include "text_buffer.h"

/*
 * Persistent storage for documents, backed by SQLite.
 *
 * The in-memory TextBuffer stays the fast working copy; every edit is also
 * written here (in one transaction) so documents survive a server restart,
 * and every edit is appended to an operation log that HISTORY reads.
 *
 * All functions are thread-safe: calls are serialised on one connection.
 */

/* Open (or create) the database at path. Returns 0 on success. */
int storage_open(const char *path);

/* Checkpoint and close. Later calls fail with -1. */
void storage_close(void);

/* Returns the document id, 0 if no such document, -1 on error. */
int storage_find_doc(const char *name);

/* Returns the new document id, 0 if the name is taken, -1 on error. */
int storage_create_doc(const char *name);

/* Load the document's lines into tb (no undo history) and its revision into *rev.
 * Returns 0 on success, -1 on error. */
int storage_load_doc(int doc_id, TextBuffer *tb, long *rev);

/*
 * Persist one line edit and log it. Returns the document's new revision,
 * or -1 on error (in which case nothing was changed).
 *   type     : INSERT_OP, DELETE_OP or UPDATE_OP (see editoperation.h)
 *   user     : who made the edit; also stored as the line's author
 *   source   : "edit", "undo" or "redo"
 *   old_text : the line's text before the edit (NULL for an insert)
 *   new_text : the line's text after the edit  (NULL for a delete)
 */
long storage_record_edit(int doc_id, const char *user, const char *source,
                         int type, int pos, const char *old_text, const char *new_text);

/* "DOCS <n>\n" then one "<name> <lines> lines, rev <rev>\n" per document.
 * Caller frees. NULL on error. */
char *storage_list_docs(void);

/* "HISTORY <n>\n" then the newest `limit` operations, newest first. Caller frees. */
char *storage_history(int doc_id, int limit);

/* "BLAME <n>\n" then "<line> <author> <date> <time> | <text>\n" for every line:
 * who last wrote each line and when. Caller frees. */
char *storage_blame(int doc_id);

#endif
