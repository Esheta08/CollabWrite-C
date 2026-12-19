/* Word suggestions: the trie, and the dictionary file new words are added to. */

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server.h"

static pthread_mutex_t dict_mutex = PTHREAD_MUTEX_INITIALIZER;
static const char *dict_path;       /* set by load_dictionary, before any client connects */

void load_dictionary(const char *filename) {
    dict_path = filename;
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
void learn_words(const char *text) {
    pthread_mutex_lock(&dict_mutex);
    FILE *dict = fopen(dict_path, "a+");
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
