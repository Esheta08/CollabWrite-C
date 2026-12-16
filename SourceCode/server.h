#ifndef SERVER_H
#define SERVER_H

#include "network.h"
#include <pthread.h>

#include "text_buffer.h"
#include "version.h"
#include "trie_suggest.h"

#define DOC_NAME_MAX 64
#define DEFAULT_DOC "default"

/* An open document: its in-memory copy plus everything that belongs to it. */
typedef struct Document {
    int id;                         /* row id in the documents table */
    char name[DOC_NAME_MAX + 1];
    TextBuffer *buf;
    VersionTree vtree;              /* snapshots (in memory only for now) */
    long rev;                       /* revision number, +1 per change */
    pthread_mutex_t lock;           /* guards buf, vtree and rev */
    struct Document *next;
} Document;

typedef struct Client {
    int sock;
    char addr[64];                  /* "ip:port", recorded as the author of edits */
    Document *doc;                  /* document this client has open (its "room") */
    struct Client *next;
} Client;

extern Client *clients;
extern pthread_mutex_t clients_mutex;

/* Returns the new client, or NULL if the server already has MAX_CLIENTS clients. */
Client *add_client(int sock, const char *addr);
void remove_client(Client *c);

/* Send msg to every client that has document d open. */
void broadcast_doc(Document *d, const char *msg);

void handle_autocomplete_request(int client_sock, const char *prefix);
void handle_autocorrect_request(int client_sock, const char *word);

void load_dictionary(const char *filename);

#endif
