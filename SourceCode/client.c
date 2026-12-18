#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <ctype.h>

#include "network.h"
#include "trie_suggest.h"

#ifndef DICT_FILE
#define DICT_FILE "words.txt"
#endif

#define USER_NAME_LEN 64

static int sockfd;
static int use_local_suggestions = 1;

/* Commands the server understands. Anything else is not sent. */
static const char *SERVER_COMMANDS[] = {
    "INS", "DEL", "UPD", "CINS", "CDEL", "SPLIT", "JOIN", "UNDO", "REDO", "SNAP", "GET", "PRINT",
    "NEW", "OPEN", "LIST", "HISTORY", "LOGIN", "WHO", "CURSOR", "BLAME",
    "VERSIONS", "DIFF", "RESTORE",
    "AUTOCOMPLETE", "AUTOCORRECT", NULL
};

/* Length of the first word of line. */
static size_t first_word_len(const char *line) {
    size_t n = 0;
    while (line[n] && !isspace((unsigned char)line[n])) n++;
    return n;
}

static int is_word(const char *line, const char *word) {
    size_t n = first_word_len(line);
    return n == strlen(word) && strncmp(line, word, n) == 0;
}

static int is_server_command(const char *line) {
    /* "@<rev> INS|DEL|UPD|CINS|CDEL|SPLIT|JOIN ...": an edit based on an older revision. */
    if (line[0] == '@') {
        const char *rest = line + first_word_len(line);
        while (isspace((unsigned char)*rest)) rest++;
        return is_word(rest, "INS") || is_word(rest, "DEL") || is_word(rest, "UPD") ||
               is_word(rest, "CINS") || is_word(rest, "CDEL") ||
               is_word(rest, "SPLIT") || is_word(rest, "JOIN");
    }
    for (int i = 0; SERVER_COMMANDS[i]; i++)
        if (is_word(line, SERVER_COMMANDS[i])) return 1;
    return 0;
}

static void *recv_thread(void *arg) {
    (void)arg;
    char buf[BUFSIZE];
    ssize_t n;
    while ((n = recv(sockfd, buf, sizeof(buf) - 1, 0)) > 0) {
        buf[n] = '\0';
        printf("\n[SERVER] %s", buf);
        fflush(stdout);
    }
    printf("\nDisconnected from server.\n");
    exit(0);
    return NULL;
}

/* Show completions for the last word of input. */
static void try_autocomplete(const char *input) {
    if (!use_local_suggestions) return;

    const char *last = input + strlen(input);
    while (last > input && !isspace((unsigned char)last[-1])) last--;

    char prefix[128];
    strncpy(prefix, last, sizeof(prefix) - 1);
    prefix[sizeof(prefix) - 1] = 0;
    if (strlen(prefix) < 2) return;

    int n = 0;
    Suggestion **s = get_autocomplete(prefix, 5, &n);
    if (n > 0) {
        printf("Suggestions for '%s': ", prefix);
        for (int k = 0; k < n; k++) printf("%s ", s[k]->word);
        printf("\n");
    }
    free_suggestions_array(s, n);
}

static void local_autocorrect(const char *line) {
    const char *arg = line + first_word_len(line);
    while (isspace((unsigned char)*arg)) arg++;
    if (!*arg) {
        printf("Usage: COR <word>\n");
        return;
    }
    int count = 0;
    Suggestion **arr = get_autocorrect(arg, 2, 5, &count);
    printf("Autocorrect suggestions for '%s':\n", arg);
    if (count == 0) printf("  (none)\n");
    for (int i = 0; i < count; ++i)
        printf("  %s (dist=%d, freq=%d)\n", arr[i]->word, arr[i]->dist, arr[i]->freq);
    free_suggestions_array(arr, count);
}

static void load_local_dictionary(const char *path) {
    trie_init();
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "Could not open dictionary %s; local suggestions disabled.\n", path);
        use_local_suggestions = 0;
        return;
    }
    char buf[512];
    while (fgets(buf, sizeof(buf), f)) {
        buf[strcspn(buf, "\r\n")] = 0;
        trie_insert(buf, 1);
    }
    fclose(f);
}

int main(int argc, char **argv) {
    const char *server_ip = (argc >= 2) ? argv[1] : "127.0.0.1";
    const char *user_name = (argc >= 3) ? argv[2] : NULL;

    signal(SIGPIPE, SIG_IGN);   /* a dropped connection shouldn't kill the client */

    sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_in serv;
    memset(&serv, 0, sizeof(serv));
    serv.sin_family = AF_INET;
    serv.sin_port = htons(PORT);
    if (inet_pton(AF_INET, server_ip, &serv.sin_addr) != 1) {
        fprintf(stderr, "Invalid server address: %s\n", server_ip);
        return 1;
    }

    if (connect(sockfd, (struct sockaddr *)&serv, sizeof(serv)) < 0) {
        perror("connect");
        return 1;
    }

    load_local_dictionary(DICT_FILE);

    printf("Connected to server %s:%d\n", server_ip, PORT);
    printf("\nCommands:\n");
    printf("  INS <pos> <text>      insert line at pos (0-based)\n");
    printf("  DEL <pos>             delete line at pos\n");
    printf("  UPD <pos> <text>      replace line at pos\n");
    printf("  CINS <pos> <col> <text>  insert text into line pos at column col\n");
    printf("  CDEL <pos> <col>      delete the character at column col of line pos\n");
    printf("  SPLIT <pos> <col>     break line pos at column col (like Enter)\n");
    printf("  JOIN <pos>            append line pos+1 to line pos\n");
    printf("  @<rev> <edit>         edit with positions as they were at revision rev; the\n");
    printf("                        server adjusts them for changes made since\n");
    printf("  UNDO / REDO / GET / PRINT\n");
    printf("  NEW <name>            create a document and switch to it\n");
    printf("  OPEN <name>           switch to an existing document\n");
    printf("  LIST                  list all documents\n");
    printf("  HISTORY [n]           last n changes to this document (default 10)\n");
    printf("  LOGIN <name>          choose your user name\n");
    printf("  WHO                   who is in this document and which line they are on\n");
    printf("  CURSOR <line>         tell others which line you are on\n");
    printf("  BLAME                 who last changed each line, and when\n");
    printf("  SNAP [label]          save the current text as a version\n");
    printf("  VERSIONS              show the version tree\n");
    printf("  DIFF <v> [v2]         changes from version v to v2 (or to the current text)\n");
    printf("  RESTORE <v>           go back to version v (current text is saved first)\n");
    printf("  AUTOCOMPLETE <prefix> / AUTOCORRECT <word>   (ask the server)\n");
    printf("  COR <word>            autocorrect using the local dictionary\n");
    printf("  QUIT\n");
    printf("Anything else is not sent: it shows completions for its last word.\n\n");

    pthread_t tid;
    pthread_create(&tid, NULL, recv_thread, NULL);

    if (user_name) {
        char login[USER_NAME_LEN + 16];
        int n = snprintf(login, sizeof(login), "LOGIN %s\n", user_name);
        if (n > 0 && (size_t)n < sizeof(login)) send_all(sockfd, login, (size_t)n);
        else fprintf(stderr, "User name too long; staying a guest.\n");
    }

    char line[BUFSIZE];
    while (1) {
        printf(">> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '\0') continue;

        if (is_word(line, "QUIT")) break;

        if (is_word(line, "COR")) {
            local_autocorrect(line);
            continue;
        }

        if (!is_server_command(line)) {
            try_autocomplete(line);
            continue;
        }

        size_t len = strlen(line);
        line[len] = '\n';  /* send command and newline in one write */
        if (send_all(sockfd, line, len + 1) < 0) {
            perror("send");
            break;
        }
    }

    close(sockfd);
    return 0;
}
