#ifndef SERVER_H
#define SERVER_H

#include "network.h"
#include <pthread.h>

#include "text_buffer.h"
#include "trie_suggest.h"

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
#define DEFAULT_DOC "default"

/* An open document: its in-memory copy plus everything that belongs to it. */
typedef struct Document {
    int id;                         /* row id in the documents table */
    char name[DOC_NAME_MAX + 1];
    TextBuffer *buf;
    long rev;                       /* revision number, +1 per change */
    long load_rev;                  /* rev when loaded; changes before it are not in recent */
    OpRecord *recent;               /* the change that made revision r is at recent[r % OT_WINDOW] */
    pthread_mutex_t lock;           /* guards buf, rev and recent */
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
    int sock;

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
    int cursor;                     /* line this client is on in its document */
    char session[SESSION_MAX + 1];  /* set by SESSION; "" if none */
    int wrong_passwords;            /* since the last right one */
    int replaced;                   /* the same session has connected again: this connection
                                       may not edit any more. Set holding both doc->lock and
                                       clients_mutex, so either one is enough to read it. */
    struct Client *next;
} Client;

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

void handle_autocomplete_request(Client *c, const char *prefix);
void handle_autocorrect_request(Client *c, const char *word);

void load_dictionary(const char *filename);

#endif
