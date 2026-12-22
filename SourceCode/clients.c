/* The connected clients, and sending messages to them. */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "server.h"

Client *clients = NULL;
static int client_count = 0;
static int guest_seq = 0;
pthread_mutex_t clients_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Caller holds clients_mutex. */
int name_in_use(const char *name, const Client *except) {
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
    conn_init(&c->conn);
    conn_attach(&c->conn, sock);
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
    pthread_mutex_destroy(&c->conn.lock);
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
void *writer_thread(void *arg) {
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

        int rc = conn_send_all(&c->conn, m->data, m->len);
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
        if (c->doc == d && c != except && c->access > 0) client_send(c, msg, len);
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

void broadcast_docf(Document *d, Client *except, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = vformat(fmt, ap);
    va_end(ap);
    if (msg) {
        broadcast_doc(d, msg, except);
        free(msg);
    }
}

void replyf(Client *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = vformat(fmt, ap);
    va_end(ap);
    if (msg) {
        client_send(c, msg, strlen(msg));
        free(msg);
    }
}

/* Stop c's writer (after it sends what is already queued) and free c.
 * c must already be off the client list. */
void finish_client(Client *c, int writer_started) {
    pthread_mutex_lock(&c->out_lock);
    c->out_closed = 1;
    pthread_cond_signal(&c->out_cond);
    pthread_mutex_unlock(&c->out_lock);
    if (writer_started) pthread_join(c->writer, NULL);
    conn_close(&c->conn);
    destroy_client(c);
}
