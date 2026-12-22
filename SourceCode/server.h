#ifndef SERVER_H
#define SERVER_H

/*
 * What the server's source files share. server.c is the program itself; the
 * others are listed below with what they offer.
 */

#include <pthread.h>

#include "network.h"
#include "tls.h"
#include "text_buffer.h"
#include "trie_suggest.h"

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
#define DOC_NAME_MAX 64
#define USER_NAME_MAX 32
#define SESSION_MAX 64
#define MAX_WRONG_PASSWORDS 5   /* then the connection is closed */

/* How many recent changes each document remembers for adjusting edits made
 * against an older revision (see ot.h). Older revisions must resync with GET. */
#define OT_WINDOW 1024

typedef struct {
    int type;                       /* INSERT_OP ... CHAR_DELETE_OP (see ot.h) */
    int pos;                        /* line */
    int col, len;                   /* CINS/CDEL: column; CINS: characters inserted */
    char user[USER_NAME_MAX + 1];
} OpRecord;

#define DEFAULT_DOC "default"     /* where every connection starts; never owned */
#define EVERYONE "everyone"       /* in SHARE; not allowed as a user name */

/* An open document: its in-memory copy plus everything that belongs to it. */
typedef struct Document {
    int id;                         /* row id in the documents table */
    char name[DOC_NAME_MAX + 1];
    char owner[USER_NAME_MAX + 1];  /* "" if nobody's */
    int everyone;                   /* what anyone may do (ACCESS_..., see storage.h) */
    TextBuffer *buf;
    long rev;                       /* revision number, +1 per change */
    long load_rev;                  /* rev when loaded; changes before it are not in recent */
    OpRecord *recent;               /* the change that made revision r is at recent[r % OT_WINDOW] */
    pthread_mutex_t lock;           /* guards owner, everyone, buf, rev and recent */
    struct Document *next;
} Document;

/* A client may fall this far behind (bytes queued behind the message being
 * sent) before the server disconnects it rather than buffer more. Memory per
 * client is bounded by this plus about two messages. */
#define MAX_CLIENT_BACKLOG (4 * 1024 * 1024)

typedef struct OutMsg {
    struct OutMsg *next;
    size_t len;
    char data[];
} OutMsg;

typedef struct Client {
    int sock;                       /* for shutdown(); I/O goes through conn */
    Conn conn;                      /* encrypted unless the server runs with -P */

    /* Outgoing messages. Every message to this client is queued here and sent
     * by its own writer thread, so no other thread ever waits on this client's
     * network connection (while holding locks, for example). */
    pthread_mutex_t out_lock;
    pthread_cond_t out_cond;
    OutMsg *out_head, *out_tail;
    size_t out_bytes;               /* queued and not yet being sent */
    int out_closed;                 /* no more messages accepted; writer finishes */
    pthread_t writer;

    char addr[64];                  /* "ip:port", for server logs */
    char user[USER_NAME_MAX + 1];   /* display name, unique among connected clients;
                                       recorded as the author of this client's edits */
    Document *doc;                  /* document this client has open (its "room") */
    int verified;                   /* this name has a password, and they gave it */
    int access;                     /* what they may do with doc; changed holding both
                                       doc->lock and clients_mutex (see access.c) */
    int cursor;                     /* line this client is on in its document */
    char session[SESSION_MAX + 1];  /* set by SESSION; "" if none */
    int wrong_passwords;            /* since the last right one */
    int replaced;                   /* the same session has connected again: this connection
                                       may not edit any more. Set holding both doc->lock and
                                       clients_mutex, so either one is enough to read it. */
    struct Client *next;
} Client;

/* Encryption for every connection, or NULL with -P (server.c). */
extern SSL_CTX *g_tls;

/* ---------- clients.c: the client list and sending ---------- */

extern Client *clients;
extern pthread_mutex_t clients_mutex;

/* Returns the new client (named guestN), or NULL if the server already has
 * MAX_CLIENTS clients. */
Client *add_client(int sock, const char *addr);
/* Take c off the client list. No other thread can reach it afterwards. */
void remove_client(Client *c);

/* Queue a message for c. Never blocks. If c is more than MAX_CLIENT_BACKLOG
 * bytes behind, it is disconnected instead. */
void client_send(Client *c, const char *msg, size_t len);

/* Send msg to every client that has document d open, except `except` (may be NULL). */
void broadcast_doc(Document *d, const char *msg, Client *except);

/* Is another client using this name? Caller holds clients_mutex. */
int name_in_use(const char *name, const Client *except);

/* The same, printf-style. */
void broadcast_docf(Document *d, Client *except, const char *fmt, ...);
void replyf(Client *c, const char *fmt, ...);

/* The thread that sends c's queued messages. */
void *writer_thread(void *arg);
/* Stop c's writer, close the connection and free c (after remove_client). */
void finish_client(Client *c, int writer_started);

/* ---------- dictionary.c: word suggestions ---------- */

/* Also remembers the file, to add new words to it. */
void load_dictionary(const char *filename);
void learn_words(const char *text);
void handle_autocomplete_request(Client *c, const char *prefix);
void handle_autocorrect_request(Client *c, const char *word);

/* ---------- documents.c: open documents ---------- */

enum { DOC_OPEN, DOC_CREATE, DOC_OPEN_OR_CREATE };

int valid_name(const char *name, size_t max);
/* owner: whose it is if it has to be created; NULL for nobody's. */
Document *get_document(const char *name, int mode, const char *owner, const char **err);
/* Replies ERR and changes nothing if c may not read d. */
void join_document(Client *c, Document *d);
void open_command(Client *c, const char *name, int mode);

/* ---------- access.c: who may read and change a document ---------- */

int client_access(const Client *c, const Document *d);
void refresh_access(Document *d);
int may(const Client *c, int level);
int require_access(Client *c, int level);
void claim_command(Client *c);
void share_command(Client *c, const char *args);

/* ---------- edits.c: changing a document ---------- */

void edit_command(Client *c, int type, char *args, const char *usage, long base_rev);
void undo_redo_command(Client *c, int is_undo);
/* Tell the room about a change as it was stored. Caller holds d->lock. */
void announce(Document *d, Client *by, long rev, int type, int pos,
              const char *old_text, const char *new_text);

/* ---------- users.c: names, passwords, sessions, cursors ---------- */

void login_command(Client *c, char *args);
void register_command(Client *c, const char *password);
void passwd_command(Client *c, char *args);
void session_command(Client *c, const char *id);
void resume_command(Client *c);
void who_command(Client *c);
void cursor_command(Client *c, char *args);

/* ---------- versions.c: saved versions ---------- */

void snapshot_command(Client *c, const char *label);
void diff_command(Client *c, char *args);
void restore_command(Client *c, char *args);

/* ---------- commands.c: reading commands ---------- */

void handle_command(Client *c, char *line);
char *match_cmd(char *line, const char *cmd);
int parse_pos(char **p, int *pos);
int parse_edit_pos(char **p, int *pos);

#endif
