#ifndef SERVER_H
#define SERVER_H

#include "network.h"
#include <pthread.h>

#include "text_buffer.h"
#include "trie_suggest.h"

#define DOC_NAME_MAX 64
#define USER_NAME_MAX 32

/* How many recent changes each document remembers for adjusting edits made
 * against an older revision (see ot.h). Older revisions must resync with GET. */
#define OT_WINDOW 1024

typedef struct {
    int type;                       /* INSERT_OP, DELETE_OP or UPDATE_OP */
    int pos;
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

typedef struct Client {
    int sock;
    char addr[64];                  /* "ip:port", for server logs */
    char user[USER_NAME_MAX + 1];   /* display name, unique among connected clients;
                                       recorded as the author of this client's edits */
    Document *doc;                  /* document this client has open (its "room") */
    int cursor;                     /* line this client is on in its document */
    struct Client *next;
} Client;

extern Client *clients;
extern pthread_mutex_t clients_mutex;

/* Returns the new client (named guestN), or NULL if the server already has
 * MAX_CLIENTS clients. */
Client *add_client(int sock, const char *addr);
void remove_client(Client *c);

/* Send msg to every client that has document d open, except `except` (may be NULL). */
void broadcast_doc(Document *d, const char *msg, Client *except);

void handle_autocomplete_request(int client_sock, const char *prefix);
void handle_autocorrect_request(int client_sock, const char *word);

void load_dictionary(const char *filename);

#endif
