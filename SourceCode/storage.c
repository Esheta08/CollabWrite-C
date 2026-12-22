#include "storage.h"
#include "editoperation.h"

#include <pthread.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 1: initial; 2: lines.author, lines.updated_at;
 * 3: versions table, documents.current_vid, 'restore' operations;
 * 4: 'SPLIT' and 'JOIN' operations; 5: operations.session;
 * 6: accounts table; 7: documents.owner, documents.everyone, shares table;
 * 8: undo_entries table */
#define SCHEMA_VERSION 8

/* The operations log: one row per change, numbered per document. */
#define OPERATIONS_COLUMNS \
    "  doc_id   INTEGER NOT NULL REFERENCES documents(id) ON DELETE CASCADE," \
    "  rev      INTEGER NOT NULL," \
    "  user     TEXT," \
    "  source   TEXT NOT NULL CHECK (source IN ('edit','undo','redo','restore'))," \
    "  type     TEXT NOT NULL CHECK (type IN ('INS','DEL','UPD','SPLIT','JOIN'))," \
    "  position INTEGER NOT NULL," \
    "  old_text TEXT," \
    "  new_text TEXT," \
    "  ts       INTEGER NOT NULL DEFAULT (strftime('%s','now'))," \
    "  session  TEXT," /* the editor session that sent it (see storage_last_session_rev) */ \
    "  PRIMARY KEY (doc_id, rev)" \
    ");"

static sqlite3 *db = NULL;
static pthread_mutex_t db_mutex = PTHREAD_MUTEX_INITIALIZER;

static const char *SCHEMA =
    "CREATE TABLE IF NOT EXISTS documents ("
    "  id         INTEGER PRIMARY KEY,"
    "  name       TEXT UNIQUE NOT NULL,"
    "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
    "  head_rev   INTEGER NOT NULL DEFAULT 0,"
    "  current_vid INTEGER,"          /* version last saved or restored: parent of the next SNAP */
    "  owner      TEXT,"              /* NULL: nobody's, everyone may edit */
    "  everyone   INTEGER NOT NULL DEFAULT 2"   /* ACCESS_...: what anyone may do */
    ");"
    /* Current text of every document, one row per line. */
    "CREATE TABLE IF NOT EXISTS lines ("
    "  doc_id  INTEGER NOT NULL REFERENCES documents(id) ON DELETE CASCADE,"
    "  line_no INTEGER NOT NULL,"
    "  text    TEXT    NOT NULL,"
    "  author  TEXT,"                 /* who last wrote this line */
    "  updated_at INTEGER,"           /* when (unix time) */
    "  PRIMARY KEY (doc_id, line_no)"
    ");"
    /* Append-only log: one row per change, numbered per document. For SPLIT,
     * old_text is the line and new_text its first part; for JOIN, old_text is
     * the first line and new_text the two joined. */
    "CREATE TABLE IF NOT EXISTS operations (" OPERATIONS_COLUMNS
    /* Saved versions. parent_vid makes them a tree: restoring an old version
     * and saving again starts a new branch. */
    "CREATE TABLE IF NOT EXISTS versions ("
    "  doc_id     INTEGER NOT NULL REFERENCES documents(id) ON DELETE CASCADE,"
    "  vid        INTEGER NOT NULL,"   /* 1, 2, 3 ... per document */
    "  parent_vid INTEGER,"
    "  rev        INTEGER NOT NULL,"   /* document revision it was taken at */
    "  label      TEXT,"
    "  author     TEXT,"
    "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
    "  content    TEXT NOT NULL,"
    "  PRIMARY KEY (doc_id, vid)"
    ");"
    /* What owners allow particular users (ACCESS_READ or ACCESS_EDIT). */
    "CREATE TABLE IF NOT EXISTS shares ("
    "  doc_id INTEGER NOT NULL REFERENCES documents(id) ON DELETE CASCADE,"
    "  user   TEXT NOT NULL,"
    "  level  INTEGER NOT NULL,"
    "  PRIMARY KEY (doc_id, user)"
    ");"
    /* User names protected by a password (see password.h). */
    "CREATE TABLE IF NOT EXISTS accounts ("
    "  name       TEXT PRIMARY KEY NOT NULL,"
    "  salt       BLOB NOT NULL,"
    "  hash       BLOB NOT NULL,"
    "  iterations INTEGER NOT NULL,"
    "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))"
    ");"
    /* Each user's undo and redo lists (see undo.c). line and col were right
     * at revision rev; changes after it are applied to them when loading. */
    "CREATE TABLE IF NOT EXISTS undo_entries ("
    "  doc_id INTEGER NOT NULL REFERENCES documents(id) ON DELETE CASCADE,"
    "  seq    INTEGER NOT NULL,"          /* larger is newer */
    "  user   TEXT NOT NULL,"
    "  redo   INTEGER NOT NULL,"          /* 0: the undo list, 1: the redo list */
    "  type   INTEGER NOT NULL,"
    "  line   INTEGER NOT NULL,"
    "  col    INTEGER NOT NULL,"
    "  n      INTEGER NOT NULL,"
    "  text   TEXT,"
    "  expect TEXT,"
    "  rev    INTEGER NOT NULL,"
    "  PRIMARY KEY (doc_id, seq)"
    ");";

/* Prepared once in storage_open, reused for every call. */
enum {
    ST_FIND_DOC, ST_CREATE_DOC, ST_DOC_REV, ST_LOAD_LINES,
    ST_SHIFT, ST_UNFLIP, ST_INSERT_LINE, ST_DELETE_LINE, ST_UPDATE_LINE,
    ST_BUMP_REV, ST_INSERT_OP, ST_LIST_DOCS, ST_HISTORY, ST_BLAME,
    ST_CUR_VID, ST_NEXT_VID, ST_INSERT_VERSION, ST_SET_CUR_VID, ST_GET_VERSION, ST_VERSIONS,
    ST_LAST_SESSION_REV, ST_GET_PASSWORD, ST_SET_PASSWORD,
    ST_GET_OWNER, ST_SET_OWNER, ST_SET_EVERYONE, ST_GET_SHARE, ST_SET_SHARE, ST_REMOVE_SHARE, ST_LIST_SHARES,
    ST_RENAME_DOC, ST_DELETE_DOC, ST_GIVE_DOC,
    ST_UNDO_PUT, ST_UNDO_DELETE, ST_UNDO_CLEAR, ST_UNDO_LOAD, ST_CHANGES_SINCE,
    ST_COUNT
};

static const char *SQL[ST_COUNT] = {
    [ST_FIND_DOC]    = "SELECT id FROM documents WHERE name = ?1",
    [ST_CREATE_DOC]  = "INSERT INTO documents(name, owner, everyone) VALUES (?1, ?2, ?3)",
    [ST_DOC_REV]     = "SELECT head_rev FROM documents WHERE id = ?1",
    [ST_LOAD_LINES]  = "SELECT text FROM lines WHERE doc_id = ?1 ORDER BY line_no",
    /* Line numbers are part of the primary key, so shifting them in place
     * would collide. Move the affected rows to unique negative numbers
     * (-1 - new_line_no) first, then flip them back. */
    [ST_SHIFT]       = "UPDATE lines SET line_no = -1 - (line_no + ?3)"
                       " WHERE doc_id = ?1 AND line_no >= ?2",
    [ST_UNFLIP]      = "UPDATE lines SET line_no = -1 - line_no"
                       " WHERE doc_id = ?1 AND line_no < 0",
    [ST_INSERT_LINE] = "INSERT INTO lines(doc_id, line_no, text, author, updated_at)"
                       " VALUES (?1, ?2, ?3, ?4, strftime('%s','now'))",
    [ST_DELETE_LINE] = "DELETE FROM lines WHERE doc_id = ?1 AND line_no = ?2",
    [ST_UPDATE_LINE] = "UPDATE lines SET text = ?3, author = ?4, updated_at = strftime('%s','now')"
                       " WHERE doc_id = ?1 AND line_no = ?2",
    [ST_BUMP_REV]    = "UPDATE documents SET head_rev = head_rev + 1 WHERE id = ?1",
    [ST_INSERT_OP]   = "INSERT INTO operations(doc_id, rev, user, source, type, position,"
                       " old_text, new_text, session) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)",
    [ST_LAST_SESSION_REV] = "SELECT COALESCE(MAX(rev), 0) FROM operations"
                       " WHERE doc_id = ?1 AND session = ?2",
    [ST_GET_PASSWORD] = "SELECT salt, hash, iterations FROM accounts WHERE name = ?1",
    [ST_SET_PASSWORD] = "INSERT INTO accounts(name, salt, hash, iterations) VALUES (?1, ?2, ?3, ?4)"
                       " ON CONFLICT(name) DO UPDATE SET salt = excluded.salt, hash = excluded.hash,"
                       " iterations = excluded.iterations",
    [ST_GET_OWNER]   = "SELECT COALESCE(owner, ''), everyone FROM documents WHERE id = ?1",
    [ST_SET_OWNER]   = "UPDATE documents SET owner = ?2 WHERE id = ?1 AND owner IS NULL",
    [ST_SET_EVERYONE] = "UPDATE documents SET everyone = ?2 WHERE id = ?1",
    [ST_GET_SHARE]   = "SELECT level FROM shares WHERE doc_id = ?1 AND user = ?2",
    [ST_SET_SHARE]   = "INSERT OR REPLACE INTO shares(doc_id, user, level) VALUES (?1, ?2, ?3)",
    [ST_REMOVE_SHARE] = "DELETE FROM shares WHERE doc_id = ?1 AND user = ?2",
    [ST_LIST_SHARES] = "SELECT 0, owner, 3 FROM documents WHERE id = ?1 AND owner IS NOT NULL"
                       " UNION ALL SELECT 1, 'everyone', everyone FROM documents WHERE id = ?1"
                       " UNION ALL SELECT 2, user, level FROM shares WHERE doc_id = ?1"
                       " ORDER BY 1, 2",
    [ST_RENAME_DOC]  = "UPDATE documents SET name = ?2 WHERE id = ?1",
    [ST_DELETE_DOC]  = "DELETE FROM documents WHERE id = ?1",
    [ST_GIVE_DOC]    = "UPDATE documents SET owner = ?3 WHERE id = ?1 AND owner = ?2",
    [ST_UNDO_PUT]    = "INSERT OR REPLACE INTO undo_entries(doc_id, seq, user, redo, type, line, col, n, text, expect, rev)"
                       " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)",
    [ST_UNDO_DELETE] = "DELETE FROM undo_entries WHERE doc_id = ?1 AND seq = ?2",
    [ST_UNDO_CLEAR]  = "DELETE FROM undo_entries WHERE doc_id = ?1",
    [ST_UNDO_LOAD]   = "SELECT seq, user, redo, type, line, col, n, text, expect, rev"
                       " FROM undo_entries WHERE doc_id = ?1 ORDER BY seq",
    [ST_CHANGES_SINCE] = "SELECT rev, type, position, old_text, new_text FROM operations"
                       " WHERE doc_id = ?1 AND rev > ?2 ORDER BY rev",
    [ST_LIST_DOCS]   = "SELECT d.name, d.head_rev,"
                       " (SELECT COUNT(*) FROM lines l WHERE l.doc_id = d.id), d.owner"
                       " FROM documents d"
                       " WHERE d.everyone > 0 OR d.owner = ?1 OR EXISTS"
                       "  (SELECT 1 FROM shares s WHERE s.doc_id = d.id AND s.user = ?1)"
                       " ORDER BY d.name",
    [ST_HISTORY]     = "SELECT rev, datetime(ts, 'unixepoch', 'localtime'), user, source,"
                       " type, position, old_text, new_text"
                       " FROM operations WHERE doc_id = ?1 ORDER BY rev DESC LIMIT ?2",
    [ST_BLAME]       = "SELECT line_no, author, datetime(updated_at, 'unixepoch', 'localtime'), text"
                       " FROM lines WHERE doc_id = ?1 ORDER BY line_no",
    [ST_CUR_VID]     = "SELECT current_vid FROM documents WHERE id = ?1",
    [ST_NEXT_VID]    = "SELECT COALESCE(MAX(vid), 0) + 1 FROM versions WHERE doc_id = ?1",
    [ST_INSERT_VERSION] = "INSERT INTO versions(doc_id, vid, parent_vid, rev, label, author, content)"
                       " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
    [ST_SET_CUR_VID] = "UPDATE documents SET current_vid = ?2 WHERE id = ?1",
    [ST_GET_VERSION] = "SELECT content FROM versions WHERE doc_id = ?1 AND vid = ?2",
    /* Walk the version tree depth-first with a recursive query. Each row's
     * path is its ancestors' ids, zero-padded, so sorting by path lists every
     * version right after its parent. */
    [ST_VERSIONS]    = "WITH RECURSIVE tree(vid, depth, path) AS ("
                       "  SELECT vid, 0, printf('%010d', vid) FROM versions"
                       "   WHERE doc_id = ?1 AND parent_vid IS NULL"
                       "  UNION ALL"
                       "  SELECT v.vid, t.depth + 1, t.path || '.' || printf('%010d', v.vid)"
                       "   FROM versions v JOIN tree t ON v.parent_vid = t.vid"
                       "   WHERE v.doc_id = ?1"
                       ")"
                       " SELECT v.vid, t.depth, v.label, v.author,"
                       "  datetime(v.created_at, 'unixepoch', 'localtime'), v.rev,"
                       "  length(v.content) - length(replace(v.content, char(10), '')),"
                       "  v.vid IS (SELECT current_vid FROM documents WHERE id = ?1)"
                       " FROM tree t JOIN versions v ON v.doc_id = ?1 AND v.vid = t.vid"
                       " ORDER BY t.path",
};

static sqlite3_stmt *stmt[ST_COUNT];

/* Reset a prepared statement and clear its old parameter values for reuse. */
static sqlite3_stmt *prep(int which) {
    sqlite3_stmt *s = stmt[which];
    sqlite3_reset(s);
    sqlite3_clear_bindings(s);
    return s;
}

static int step_done(sqlite3_stmt *s) {
    int rc = sqlite3_step(s);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        fprintf(stderr, "[STORAGE] %s\n", sqlite3_errmsg(db));
        return -1;
    }
    return 0;
}

static int exec(const char *sql) {
    char *err = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "[STORAGE] %s: %s\n", sql, err ? err : "error");
        sqlite3_free(err);
        return -1;
    }
    return 0;
}

static int get_user_version(void) {
    sqlite3_stmt *s;
    int v = -1;
    if (sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &s, NULL) != SQLITE_OK) return -1;
    if (sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
    return v;
}

/* Bring a database created by an older version of the server up to date. */
static int migrate(void) {
    int v = get_user_version();
    if (v < 0) return -1;
    if (v > SCHEMA_VERSION) {
        fprintf(stderr, "[STORAGE] Database schema v%d is newer than this server (v%d)\n",
                v, SCHEMA_VERSION);
        return -1;
    }
    /* v == 0 is a brand-new database: SCHEMA already created everything. */
    if (v >= 1 && v < SCHEMA_VERSION) {
        if (exec("BEGIN;") < 0) return -1;
        int failed = 0;
        if (v < 2)
            failed = exec("ALTER TABLE lines ADD COLUMN author TEXT;") < 0 ||
                     exec("ALTER TABLE lines ADD COLUMN updated_at INTEGER;") < 0;
        if (!failed && v < 3)
            failed = exec("ALTER TABLE documents ADD COLUMN current_vid INTEGER;") < 0;
        if (!failed && v < 4)
            /* SQLite cannot change a CHECK constraint in place, so rebuild the
             * operations table to allow the new values ('restore' in v3,
             * 'SPLIT' and 'JOIN' in v4). */
            failed = exec("CREATE TABLE operations_new (" OPERATIONS_COLUMNS) < 0 ||
                     exec("INSERT INTO operations_new(doc_id, rev, user, source, type, position, old_text, new_text, ts)"
                          " SELECT doc_id, rev, user, source, type, position, old_text, new_text, ts"
                          " FROM operations;") < 0 ||
                     exec("DROP TABLE operations;") < 0 ||
                     exec("ALTER TABLE operations_new RENAME TO operations;") < 0;
        if (!failed && v == 4)
            failed = exec("ALTER TABLE operations ADD COLUMN session TEXT;") < 0;
        if (!failed && v < 7)  /* existing documents stay open to everyone */
            failed = exec("ALTER TABLE documents ADD COLUMN owner TEXT;") < 0 ||
                     exec("ALTER TABLE documents ADD COLUMN everyone INTEGER NOT NULL DEFAULT 2;") < 0;
        if (failed) {
            exec("ROLLBACK;");
            return -1;
        }
        if (exec("COMMIT;") < 0) return -1;
        printf("[STORAGE] Upgraded database schema from v%d to v%d\n", v, SCHEMA_VERSION);
    }
    /* Not in SCHEMA: an old operations table only gets its session column above. */
    if (exec("CREATE INDEX IF NOT EXISTS operations_session ON operations(doc_id, session, rev)"
             " WHERE session IS NOT NULL;") < 0) return -1;
    char pragma[64];
    snprintf(pragma, sizeof(pragma), "PRAGMA user_version=%d;", SCHEMA_VERSION);
    return exec(pragma);
}

int storage_open(const char *path) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (sqlite3_open(path, &db) != SQLITE_OK) {
        fprintf(stderr, "[STORAGE] Cannot open %s: %s\n", path, sqlite3_errmsg(db));
        sqlite3_close(db);
        db = NULL;
        goto out;
    }
    sqlite3_busy_timeout(db, 2000);
    if (exec("PRAGMA journal_mode=WAL;") < 0 ||   /* crash-safe, readers don't block the writer */
        exec("PRAGMA synchronous=NORMAL;") < 0 ||
        exec("PRAGMA foreign_keys=ON;") < 0 ||
        exec(SCHEMA) < 0 ||
        migrate() < 0)
        goto fail;

    for (int i = 0; i < ST_COUNT; i++) {
        if (sqlite3_prepare_v2(db, SQL[i], -1, &stmt[i], NULL) != SQLITE_OK) {
            fprintf(stderr, "[STORAGE] Bad SQL %d: %s\n", i, sqlite3_errmsg(db));
            goto fail;
        }
    }
    rc = 0;
    goto out;

fail:
    for (int i = 0; i < ST_COUNT; i++) {
        sqlite3_finalize(stmt[i]);
        stmt[i] = NULL;
    }
    sqlite3_close(db);
    db = NULL;
out:
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

void storage_close(void) {
    pthread_mutex_lock(&db_mutex);
    if (db) {
        for (int i = 0; i < ST_COUNT; i++) {
            sqlite3_finalize(stmt[i]);
            stmt[i] = NULL;
        }
        sqlite3_close(db);
        db = NULL;
    }
    pthread_mutex_unlock(&db_mutex);
}

int storage_find_doc(const char *name) {
    pthread_mutex_lock(&db_mutex);
    int id = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_FIND_DOC);
        sqlite3_bind_text(s, 1, name, -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(s);
        if (rc == SQLITE_ROW) id = sqlite3_column_int(s, 0);
        else if (rc == SQLITE_DONE) id = 0;
        else fprintf(stderr, "[STORAGE] %s\n", sqlite3_errmsg(db));
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return id;
}

int storage_create_doc(const char *name, const char *owner) {
    pthread_mutex_lock(&db_mutex);
    int id = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_CREATE_DOC);
        sqlite3_bind_text(s, 1, name, -1, SQLITE_TRANSIENT);
        if (owner) sqlite3_bind_text(s, 2, owner, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(s, 3, owner ? ACCESS_NONE : ACCESS_EDIT);
        int rc = sqlite3_step(s);
        if (rc == SQLITE_DONE) id = (int)sqlite3_last_insert_rowid(db);
        else if ((rc & 0xff) == SQLITE_CONSTRAINT) id = 0;   /* name already taken */
        else fprintf(stderr, "[STORAGE] %s\n", sqlite3_errmsg(db));
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return id;
}

int storage_load_doc(int doc_id, TextBuffer *tb, long *rev) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_DOC_REV);
        sqlite3_bind_int(s, 1, doc_id);
        if (sqlite3_step(s) == SQLITE_ROW) {
            *rev = sqlite3_column_int64(s, 0);
            rc = 0;
        }
        sqlite3_reset(s);

        if (rc == 0) {
            clearBuffer(tb);
            s = prep(ST_LOAD_LINES);
            sqlite3_bind_int(s, 1, doc_id);
            int r;
            while ((r = sqlite3_step(s)) == SQLITE_ROW)
                appendLineNoHistory(tb, (const char *)sqlite3_column_text(s, 0));
            if (r != SQLITE_DONE) rc = -1;
            sqlite3_reset(s);
        }
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

static int shift_lines(int doc_id, int from, int delta) {
    sqlite3_stmt *s = prep(ST_SHIFT);
    sqlite3_bind_int(s, 1, doc_id);
    sqlite3_bind_int(s, 2, from);
    sqlite3_bind_int(s, 3, delta);
    if (step_done(s) < 0) return -1;
    s = prep(ST_UNFLIP);
    sqlite3_bind_int(s, 1, doc_id);
    return step_done(s);
}

/* Run a statement that must change exactly one row (catches memory/DB drift). */
static int step_one_row(sqlite3_stmt *s) {
    if (step_done(s) < 0) return -1;
    if (sqlite3_changes(db) != 1) {
        fprintf(stderr, "[STORAGE] expected 1 row changed, got %d\n", sqlite3_changes(db));
        return -1;
    }
    return 0;
}

static const char *type_name(int type) {
    switch (type) {
        case INSERT_OP: return "INS";
        case DELETE_OP: return "DEL";
        case UPDATE_OP: return "UPD";
        case SPLIT_OP:  return "SPLIT";
        case JOIN_OP:   return "JOIN";
    }
    return NULL;
}

/* Reset every statement after a failure, then roll back. Caller holds db_mutex. */
static void rollback(void) {
    for (int i = 0; i < ST_COUNT; i++) sqlite3_reset(stmt[i]);
    exec("ROLLBACK;");
}

/* Apply one line edit and log it. Caller holds db_mutex and has a transaction
 * open. Returns the new revision, or -1 (caller rolls back). */
static int insert_line(int doc_id, int pos, const char *text, const char *user) {
    if (shift_lines(doc_id, pos, +1) < 0) return -1;
    sqlite3_stmt *s = prep(ST_INSERT_LINE);
    sqlite3_bind_int(s, 1, doc_id);
    sqlite3_bind_int(s, 2, pos);
    sqlite3_bind_text(s, 3, text, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 4, user, -1, SQLITE_TRANSIENT);
    return step_one_row(s);
}

static int delete_line(int doc_id, int pos) {
    sqlite3_stmt *s = prep(ST_DELETE_LINE);
    sqlite3_bind_int(s, 1, doc_id);
    sqlite3_bind_int(s, 2, pos);
    if (step_one_row(s) < 0) return -1;
    return shift_lines(doc_id, pos + 1, -1);
}

static int update_line(int doc_id, int pos, const char *text, const char *user) {
    sqlite3_stmt *s = prep(ST_UPDATE_LINE);
    sqlite3_bind_int(s, 1, doc_id);
    sqlite3_bind_int(s, 2, pos);
    sqlite3_bind_text(s, 3, text, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 4, user, -1, SQLITE_TRANSIENT);
    return step_one_row(s);
}

static long record_edit_tx(int doc_id, const char *user, const char *session, const char *source,
                           int type, int pos, const char *old_text, const char *new_text) {
    const char *tname = type_name(type);
    if (!tname) return -1;

    sqlite3_stmt *s;
    switch (type) {
        case INSERT_OP:
            if (insert_line(doc_id, pos, new_text, user) < 0) return -1;
            break;
        case DELETE_OP:
            if (delete_line(doc_id, pos) < 0) return -1;
            break;
        case UPDATE_OP:
            if (update_line(doc_id, pos, new_text, user) < 0) return -1;
            break;
        case SPLIT_OP:                   /* new_text is the start of old_text */
            if (update_line(doc_id, pos, new_text, user) < 0 ||
                insert_line(doc_id, pos + 1, old_text + strlen(new_text), user) < 0) return -1;
            break;
        case JOIN_OP:
            if (update_line(doc_id, pos, new_text, user) < 0 || delete_line(doc_id, pos + 1) < 0) return -1;
            break;
    }

    s = prep(ST_BUMP_REV);
    sqlite3_bind_int(s, 1, doc_id);
    if (step_one_row(s) < 0) return -1;

    s = prep(ST_DOC_REV);
    sqlite3_bind_int(s, 1, doc_id);
    if (sqlite3_step(s) != SQLITE_ROW) return -1;
    long new_rev = sqlite3_column_int64(s, 0);
    sqlite3_reset(s);

    s = prep(ST_INSERT_OP);
    sqlite3_bind_int(s, 1, doc_id);
    sqlite3_bind_int64(s, 2, new_rev);
    sqlite3_bind_text(s, 3, user, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 4, source, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 5, tname, -1, SQLITE_STATIC);
    sqlite3_bind_int(s, 6, pos);
    if (old_text) sqlite3_bind_text(s, 7, old_text, -1, SQLITE_TRANSIENT);
    if (new_text) sqlite3_bind_text(s, 8, new_text, -1, SQLITE_TRANSIENT);
    if (session) sqlite3_bind_text(s, 9, session, -1, SQLITE_TRANSIENT);
    if (step_one_row(s) < 0) return -1;
    return new_rev;
}

long storage_record_edit(int doc_id, const char *user, const char *session, const char *source,
                         int type, int pos, const char *old_text, const char *new_text) {
    pthread_mutex_lock(&db_mutex);
    long rev = -1;
    if (db && exec("BEGIN IMMEDIATE;") == 0) {
        rev = record_edit_tx(doc_id, user, session, source, type, pos, old_text, new_text);
        if (rev < 0 || exec("COMMIT;") < 0) {
            rollback();
            rev = -1;
        }
    }
    pthread_mutex_unlock(&db_mutex);
    return rev;
}

int storage_get_password(const char *user, PasswordHash *out) {
    pthread_mutex_lock(&db_mutex);
    int found = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_GET_PASSWORD);
        sqlite3_bind_text(s, 1, user, -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(s);
        if (rc == SQLITE_DONE) found = 0;
        else if (rc == SQLITE_ROW && sqlite3_column_bytes(s, 0) == PASSWORD_SALT_LEN &&
                 sqlite3_column_bytes(s, 1) == PASSWORD_HASH_LEN) {
            memcpy(out->salt, sqlite3_column_blob(s, 0), PASSWORD_SALT_LEN);
            memcpy(out->hash, sqlite3_column_blob(s, 1), PASSWORD_HASH_LEN);
            out->iterations = sqlite3_column_int(s, 2);
            found = 1;
        } else {
            fprintf(stderr, "[STORAGE] Cannot read the password of '%s'\n", user);
        }
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return found;
}

int storage_set_password(const char *user, const PasswordHash *pw) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_SET_PASSWORD);
        sqlite3_bind_text(s, 1, user, -1, SQLITE_TRANSIENT);
        sqlite3_bind_blob(s, 2, pw->salt, PASSWORD_SALT_LEN, SQLITE_TRANSIENT);
        sqlite3_bind_blob(s, 3, pw->hash, PASSWORD_HASH_LEN, SQLITE_TRANSIENT);
        sqlite3_bind_int(s, 4, pw->iterations);
        rc = step_done(s);
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

/* ---------- access ---------- */

const char *access_name(int level) {
    static const char *names[] = { "none", "read", "edit", "owner" };
    return names[level];
}

int storage_get_owner(int doc_id, char *owner, size_t size, int *everyone) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_GET_OWNER);
        sqlite3_bind_int(s, 1, doc_id);
        if (sqlite3_step(s) == SQLITE_ROW) {
            snprintf(owner, size, "%s", (const char *)sqlite3_column_text(s, 0));
            *everyone = sqlite3_column_int(s, 1);
            rc = 0;
        }
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

/* Run a statement on (doc_id, user, level), leaving out user if NULL and level if < 0. */
static int access_change(int which, int doc_id, const char *user, int level) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db) {
        sqlite3_stmt *s = prep(which);
        int k = 1;
        sqlite3_bind_int(s, k++, doc_id);
        if (user) sqlite3_bind_text(s, k++, user, -1, SQLITE_TRANSIENT);
        if (level >= 0) sqlite3_bind_int(s, k++, level);
        rc = step_done(s);
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

int storage_set_owner(int doc_id, const char *owner) {
    return access_change(ST_SET_OWNER, doc_id, owner, -1);
}

int storage_set_everyone(int doc_id, int level) {
    return access_change(ST_SET_EVERYONE, doc_id, NULL, level);
}

int storage_set_share(int doc_id, const char *user, int level) {
    if (level == ACCESS_NONE) return access_change(ST_REMOVE_SHARE, doc_id, user, -1);
    return access_change(ST_SET_SHARE, doc_id, user, level);
}

int storage_rename_doc(int doc_id, const char *name) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_RENAME_DOC);
        sqlite3_bind_int(s, 1, doc_id);
        sqlite3_bind_text(s, 2, name, -1, SQLITE_TRANSIENT);
        int r = sqlite3_step(s);
        if (r == SQLITE_DONE && sqlite3_changes(db) == 1) rc = 1;
        else if ((r & 0xff) == SQLITE_CONSTRAINT) rc = 0;      /* the name is taken */
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

int storage_delete_doc(int doc_id) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_DELETE_DOC);
        sqlite3_bind_int(s, 1, doc_id);
        rc = step_one_row(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

int storage_give_doc(int doc_id, const char *from, const char *to) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db && exec("BEGIN IMMEDIATE;") == 0) {
        sqlite3_stmt *s = prep(ST_GIVE_DOC);
        sqlite3_bind_int(s, 1, doc_id);
        sqlite3_bind_text(s, 2, from, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 3, to, -1, SQLITE_TRANSIENT);
        rc = step_one_row(s);
        if (rc == 0) {                  /* an owner needs no share; the old one may still edit */
            s = prep(ST_REMOVE_SHARE);
            sqlite3_bind_int(s, 1, doc_id);
            sqlite3_bind_text(s, 2, to, -1, SQLITE_TRANSIENT);
            rc = step_done(s);
        }
        if (rc == 0) {
            s = prep(ST_SET_SHARE);
            sqlite3_bind_int(s, 1, doc_id);
            sqlite3_bind_text(s, 2, from, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(s, 3, ACCESS_EDIT);
            rc = step_done(s);
        }
        if (rc < 0 || exec("COMMIT;") < 0) {
            rollback();
            rc = -1;
        }
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

int storage_get_share(int doc_id, const char *user) {
    pthread_mutex_lock(&db_mutex);
    int level = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_GET_SHARE);
        sqlite3_bind_int(s, 1, doc_id);
        sqlite3_bind_text(s, 2, user, -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(s);
        if (rc == SQLITE_ROW) level = sqlite3_column_int(s, 0);
        else if (rc == SQLITE_DONE) level = ACCESS_NONE;
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return level;
}

long storage_last_session_rev(int doc_id, const char *session) {
    pthread_mutex_lock(&db_mutex);
    long rev = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_LAST_SESSION_REV);
        sqlite3_bind_int(s, 1, doc_id);
        sqlite3_bind_text(s, 2, session, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(s) == SQLITE_ROW) rev = sqlite3_column_int64(s, 0);
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return rev;
}

/* Save content as a new version, child of the document's current version, and
 * make it the current version. Caller holds db_mutex and has a transaction
 * open. Returns the new version id, or -1. */
static int snapshot_tx(int doc_id, const char *user, const char *label,
                       const char *content, long rev) {
    sqlite3_stmt *s = prep(ST_CUR_VID);
    sqlite3_bind_int(s, 1, doc_id);
    if (sqlite3_step(s) != SQLITE_ROW) return -1;
    int has_parent = sqlite3_column_type(s, 0) != SQLITE_NULL;
    int parent = sqlite3_column_int(s, 0);
    sqlite3_reset(s);

    s = prep(ST_NEXT_VID);
    sqlite3_bind_int(s, 1, doc_id);
    if (sqlite3_step(s) != SQLITE_ROW) return -1;
    int vid = sqlite3_column_int(s, 0);
    sqlite3_reset(s);

    s = prep(ST_INSERT_VERSION);
    sqlite3_bind_int(s, 1, doc_id);
    sqlite3_bind_int(s, 2, vid);
    if (has_parent) sqlite3_bind_int(s, 3, parent);
    sqlite3_bind_int64(s, 4, rev);
    if (label && *label) sqlite3_bind_text(s, 5, label, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 6, user, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 7, content, -1, SQLITE_TRANSIENT);
    if (step_one_row(s) < 0) return -1;

    s = prep(ST_SET_CUR_VID);
    sqlite3_bind_int(s, 1, doc_id);
    sqlite3_bind_int(s, 2, vid);
    if (step_one_row(s) < 0) return -1;
    return vid;
}

int storage_snapshot(int doc_id, const char *user, const char *label,
                     const char *content, long rev) {
    pthread_mutex_lock(&db_mutex);
    int vid = -1;
    if (db && exec("BEGIN IMMEDIATE;") == 0) {
        vid = snapshot_tx(doc_id, user, label, content, rev);
        if (vid < 0 || exec("COMMIT;") < 0) {
            rollback();
            vid = -1;
        }
    }
    pthread_mutex_unlock(&db_mutex);
    return vid;
}

int storage_get_version(int doc_id, int vid, char **content) {
    pthread_mutex_lock(&db_mutex);
    int found = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_GET_VERSION);
        sqlite3_bind_int(s, 1, doc_id);
        sqlite3_bind_int(s, 2, vid);
        int rc = sqlite3_step(s);
        if (rc == SQLITE_ROW) {
            const char *text = (const char *)sqlite3_column_text(s, 0);
            *content = strdup(text ? text : "");
            found = *content ? 1 : -1;
        } else if (rc == SQLITE_DONE) {
            found = 0;
        }
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return found;
}

int storage_restore(int doc_id, const char *user, int target_vid,
                    const char *current_content, long rev,
                    const StorageEdit *edits, int n_edits,
                    int *saved_vid, long *new_rev) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    *saved_vid = 0;
    *new_rev = rev;
    if (!db || exec("BEGIN IMMEDIATE;") < 0) goto out;

    if (n_edits > 0) {
        char label[64];
        snprintf(label, sizeof(label), "auto: before restoring v%d", target_vid);
        if ((*saved_vid = snapshot_tx(doc_id, user, label, current_content, rev)) < 0) goto fail;
    }
    for (int i = 0; i < n_edits; i++) {
        long r = record_edit_tx(doc_id, user, NULL, "restore", edits[i].type, edits[i].pos,
                                edits[i].old_text, edits[i].new_text);
        if (r < 0) goto fail;
        *new_rev = r;
    }
    sqlite3_stmt *s = prep(ST_SET_CUR_VID);
    sqlite3_bind_int(s, 1, doc_id);
    sqlite3_bind_int(s, 2, target_vid);
    if (step_one_row(s) < 0 || exec("COMMIT;") < 0) goto fail;
    rc = 0;
    goto out;

fail:
    rollback();
    *saved_vid = 0;
    *new_rev = rev;
out:
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

/* ---- growable string for multi-line replies ---- */

typedef struct { char *s; size_t len, cap; int failed; } StrBuf;

static void sb_printf(StrBuf *b, const char *fmt, ...) {
    if (b->failed) return;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) { b->failed = 1; va_end(ap); return; }
    if (b->len + (size_t)n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (b->len + (size_t)n + 1 > cap) cap *= 2;
        char *p = realloc(b->s, cap);
        if (!p) { b->failed = 1; va_end(ap); return; }
        b->s = p;
        b->cap = cap;
    }
    vsnprintf(b->s + b->len, (size_t)n + 1, fmt, ap);
    b->len += (size_t)n;
    va_end(ap);
}

static char *sb_finish(StrBuf *b) {
    if (b->failed) { free(b->s); return NULL; }
    return b->s;
}

char *storage_list_docs(const char *user) {
    pthread_mutex_lock(&db_mutex);
    StrBuf body = {0};
    int count = 0, ok = 0;
    if (db) {
        sqlite3_stmt *s = prep(ST_LIST_DOCS);
        if (user) sqlite3_bind_text(s, 1, user, -1, SQLITE_TRANSIENT);
        int r;
        while ((r = sqlite3_step(s)) == SQLITE_ROW) {
            const char *owner = (const char *)sqlite3_column_text(s, 3);
            sb_printf(&body, "%s %d lines, rev %lld%s%s\n",
                      (const char *)sqlite3_column_text(s, 0),
                      sqlite3_column_int(s, 2),
                      (long long)sqlite3_column_int64(s, 1),
                      owner ? ", owner " : "", owner ? owner : "");
            count++;
        }
        ok = (r == SQLITE_DONE);
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);

    char *rows = sb_finish(&body);
    if (!ok || (count && !rows)) { free(rows); return NULL; }
    StrBuf out = {0};
    sb_printf(&out, "DOCS %d\n%s", count, rows ? rows : "");
    free(rows);
    return sb_finish(&out);
}

char *storage_list_shares(int doc_id) {
    pthread_mutex_lock(&db_mutex);
    StrBuf body = {0};
    int count = 0, ok = 0;
    if (db) {
        sqlite3_stmt *s = prep(ST_LIST_SHARES);
        sqlite3_bind_int(s, 1, doc_id);
        int r;
        while ((r = sqlite3_step(s)) == SQLITE_ROW) {
            sb_printf(&body, "%s %s\n", (const char *)sqlite3_column_text(s, 1),
                      access_name(sqlite3_column_int(s, 2)));
            count++;
        }
        ok = (r == SQLITE_DONE);
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);

    char *rows = sb_finish(&body);
    if (!ok || (count && !rows)) { free(rows); return NULL; }
    StrBuf out = {0};
    sb_printf(&out, "SHARES %d\n%s", count, rows ? rows : "");
    free(rows);
    return sb_finish(&out);
}

char *storage_history(int doc_id, int limit) {
    pthread_mutex_lock(&db_mutex);
    StrBuf body = {0};
    int count = 0, ok = 0;
    if (db) {
        sqlite3_stmt *s = prep(ST_HISTORY);
        sqlite3_bind_int(s, 1, doc_id);
        sqlite3_bind_int(s, 2, limit);
        int r;
        while ((r = sqlite3_step(s)) == SQLITE_ROW) {
            const char *user = (const char *)sqlite3_column_text(s, 2);
            const char *type = (const char *)sqlite3_column_text(s, 4);
            const char *old_text = (const char *)sqlite3_column_text(s, 6);
            const char *new_text = (const char *)sqlite3_column_text(s, 7);
            sb_printf(&body, "#%lld %s %s %s %s %d",
                      (long long)sqlite3_column_int64(s, 0),
                      (const char *)sqlite3_column_text(s, 1),
                      user ? user : "-",
                      (const char *)sqlite3_column_text(s, 3),
                      type, sqlite3_column_int(s, 5));
            if (strcmp(type, "INS") == 0)      sb_printf(&body, " %s\n", new_text ? new_text : "");
            else if (strcmp(type, "DEL") == 0) sb_printf(&body, " (was: %s)\n", old_text ? old_text : "");
            else if (strcmp(type, "SPLIT") == 0)
                sb_printf(&body, " at %d (was: %s)\n", new_text ? (int)strlen(new_text) : 0, old_text ? old_text : "");
            else sb_printf(&body, " %s (was: %s)\n", new_text ? new_text : "", old_text ? old_text : "");
            count++;
        }
        ok = (r == SQLITE_DONE);
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);

    char *rows = sb_finish(&body);
    if (!ok || (count && !rows)) { free(rows); return NULL; }
    StrBuf out = {0};
    sb_printf(&out, "HISTORY %d\n%s", count, rows ? rows : "");
    free(rows);
    return sb_finish(&out);
}

char *storage_blame(int doc_id) {
    pthread_mutex_lock(&db_mutex);
    StrBuf body = {0};
    int count = 0, ok = 0;
    if (db) {
        sqlite3_stmt *s = prep(ST_BLAME);
        sqlite3_bind_int(s, 1, doc_id);
        int r;
        while ((r = sqlite3_step(s)) == SQLITE_ROW) {
            const char *author = (const char *)sqlite3_column_text(s, 1);
            const char *when = (const char *)sqlite3_column_text(s, 2);
            sb_printf(&body, "%d %s %s | %s\n",
                      sqlite3_column_int(s, 0),
                      author ? author : "-",
                      when ? when : "-",
                      (const char *)sqlite3_column_text(s, 3));
            count++;
        }
        ok = (r == SQLITE_DONE);
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);

    char *rows = sb_finish(&body);
    if (!ok || (count && !rows)) { free(rows); return NULL; }
    StrBuf out = {0};
    sb_printf(&out, "BLAME %d\n%s", count, rows ? rows : "");
    free(rows);
    return sb_finish(&out);
}

char *storage_versions(int doc_id) {
    pthread_mutex_lock(&db_mutex);
    StrBuf body = {0};
    int count = 0, ok = 0;
    if (db) {
        sqlite3_stmt *s = prep(ST_VERSIONS);
        sqlite3_bind_int(s, 1, doc_id);
        int r;
        while ((r = sqlite3_step(s)) == SQLITE_ROW) {
            const char *label = (const char *)sqlite3_column_text(s, 2);
            const char *author = (const char *)sqlite3_column_text(s, 3);
            sb_printf(&body, "%*sv%d%s%s%s by %s at %s (rev %lld, %d lines)%s\n",
                      2 * sqlite3_column_int(s, 1), "",
                      sqlite3_column_int(s, 0),
                      label ? " \"" : "", label ? label : "", label ? "\"" : "",
                      author ? author : "-",
                      (const char *)sqlite3_column_text(s, 4),
                      (long long)sqlite3_column_int64(s, 5),
                      sqlite3_column_int(s, 6),
                      sqlite3_column_int(s, 7) ? "  <- current" : "");
            count++;
        }
        ok = (r == SQLITE_DONE);
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);

    char *rows = sb_finish(&body);
    if (!ok || (count && !rows)) { free(rows); return NULL; }
    StrBuf out = {0};
    sb_printf(&out, "VERSIONS %d\n%s", count, rows ? rows : "");
    free(rows);
    return sb_finish(&out);
}

/* ---------- undo histories ---------- */

static int undo_put(int doc_id, const StoredUndo *u) {
    sqlite3_stmt *s = prep(ST_UNDO_PUT);
    sqlite3_bind_int(s, 1, doc_id);
    sqlite3_bind_int64(s, 2, u->seq);
    sqlite3_bind_text(s, 3, u->user, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(s, 4, u->redo);
    sqlite3_bind_int(s, 5, u->type);
    sqlite3_bind_int(s, 6, u->line);
    sqlite3_bind_int(s, 7, u->col);
    sqlite3_bind_int(s, 8, u->n);
    if (u->text) sqlite3_bind_text(s, 9, u->text, -1, SQLITE_TRANSIENT);
    if (u->expect) sqlite3_bind_text(s, 10, u->expect, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(s, 11, u->rev);
    return step_done(s);
}

int storage_undo_put(int doc_id, const StoredUndo *u) {
    pthread_mutex_lock(&db_mutex);
    int rc = db ? undo_put(doc_id, u) : -1;
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

static int undo_by_doc(int which, int doc_id, long seq) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db) {
        sqlite3_stmt *s = prep(which);
        sqlite3_bind_int(s, 1, doc_id);
        if (which == ST_UNDO_DELETE) sqlite3_bind_int64(s, 2, seq);
        rc = step_done(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

int storage_undo_delete(int doc_id, long seq) { return undo_by_doc(ST_UNDO_DELETE, doc_id, seq); }
int storage_undo_clear(int doc_id) { return undo_by_doc(ST_UNDO_CLEAR, doc_id, 0); }

int storage_undo_replace(int doc_id, const StoredUndo *u, int n) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db && exec("BEGIN IMMEDIATE;") == 0) {
        sqlite3_stmt *s = prep(ST_UNDO_CLEAR);
        sqlite3_bind_int(s, 1, doc_id);
        rc = step_done(s);
        for (int i = 0; rc == 0 && i < n; i++) rc = undo_put(doc_id, &u[i]);
        if (rc < 0 || exec("COMMIT;") < 0) {
            rollback();
            rc = -1;
        }
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

int storage_undo_load(int doc_id, void (*fn)(void *arg, const StoredUndo *u), void *arg) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_UNDO_LOAD);
        sqlite3_bind_int(s, 1, doc_id);
        int r;
        while ((r = sqlite3_step(s)) == SQLITE_ROW) {
            StoredUndo u = {
                sqlite3_column_int64(s, 0), (const char *)sqlite3_column_text(s, 1), sqlite3_column_int(s, 2),
                sqlite3_column_int(s, 3), sqlite3_column_int(s, 4), sqlite3_column_int(s, 5),
                sqlite3_column_int(s, 6), (const char *)sqlite3_column_text(s, 7),
                (const char *)sqlite3_column_text(s, 8), sqlite3_column_int64(s, 9)
            };
            fn(arg, &u);
        }
        rc = r == SQLITE_DONE ? 0 : -1;
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}

static int type_from_name(const char *name) {
    static const int types[] = { INSERT_OP, DELETE_OP, UPDATE_OP, SPLIT_OP, JOIN_OP };
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        if (name && strcmp(name, type_name(types[i])) == 0) return types[i];
    return -1;
}

int storage_changes_since(int doc_id, long rev,
                          void (*fn)(void *arg, long rev, int type, int pos, const char *old_text, const char *new_text),
                          void *arg) {
    pthread_mutex_lock(&db_mutex);
    int rc = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_CHANGES_SINCE);
        sqlite3_bind_int(s, 1, doc_id);
        sqlite3_bind_int64(s, 2, rev);
        int r;
        while ((r = sqlite3_step(s)) == SQLITE_ROW)
            fn(arg, sqlite3_column_int64(s, 0), type_from_name((const char *)sqlite3_column_text(s, 1)),
               sqlite3_column_int(s, 2), (const char *)sqlite3_column_text(s, 3), (const char *)sqlite3_column_text(s, 4));
        rc = r == SQLITE_DONE ? 0 : -1;
        sqlite3_reset(s);
    }
    pthread_mutex_unlock(&db_mutex);
    return rc;
}
