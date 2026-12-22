#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <ctype.h>
#include <termios.h>
#include <time.h>

#include "network.h"
#include "tls.h"
#include "trie_suggest.h"

#ifndef DICT_FILE
#define DICT_FILE "words.txt"
#endif

#define USER_NAME_LEN 64
#define PASSWORD_LEN 160

static int sockfd;
static Conn cn;                 /* sockfd, encrypted unless -P */
static int use_local_suggestions = 1;

/* Commands the server understands. Anything else is not sent. */
static const char *SERVER_COMMANDS[] = {
    "INS", "DEL", "UPD", "CINS", "CDEL", "SPLIT", "JOIN", "UNDO", "REDO", "SNAP", "GET", "PRINT",
    "NEW", "OPEN", "LIST", "HISTORY", "LOGIN", "REGISTER", "PASSWD", "CLAIM", "SHARE", "SHARES", "GIVE", "RENAME", "DELETE", "WHO", "CURSOR", "BLAME",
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

/* The answer to the last LOGIN, for the main thread to wait for. */
static pthread_mutex_t login_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t login_cond = PTHREAD_COND_INITIALIZER;
static enum { LOGIN_WAITING, LOGIN_DONE, LOGIN_NEEDS_PASSWORD } login_state = LOGIN_DONE;
static char login_as[USER_NAME_LEN];

static void login_answer(const char *line) {
    char name[USER_NAME_LEN];
    int state = LOGIN_WAITING;
    if (strncmp(line, "ERR password needed", 19) == 0) state = LOGIN_NEEDS_PASSWORD;
    else if (strncmp(line, "ERR ", 4) == 0) state = LOGIN_DONE;
    pthread_mutex_lock(&login_mutex);
    /* (The greeting is a WELCOME too, with a guest name.) */
    if (sscanf(line, "WELCOME %63s", name) == 1 && strcmp(name, login_as) == 0) state = LOGIN_DONE;
    if (state != LOGIN_WAITING && login_state == LOGIN_WAITING) {
        login_state = state;
        pthread_cond_signal(&login_cond);
    }
    pthread_mutex_unlock(&login_mutex);
}

/* Read a line without showing it. Returns 0, or -1 if there is nothing. */
static int read_hidden(const char *prompt, char *out, size_t size) {
    struct termios old, hidden;
    if (tcgetattr(STDIN_FILENO, &old) < 0) return -1;
    hidden = old;
    hidden.c_lflag &= ~(tcflag_t)ECHO;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden);
    printf("%s", prompt);
    fflush(stdout);
    char *ok = fgets(out, (int)size, stdin);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
    printf("\n");
    if (!ok) return -1;
    out[strcspn(out, "\r\n")] = '\0';
    return out[0] ? 0 : -1;
}

/* Send "LOGIN <name>"; if that name has a password, ask for it. */
static void login(const char *name) {
    char msg[USER_NAME_LEN + PASSWORD_LEN + 16], pw[PASSWORD_LEN], prompt[USER_NAME_LEN + 32];
    pthread_mutex_lock(&login_mutex);
    snprintf(login_as, sizeof(login_as), "%s", name);
    login_state = LOGIN_WAITING;
    pthread_mutex_unlock(&login_mutex);
    int n = snprintf(msg, sizeof(msg), "LOGIN %s\n", name);
    conn_send_all(&cn, msg, (size_t)n);

    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 5;
    pthread_mutex_lock(&login_mutex);
    while (login_state == LOGIN_WAITING && pthread_cond_timedwait(&login_cond, &login_mutex, &until) == 0) ;
    int needs = login_state == LOGIN_NEEDS_PASSWORD;
    login_state = LOGIN_DONE;
    pthread_mutex_unlock(&login_mutex);
    if (!needs || !isatty(STDIN_FILENO)) return;

    snprintf(prompt, sizeof(prompt), "Password for %s: ", name);
    if (read_hidden(prompt, pw, sizeof(pw)) < 0) return;
    n = snprintf(msg, sizeof(msg), "LOGIN %s %s\n", name, pw);
    conn_send_all(&cn, msg, (size_t)n);
    memset(msg, 0, sizeof(msg));
    memset(pw, 0, sizeof(pw));
}

/* REGISTER and PASSWD typed without a password at a terminal: ask for it. */
static void set_password(int change) {
    char old[PASSWORD_LEN] = "", pw[PASSWORD_LEN], again[PASSWORD_LEN], msg[2 * PASSWORD_LEN + 16];
    if (change && read_hidden("Current password: ", old, sizeof(old)) < 0) return;
    if (read_hidden("New password (at least 8 characters, no spaces): ", pw, sizeof(pw)) < 0 ||
        read_hidden("New password again: ", again, sizeof(again)) < 0) return;
    if (strcmp(pw, again) != 0) {
        printf("Not changed: the two passwords differ.\n");
        return;
    }
    int n = change ? snprintf(msg, sizeof(msg), "PASSWD %s %s\n", old, pw)
                   : snprintf(msg, sizeof(msg), "REGISTER %s\n", pw);
    conn_send_all(&cn, msg, (size_t)n);
    memset(msg, 0, sizeof(msg));
}

static void *recv_thread(void *arg) {
    (void)arg;
    char buf[BUFSIZE];
    char line[128];             /* the line being received, cut short if long */
    size_t len = 0;
    ssize_t n;
    while ((n = conn_recv(&cn, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = '\0';
        printf("\n[SERVER] %s", buf);
        fflush(stdout);
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] != '\n') {
                if (len < sizeof(line) - 1) line[len++] = buf[i];
                continue;
            }
            line[len] = '\0';
            login_answer(line);
            len = 0;
        }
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
    int opt, plain = 0;
    while ((opt = getopt(argc, argv, "Ph")) != -1) {
        if (opt == 'P') plain = 1;
        else {
            fprintf(stderr, "Usage: %s [-P] [server-ip] [user-name]\n"
                            "  -P  connect without encryption (to a server started with -P)\n", argv[0]);
            return 2;
        }
    }
    argc -= optind - 1;
    argv += optind - 1;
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
    conn_init(&cn);
    conn_attach(&cn, sockfd);
    if (!plain) {
        SSL_CTX *tls = tls_client_context();
        if (!tls || tls_client_handshake(&cn, tls, 10000) < 0) {
            fprintf(stderr, "Could not set up an encrypted connection (%s).\n"
                            "If the server was started with -P, start the client with -P too.\n", tls_error());
            return 1;
        }
        char fp[TLS_FINGERPRINT_LEN + 1], file[1024] = "~/.collabwrite/known_servers";
        int trust = tls_check_server(&cn, server_ip, PORT, fp, file, sizeof(file));
        if (trust == TRUST_CHANGED) {
            fprintf(stderr, "The server at %s:%d has a different key than before (now %s).\n"
                            "Someone may be pretending to be it, so the client stopped.\n"
                            "If its owner really made a new key, remove the line for %s:%d from %s and start again.\n",
                    server_ip, PORT, fp, server_ip, PORT, file);
            return 1;
        }
        if (trust == TRUST_ERROR) {
            fprintf(stderr, "The server sent no usable certificate.\n");
            return 1;
        }
        if (trust == TRUST_NEW) printf("First connection to %s: its key %s is remembered in %s\n", server_ip, fp, file);
    }

    load_local_dictionary(DICT_FILE);

    printf("Connected to server %s:%d%s\n", server_ip, PORT, plain ? " (not encrypted)" : " (encrypted)");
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
    printf("  UNDO / REDO           undo / redo your own last change\n");
    printf("  GET / PRINT\n");
    printf("  NEW <name>            create a document and switch to it\n");
    printf("  OPEN <name>           switch to an existing document\n");
    printf("  LIST                  list all documents\n");
    printf("  HISTORY [n]           last n changes to this document (default 10)\n");
    printf("  LOGIN <name>          choose your user name (asks for its password if it has one)\n");
    printf("  REGISTER              protect your user name with a password\n");
    printf("  PASSWD                change your password\n");
    printf("  SHARE <user|everyone> <none|read|edit>   who may open your document\n");
    printf("  SHARES                who may open this document\n");
    printf("  CLAIM                 become the owner of a document without one\n");
    printf("  GIVE <user>           make someone else the owner (you can still edit)\n");
    printf("  RENAME <name>         give your document a new name\n");
    printf("  DELETE <name>         delete your document (name the open one, to be sure)\n");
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
        if (strlen(user_name) < USER_NAME_LEN) login(user_name);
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

        /* At a terminal, passwords are asked for instead of shown. */
        if (isatty(STDIN_FILENO)) {
            char name[USER_NAME_LEN], extra;
            if (strcmp(line, "REGISTER") == 0 || strcmp(line, "PASSWD") == 0) {
                set_password(line[0] == 'P');
                continue;
            }
            if (sscanf(line, "LOGIN %63s %c", name, &extra) == 1) {
                login(name);
                continue;
            }
        }

        size_t len = strlen(line);
        line[len] = '\n';  /* send command and newline in one write */
        if (conn_send_all(&cn, line, len + 1) < 0) {
            perror("send");
            break;
        }
    }

    /* The receiving thread may be reading: don't free the connection under it. */
    shutdown(sockfd, SHUT_RDWR);
    return 0;
}
