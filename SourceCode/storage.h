#ifndef STORAGE_H
#define STORAGE_H

#include "password.h"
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

/* Returns the new document id, 0 if the name is taken, -1 on error. With an
 * owner, only they can open it at first; with NULL, everyone can edit it. */
int storage_create_doc(const char *name, const char *owner);

/* Who may do what with a document. */
enum { ACCESS_NONE, ACCESS_READ, ACCESS_EDIT, ACCESS_OWNER };

/* A document's owner ("" if none; at least 33 bytes) and what everyone may do. 0 or -1. */
int storage_get_owner(int doc_id, char *owner, size_t size, int *everyone);
/* Give an unowned document an owner. 0 or -1. */
int storage_set_owner(int doc_id, const char *owner);
int storage_set_everyone(int doc_id, int level);
/* What this user was given personally: a level, or -1 on error. */
int storage_get_share(int doc_id, const char *user);
int storage_set_share(int doc_id, const char *user, int level);   /* ACCESS_NONE removes it */
/* Give a document a new name: 1, 0 if the name is taken, -1 on error. */
int storage_rename_doc(int doc_id, const char *name);
/* Delete a document with its lines, history, versions, shares and undo histories. 0 or -1. */
int storage_delete_doc(int doc_id);
/* Make `to` the owner instead of `from`, who keeps a share to edit. 0 or -1. */
int storage_give_doc(int doc_id, const char *from, const char *to);
/* "SHARES <n>\n", then "<user> <owner|edit|read|none>\n" per line: the owner,
 * everyone, and each user with a share. Caller frees. NULL on error. */
char *storage_list_shares(int doc_id);
const char *access_name(int level);

/* Load the document's lines into tb (no undo history) and its revision into *rev.
 * Returns 0 on success, -1 on error. */
int storage_load_doc(int doc_id, TextBuffer *tb, long *rev);

/*
 * Persist one line edit and log it. Returns the document's new revision,
 * or -1 on error (in which case nothing was changed).
 *   type     : INSERT_OP, DELETE_OP, UPDATE_OP, SPLIT_OP or JOIN_OP (see editoperation.h)
 *   user     : who made the edit; also stored as the line's author
 *   session  : the editor session an @rev edit came from, or NULL
 *   source   : "edit", "undo", "redo" (or "restore", via storage_restore)
 *   old_text : the line's text before the edit (NULL for an insert)
 *   new_text : the line's text after the edit  (NULL for a delete)
 *              SPLIT: old_text is the whole line, new_text the part it keeps;
 *              JOIN:  old_text is line pos, new_text it with line pos + 1 appended
 */
long storage_record_edit(int doc_id, const char *user, const char *session, const char *source,
                         int type, int pos, const char *old_text, const char *new_text);

/* Passwords that protect user names. */
int storage_get_password(const char *user, PasswordHash *out);   /* 1 found, 0 none, -1 error */
int storage_set_password(const char *user, const PasswordHash *pw);   /* add or replace; 0 or -1 */

/* The revision made by the newest edit saved with this session, 0 if none, -1
 * on error. Saved together with the edit itself, so an editor that lost its
 * connection can find out for certain whether its last edit was applied. */
long storage_last_session_rev(int doc_id, const char *session);

/* "DOCS <n>\n" then one "<name> <lines> lines, rev <rev>[, owner <user>]\n" per
 * document that this user (NULL: anyone) may open. Caller frees. NULL on error. */
char *storage_list_docs(const char *user);

/* "HISTORY <n>\n" then the newest `limit` operations, newest first. Caller frees. */
char *storage_history(int doc_id, int limit);

/* "BLAME <n>\n" then "<line> <author> <date> <time> | <text>\n" for every line:
 * who last wrote each line and when. Caller frees. */
char *storage_blame(int doc_id);

/* ---- versions ----
 * Versions are full copies of a document's text, arranged as a tree: each new
 * version's parent is the document's "current" version, the one last saved or
 * restored. Restoring an old version and saving again therefore starts a branch. */

/* Save content as a new version. Returns its id (1, 2, ... per document), or -1. */
int storage_snapshot(int doc_id, const char *user, const char *label,
                     const char *content, long rev);

/* Fetch a version's text into *content (caller frees).
 * Returns 1 if found, 0 if there is no such version, -1 on error. */
int storage_get_version(int doc_id, int vid, char **content);

/* "VERSIONS <n>\n" then the version tree, children indented under their parent.
 * Caller frees. NULL on error. */
char *storage_versions(int doc_id);

typedef struct {
    int type;                 /* INSERT_OP or DELETE_OP (UPDATE_OP also works) */
    int pos;
    const char *old_text;
    const char *new_text;
} StorageEdit;

/*
 * Restore a version, all in one transaction:
 *   1. if there are edits, save current_content as a new version first (so the
 *      text being replaced can be restored later); its id goes in *saved_vid,
 *   2. apply the edits in order, logged with source "restore",
 *   3. make target_vid the current version.
 * On success returns 0 and the final revision in *new_rev. On failure nothing
 * changes and -1 is returned.
 */
int storage_restore(int doc_id, const char *user, int target_vid,
                    const char *current_content, long rev,
                    const StorageEdit *edits, int n_edits,
                    int *saved_vid, long *new_rev);

/* ---- undo histories (see undo.c) ---- */

typedef struct {
    long seq;                 /* unique per document; larger is newer */
    const char *user;
    int redo;                 /* 0: in the undo list, 1: in the redo list */
    int type, line, col, n;   /* what undoing (redoing) it does; n: characters */
    const char *text, *expect;
    long rev;                 /* the revision at which line and col were right */
} StoredUndo;

int storage_undo_put(int doc_id, const StoredUndo *u);       /* add, or replace by seq; 0 or -1 */
int storage_undo_delete(int doc_id, long seq);
int storage_undo_clear(int doc_id);
/* Replace all of the document's saved entries with these, in one transaction. */
int storage_undo_replace(int doc_id, const StoredUndo *u, int n);
/* Call fn for every saved entry, oldest first (fn must not call storage). 0 or -1. */
int storage_undo_load(int doc_id, void (*fn)(void *arg, const StoredUndo *u), void *arg);
/* Call fn for every change after revision rev, oldest first, as stored by
 * storage_record_edit (fn must not call storage). 0 or -1. */
int storage_changes_since(int doc_id, long rev,
                          void (*fn)(void *arg, long rev, int type, int pos, const char *old_text, const char *new_text),
                          void *arg);

#endif
