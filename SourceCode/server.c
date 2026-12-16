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
#include "version.h"
#include "network.h"
#include "editoperation.h"
#include "trie_suggest.h"

#ifndef DICT_FILE
#define DICT_FILE "words.txt"
#endif

/*
 * Locking rules
 *   buf_mutex     : the document, undo/redo history and version tree.
 *                   Edits are broadcast while it is held, so every client
 *                   receives edits in the same order the server applied them.
 *   clients_mutex : the client list. May be taken while holding buf_mutex,
 *                   never the other way round.
 *   dict_mutex    : the trie and the dictionary file. Never nested with the others.
 */
static TextBuffer *g_buffer;
static VersionTree g_vtree;
static const char *g_dict_path = DICT_FILE;
static volatile sig_atomic_t g_running = 1;

Client *clients = NULL;
static int client_count = 0;
pthread_mutex_t clients_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t buf_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t dict_mutex = PTHREAD_MUTEX_INITIALIZER;

/* ---------- client list ---------- */

int add_client(int sock) {
    pthread_mutex_lock(&clients_mutex);
    if (client_count >= MAX_CLIENTS) {
        pthread_mutex_unlock(&clients_mutex);
        return -1;
    }
    Client *c = (Client*)malloc(sizeof(Client));
    if (!c) {
        pthread_mutex_unlock(&clients_mutex);
        return -1;
    }
    c->sock = sock;
    c->next = clients;
    clients = c;
    client_count++;
    pthread_mutex_unlock(&clients_mutex);
    return 0;
}

void remove_client(int sock) {
    pthread_mutex_lock(&clients_mutex);
    Client **pc = &clients;
    while (*pc) {
        if ((*pc)->sock == sock) {
            Client *tmp = *pc;
            *pc = tmp->next;
            free(tmp);
            client_count--;
            break;
        }
        pc = &(*pc)->next;
    }
    pthread_mutex_unlock(&clients_mutex);
}

void broadcast(const char *msg) {
    size_t len = strlen(msg);
    pthread_mutex_lock(&clients_mutex);
    for (Client *c = clients; c; c = c->next) {
        /* A failed send means that client went away; its own thread cleans it up. */
        send_all(c->sock, msg, len);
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

static void broadcastf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = vformat(fmt, ap);
    va_end(ap);
    if (msg) {
        broadcast(msg);
        free(msg);
    }
}

static void replyf(int sock, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = vformat(fmt, ap);
    va_end(ap);
    if (msg) {
        send_all(sock, msg, strlen(msg));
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

static void send_suggestions(int sock, const char *tag, Suggestion **s, int n) {
    size_t len = strlen(tag) + 3;
    for (int i = 0; i < n; i++) len += strlen(s[i]->word) + 1;
    char *reply = (char*)malloc(len);
    if (!reply) return;
    size_t used = (size_t)snprintf(reply, len, "%s ", tag);
    for (int i = 0; i < n; i++)
        used += (size_t)snprintf(reply + used, len - used, "%s%s", s[i]->word, i < n - 1 ? "," : "");
    snprintf(reply + used, len - used, "\n");
    send_all(sock, reply, strlen(reply));
    free(reply);
}

void handle_autocomplete_request(int client_sock, const char *prefix) {
    int n = 0;
    pthread_mutex_lock(&dict_mutex);
    Suggestion **s = get_autocomplete(prefix, 5, &n);
    pthread_mutex_unlock(&dict_mutex);
    send_suggestions(client_sock, "SUGGEST", s, n);
    free_suggestions_array(s, n);
}

void handle_autocorrect_request(int client_sock, const char *word) {
    int n = 0;
    pthread_mutex_lock(&dict_mutex);
    Suggestion **s = get_autocorrect(word, 2, 3, &n);
    pthread_mutex_unlock(&dict_mutex);
    send_suggestions(client_sock, "CORRECT", s, n);
    free_suggestions_array(s, n);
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

/* Parse a non-negative line number at *p and advance *p past it (and any spaces). */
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

/* Tell every client what an undo/redo actually changed, in the same
 * APPLY INS/DEL/UPD format used for normal edits. */
static void broadcast_history_change(const EditOperation *op, int is_undo) {
    switch (op->type) {
        case INSERT_OP:
            if (is_undo) broadcastf("APPLY DEL %d\n", op->position);
            else         broadcastf("APPLY INS %d %s\n", op->position, op->newText);
            break;
        case DELETE_OP:
            if (is_undo) broadcastf("APPLY INS %d %s\n", op->position, op->oldText);
            else         broadcastf("APPLY DEL %d\n", op->position);
            break;
        case UPDATE_OP:
            broadcastf("APPLY UPD %d %s\n", op->position, is_undo ? op->oldText : op->newText);
            break;
    }
}

static void handle_command(char *line, int sock) {
    size_t L = strlen(line);
    if (L && line[L - 1] == '\r') line[--L] = '\0';  /* tolerate CRLF (telnet, nc -C) */
    if (L == 0) return;

    char *args;
    int pos;

    if ((args = match_cmd(line, "INS"))) {
        if (parse_pos(&args, &pos) < 0) { replyf(sock, "ERR usage: INS <pos> <text>\n"); return; }
        pthread_mutex_lock(&buf_mutex);
        if (!valid_position(g_buffer, pos)) {
            pthread_mutex_unlock(&buf_mutex);
            replyf(sock, "ERR invalid position %d\n", pos);
            return;
        }
        insertLine(g_buffer, pos, args);
        broadcastf("APPLY INS %d %s\n", pos, args);
        pthread_mutex_unlock(&buf_mutex);
        learn_words(args);
    }
    else if ((args = match_cmd(line, "DEL"))) {
        if (parse_pos(&args, &pos) < 0) { replyf(sock, "ERR usage: DEL <pos>\n"); return; }
        pthread_mutex_lock(&buf_mutex);
        if (pos >= g_buffer->line_count) {
            pthread_mutex_unlock(&buf_mutex);
            replyf(sock, "ERR invalid position %d\n", pos);
            return;
        }
        deleteLine(g_buffer, pos);
        broadcastf("APPLY DEL %d\n", pos);
        pthread_mutex_unlock(&buf_mutex);
    }
    else if ((args = match_cmd(line, "UPD"))) {
        if (parse_pos(&args, &pos) < 0) { replyf(sock, "ERR usage: UPD <pos> <text>\n"); return; }
        pthread_mutex_lock(&buf_mutex);
        if (pos >= g_buffer->line_count) {
            pthread_mutex_unlock(&buf_mutex);
            replyf(sock, "ERR invalid position %d\n", pos);
            return;
        }
        updateLine(g_buffer, pos, args);
        broadcastf("APPLY UPD %d %s\n", pos, args);
        pthread_mutex_unlock(&buf_mutex);
        learn_words(args);
    }
    else if (strcmp(line, "UNDO") == 0 || strcmp(line, "REDO") == 0) {
        int is_undo = (line[0] == 'U');
        pthread_mutex_lock(&buf_mutex);
        const EditOperation *op = is_undo ? undo(g_buffer) : redo(g_buffer);
        if (op) broadcast_history_change(op, is_undo);
        pthread_mutex_unlock(&buf_mutex);
        if (!op) replyf(sock, "ERR nothing to %s\n", is_undo ? "undo" : "redo");
    }
    else if (strcmp(line, "SNAP") == 0) {
        pthread_mutex_lock(&buf_mutex);
        VersionNode *v = vtree_snapshot(&g_vtree, g_buffer);
        if (v) broadcastf("SNAPSHOT v%d\n", v->id);
        pthread_mutex_unlock(&buf_mutex);
        if (!v) replyf(sock, "ERR snapshot failed\n");
    }
    else if (strcmp(line, "GET") == 0) {
        pthread_mutex_lock(&buf_mutex);
        char *doc = buffer_to_string(g_buffer);
        int count = g_buffer->line_count;
        pthread_mutex_unlock(&buf_mutex);
        replyf(sock, "DOC %d\n", count);
        if (doc) send_all(sock, doc, strlen(doc));
        free(doc);
    }
    else if (strcmp(line, "PRINT") == 0) {
        pthread_mutex_lock(&buf_mutex);
        printBuffer(g_buffer);
        pthread_mutex_unlock(&buf_mutex);
        fflush(stdout);
    }
    else if ((args = match_cmd(line, "AUTOCOMPLETE"))) {
        handle_autocomplete_request(sock, args);
    }
    else if ((args = match_cmd(line, "AUTOCORRECT"))) {
        handle_autocorrect_request(sock, args);
    }
    else {
        replyf(sock, "ERR unknown command\n");
    }
}

/* ---------- connections ---------- */

static void *client_thread(void *arg) {
    int sock = *(int*)arg;
    free(arg);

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
            if (skipping) skipping = 0;
            else handle_command(acc + start, sock);
            start = (size_t)(nl - acc) + 1;
        }
        memmove(acc, acc + start, len - start);
        len -= start;

        if (len == sizeof(acc) - 1) {   /* buffer full and still no newline */
            if (!skipping) replyf(sock, "ERR line too long (max %d bytes)\n", BUFSIZE - 2);
            skipping = 1;
            len = 0;
        }
    }

    remove_client(sock);
    close(sock);
    return NULL;
}

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

int main(int argc, char **argv) {
    if (argc >= 2) g_dict_path = argv[1];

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

    g_buffer = createBuffer();
    vtree_init(&g_vtree);
    trie_init();
    load_dictionary(g_dict_path);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); exit(1); }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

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
        if (add_client(csock) < 0) {
            replyf(csock, "ERR server full\n");
            close(csock);
            continue;
        }
        printf("[SERVER] Client connected: %s:%d\n", inet_ntoa(caddr.sin_addr), ntohs(caddr.sin_port));
        fflush(stdout);

        int *p = malloc(sizeof(int));
        pthread_t tid;
        pthread_sigmask(SIG_BLOCK, &block, &old);
        int err = p ? (*p = csock, pthread_create(&tid, NULL, client_thread, p)) : ENOMEM;
        pthread_sigmask(SIG_SETMASK, &old, NULL);
        if (err) {
            fprintf(stderr, "[SERVER] Could not start client thread: %s\n", strerror(err));
            free(p);
            remove_client(csock);
            close(csock);
            continue;
        }
        pthread_detach(tid);
    }

    printf("\n[SERVER] Shutting down.\n");
    close(server_fd);

    /* Wake every client thread so their connections close. New words were already
     * appended to the dictionary as they arrived, so nothing else needs saving.
     * The buffer is not freed here because detached client threads may still be
     * finishing; the OS reclaims it on exit. */
    pthread_mutex_lock(&clients_mutex);
    for (Client *c = clients; c; c = c->next) shutdown(c->sock, SHUT_RDWR);
    pthread_mutex_unlock(&clients_mutex);

    return 0;
}
