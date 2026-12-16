#include "storage.h"
#include "editoperation.h"

#include <pthread.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCHEMA_VERSION 2   /* 1: initial; 2: lines.author, lines.updated_at */

static sqlite3 *db = NULL;
static pthread_mutex_t db_mutex = PTHREAD_MUTEX_INITIALIZER;

static const char *SCHEMA =
    "CREATE TABLE IF NOT EXISTS documents ("
    "  id         INTEGER PRIMARY KEY,"
    "  name       TEXT UNIQUE NOT NULL,"
    "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
    "  head_rev   INTEGER NOT NULL DEFAULT 0"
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
    /* Append-only log: one row per change, numbered per document. */
    "CREATE TABLE IF NOT EXISTS operations ("
    "  doc_id   INTEGER NOT NULL REFERENCES documents(id) ON DELETE CASCADE,"
    "  rev      INTEGER NOT NULL,"
    "  user     TEXT,"
    "  source   TEXT NOT NULL CHECK (source IN ('edit','undo','redo')),"
    "  type     TEXT NOT NULL CHECK (type IN ('INS','DEL','UPD')),"
    "  position INTEGER NOT NULL,"
    "  old_text TEXT,"
    "  new_text TEXT,"
    "  ts       INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
    "  PRIMARY KEY (doc_id, rev)"
    ");";

/* Prepared once in storage_open, reused for every call. */
enum {
    ST_FIND_DOC, ST_CREATE_DOC, ST_DOC_REV, ST_LOAD_LINES,
    ST_SHIFT, ST_UNFLIP, ST_INSERT_LINE, ST_DELETE_LINE, ST_UPDATE_LINE,
    ST_BUMP_REV, ST_INSERT_OP, ST_LIST_DOCS, ST_HISTORY, ST_BLAME, ST_COUNT
};

static const char *SQL[ST_COUNT] = {
    [ST_FIND_DOC]    = "SELECT id FROM documents WHERE name = ?1",
    [ST_CREATE_DOC]  = "INSERT INTO documents(name) VALUES (?1)",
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
                       " old_text, new_text) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)",
    [ST_LIST_DOCS]   = "SELECT d.name, d.head_rev,"
                       " (SELECT COUNT(*) FROM lines l WHERE l.doc_id = d.id)"
                       " FROM documents d ORDER BY d.name",
    [ST_HISTORY]     = "SELECT rev, datetime(ts, 'unixepoch', 'localtime'), user, source,"
                       " type, position, old_text, new_text"
                       " FROM operations WHERE doc_id = ?1 ORDER BY rev DESC LIMIT ?2",
    [ST_BLAME]       = "SELECT line_no, author, datetime(updated_at, 'unixepoch', 'localtime'), text"
                       " FROM lines WHERE doc_id = ?1 ORDER BY line_no",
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
    if (v == 1) {
        if (exec("BEGIN;") < 0) return -1;
        if (exec("ALTER TABLE lines ADD COLUMN author TEXT;") < 0 ||
            exec("ALTER TABLE lines ADD COLUMN updated_at INTEGER;") < 0) {
            exec("ROLLBACK;");
            return -1;
        }
        if (exec("COMMIT;") < 0) return -1;
        printf("[STORAGE] Upgraded database schema from v1 to v2\n");
    }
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

int storage_create_doc(const char *name) {
    pthread_mutex_lock(&db_mutex);
    int id = -1;
    if (db) {
        sqlite3_stmt *s = prep(ST_CREATE_DOC);
        sqlite3_bind_text(s, 1, name, -1, SQLITE_TRANSIENT);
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
    }
    return NULL;
}

long storage_record_edit(int doc_id, const char *user, const char *source,
                         int type, int pos, const char *old_text, const char *new_text) {
    const char *tname = type_name(type);
    if (!tname) return -1;

    pthread_mutex_lock(&db_mutex);
    long rev = -1;
    if (!db || exec("BEGIN IMMEDIATE;") < 0) goto out;

    sqlite3_stmt *s;
    switch (type) {
        case INSERT_OP:
            if (shift_lines(doc_id, pos, +1) < 0) goto rollback;
            s = prep(ST_INSERT_LINE);
            sqlite3_bind_int(s, 1, doc_id);
            sqlite3_bind_int(s, 2, pos);
            sqlite3_bind_text(s, 3, new_text, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(s, 4, user, -1, SQLITE_TRANSIENT);
            if (step_one_row(s) < 0) goto rollback;
            break;
        case DELETE_OP:
            s = prep(ST_DELETE_LINE);
            sqlite3_bind_int(s, 1, doc_id);
            sqlite3_bind_int(s, 2, pos);
            if (step_one_row(s) < 0) goto rollback;
            if (shift_lines(doc_id, pos + 1, -1) < 0) goto rollback;
            break;
        case UPDATE_OP:
            s = prep(ST_UPDATE_LINE);
            sqlite3_bind_int(s, 1, doc_id);
            sqlite3_bind_int(s, 2, pos);
            sqlite3_bind_text(s, 3, new_text, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(s, 4, user, -1, SQLITE_TRANSIENT);
            if (step_one_row(s) < 0) goto rollback;
            break;
    }

    s = prep(ST_BUMP_REV);
    sqlite3_bind_int(s, 1, doc_id);
    if (step_one_row(s) < 0) goto rollback;

    s = prep(ST_DOC_REV);
    sqlite3_bind_int(s, 1, doc_id);
    if (sqlite3_step(s) != SQLITE_ROW) goto rollback;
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
    if (step_one_row(s) < 0) goto rollback;

    if (exec("COMMIT;") < 0) goto rollback;
    rev = new_rev;
    goto out;

rollback:
    for (int i = 0; i < ST_COUNT; i++) sqlite3_reset(stmt[i]);
    exec("ROLLBACK;");
out:
    pthread_mutex_unlock(&db_mutex);
    return rev;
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

char *storage_list_docs(void) {
    pthread_mutex_lock(&db_mutex);
    StrBuf body = {0};
    int count = 0, ok = 0;
    if (db) {
        sqlite3_stmt *s = prep(ST_LIST_DOCS);
        int r;
        while ((r = sqlite3_step(s)) == SQLITE_ROW) {
            sb_printf(&body, "%s %d lines, rev %lld\n",
                      (const char *)sqlite3_column_text(s, 0),
                      sqlite3_column_int(s, 2),
                      (long long)sqlite3_column_int64(s, 1));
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
