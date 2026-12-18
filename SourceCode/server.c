#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <limits.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <errno.h>
#include <ctype.h>

#include "server.h"
#include "text_buffer.h"
#include "diff.h"
#include "ot.h"
#include "network.h"
#include "editoperation.h"
#include "trie_suggest.h"
#include "storage.h"

#ifndef DICT_FILE
#define DICT_FILE "words.txt"
#endif

#ifndef DB_FILE
#define DB_FILE "collabwrite.db"
#endif

/*
 * Locking rules (always take locks in this order, never the reverse)
 *   docs_mutex    : the list of open documents.
 *   doc->lock     : one document's text, undo/redo history, rev and recent changes.
 *                   Edits are saved and broadcast while it is held, so every
 *                   client in the room sees edits in the order they were applied.
 *   clients_mutex : the client list and each client's name, open document and cursor.
 *   c->out_lock   : one client's outgoing queue. Taken last, held only briefly;
 *                   nothing ever waits on the network while holding any lock.
 *                   A client's own thread may read its own fields without it,
 *                   because it is the only thread that changes them (cursors
 *                   moved by other people's edits are only read under the lock).
 *   storage       : SQLite access has its own internal lock, taken last.
 *   dict_mutex    : the trie and the dictionary file. Never nested with the others.
 */
static Document *g_docs = NULL;
static pthread_mutex_t docs_mutex = PTHREAD_MUTEX_INITIALIZER;
static const char *g_dict_path = DICT_FILE;
static const char *g_db_path = DB_FILE;
static volatile sig_atomic_t g_running = 1;

Client *clients = NULL;
static int client_count = 0;
static int guest_seq = 0;
pthread_mutex_t clients_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t dict_mutex = PTHREAD_MUTEX_INITIALIZER;

/* ---------- client list ---------- */

/* Caller holds clients_mutex. */
static int name_in_use(const char *name, const Client *except) {
    for (Client *c = clients; c; c = c->next)
        if (c != except && !c->replaced && strcmp(c->user, name) == 0) return 1;
    return 0;
}

Client *add_client(int sock, const char *addr) {
    pthread_mutex_lock(&clients_mutex);
    if (client_count >= MAX_CLIENTS) {
        pthread_mutex_unlock(&clients_mutex);
        return NULL;
    }
    Client *c = (Client*)calloc(1, sizeof(Client));
    if (!c) {
        pthread_mutex_unlock(&clients_mutex);
        return NULL;
    }
    c->sock = sock;
    pthread_mutex_init(&c->out_lock, NULL);
    pthread_cond_init(&c->out_cond, NULL);
    snprintf(c->addr, sizeof(c->addr), "%s", addr);
    do snprintf(c->user, sizeof(c->user), "guest%d", ++guest_seq);
    while (name_in_use(c->user, NULL));
    c->next = clients;
    clients = c;
    client_count++;
    pthread_mutex_unlock(&clients_mutex);
    return c;
}

void remove_client(Client *c) {
    pthread_mutex_lock(&clients_mutex);
    for (Client **pc = &clients; *pc; pc = &(*pc)->next) {
        if (*pc == c) {
            *pc = c->next;
            client_count--;
            break;
        }
    }
    pthread_mutex_unlock(&clients_mutex);
}

/* Free a client that is off the list and whose writer has finished (or never started). */
static void destroy_client(Client *c) {
    OutMsg *m = c->out_head;
    while (m) {
        OutMsg *next = m->next;
        free(m);
        m = next;
    }
    pthread_mutex_destroy(&c->out_lock);
    pthread_cond_destroy(&c->out_cond);
    free(c);
}

void client_send(Client *c, const char *msg, size_t len) {
    pthread_mutex_lock(&c->out_lock);
    if (c->out_closed) {
        pthread_mutex_unlock(&c->out_lock);
        return;
    }
    /* Judge by what is already waiting, so one large reply (a big GET) to a
     * client that is keeping up is always allowed. */
    if (c->out_bytes > MAX_CLIENT_BACKLOG) {
        /* Not reading fast enough. Stop queueing and cut the connection: the
         * writer's send fails and the client's reader thread sees the close
         * and cleans up (which also tells the room it left). */
        size_t behind = c->out_bytes;
        c->out_closed = 1;
        shutdown(c->sock, SHUT_RDWR);
        pthread_cond_signal(&c->out_cond);
        pthread_mutex_unlock(&c->out_lock);
        printf("[SERVER] Disconnecting %s (%s): too slow, %zu bytes waiting\n", c->user, c->addr, behind);
        fflush(stdout);
        return;
    }
    OutMsg *m = malloc(sizeof(OutMsg) + len);
    if (m) {
        m->next = NULL;
        m->len = len;
        memcpy(m->data, msg, len);
        if (c->out_tail) c->out_tail->next = m;
        else c->out_head = m;
        c->out_tail = m;
        c->out_bytes += len;
        pthread_cond_signal(&c->out_cond);
    }
    pthread_mutex_unlock(&c->out_lock);
}

/* Sends c's queued messages in order. Holds no lock while sending. Exits once
 * the queue is empty and closed, or the connection fails. */
static void *writer_thread(void *arg) {
    Client *c = (Client*)arg;
    for (;;) {
        pthread_mutex_lock(&c->out_lock);
        while (!c->out_head && !c->out_closed) pthread_cond_wait(&c->out_cond, &c->out_lock);
        OutMsg *m = c->out_head;
        if (m) {
            c->out_head = m->next;
            if (!c->out_head) c->out_tail = NULL;
            /* Only messages still waiting count as backlog: a client in the
             * middle of downloading one large reply is not "behind". */
            c->out_bytes -= m->len;
        }
        pthread_mutex_unlock(&c->out_lock);
        if (!m) break;                       /* closed and nothing left */

        int rc = send_all(c->sock, m->data, m->len);
        free(m);
        if (rc < 0) {
            pthread_mutex_lock(&c->out_lock);
            c->out_closed = 1;               /* connection gone: drop the rest */
            pthread_mutex_unlock(&c->out_lock);
            shutdown(c->sock, SHUT_RDWR);    /* make sure the reader notices too */
            break;
        }
    }
    return NULL;
}

void broadcast_doc(Document *d, const char *msg, Client *except) {
    size_t len = strlen(msg);
    pthread_mutex_lock(&clients_mutex);
    for (Client *c = clients; c; c = c->next) {
        /* A failed send means that client went away; its own thread cleans it up. */
        if (c->doc == d && c != except) client_send(c, msg, len);
    }
    pthread_mutex_unlock(&clients_mutex);
}

/* printf-style helpers that allocate exactly the space needed (no truncation). */
static char *vformat(const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) return NULL;
    char *s = (char*)malloc((size_t)n + 1);
    if (s) vsnprintf(s, (size_t)n + 1, fmt, ap);
    return s;
}

static void broadcast_docf(Document *d, Client *except, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = vformat(fmt, ap);
    va_end(ap);
    if (msg) {
        broadcast_doc(d, msg, except);
        free(msg);
    }
}

static void replyf(Client *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = vformat(fmt, ap);
    va_end(ap);
    if (msg) {
        client_send(c, msg, strlen(msg));
        free(msg);
    }
}

/* ---------- dictionary ---------- */

void load_dictionary(const char *filename) {
    FILE *f = fopen(filename, "r");
    if (!f) {
        fprintf(stderr, "[SERVER] Could not open dictionary %s: %s\n", filename, strerror(errno));
        return;
    }
    char buf[512];
    int count = 0;
    pthread_mutex_lock(&dict_mutex);
    while (fgets(buf, sizeof(buf), f)) {
        buf[strcspn(buf, "\r\n")] = 0;
        trie_insert(buf, 1);
        count++;
    }
    pthread_mutex_unlock(&dict_mutex);
    fclose(f);
    printf("[SERVER] Loaded %d words from %s.\n", count, filename);
}

static void learn_word(const char *word, FILE *dict) {
    if (!trie_contains(word)) {
        trie_insert(word, 1);                  /* new word: frequency 1 */
        if (dict) fprintf(dict, "%s\n", word); /* persist it immediately */
    } else {
        trie_insert(word, 0);                  /* known word: bump frequency */
    }
}

/* Add every word in text to the trie and append new ones to the dictionary file. */
static void learn_words(const char *text) {
    pthread_mutex_lock(&dict_mutex);
    FILE *dict = fopen(g_dict_path, "a+");
    if (!dict) {
        perror("Unable to open dictionary for appending");
    } else if (fseek(dict, -1, SEEK_END) == 0 && fgetc(dict) != '\n') {
        fputc('\n', dict);   /* don't glue the new word onto the last line */
    }

    char word[128];
    size_t j = 0;
    for (const char *p = text; ; p++) {
        if (*p && isalpha((unsigned char)*p)) {
            if (j < sizeof(word) - 1) word[j++] = (char)tolower((unsigned char)*p);
        } else {
            if (j > 0) {
                word[j] = '\0';
                learn_word(word, dict);
                j = 0;
            }
            if (!*p) break;
        }
    }
    if (dict) fclose(dict);
    pthread_mutex_unlock(&dict_mutex);
}

static void send_suggestions(Client *c, const char *tag, Suggestion **s, int n) {
    size_t len = strlen(tag) + 3;
    for (int i = 0; i < n; i++) len += strlen(s[i]->word) + 1;
    char *reply = (char*)malloc(len);
    if (!reply) return;
    size_t used = (size_t)snprintf(reply, len, "%s ", tag);
    for (int i = 0; i < n; i++)
        used += (size_t)snprintf(reply + used, len - used, "%s%s", s[i]->word, i < n - 1 ? "," : "");
    snprintf(reply + used, len - used, "\n");
    client_send(c, reply, strlen(reply));
    free(reply);
}

void handle_autocomplete_request(Client *c, const char *prefix) {
    int n = 0;
    pthread_mutex_lock(&dict_mutex);
    Suggestion **s = get_autocomplete(prefix, 5, &n);
    pthread_mutex_unlock(&dict_mutex);
    send_suggestions(c, "SUGGEST", s, n);
    free_suggestions_array(s, n);
}

void handle_autocorrect_request(Client *c, const char *word) {
    int n = 0;
    pthread_mutex_lock(&dict_mutex);
    Suggestion **s = get_autocorrect(word, 2, 3, &n);
    pthread_mutex_unlock(&dict_mutex);
    send_suggestions(c, "CORRECT", s, n);
    free_suggestions_array(s, n);
}

/* ---------- documents ---------- */

enum { DOC_OPEN, DOC_CREATE, DOC_OPEN_OR_CREATE };

/* Document and user names: 1..max letters, digits, '_', '-' or '.'. */
static int valid_name(const char *name, size_t max) {
    size_t n = strlen(name);
    if (n == 0 || n > max) return 0;
    for (const char *p = name; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.') return 0;
    return 1;
}

/* Find an open document, or load (and with DOC_CREATE / DOC_OPEN_OR_CREATE,
 * create) it from storage. On failure returns NULL and sets *err. */
static Document *get_document(const char *name, int mode, const char **err) {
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
        if (id == 0) id = storage_create_doc(name);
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
            pthread_mutex_init(&d->lock, NULL);
            if (storage_load_doc(id, d->buf, &d->rev) < 0) {
                freeBuffer(d->buf);
                pthread_mutex_destroy(&d->lock);
                free(d->recent);
                free(d);
                d = NULL;
                *err = "storage error";
            } else {
                d->load_rev = d->rev;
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

/* Move the client into document d and send it the full text. The text is
 * captured and sent while d->lock is held, so the client then receives every
 * later edit as an APPLY message exactly once: none missed, none doubled. */
static void join_document(Client *c, Document *d) {
    Document *old = c->doc;
    pthread_mutex_lock(&d->lock);
    char *text = buffer_to_string(d->buf);
    pthread_mutex_lock(&clients_mutex);
    c->doc = d;
    c->cursor = 0;
    pthread_mutex_unlock(&clients_mutex);
    replyf(c, "OPENED %s rev %ld\nDOC %d rev %ld\n%s",
           d->name, d->rev, d->buf->line_count, d->rev, text ? text : "");
    if (old != d) broadcast_docf(d, c, "JOIN %s\n", c->user);
    pthread_mutex_unlock(&d->lock);
    free(text);

    if (old && old != d) broadcast_docf(old, NULL, "LEAVE %s\n", c->user);
}

/* Keep everyone's cursor on the same line of text when lines are inserted or
 * deleted above it, and put the editor's own cursor on the line they changed
 * (after a SPLIT, on the new line, as Enter does).
 * Caller holds d->lock (and has applied the change, so line_count is current). */
static void move_cursors(Document *d, Client *editor, int type, int pos) {
    int last = d->buf->line_count > 0 ? d->buf->line_count - 1 : 0;
    pthread_mutex_lock(&clients_mutex);
    for (Client *c = clients; c; c = c->next) {
        if (c->doc != d) continue;
        if (c == editor) c->cursor = type == SPLIT_OP ? pos + 1 : pos;
        else if (type == INSERT_OP && c->cursor >= pos) c->cursor++;
        else if (type == DELETE_OP && c->cursor > pos) c->cursor--;
        else if (type == SPLIT_OP && c->cursor > pos) c->cursor++;
        else if (type == JOIN_OP && c->cursor > pos) c->cursor--;
        if (c->cursor > last) c->cursor = last;
    }
    pthread_mutex_unlock(&clients_mutex);
}

static const char *op_name(int type) {
    switch (type) {
        case INSERT_OP:      return "INS";
        case DELETE_OP:      return "DEL";
        case UPDATE_OP:      return "UPD";
        case CHAR_INSERT_OP: return "CINS";
        case CHAR_DELETE_OP: return "CDEL";
        case SPLIT_OP:       return "SPLIT";
        default:             return "JOIN";
    }
}

/* Edits whose messages carry a column after the line: CINS, CDEL, SPLIT, JOIN. */
static int has_col(int type) {
    return type == CHAR_INSERT_OP || type == CHAR_DELETE_OP || type == SPLIT_OP || type == JOIN_OP;
}

/* The OtOp for a change as it is stored (see storage_record_edit). */
static OtOp stored_op(int type, int pos, const char *old_text, const char *new_text) {
    OtOp op = { type, pos, 0, 0 };
    if (type == SPLIT_OP) op.col = (int)strlen(new_text);
    if (type == JOIN_OP) op.col = (int)strlen(old_text);
    return op;
}

/* Tell the room about the change that produced revision rev, and remember it
 * so later edits based on older revisions can be adjusted. Caller holds d->lock.
 * text is the line for INS/UPD and the inserted text for CINS.
 * SPLIT and JOIN are sent with their column: "SPLIT <line> <col>" and
 * "JOIN <line> <col>", col being the length of line <line> before the join.
 * With ack set (an @rev edit), the author gets "ACK <rev> <op> <line> [<col>]"
 * instead of the APPLY: a client keeping its own copy has already applied its
 * edit, and this way every APPLY it receives is a change it has not applied yet. */
static void announce_op(Document *d, Client *by, long rev, const OtOp *op, const char *text, int ack) {
    Client *skip = ack ? by : NULL;
    const char *name = op_name(op->type);
    switch (op->type) {
        case INSERT_OP:
        case UPDATE_OP:
            broadcast_docf(d, skip, "APPLY %ld %s %s %d %s\n", rev, by->user, name, op->line, text);
            break;
        case DELETE_OP:
            broadcast_docf(d, skip, "APPLY %ld %s DEL %d\n", rev, by->user, op->line);
            break;
        case CHAR_INSERT_OP:
            broadcast_docf(d, skip, "APPLY %ld %s CINS %d %d %s\n", rev, by->user, op->line, op->col, text);
            break;
        default:
            broadcast_docf(d, skip, "APPLY %ld %s %s %d %d\n", rev, by->user, name, op->line, op->col);
            break;
    }
    if (ack) {
        if (has_col(op->type))
            replyf(by, "ACK %ld %s %d %d\n", rev, name, op->line, op->col);
        else
            replyf(by, "ACK %ld %s %d\n", rev, name, op->line);
    }
    OpRecord *r = &d->recent[rev % OT_WINDOW];
    r->type = op->type;
    r->pos = op->line;
    r->col = op->col;
    r->len = op->len;
    snprintf(r->user, sizeof(r->user), "%s", by->user);
    move_cursors(d, by, op->type, op->line);
}

/* A change as stored (used by UNDO, REDO and RESTORE). */
static void announce(Document *d, Client *by, long rev, int type, int pos,
                     const char *old_text, const char *new_text) {
    OtOp op = stored_op(type, pos, old_text, new_text);
    announce_op(d, by, rev, &op, new_text, 0);
}

/* ---------- command parsing ---------- */

/* If line starts with the command word cmd (followed by a space or end of line),
 * return a pointer to its arguments; otherwise NULL. */
static char *match_cmd(char *line, const char *cmd) {
    size_t n = strlen(cmd);
    if (strncmp(line, cmd, n) != 0) return NULL;
    if (line[n] == '\0') return line + n;
    if (line[n] != ' ') return NULL;
    char *args = line + n;
    while (*args == ' ') args++;
    return args;
}

/* Parse a non-negative number at *p and advance *p past it (and any spaces). */
static int parse_pos(char **p, int *pos) {
    char *end;
    errno = 0;
    long v = strtol(*p, &end, 10);
    if (end == *p || errno || v < 0 || v > INT_MAX) return -1;
    while (*end == ' ') end++;
    *pos = (int)v;
    *p = end;
    return 0;
}

/* Parse a line or column number of an edit. Exactly one space separates it from the
 * text, so text keeps its leading spaces (indentation). */
static int parse_edit_pos(char **p, int *pos) {
    char *end;
    if (!isdigit((unsigned char)**p)) return -1;
    errno = 0;
    long v = strtol(*p, &end, 10);
    if (end == *p || errno || v < 0 || v > INT_MAX || (*end && *end != ' ')) return -1;
    if (*end == ' ') end++;
    *pos = (int)v;
    *p = end;
    return 0;
}

/* Why an @rev edit was dropped, from the kind of change that made it impossible. */
static const char *drop_reason(int done_type) {
    switch (done_type) {
        case DELETE_OP:      return "that line was deleted";
        case UPDATE_OP:      return "that line was replaced";
        case CHAR_DELETE_OP: return "that character was already deleted";
        case SPLIT_OP:       return "that line was split";
        case JOIN_OP:        return "those lines were joined";
        case INSERT_OP:      return "a line was inserted between them";
        default:             return "it no longer applies";
    }
}

/*
 * INS / DEL / UPD (whole lines), CINS / CDEL (within a line) and SPLIT / JOIN
 * (break a line in two, or join a line to the next).
 *
 * base_rev is the revision the client's position refers to, or -1 to mean
 * "the current text". If other changes happened after base_rev, the position
 * is adjusted for each of them in order (see ot.h).
 *
 * The edit is saved to SQLite first; only if that succeeds is it applied in
 * memory and broadcast, so memory and disk never disagree. CINS and CDEL are
 * saved, and kept in the undo history, as an update of the whole line.
 */
static void edit_command(Client *c, int type, char *args, const char *usage, long base_rev) {
    OtOp op = { type, 0, 0, 0 };
    int is_char = (type == CHAR_INSERT_OP || type == CHAR_DELETE_OP);
    int takes_col = is_char || type == SPLIT_OP;     /* JOIN's column is worked out here */
    int no_text = type == CHAR_DELETE_OP || type == SPLIT_OP || type == JOIN_OP;
    if (parse_edit_pos(&args, &op.line) < 0 || (takes_col && parse_edit_pos(&args, &op.col) < 0) ||
        (type == CHAR_INSERT_OP && *args == '\0') || (no_text && *args != '\0')) {
        replyf(c, "ERR usage: %s\n", usage);
        return;
    }
    if (type == CHAR_INSERT_OP) op.len = (int)strlen(args);

    /* How the client named the position, for messages. */
    char where[32];
    if (takes_col) snprintf(where, sizeof(where), "%d %d", op.line, op.col);
    else snprintf(where, sizeof(where), "%d", op.line);
    const char *what = op_name(type);

    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);

    if (c->replaced) {          /* its editor has reconnected and will send this again */
        pthread_mutex_unlock(&d->lock);
        return;
    }

    /* An @rev edit that is not applied always gets a "CONFLICT dropped" reply
     * (never a plain ERR), sent under the lock so it reaches the client in
     * order with the APPLY messages around it. */
    char overwrote[USER_NAME_MAX + 1] = "";
    long overwrote_rev = 0;
    if (base_rev >= 0) {
        long oldest = d->load_rev > d->rev - OT_WINDOW ? d->load_rev : d->rev - OT_WINDOW;
        if (base_rev > d->rev || base_rev < oldest) {
            if (base_rev > d->rev)
                replyf(c, "CONFLICT dropped %s %s @%ld: revision %ld is newer than the document (rev %ld)\n",
                       what, where, base_rev, base_rev, d->rev);
            else
                replyf(c, "CONFLICT dropped %s %s @%ld: revision %ld is too old (oldest usable is %ld); "
                       "send GET to resync\n", what, where, base_rev, base_rev, oldest);
            pthread_mutex_unlock(&d->lock);
            return;
        }
        for (long r = base_rev + 1; r <= d->rev; r++) {
            const OpRecord *rec = &d->recent[r % OT_WINDOW];
            OtOp done = { rec->type, rec->pos, rec->col, rec->len };
            int res = ot_transform_op(&op, &done);
            if (res == OT_DROP) {
                replyf(c, "CONFLICT dropped %s %s @%ld: %s by %s at rev %ld\n",
                       what, where, base_rev, drop_reason(rec->type), rec->user, r);
                pthread_mutex_unlock(&d->lock);
                return;
            }
            if (res == OT_OVERWRITE) {
                snprintf(overwrote, sizeof(overwrote), "%s", rec->user);
                overwrote_rev = r;
            }
        }
    }

    /* Check the (adjusted) position against the current text. */
    int pos = op.line;
    int valid = pos < d->buf->line_count + (type == INSERT_OP ? 1 : 0) - (type == JOIN_OP ? 1 : 0);
    const char *old_text = (valid && type != INSERT_OP) ? getLine(d->buf, pos) : NULL;
    if (valid && takes_col) {
        int len = (int)strlen(old_text);
        valid = type == CHAR_DELETE_OP ? op.col < len : op.col <= len;
    }
    if (!valid) {
        if (base_rev >= 0)
            replyf(c, "CONFLICT dropped %s %s @%ld: invalid position\n", what, where, base_rev);
        else
            replyf(c, "ERR invalid position %s\n", where);
        pthread_mutex_unlock(&d->lock);
        return;
    }

    /* The line's new text (for SPLIT, the part it keeps; for JOIN, both lines). */
    char *spliced = NULL;
    const char *new_text = (type == DELETE_OP) ? NULL : args;
    if (is_char || type == SPLIT_OP || type == JOIN_OP) {
        size_t len = strlen(old_text), add = 0;
        if (type == CHAR_INSERT_OP) add = (size_t)op.len;
        if (type == JOIN_OP) add = strlen(getLine(d->buf, pos + 1));
        spliced = malloc(len + add + 1);
        if (!spliced) {
            if (base_rev >= 0) replyf(c, "CONFLICT dropped %s %s @%ld: out of memory\n", what, where, base_rev);
            else replyf(c, "ERR out of memory\n");
            pthread_mutex_unlock(&d->lock);
            return;
        }
        if (type == SPLIT_OP) {
            memcpy(spliced, old_text, (size_t)op.col);
            spliced[op.col] = '\0';
        } else if (type == JOIN_OP) {
            op.col = (int)len;
            memcpy(spliced, old_text, len);
            memcpy(spliced + len, getLine(d->buf, pos + 1), add + 1);
        } else if (type == CHAR_INSERT_OP) {
            memcpy(spliced, old_text, (size_t)op.col);
            memcpy(spliced + op.col, args, add);
            memcpy(spliced + op.col + add, old_text + op.col, len - (size_t)op.col + 1);
        } else {
            memcpy(spliced, old_text, (size_t)op.col);
            memcpy(spliced + op.col, old_text + op.col + 1, len - (size_t)op.col);
        }
        new_text = spliced;
    }

    int stored_type = is_char ? UPDATE_OP : type;
    long rev = storage_record_edit(d->id, c->user, base_rev >= 0 && c->session[0] ? c->session : NULL,
                                   "edit", stored_type, pos, old_text, new_text);
    if (rev < 0) {
        if (base_rev >= 0)
            replyf(c, "CONFLICT dropped %s %s @%ld: could not save edit\n", what, where, base_rev);
        else
            replyf(c, "ERR could not save edit\n");
        pthread_mutex_unlock(&d->lock);
        free(spliced);
        return;
    }
    d->rev = rev;
    switch (stored_type) {
        case INSERT_OP: insertLine(d->buf, pos, new_text); break;
        case DELETE_OP: deleteLine(d->buf, pos); break;
        case UPDATE_OP: updateLine(d->buf, pos, new_text); break;
        case SPLIT_OP:  splitLine(d->buf, pos, op.col); break;
        case JOIN_OP:   joinLines(d->buf, pos); break;
    }
    announce_op(d, c, rev, &op, type == CHAR_INSERT_OP ? args : new_text, base_rev >= 0);
    pthread_mutex_unlock(&d->lock);

    if (overwrote[0])
        replyf(c, "CONFLICT overwrote line %d @%ld: it was also changed by %s at rev %ld\n",
               pos, base_rev, overwrote, overwrote_rev);
    /* Learn words only from whole lines: a CINS is usually part of a word
     * still being typed, and would put fragments into the dictionary.
     * SPLIT and JOIN only move text that is already there. */
    if (type == INSERT_OP || type == UPDATE_OP) learn_words(new_text);
    free(spliced);
}

/* UNDO / REDO: work out the change it makes, save it, then apply it. */
static void undo_redo_command(Client *c, int is_undo) {
    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    if (c->replaced) {
        pthread_mutex_unlock(&d->lock);
        return;
    }
    const EditOperation *op = is_undo ? peekUndo(d->buf) : peekRedo(d->buf);
    if (!op) {
        pthread_mutex_unlock(&d->lock);
        replyf(c, "ERR nothing to %s\n", is_undo ? "undo" : "redo");
        return;
    }

    /* Redo repeats the operation; undo applies its inverse. */
    int type = op->type;
    const char *old_text = op->oldText, *new_text = op->newText;
    if (is_undo) {
        switch (op->type) {
            case INSERT_OP: type = DELETE_OP; old_text = op->newText; new_text = NULL; break;
            case DELETE_OP: type = INSERT_OP; old_text = NULL; new_text = op->oldText; break;
            case UPDATE_OP: old_text = op->newText; new_text = op->oldText; break;
            /* A split is undone by joining the lines again, and the other way round. */
            case SPLIT_OP:  type = JOIN_OP;  old_text = op->newText; new_text = op->oldText; break;
            case JOIN_OP:   type = SPLIT_OP; old_text = op->newText; new_text = op->oldText; break;
        }
    }

    long rev = storage_record_edit(d->id, c->user, NULL, is_undo ? "undo" : "redo",
                                   type, op->position, old_text, new_text);
    if (rev < 0) {
        pthread_mutex_unlock(&d->lock);
        replyf(c, "ERR could not save %s\n", is_undo ? "undo" : "redo");
        return;
    }
    d->rev = rev;
    /* op only moves between the undo and redo stacks, so its text stays valid. */
    if (is_undo) undo(d->buf);
    else redo(d->buf);
    announce(d, c, rev, type, op->position, old_text, new_text);
    pthread_mutex_unlock(&d->lock);
}

static void open_command(Client *c, const char *name, int mode) {
    if (!valid_name(name, DOC_NAME_MAX)) {
        replyf(c, "ERR document names are 1-%d letters, digits, '_', '-' or '.'\n", DOC_NAME_MAX);
        return;
    }
    const char *err = "error";
    Document *d = get_document(name, mode, &err);
    if (!d) {
        replyf(c, "ERR %s\n", err);
        return;
    }
    join_document(c, d);
}

/* ---------- user names and passwords ---------- */

/*
 * Anyone may use any free name, unless it has been protected with REGISTER:
 * then LOGIN needs its password. Hashing takes a good fraction of a second, so
 * it is always done without holding a lock.
 */

/* Check a password. After a wrong one, wait a second and reply ERR; after
 * several, close the connection. */
static int password_ok(Client *c, const char *password, const PasswordHash *stored) {
    if (password_check(password, stored)) {
        c->wrong_passwords = 0;
        return 1;
    }
    sleep(1);
    replyf(c, "ERR wrong password\n");
    if (++c->wrong_passwords >= MAX_WRONG_PASSWORDS) {
        printf("[SERVER] %s: too many wrong passwords\n", c->addr);
        fflush(stdout);
        shutdown(c->sock, SHUT_RD);     /* ends client_thread's loop */
    }
    return 0;
}

/* LOGIN <name> [<password>]: choose a user name. Tells the room about the change. */
static void login_command(Client *c, char *args) {
    char *name = args, *password = strchr(args, ' ');
    if (password) *password++ = '\0';
    if (!valid_name(name, USER_NAME_MAX)) {
        replyf(c, "ERR user names are 1-%d letters, digits, '_', '-' or '.'\n", USER_NAME_MAX);
        return;
    }
    if (strcmp(name, c->user) == 0) {       /* already us: nothing to prove */
        replyf(c, "WELCOME %s\n", c->user);
        return;
    }

    PasswordHash stored;
    int has_password = storage_get_password(name, &stored);
    if (has_password < 0) {
        replyf(c, "ERR storage error\n");
        return;
    }
    if (has_password && !password) {
        replyf(c, "ERR password needed for '%s'\n", name);
        return;
    }
    if (!has_password && password) {
        replyf(c, "ERR '%s' has no password: use LOGIN %s, then REGISTER\n", name, name);
        return;
    }
    if (has_password && !password_ok(c, password, &stored)) return;

    char old[USER_NAME_MAX + 1];
    pthread_mutex_lock(&clients_mutex);
    const char *err = NULL;
    if (name_in_use(name, c)) err = "ERR name '%s' is already in use\n";
    /* Only the user holding a name can protect it, and nobody is now, so
     * this settles whether that happened since we looked. */
    else if (!has_password && storage_get_password(name, &stored) != 0) err = "ERR password needed for '%s'\n";
    if (!err) {
        snprintf(old, sizeof(old), "%s", c->user);
        snprintf(c->user, sizeof(c->user), "%s", name);
    }
    pthread_mutex_unlock(&clients_mutex);
    if (err) {
        replyf(c, err, name);
        return;
    }
    replyf(c, "WELCOME %s\n", c->user);
    broadcast_docf(c->doc, c, "RENAME %s %s\n", old, c->user);
}

/* REGISTER <password>: from now on, LOGIN as our current name needs it. */
static void register_command(Client *c, const char *password) {
    PasswordHash pw;
    if (strncmp(c->user, "guest", 5) == 0) {     /* the server gives these names out itself */
        replyf(c, "ERR names starting with 'guest' can't have a password: choose one with LOGIN first\n");
        return;
    }
    int has_password = storage_get_password(c->user, &pw);
    if (has_password > 0)
        replyf(c, "ERR '%s' already has a password: use PASSWD <old> <new>\n", c->user);
    else if (!password_valid(password))
        replyf(c, "ERR passwords are %d-%d characters without spaces\n", PASSWORD_MIN, PASSWORD_MAX);
    else if (has_password < 0 || password_make(password, &pw) < 0 || storage_set_password(c->user, &pw) < 0)
        replyf(c, "ERR storage error\n");
    else
        replyf(c, "REGISTERED %s\n", c->user);
}

/* PASSWD <old> <new> */
static void passwd_command(Client *c, char *args) {
    PasswordHash pw;
    char *new_password = strchr(args, ' ');
    if (!new_password) {
        replyf(c, "ERR usage: PASSWD <old password> <new password>\n");
        return;
    }
    *new_password++ = '\0';
    int has_password = storage_get_password(c->user, &pw);
    if (has_password == 0)
        replyf(c, "ERR '%s' has no password: use REGISTER <password>\n", c->user);
    else if (!password_valid(new_password))
        replyf(c, "ERR passwords are %d-%d characters without spaces\n", PASSWORD_MIN, PASSWORD_MAX);
    else if (has_password < 0)
        replyf(c, "ERR storage error\n");
    else if (password_ok(c, args, &pw)) {
        if (password_make(new_password, &pw) < 0 || storage_set_password(c->user, &pw) < 0)
            replyf(c, "ERR storage error\n");
        else
            replyf(c, "PASSWORD changed\n");
    }
}

/* Shut out older connections of the same session: an editor that reconnects may
 * do so before the server notices its old connection is gone, and an edit still
 * on its way through that one must not be applied after the editor has asked
 * what was. Setting the flag under the document's lock means every edit is
 * either already applied or never will be. */
static void replace_old_connections(Client *c) {
    for (;;) {
        Document *d = NULL;
        pthread_mutex_lock(&clients_mutex);
        for (Client *o = clients; o && !d; o = o->next)
            if (o != c && !o->replaced && strcmp(o->session, c->session) == 0) d = o->doc;
        pthread_mutex_unlock(&clients_mutex);
        if (!d) return;

        pthread_mutex_lock(&d->lock);
        pthread_mutex_lock(&clients_mutex);
        char gone[USER_NAME_MAX + 1] = "";
        for (Client *o = clients; o; o = o->next) {
            if (o != c && !o->replaced && o->doc == d && strcmp(o->session, c->session) == 0) {
                o->replaced = 1;
                snprintf(gone, sizeof(gone), "%s", o->user);
                shutdown(o->sock, SHUT_RDWR);     /* its own thread cleans up */
                break;
            }
        }
        pthread_mutex_unlock(&clients_mutex);
        if (gone[0]) broadcast_docf(d, NULL, "LEAVE %s\n", gone);
        pthread_mutex_unlock(&d->lock);
    }
}

/* SESSION <id>: name this editor session, so that it can RESUME after losing
 * its connection. */
static void session_command(Client *c, const char *id) {
    if (!valid_name(id, SESSION_MAX)) {
        replyf(c, "ERR session ids are 1-%d letters, digits, '_', '-' or '.'\n", SESSION_MAX);
        return;
    }
    pthread_mutex_lock(&clients_mutex);
    snprintf(c->session, sizeof(c->session), "%s", id);
    pthread_mutex_unlock(&clients_mutex);
    replace_old_connections(c);
    replyf(c, "SESSION ok\n");
}

/* RESUME: the document, preceded by the revision of the last @rev edit this
 * session made in it (0 if none). */
static void resume_command(Client *c) {
    if (!c->session[0]) {
        replyf(c, "ERR send SESSION <id> first\n");
        return;
    }
    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    long last = storage_last_session_rev(d->id, c->session);
    char *text = last >= 0 ? buffer_to_string(d->buf) : NULL;
    if (last < 0) replyf(c, "ERR storage error\n");
    else replyf(c, "RESUME %ld\nDOC %d rev %ld\n%s", last, d->buf->line_count, d->rev, text ? text : "");
    pthread_mutex_unlock(&d->lock);
    free(text);
}

/* WHO: everyone in this document and the line they are on. */
static void who_command(Client *c) {
    size_t cap = 32, len = 0;
    int count = 0;
    pthread_mutex_lock(&clients_mutex);
    for (Client *o = clients; o; o = o->next)
        if (o->doc == c->doc && !o->replaced) cap += strlen(o->user) + 32;
    char *rows = malloc(cap);
    if (rows) {
        rows[0] = '\0';
        for (Client *o = clients; o; o = o->next) {
            if (o->doc != c->doc || o->replaced) continue;
            len += (size_t)snprintf(rows + len, cap - len, "%s line %d%s\n",
                                    o->user, o->cursor, o == c ? " (you)" : "");
            count++;
        }
    }
    pthread_mutex_unlock(&clients_mutex);
    if (!rows) return;
    replyf(c, "USERS %d\n%s", count, rows);
    free(rows);
}

/* CURSOR <line>: say which line you are on; the rest of the room is told. */
static void cursor_command(Client *c, char *args) {
    int line;
    if (parse_pos(&args, &line) < 0) {
        replyf(c, "ERR usage: CURSOR <line>\n");
        return;
    }
    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    int last = d->buf->line_count > 0 ? d->buf->line_count - 1 : 0;
    if (line > last) {
        pthread_mutex_unlock(&d->lock);
        replyf(c, "ERR invalid line %d\n", line);
        return;
    }
    pthread_mutex_lock(&clients_mutex);
    c->cursor = line;
    pthread_mutex_unlock(&clients_mutex);
    broadcast_docf(d, c, "CURSOR %s %d\n", c->user, line);
    pthread_mutex_unlock(&d->lock);
}

/* ---------- versions ---------- */

#define LABEL_MAX 100

/* Version numbers may be written "3" or "v3". */
static int parse_vid(char **p, int *vid) {
    if (**p == 'v' || **p == 'V') (*p)++;
    if (!isdigit((unsigned char)**p) || parse_pos(p, vid) < 0 || *vid < 1) return -1;
    return 0;
}

/* SNAP [label]: save the current text as a new version. */
static void snapshot_command(Client *c, const char *label) {
    if (strlen(label) > LABEL_MAX) {
        replyf(c, "ERR label too long (max %d characters)\n", LABEL_MAX);
        return;
    }
    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    char *text = buffer_to_string(d->buf);
    int vid = text ? storage_snapshot(d->id, c->user, label, text, d->rev) : -1;
    if (vid > 0)
        broadcast_docf(d, NULL, "SNAPSHOT %s v%d%s%s\n", c->user, vid, *label ? " " : "", label);
    pthread_mutex_unlock(&d->lock);
    free(text);
    if (vid <= 0) replyf(c, "ERR could not save version\n");
}

/* Load a version's text, replying with an error if it can't. Caller frees. */
static char *load_version(Client *c, int vid) {
    char *text = NULL;
    int found = storage_get_version(c->doc->id, vid, &text);
    if (found == 0) replyf(c, "ERR no such version v%d (see VERSIONS)\n", vid);
    else if (found < 0) replyf(c, "ERR storage error\n");
    return found == 1 ? text : NULL;
}

/* DIFF <a> [b]: what changed from version a to version b (default: the
 * current text). Lines only in a start with '-', lines only in b with '+';
 * each carries its 0-based line number in that text. */
static void diff_command(Client *c, char *args) {
    int va, vb = 0;
    if (parse_vid(&args, &va) < 0 || (*args && parse_vid(&args, &vb) < 0) || *args) {
        replyf(c, "ERR usage: DIFF <version> [version]\n");
        return;
    }
    char *ta = load_version(c, va), *tb = NULL;
    if (!ta) return;
    if (vb) {
        if (!(tb = load_version(c, vb))) { free(ta); return; }
    } else {
        pthread_mutex_lock(&c->doc->lock);
        tb = buffer_to_string(c->doc->buf);
        pthread_mutex_unlock(&c->doc->lock);
    }

    int n = 0, m = 0, count = 0;
    char **a = split_lines(ta, &n), **b = tb ? split_lines(tb, &m) : NULL;
    DiffItem *items = NULL;
    if (!a || !b || diff_lines(a, n, b, m, &items, &count) < 0) {
        replyf(c, "ERR documents too large to compare\n");
    } else {
        size_t size = 64;
        int adds = 0, dels = 0;
        for (int i = 0; i < count; i++) {
            if (items[i].op == DIFF_DEL) { size += strlen(a[items[i].a_index]) + 16; dels++; }
            if (items[i].op == DIFF_ADD) { size += strlen(b[items[i].b_index]) + 16; adds++; }
        }
        char *out = malloc(size);
        if (out) {
            char to[16];
            if (vb) snprintf(to, sizeof(to), "v%d", vb);
            else snprintf(to, sizeof(to), "current");
            size_t len = (size_t)snprintf(out, size, "DIFF v%d %s +%d -%d\n", va, to, adds, dels);
            for (int i = 0; i < count; i++) {
                if (items[i].op == DIFF_DEL)
                    len += (size_t)snprintf(out + len, size - len, "- %d %s\n", items[i].a_index, a[items[i].a_index]);
                else if (items[i].op == DIFF_ADD)
                    len += (size_t)snprintf(out + len, size - len, "+ %d %s\n", items[i].b_index, b[items[i].b_index]);
            }
            client_send(c, out, len);
            free(out);
        }
    }
    free(items);
    free_lines(a, n);
    free_lines(b, m);
    free(ta);
    free(tb);
}

/* RESTORE <v>: make the document's text equal to version v.
 * The change is made as ordinary line deletes and inserts (found with the
 * line diff), so every client updates through the usual APPLY messages.
 * The text being replaced is saved as a new version first, and undo history
 * is cleared: to go back, restore that saved version. */
static void restore_command(Client *c, char *args) {
    int vid;
    if (parse_vid(&args, &vid) < 0 || *args) {
        replyf(c, "ERR usage: RESTORE <version>\n");
        return;
    }
    char *target = load_version(c, vid);
    if (!target) return;

    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    char *current = buffer_to_string(d->buf);
    int n = 0, m = 0, count = 0;
    char **a = current ? split_lines(current, &n) : NULL;
    char **b = split_lines(target, &m);
    DiffItem *items = NULL;
    StorageEdit *edits = NULL;
    int n_edits = 0, saved = 0, ok = 0;
    long new_rev = d->rev;

    if (a && b && diff_lines(a, n, b, m, &items, &count) < 0) {
        /* Too big for the diff table: replace every line instead. */
        items = malloc(sizeof(DiffItem) * (size_t)(n + m + 1));
        count = 0;
        if (items) {
            for (int i = 0; i < n; i++) items[count++] = (DiffItem){ DIFF_DEL, i, -1 };
            for (int j = 0; j < m; j++) items[count++] = (DiffItem){ DIFF_ADD, -1, j };
        }
    }
    if (a && b && items && (edits = malloc(sizeof(StorageEdit) * (size_t)(count + 1)))) {
        /* Turn the diff into edits at the right positions as the text changes. */
        int k = 0;
        for (int i = 0; i < count; i++) {
            if (items[i].op == DIFF_SAME) k++;
            else if (items[i].op == DIFF_DEL)
                edits[n_edits++] = (StorageEdit){ DELETE_OP, k, a[items[i].a_index], NULL };
            else
                edits[n_edits++] = (StorageEdit){ INSERT_OP, k++, NULL, b[items[i].b_index] };
        }
        ok = storage_restore(d->id, c->user, vid, current, d->rev, edits, n_edits, &saved, &new_rev) == 0;
    }

    if (ok) {
        /* storage_restore numbered the edits d->rev + 1, d->rev + 2, ... */
        for (int i = 0; i < n_edits; i++) {
            if (edits[i].type == DELETE_OP) deleteLine(d->buf, edits[i].pos);
            else insertLine(d->buf, edits[i].pos, edits[i].new_text);
            announce(d, c, d->rev + 1 + i, edits[i].type, edits[i].pos, edits[i].old_text, edits[i].new_text);
        }
        if (n_edits > 0) clearHistory(d->buf);
        d->rev = new_rev;
        if (saved)
            broadcast_docf(d, NULL, "RESTORED %s v%d rev %ld (previous text saved as v%d)\n",
                           c->user, vid, d->rev, saved);
        else
            broadcast_docf(d, NULL, "RESTORED %s v%d rev %ld (text already matched)\n",
                           c->user, vid, d->rev);
    }
    pthread_mutex_unlock(&d->lock);
    if (!ok) replyf(c, "ERR could not restore v%d\n", vid);

    free(edits);
    free(items);
    free_lines(a, n);
    free_lines(b, m);
    free(current);
    free(target);
}

static void reply_owned(Client *c, char *text) {
    if (!text) {
        replyf(c, "ERR storage error\n");
        return;
    }
    client_send(c, text, strlen(text));
    free(text);
}

static void handle_command(Client *c, char *line) {
    size_t L = strlen(line);
    if (L && line[L - 1] == '\r') line[--L] = '\0';  /* tolerate CRLF (telnet, nc -C) */
    if (L == 0) return;

    Document *d = c->doc;   /* only this client's own thread changes c->doc */
    char *args;

    /* "@<rev> INS|DEL|UPD|CINS|CDEL|SPLIT|JOIN ...": an edit whose position refers to revision <rev>. */
    long base_rev = -1;
    if (line[0] == '@') {
        char *p = line + 1;
        int r;
        if (!isdigit((unsigned char)*p) || parse_pos(&p, &r) < 0 || p[-1] != ' ' ||
            !(match_cmd(p, "INS") || match_cmd(p, "DEL") || match_cmd(p, "UPD") ||
              match_cmd(p, "CINS") || match_cmd(p, "CDEL") || match_cmd(p, "SPLIT") || match_cmd(p, "JOIN"))) {
            replyf(c, "ERR usage: @<rev> INS|DEL|UPD|CINS|CDEL|SPLIT|JOIN ...\n");
            return;
        }
        base_rev = r;
        line = p;
    }

    if ((args = match_cmd(line, "INS")))      edit_command(c, INSERT_OP, args, "INS <pos> <text>", base_rev);
    else if ((args = match_cmd(line, "DEL"))) edit_command(c, DELETE_OP, args, "DEL <pos>", base_rev);
    else if ((args = match_cmd(line, "UPD"))) edit_command(c, UPDATE_OP, args, "UPD <pos> <text>", base_rev);
    else if ((args = match_cmd(line, "CINS")))
        edit_command(c, CHAR_INSERT_OP, args, "CINS <line> <col> <text>", base_rev);
    else if ((args = match_cmd(line, "CDEL")))
        edit_command(c, CHAR_DELETE_OP, args, "CDEL <line> <col>", base_rev);
    else if ((args = match_cmd(line, "SPLIT")))
        edit_command(c, SPLIT_OP, args, "SPLIT <line> <col>", base_rev);
    else if ((args = match_cmd(line, "JOIN")))
        edit_command(c, JOIN_OP, args, "JOIN <line>", base_rev);
    else if (strcmp(line, "UNDO") == 0)       undo_redo_command(c, 1);
    else if (strcmp(line, "REDO") == 0)       undo_redo_command(c, 0);
    else if ((args = match_cmd(line, "NEW")))  open_command(c, args, DOC_CREATE);
    else if ((args = match_cmd(line, "OPEN"))) open_command(c, args, DOC_OPEN);
    else if (strcmp(line, "LIST") == 0)       reply_owned(c, storage_list_docs());
    else if ((args = match_cmd(line, "LOGIN")))  login_command(c, args);
    else if ((args = match_cmd(line, "REGISTER"))) register_command(c, args);
    else if ((args = match_cmd(line, "PASSWD")))   passwd_command(c, args);
    else if ((args = match_cmd(line, "SESSION"))) session_command(c, args);
    else if (strcmp(line, "RESUME") == 0)     resume_command(c);
    else if (strcmp(line, "WHO") == 0)        who_command(c);
    else if ((args = match_cmd(line, "CURSOR"))) cursor_command(c, args);
    else if (strcmp(line, "BLAME") == 0)      reply_owned(c, storage_blame(d->id));
    else if ((args = match_cmd(line, "HISTORY"))) {
        int n = 10;
        if (*args && (parse_pos(&args, &n) < 0 || n < 1)) {
            replyf(c, "ERR usage: HISTORY [count]\n");
            return;
        }
        if (n > 100) n = 100;
        reply_owned(c, storage_history(d->id, n));
    }
    else if ((args = match_cmd(line, "SNAP")))    snapshot_command(c, args);
    else if (strcmp(line, "VERSIONS") == 0)       reply_owned(c, storage_versions(d->id));
    else if ((args = match_cmd(line, "DIFF")))    diff_command(c, args);
    else if ((args = match_cmd(line, "RESTORE"))) restore_command(c, args);
    else if (strcmp(line, "GET") == 0) {
        /* One reply, sent while holding the lock: the text and its revision
         * match, and no APPLY can arrive in the middle of it or before it. */
        pthread_mutex_lock(&d->lock);
        char *text = buffer_to_string(d->buf);
        replyf(c, "DOC %d rev %ld\n%s", d->buf->line_count, d->rev, text ? text : "");
        pthread_mutex_unlock(&d->lock);
        free(text);
    }
    else if (strcmp(line, "PRINT") == 0) {
        pthread_mutex_lock(&d->lock);
        printf("[SERVER] Document '%s':\n", d->name);
        printBuffer(d->buf);
        pthread_mutex_unlock(&d->lock);
        fflush(stdout);
    }
    else if ((args = match_cmd(line, "AUTOCOMPLETE"))) handle_autocomplete_request(c, args);
    else if ((args = match_cmd(line, "AUTOCORRECT")))  handle_autocorrect_request(c, args);
    else replyf(c, "ERR unknown command\n");
}

/* ---------- connections ---------- */

/* Stop c's writer (after it sends what is already queued) and free c.
 * c must already be off the client list. */
static void finish_client(Client *c, int writer_started) {
    pthread_mutex_lock(&c->out_lock);
    c->out_closed = 1;
    pthread_cond_signal(&c->out_cond);
    pthread_mutex_unlock(&c->out_lock);
    if (writer_started) pthread_join(c->writer, NULL);
    close(c->sock);
    destroy_client(c);
}

static void *client_thread(void *arg) {
    Client *c = (Client*)arg;
    int sock = c->sock;

    int rc = pthread_create(&c->writer, NULL, writer_thread, c);
    if (rc) {
        fprintf(stderr, "[SERVER] Could not start writer thread: %s\n", strerror(rc));
        remove_client(c);
        finish_client(c, 0);
        return NULL;
    }

    /* Everyone starts in the default document. */
    const char *err = "error";
    Document *d = get_document(DEFAULT_DOC, DOC_OPEN_OR_CREATE, &err);
    if (!d) {
        replyf(c, "ERR %s\n", err);
        remove_client(c);
        finish_client(c, 1);
        return NULL;
    }
    replyf(c, "WELCOME %s\n", c->user);
    join_document(c, d);

    /* TCP is a byte stream: one recv() can hold half a command or several.
     * Accumulate bytes and only run complete '\n'-terminated lines. */
    char acc[BUFSIZE];
    size_t len = 0;
    int skipping = 0;   /* discarding the rest of an over-long line */
    ssize_t n;

    while ((n = recv(sock, acc + len, sizeof(acc) - 1 - len, 0)) > 0) {
        len += (size_t)n;
        size_t start = 0;
        char *nl;
        while ((nl = memchr(acc + start, '\n', len - start)) != NULL) {
            *nl = '\0';
            size_t cmd_len = (size_t)(nl - (acc + start));
            if (skipping) skipping = 0;
            else handle_command(c, acc + start);
            password_wipe(acc + start, cmd_len);      /* it may have held a password */
            start = (size_t)(nl - acc) + 1;
        }
        memmove(acc, acc + start, len - start);
        len -= start;

        if (len == sizeof(acc) - 1) {   /* buffer full and still no newline */
            if (!skipping) replyf(c, "ERR line too long (max %d bytes)\n", BUFSIZE - 2);
            skipping = 1;
            len = 0;
        }
    }

    pthread_mutex_lock(&clients_mutex);
    int replaced = c->replaced;         /* then the room has been told already */
    pthread_mutex_unlock(&clients_mutex);
    if (!replaced) broadcast_docf(c->doc, c, "LEAVE %s\n", c->user);
    remove_client(c);
    finish_client(c, 1);
    return NULL;
}

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void usage(const char *prog) {
    fprintf(stderr, "Usage: %s [-w words.txt] [-d collabwrite.db]\n"
                    "       %s [-d collabwrite.db] -r <user>   remove a forgotten password and exit\n",
            prog, prog);
    exit(2);
}

int main(int argc, char **argv) {
    int opt;
    const char *reset_user = NULL;
    while ((opt = getopt(argc, argv, "w:d:r:h")) != -1) {
        switch (opt) {
            case 'w': g_dict_path = optarg; break;
            case 'd': g_db_path = optarg; break;
            case 'r': reset_user = optarg; break;
            default:  usage(argv[0]);
        }
    }
    if (optind != argc) usage(argv[0]);

    /* Writing to a client that has disconnected raises SIGPIPE, which would
     * kill the whole server. Ignore it and handle the send() error instead. */
    signal(SIGPIPE, SIG_IGN);

    /* Ctrl+C / kill: stop accepting and shut down cleanly.
     * No SA_RESTART, so accept() returns EINTR and the loop can exit. */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (storage_open(g_db_path) < 0) {
        fprintf(stderr, "[SERVER] Could not open database %s\n", g_db_path);
        return 1;
    }
    if (reset_user) {
        int rc = storage_remove_password(reset_user);
        storage_close();
        if (rc > 0) printf("Removed the password of '%s'.\n", reset_user);
        else if (rc == 0) fprintf(stderr, "'%s' has no password.\n", reset_user);
        return rc > 0 ? 0 : 1;
    }
    printf("[SERVER] Using database %s\n", g_db_path);

    const char *err = "error";
    if (!get_document(DEFAULT_DOC, DOC_OPEN_OR_CREATE, &err)) {
        fprintf(stderr, "[SERVER] Could not load document '%s': %s\n", DEFAULT_DOC, err);
        return 1;
    }

    trie_init();
    load_dictionary(g_dict_path);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); exit(1); }

    int one = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) { perror("bind"); exit(1); }
    if (listen(server_fd, 16) < 0) { perror("listen"); exit(1); }

    printf("[SERVER] Listening on port %d (Ctrl+C to stop)\n", PORT);
    fflush(stdout);

    /* Worker threads block SIGINT/SIGTERM so only the main thread handles them. */
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);

    while (g_running) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int csock = accept(server_fd, (struct sockaddr*)&caddr, &clen);
        if (csock < 0) {
            if (errno != EINTR) perror("accept");
            continue;
        }
        char peer[64];
        snprintf(peer, sizeof(peer), "%s:%d", inet_ntoa(caddr.sin_addr), ntohs(caddr.sin_port));

        Client *c = add_client(csock, peer);
        if (!c) {
            const char *full = "ERR server full\n";
            send_all(csock, full, strlen(full));
            close(csock);
            continue;
        }
        printf("[SERVER] Client connected: %s\n", peer);
        fflush(stdout);

        pthread_t tid;
        pthread_sigmask(SIG_BLOCK, &block, &old);
        int rc = pthread_create(&tid, NULL, client_thread, c);
        pthread_sigmask(SIG_SETMASK, &old, NULL);
        if (rc) {
            fprintf(stderr, "[SERVER] Could not start client thread: %s\n", strerror(rc));
            remove_client(c);
            finish_client(c, 0);
            continue;
        }
        pthread_detach(tid);
    }

    printf("\n[SERVER] Shutting down.\n");
    close(server_fd);

    /* Wake every client thread so their connections close. */
    pthread_mutex_lock(&clients_mutex);
    for (Client *c = clients; c; c = c->next) shutdown(c->sock, SHUT_RDWR);
    pthread_mutex_unlock(&clients_mutex);

    /* Every edit was committed as it happened; closing just checkpoints the
     * write-ahead log. A client thread still mid-command gets a storage error.
     * Documents are not freed because detached threads may still be finishing;
     * the OS reclaims them on exit. */
    storage_close();
    return 0;
}
