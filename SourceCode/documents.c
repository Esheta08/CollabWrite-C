/* The open documents, and moving clients between them. */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server.h"
#include "storage.h"

static Document *g_docs = NULL;
static Document *g_deleted = NULL;   /* kept (emptied) for clients that still point to them */
static pthread_mutex_t docs_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Document and user names: 1..max letters, digits, '_', '-' or '.'. */
int valid_name(const char *name, size_t max) {
    size_t n = strlen(name);
    if (n == 0 || n > max) return 0;
    for (const char *p = name; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.') return 0;
    return 1;
}

/* Find an open document, or load (and with DOC_CREATE / DOC_OPEN_OR_CREATE,
 * create) it from storage. On failure returns NULL and sets *err. */
Document *get_document(const char *name, int mode, const char *owner, const char **err) {
    pthread_mutex_lock(&docs_mutex);
    Document *d;
    for (d = g_docs; d; d = d->next)
        if (strcmp(d->name, name) == 0) break;
    if (d) {
        if (mode == DOC_CREATE) {
            *err = "document already exists";
            d = NULL;
        }
        pthread_mutex_unlock(&docs_mutex);
        return d;
    }

    int id = storage_find_doc(name);
    if (id > 0 && mode == DOC_CREATE) {
        *err = "document already exists";
    } else if (id == 0 && mode == DOC_OPEN) {
        *err = "no such document (use NEW to create it)";
    } else if (id < 0) {
        *err = "storage error";
    } else {
        if (id == 0) id = storage_create_doc(name, owner);
        if (id <= 0) {
            *err = (id == 0) ? "document already exists" : "storage error";
        } else if ((d = calloc(1, sizeof(Document))) == NULL ||
                   (d->recent = calloc(OT_WINDOW, sizeof(OpRecord))) == NULL) {
            free(d);
            d = NULL;
            *err = "out of memory";
        } else {
            d->id = id;
            snprintf(d->name, sizeof(d->name), "%s", name);
            d->buf = createBuffer();
            d->buf->keep_history = 0;           /* each user's history is in undo.c */
            pthread_mutex_init(&d->lock, NULL);
            if (storage_load_doc(id, d->buf, &d->rev) < 0 ||
                storage_get_owner(id, d->owner, sizeof(d->owner), &d->everyone) < 0) {
                freeBuffer(d->buf);
                pthread_mutex_destroy(&d->lock);
                free(d->recent);
                free(d);
                d = NULL;
                *err = "storage error";
            } else {
                d->load_rev = d->rev;
                pthread_mutex_lock(&d->lock);
                undo_load(d);
                pthread_mutex_unlock(&d->lock);
                d->next = g_docs;
                g_docs = d;
                printf("[SERVER] Loaded document '%s' (%d lines, rev %ld)\n",
                       d->name, d->buf->line_count, d->rev);
                fflush(stdout);
            }
        }
    }
    pthread_mutex_unlock(&docs_mutex);
    return d;
}

void for_each_document(void (*fn)(Document *d)) {
    pthread_mutex_lock(&docs_mutex);
    for (Document *d = g_docs; d; d = d->next) fn(d);
    pthread_mutex_unlock(&docs_mutex);
}

/* Move the client into document d and send it the full text. The text is
 * captured and sent while d->lock is held, so the client then receives every
 * later edit as an APPLY message exactly once: none missed, none doubled. */
void join_document(Client *c, Document *d) {
    Document *old = c->doc;
    pthread_mutex_lock(&d->lock);
    int level = client_access(c, d);
    if (level < ACCESS_READ) {
        pthread_mutex_unlock(&d->lock);
        replyf(c, "ERR no access to '%s'\n", d->name);
        return;
    }
    char *text = buffer_to_string(d->buf);
    pthread_mutex_lock(&clients_mutex);
    int had_access = c->access > ACCESS_NONE;     /* else the old room has seen us leave */
    c->doc = d;
    c->access = level;
    c->cursor = 0;
    pthread_mutex_unlock(&clients_mutex);
    replyf(c, "OPENED %s rev %ld\nDOC %d rev %ld\n%s",
           d->name, d->rev, d->buf->line_count, d->rev, text ? text : "");
    if (d->owner[0]) replyf(c, "ACCESS %s %s\n", access_name(level), d->name);
    if (old != d || !had_access) broadcast_docf(d, c, "JOIN %s\n", c->user);
    pthread_mutex_unlock(&d->lock);
    free(text);

    if (old && old != d && had_access) broadcast_docf(old, NULL, "LEAVE %s\n", c->user);
}

/* OPEN, NEW */
void open_command(Client *c, const char *name, int mode) {
    if (!valid_name(name, DOC_NAME_MAX)) {
        replyf(c, "ERR document names are 1-%d letters, digits, '_', '-' or '.'\n", DOC_NAME_MAX);
        return;
    }
    const char *err = "error";
    Document *d = get_document(name, mode, c->verified ? c->user : NULL, &err);
    if (!d) {
        replyf(c, "ERR %s\n", err);
        return;
    }
    join_document(c, d);
}

/* Holding docs_mutex: is this name taken by an open document or a saved one? */
static int name_taken(const char *name) {
    for (Document *d = g_docs; d; d = d->next)
        if (strcmp(d->name, name) == 0) return 1;
    return storage_find_doc(name) != 0;
}

/* RENAME <name>: owner only. Everyone in the document gets "RENAMED <old> <new>". */
void rename_command(Client *c, const char *name) {
    if (!valid_name(name, DOC_NAME_MAX)) {
        replyf(c, "ERR document names are 1-%d letters, digits, '_', '-' or '.'\n", DOC_NAME_MAX);
        return;
    }
    Document *d = c->doc;
    pthread_mutex_lock(&docs_mutex);
    pthread_mutex_lock(&d->lock);
    if (require_access(c, ACCESS_OWNER)) {
        int r = name_taken(name) ? 0 : storage_rename_doc(d->id, name);
        if (r == 0) {
            replyf(c, "ERR there is already a document called '%s'\n", name);
        } else if (r < 0) {
            replyf(c, "ERR storage error\n");
        } else {
            char old[DOC_NAME_MAX + 1];
            snprintf(old, sizeof(old), "%s", d->name);
            pthread_mutex_lock(&clients_mutex);       /* see require_access */
            snprintf(d->name, sizeof(d->name), "%s", name);
            pthread_mutex_unlock(&clients_mutex);
            broadcast_docf(d, NULL, "RENAMED %s %s\n", old, name);
            printf("[SERVER] %s renamed '%s' to '%s'\n", c->user, old, name);
            fflush(stdout);
        }
    }
    pthread_mutex_unlock(&d->lock);
    pthread_mutex_unlock(&docs_mutex);
}

/*
 * DELETE <name>: owner only, and only the open document, named again so that
 * it isn't deleted by mistake. Everyone in it gets "DELETED <name> <user>" and
 * loses access; the one who deleted it is moved to the default document.
 * The Document itself is kept (clients may still point to it), with deleted set,
 * but its text and undo histories are freed: nobody may read them any more.
 */
void delete_command(Client *c, const char *name) {
    Document *d = c->doc;
    int done = 0;
    pthread_mutex_lock(&docs_mutex);
    pthread_mutex_lock(&d->lock);
    if (require_access(c, ACCESS_OWNER)) {
        if (strcmp(name, d->name) != 0) {
            replyf(c, "ERR usage: DELETE <name of the open document> (this is '%s')\n", d->name);
        } else if (storage_delete_doc(d->id) < 0) {
            replyf(c, "ERR storage error\n");
        } else {
            for (Document **p = &g_docs; *p; p = &(*p)->next)
                if (*p == d) {
                    *p = d->next;
                    break;
                }
            d->next = g_deleted;
            g_deleted = d;
            broadcast_docf(d, NULL, "DELETED %s %s\n", d->name, c->user);
            d->deleted = 1;
            pthread_mutex_lock(&clients_mutex);
            for (Client *o = clients; o; o = o->next)
                if (o->doc == d) o->access = ACCESS_NONE;
            pthread_mutex_unlock(&clients_mutex);
            clearBuffer(d->buf);
            undo_clear(d);
            printf("[SERVER] %s deleted '%s'\n", c->user, d->name);
            fflush(stdout);
            done = 1;
        }
    }
    pthread_mutex_unlock(&d->lock);
    pthread_mutex_unlock(&docs_mutex);
    if (done) open_command(c, DEFAULT_DOC, DOC_OPEN_OR_CREATE);
}
