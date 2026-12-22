/*
 * CollabWrite full-screen editor (ncurses).
 *
 *   ./editor [-P] [server-ip] [user-name] [document]
 *
 * Connections are encrypted; -P connects to a server started with -P instead.
 * Keeps its own copy of the document (doc_sync.c), so typing is instant and
 * other people's changes appear as they happen. One thread: poll() waits for
 * either a key press or data from the server.
 */
#include <ctype.h>
#include <errno.h>
#include <locale.h>
#include <ncurses.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <termios.h>

#include "doc_sync.h"
#include "network.h"
#include "password.h"
#include "tls.h"

#define MAX_LINE 4000          /* longest line the editor will build */
#define MAX_USERS 64
#define GUTTER 6               /* "1234" + marker + space */
#define SILENCE_LIMIT 15       /* seconds without a word from the server (it answers our
                                  WHO every 5 s) before the connection counts as lost */
#define RETRY_MAX 10           /* longest wait between attempts to reconnect, in seconds */
#undef CTRL
#define CTRL(k) ((k) & 0x1f)

typedef struct { char name[64]; int line; } User;

static DocSync doc;
static char me[64] = "";
#define DEFAULT_DOC_NAME "default"
static char docname[80] = DEFAULT_DOC_NAME;
static const char *want_doc = NULL;    /* document named on the command line */
static enum { NO_ACCESS, CAN_READ, CAN_EDIT, IS_OWNER } access_now = CAN_EDIT;
static int open_after_login;           /* opening our document has to wait for the password */
static int just_created;
static int keep_status;                /* don't replace the message when the document loads */

/* The connection. Editing goes on in every state; see doc_sync.h for how the
 * edits made meanwhile are merged. */
static enum {
    ONLINE,
    OFFLINE,                           /* waiting until retry_at to try again */
    CONNECTING,                        /* connect() in progress */
    HANDSHAKING,                       /* setting up encryption */
    RESUMING                           /* connected; waiting for the document */
} conn = ONLINE;
static int sock = -1;
static Conn cn;                        /* sock, encrypted unless -P */
static SSL_CTX *tls;                   /* NULL with -P */
static int hs_want_write;              /* what the handshake waits for */
static const char *server_ip;
static char key_problem[4096];         /* the server's key changed: we stop */
static int conn_failed;                /* a send failed: noticed by the main loop */
static struct sockaddr_in server_addr;
static char session[33];               /* random id, so the server recognises us again */
static char login_name[64];            /* who we were when the connection was lost */
/* Our password, kept so that we can log in again after losing the connection.
 * new_password is one we sent; it becomes ours when the server accepts it. */
static char password[PASSWORD_MAX + 1], password_name[64];
static char new_password[PASSWORD_MAX + 1], new_password_name[64];
static int resume_sent;
static int retry_delay = 1;
static time_t retry_at, last_heard, attempt_started;
static int quit_warned;

static int cy, cx;                     /* cursor: line, byte column */
static int top, left;                  /* scroll position */
static int last_cursor_sent = -1;

static User users[MAX_USERS];
static int nusers;
static int users_expect = 0;           /* lines of a USERS reply still to read */

static char status_msg[512];
static char suggestions[256];          /* "word1 word2 ..." from SUGGEST */
static char suggest_prefix[128];       /* the prefix they complete */
static char asked_prefix[128];         /* last AUTOCOMPLETE sent */

/* Overlay: a box showing a multi-line reply (VERSIONS, HISTORY, ...) or help. */
static char **ov_lines;
static int ov_n, ov_expect, ov_scroll, ov_visible;
static char ov_title[256];

static int prompting;                  /* typing a server command at the bottom */
static char prompt_buf[1024];
static enum {                          /* what is being typed there */
    ASK_COMMAND,
    ASK_LOGIN,                         /* the password of ask_name */
    ASK_OLD, ASK_NEW, ASK_REPEAT       /* setting or changing our password */
} asking;
static char ask_name[64];
static int ask_wrong;                  /* the last password for it was wrong */
static char ask_old[PASSWORD_MAX + 1], ask_new[PASSWORD_MAX + 1];
static int prompt_len;

static char inbuf[1 << 16];
static size_t inlen;

/* ---------- small helpers ---------- */

static void set_status(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(status_msg, sizeof(status_msg), fmt, ap);
    va_end(ap);
}

static void send_line(const char *fmt, ...) {
    char buf[MAX_LINE + 128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof(buf) - 1) return;
    buf[n++] = '\n';
    if ((conn == ONLINE || conn == RESUMING) && conn_send_all(&cn, buf, (size_t)n) < 0) conn_failed = 1;
}

static void send_edits(void) {
    char *out = sync_take_outgoing(&doc);
    if (!out) return;
    if (conn_send_all(&cn, out, strlen(out)) < 0) conn_failed = 1;
    free(out);
}

static void send_login(const char *name, const char *pw) {
    snprintf(new_password_name, sizeof(new_password_name), "%s", name);
    snprintf(new_password, sizeof(new_password), "%s", pw);
    send_line("LOGIN %s %s", name, pw);
}

/* The server accepted the password we sent last for this name. */
static void password_accepted(const char *name) {
    if (!new_password[0] || strcmp(name, new_password_name) != 0) return;
    snprintf(password, sizeof(password), "%s", new_password);
    snprintf(password_name, sizeof(password_name), "%s", name);
    password_wipe(new_password, sizeof(new_password));
}

static void ask(int what) {
    password_wipe(prompt_buf, sizeof(prompt_buf));
    prompt_len = 0;
    prompting = 1;
    asking = what;
}

static const char *ask_label(void) {
    static char label[128];
    switch (asking) {
        case ASK_COMMAND: return "command> ";
        case ASK_LOGIN:
            snprintf(label, sizeof(label), "%sassword for %s (Esc: stay a guest): ",
                     ask_wrong ? "Wrong password. P" : "P", ask_name);
            return label;
        case ASK_OLD:     return "Current password: ";
        case ASK_NEW:     return "New password (at least 8 characters, no spaces): ";
        case ASK_REPEAT:  return "New password again: ";
    }
    return "";
}

/* For commands only the server can carry out. */
static int need_server(void) {
    if (conn == ONLINE) return 1;
    set_status("Not connected: you can keep typing, but this needs the server");
    return 0;
}

static const char *line_at(int i) {
    return (i >= 0 && i < doc.n) ? doc.lines[i] : "";
}

static void clamp_cursor(void) {
    if (cy >= doc.n) cy = doc.n > 0 ? doc.n - 1 : 0;
    if (cy < 0) cy = 0;
    int len = (int)strlen(line_at(cy));
    if (cx > len) cx = len;
    if (cx < 0) cx = 0;
}

static void ov_clear(void) {
    for (int i = 0; i < ov_n; i++) free(ov_lines[i]);
    free(ov_lines);
    ov_lines = NULL;
    ov_n = ov_expect = ov_scroll = 0;
}

static void ov_add(const char *line) {
    char **grown = realloc(ov_lines, sizeof(char *) * (size_t)(ov_n + 1));
    if (!grown) return;
    ov_lines = grown;
    ov_lines[ov_n++] = strdup(line);
}

static void ov_begin(const char *title, int expect) {
    ov_clear();
    snprintf(ov_title, sizeof(ov_title), "%s", title);
    ov_expect = expect;
    ov_visible = 1;
}

/* ---------- losing and regaining the connection ---------- */

static void tcp_connected(void);

static void make_session_id(void) {
    unsigned char r[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, r, sizeof(r)) != (ssize_t)sizeof(r)) {
        fprintf(stderr, "Cannot read /dev/urandom\n");
        exit(1);
    }
    close(fd);
    for (size_t i = 0; i < sizeof(r); i++) snprintf(session + 2 * i, 3, "%02x", r[i]);
}

static void retry_later(void) {
    conn_close(&cn);
    sock = -1;
    conn = OFFLINE;
    conn_failed = 0;
    retry_at = time(NULL) + retry_delay;
    retry_delay = retry_delay * 2 > RETRY_MAX ? RETRY_MAX : retry_delay * 2;
}

static void connection_lost(void) {
    if (conn == ONLINE) {
        snprintf(login_name, sizeof(login_name), "%s", me);
        retry_delay = 1;
        set_status("Connection lost. Keep typing: your changes will be merged when it is back.");
    }
    if (prompting && asking == ASK_LOGIN) {       /* asked again once we are back */
        snprintf(login_name, sizeof(login_name), "%s", ask_name);
        prompting = 0;
    }
    if (want_doc) {                    /* never got to our document: start afresh */
        sync_free(&doc);
        sync_init(&doc);
        sync_follow_cursor(&doc, &cy, &cx);
    }
    sync_disconnected(&doc);
    open_after_login = keep_status = 0;
    inlen = 0;
    users_expect = ov_expect = nusers = 0;
    last_cursor_sent = -1;
    suggestions[0] = asked_prefix[0] = '\0';
    retry_later();
}

/* Compare the server's key with the one remembered for it. 0 to go on;
 * -1 if it changed (key_problem says what to do). */
static int check_server_key(char *note, size_t note_size) {
    char fp[TLS_FINGERPRINT_LEN + 1], file[1024] = "~/.collabwrite/known_servers";
    note[0] = '\0';
    int t = tls_check_server(&cn, server_ip, PORT, fp, file, sizeof(file));
    if (t == TRUST_NEW)
        snprintf(note, note_size, "First connection to %s: its key %s is remembered in %s", server_ip, fp, file);
    if (t == TRUST_CHANGED)
        snprintf(key_problem, sizeof(key_problem),
                 "The server at %s:%d has a different key than before (now %s).\n"
                 "Someone may be pretending to be it, so the editor stopped.\n"
                 "If its owner really made a new key, remove the line for %s:%d from %s and start again.\n",
                 server_ip, PORT, fp, server_ip, PORT, file);
    return t == TRUST_CHANGED || t == TRUST_ERROR ? -1 : 0;
}

/* Connected (and encrypted): ask for our document again. */
static void connected(void) {
    conn = RESUMING;
    resume_sent = 0;
    last_heard = time(NULL);
    /* SESSION first: it shuts out our old connection, if the server still has
     * it, which also frees our name. RESUME follows once OPENED arrives. */
    send_line("SESSION %s", session);
    if (login_name[0] && password[0] && strcmp(login_name, password_name) == 0) send_login(login_name, password);
    else if (login_name[0]) send_line("LOGIN %s", login_name);
    send_line("OPEN %s", want_doc ? want_doc : docname);
}

static void start_connecting(void) {
    attempt_started = time(NULL);
    sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        retry_later();
        return;
    }
    conn_attach(&cn, sock);            /* non-blocking from here on */
    if (connect(sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) == 0) tcp_connected();
    else if (errno == EINPROGRESS) conn = CONNECTING;
    else retry_later();
}

/* Encryption set up a step further. */
static void continue_handshake(void) {
    int r = tls_handshake_step(&cn, &hs_want_write);
    if (r < 0) {
        retry_later();
        return;
    }
    if (r == 0) return;
    char note[1200];
    if (check_server_key(note, sizeof(note)) < 0) {
        retry_later();
        return;
    }
    if (note[0]) set_status("%s", note);
    connected();
}

static void tcp_connected(void) {
    if (!tls) {
        connected();
        return;
    }
    if (tls_client_start(&cn, tls) < 0) {
        retry_later();
        return;
    }
    conn = HANDSHAKING;
    continue_handshake();
}

static void finish_connecting(void) {
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err) retry_later();
    else tcp_connected();
}

/* Called about four times a second. */
static void check_connection(void) {
    time_t now = time(NULL);
    if (conn_failed) connection_lost();
    else if (conn == ONLINE && now - last_heard > SILENCE_LIMIT) connection_lost();
    else if (conn == OFFLINE && now >= retry_at) start_connecting();
    else if ((conn == CONNECTING || conn == HANDSHAKING) && now - attempt_started > 5) retry_later();
    else if (conn == RESUMING && now - last_heard > SILENCE_LIMIT) connection_lost();
}

/* The password prompt for logging in is open. */
static int login_pending(void) { return prompting && asking == ASK_LOGIN; }

/* We logged in, or decided not to: now open the document that had to wait. */
static void open_waiting_document(void) {
    if (!open_after_login) return;
    open_after_login = 0;
    send_line("OPEN %s", want_doc ? want_doc : docname);
}

/* Our copy of the document, with the changes the server won't take, in a new
 * file that only we can read. Returns 0, or -1. */
static int save_copy(char *path, size_t size) {
    int fd = -1;
    for (int i = 1; fd < 0 && i < 1000; i++) {
        snprintf(path, size, "%s.unsent-%d.txt", docname, i);
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0 && errno != EEXIST) return -1;
    }
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!f) return -1;
    for (int i = 0; i < doc.n; i++) fprintf(f, "%s\n", doc.lines[i]);
    int failed = ferror(f);
    return fclose(f) == 0 && !failed ? 0 : -1;
}

/* The server won't accept our unsent changes any more. */
static void discard_unsent(void) {
    char path[128];
    int saved = save_copy(path, sizeof(path)) == 0;
    if (sync_discard(&doc)) send_line("GET");
    if (saved) set_status("You can only read '%s' now. Your copy with the unsent changes is in %s", docname, path);
    else set_status("You can only read '%s' now; your unsent changes were lost", docname);
    keep_status = 1;
}

/* DELETED <name> <user>: the document we have open is gone. Whoever deleted it
 * is moved to the default document by the server; everyone else opens it here. */
static void document_deleted(const char *name, const char *by) {
    if (strcmp(name, docname) != 0) return;
    char path[128], saved[200] = "";
    if (sync_busy(&doc)) {
        if (save_copy(path, sizeof(path)) == 0) snprintf(saved, sizeof(saved), " Your unsent changes are in %s.", path);
        else snprintf(saved, sizeof(saved), " Your unsent changes were lost.");
        sync_discard(&doc);
    }
    access_now = NO_ACCESS;
    nusers = 0;
    if (strcmp(by, me) != 0) send_line("OPEN %s", DEFAULT_DOC_NAME);
    set_status("'%s' was deleted by %s.%s", name, by, saved);
    keep_status = 1;
}

/* ACCESS <none|read|edit|owner> <document>: what we may do has changed, or
 * this document has an owner (sent right after opening it). */
static void access_changed(const char *level, const char *name) {
    static const char *levels[] = { "none", "read", "edit", "owner" };
    if (strcmp(name, docname) != 0) return;
    for (int i = NO_ACCESS; i <= IS_OWNER; i++)
        if (strcmp(level, levels[i]) == 0) access_now = i;
    if (conn != ONLINE) return;        /* once the document is merged */
    if (access_now == NO_ACCESS) {
        nusers = 0;
        set_status("You no longer have access to '%s'. Ctrl+P, OPEN <name> opens another.", name);
    } else if (access_now == CAN_READ) {
        if (sync_busy(&doc)) discard_unsent();
        else set_status("You can only read '%s'", name);
    } else if (just_created) {
        set_status("'%s' is yours and private. Ctrl+P, SHARE <user> <read|edit> lets others in.", name);
    } else {
        set_status(access_now == IS_OWNER ? "'%s' is yours" : "You can edit '%s'", name);
    }
    just_created = 0;
}

/* ---------- users and cursors ---------- */

static User *find_user(const char *name) {
    for (int i = 0; i < nusers; i++)
        if (strcmp(users[i].name, name) == 0) return &users[i];
    return NULL;
}

static void set_user(const char *name, int line) {
    if (strcmp(name, me) == 0) return;
    User *u = find_user(name);
    if (!u && nusers < MAX_USERS) {
        u = &users[nusers++];
        snprintf(u->name, sizeof(u->name), "%s", name);
    }
    if (u) u->line = line;
}

static void remove_user(const char *name) {
    User *u = find_user(name);
    if (u) *u = users[--nusers];
}

/* Keep a line number on the same text when a line is inserted/deleted. */
static int shift_line(int line, int type, int pos) {
    if (type == INSERT_OP && pos <= line) return line + 1;
    if ((type == DELETE_OP || type == JOIN_OP) && pos < line) return line - 1;
    if (type == SPLIT_OP && pos < line) return line + 1;
    return line;
}

/* ---------- local editing ---------- */

/* Make sure there is a line to type into. */
static void ensure_line(void) {
    if (doc.n == 0) sync_local(&doc, INSERT_OP, 0, "");
}

static void request_suggestions(void) {
    const char *l = line_at(cy);
    int start = cx;
    while (start > 0 && isalpha((unsigned char)l[start - 1])) start--;
    int len = cx - start;
    if (len < 2 || len >= (int)sizeof(asked_prefix)) {
        suggestions[0] = suggest_prefix[0] = asked_prefix[0] = '\0';
        return;
    }
    char prefix[128];
    memcpy(prefix, l + start, (size_t)len);
    prefix[len] = '\0';
    if (strcmp(prefix, asked_prefix) != 0) {
        snprintf(asked_prefix, sizeof(asked_prefix), "%s", prefix);
        send_line("AUTOCOMPLETE %s", prefix);
    }
}

static int can_edit(void) {
    if (access_now < CAN_EDIT) {
        set_status(access_now == CAN_READ ? "You can only read this document"
                                          : "You no longer have access to this document");
        return 0;
    }
    return sync_editable(&doc);
}

static void insert_text(const char *s) {
    if (!can_edit()) return;
    ensure_line();
    size_t len = strlen(line_at(cy)), add = strlen(s);
    if (len + add > MAX_LINE) {
        set_status("Line too long");
        return;
    }
    /* A character edit: others typing on this line keep their changes too. */
    if (sync_insert_text(&doc, cy, cx, s) < 0) return;
    cx += (int)add;
    request_suggestions();
}

static void accept_suggestion(void) {
    size_t plen = strlen(suggest_prefix);
    /* Only if the word before the cursor is still that prefix. */
    if (suggestions[0] && plen > 0 && (size_t)cx >= plen &&
        strncasecmp(line_at(cy) + cx - plen, suggest_prefix, plen) == 0) {
        /* The first suggestion that adds something (the prefix itself may be a word). */
        char copy[sizeof(suggestions)];
        snprintf(copy, sizeof(copy), "%s", suggestions);
        for (char *w = strtok(copy, " "); w; w = strtok(NULL, " ")) {
            if (strlen(w) > plen) {
                insert_text(w + plen);
                suggestions[0] = '\0';
                return;
            }
        }
    }
    insert_text("    ");
}

static void key_enter(void) {
    if (!can_edit()) return;
    ensure_line();
    /* A split: others typing on this line keep their text, on its side of the break. */
    if (sync_split_line(&doc, cy, cx) < 0) return;
    cy++;
    cx = 0;
    suggestions[0] = '\0';
}

static void key_backspace(void) {
    if (!can_edit() || doc.n == 0) return;
    const char *l = line_at(cy);
    if (cx > 0) {
        if (sync_delete_char(&doc, cy, cx - 1) == 0) cx--;
        request_suggestions();
    } else if (cy > 0) {
        size_t plen = strlen(line_at(cy - 1));
        if (plen + strlen(l) > MAX_LINE) return;
        if (sync_join_lines(&doc, cy - 1) < 0) return;
        cy--;
        cx = (int)plen;
    }
}

static void key_delete(void) {
    if (!can_edit() || doc.n == 0) return;
    const char *l = line_at(cy);
    int len = (int)strlen(l);
    if (cx < len) {
        sync_delete_char(&doc, cy, cx);
    } else if (cy + 1 < doc.n) {
        if (strlen(l) + strlen(line_at(cy + 1)) > MAX_LINE) return;
        sync_join_lines(&doc, cy);
    }
}

static void key_kill_line(void) {
    if (!can_edit() || doc.n == 0) return;
    sync_local(&doc, DELETE_OP, cy, NULL);
    clamp_cursor();
}

/* ---------- messages from the server ---------- */

static void show_help(void) {
    static const char *help[] = {
        "Type to edit. Changes are shared as you type.",
        "",
        "Arrows, Home/End (or Ctrl+A/Ctrl+E), PgUp/PgDn   move",
        "Enter / Backspace / Delete     split / join lines",
        "Tab            accept the first suggestion (else 4 spaces)",
        "Ctrl+K         delete the current line",
        "Ctrl+S         save a version (SNAP)",
        "Ctrl+Z/Ctrl+Y  undo / redo your own changes (a word of typing at a time)",
        "Ctrl+W         who is here and which line they are on",
        "Ctrl+P         type any server command, e.g. VERSIONS, DIFF 1,",
        "               or REGISTER to protect your name with a password,",
        "               SHARE <user|everyone> <none|read|edit>, SHARES, CLAIM,",
        "               GIVE <user>, RENAME <name>, DELETE <this document's name>,",
        "               RESTORE 2, HISTORY 20, BLAME, OPEN notes, LIST",
        "Ctrl+G         this help",
        "Ctrl+Q         quit",
        "",
        "Letters in the margin show where other people's cursors are.",
    };
    ov_begin("Help", 0);
    for (size_t i = 0; i < sizeof(help) / sizeof(help[0]); i++) ov_add(help[i]);
}

/* Replies that carry a count of following lines: show them in the overlay. */
static int multiline_count(const char *line) {
    int n, a, d;
    char tag[16];
    if (sscanf(line, "%15s %d", tag, &n) == 2 &&
        (!strcmp(tag, "DOCS") || !strcmp(tag, "HISTORY") || !strcmp(tag, "BLAME") ||
         !strcmp(tag, "VERSIONS") || !strcmp(tag, "SHARES") || !strcmp(tag, "DOC")))
        return n;
    if (strncmp(line, "DIFF ", 5) == 0) {
        const char *plus = strstr(line, " +");
        if (plus && sscanf(plus, " +%d -%d", &a, &d) == 2) return a + d;
    }
    return -1;
}

static void handle_server_line(char *raw) {
    if (ov_expect > 0) {                       /* body of a multi-line reply */
        ov_add(raw);
        ov_expect--;
        return;
    }
    if (users_expect > 0) {                    /* body of a USERS reply */
        char name[64];
        int line;
        if (sscanf(raw, "%63s line %d", name, &line) == 2) set_user(name, line);
        users_expect--;
        return;
    }

    char line[MAX_LINE + 256];
    snprintf(line, sizeof(line), "%s", raw);
    SyncEvent ev = sync_handle_line(&doc, raw);

    switch (ev.kind) {
        case SYNC_EV_LOADED:
            clamp_cursor();
            last_cursor_sent = -1;
            if (conn == RESUMING) {
                conn = ONLINE;
                retry_delay = 1;
                send_line("WHO");
                if (access_now < CAN_EDIT && sync_busy(&doc)) {
                    discard_unsent();
                    return;
                }
            }
            if (keep_status) {
                keep_status = 0;
                return;
            }
            if (ev.dropped) {
                set_status("Document reloaded; %d unsent change(s) could not be merged", ev.dropped);
                return;
            }
            if (ev.merged) {
                set_status("Up to date with the server again%s",
                           sync_busy(&doc) ? "; sending your changes" : "");
                return;
            }
            set_status("Opened '%s' (rev %ld, %d lines)", docname, doc.rev, doc.n);
            return;
        case SYNC_EV_REMOTE:
            if (ev.type != SYNC_NOOP) {
                sync_move_cursor(&ev, &cy, &cx);
                for (int i = 0; i < nusers; i++) users[i].line = shift_line(users[i].line, ev.type, ev.pos);
                if (ev.user) set_user(ev.user, ev.type == SPLIT_OP ? ev.pos + 1 : ev.pos);
                clamp_cursor();
            }
            return;
        case SYNC_EV_DROPPED:
            set_status("Someone deleted that line first; your change to it was dropped");
            return;
        case SYNC_EV_RESYNC:
            send_line("GET");
            set_status("Out of step with the server: reloading (your unsent changes are kept)");
            return;
        case SYNC_EV_ACKED:
        case SYNC_EV_CONSUMED:
            return;
        case SYNC_EV_NONE:
            break;
    }

    char a[64], b[64], name[80];
    int n;
    int missing = strncmp(line, "ERR no such document", 20) == 0;
    int refused = strncmp(line, "ERR no access to '", 18) == 0;
    if ((missing || refused) && login_pending() && (want_doc || conn == RESUMING)) {
        open_after_login = 1;          /* not as a guest: it may be ours, or become ours */
    } else if (sscanf(line, "WELCOME %63s", a) == 1) {
        snprintf(me, sizeof(me), "%s", a);
        password_accepted(a);
        if (strcmp(a, ask_name) == 0) open_waiting_document();
    } else if (sscanf(line, "ACCESS %63s %79s", a, name) == 2) {
        access_changed(a, name);
    } else if (sscanf(line, "RENAMED %63s %79s", a, name) == 2) {
        if (strcmp(a, docname) == 0) {
            snprintf(docname, sizeof(docname), "%s", name);
            if (want_doc && strcmp(want_doc, a) == 0) want_doc = NULL;
            set_status("'%s' is now called '%s'", a, name);
        }
    } else if (sscanf(line, "DELETED %79s %63s", name, a) == 2) {
        document_deleted(name, a);
    } else if (sscanf(line, "REGISTERED %63s", a) == 1) {
        password_accepted(a);
        set_status("The name %s is now protected by your password", a);
    } else if (strcmp(line, "PASSWORD changed") == 0) {
        password_accepted(me);
        set_status("Password changed");
    } else if (sscanf(line, "ERR password needed for '%63[^']'", a) == 1) {
        snprintf(ask_name, sizeof(ask_name), "%s", a);
        ask_wrong = 0;
        ask(ASK_LOGIN);
    } else if (strcmp(line, "ERR wrong password") == 0) {
        set_status("Wrong password");
        if (new_password[0] && strcmp(new_password_name, me) != 0) {     /* we were logging in */
            snprintf(ask_name, sizeof(ask_name), "%s", new_password_name);
            ask_wrong = 1;
            ask(ASK_LOGIN);
        }
        password_wipe(new_password, sizeof(new_password));
    } else if (strcmp(line, "SESSION ok") == 0) {
        /* expected */
    } else if (conn == RESUMING && strncmp(line, "OPENED ", 7) == 0) {
        /* Our document again (or the one everybody starts in). */
        const char *ours = want_doc ? want_doc : docname;
        if (sscanf(line, "OPENED %79s", name) == 1 && strcmp(name, ours) == 0 && !resume_sent) {
            send_line("RESUME");
            resume_sent = 1;
            snprintf(docname, sizeof(docname), "%s", name);
            want_doc = NULL;
            access_now = CAN_EDIT;     /* unless ACCESS follows */
        }
    } else if (conn == RESUMING && refused) {
        conn_failed = 1;
        set_status("No access to '%s'; your copy is kept here", want_doc ? want_doc : docname);
    } else if (conn == RESUMING && !want_doc && missing) {
        conn_failed = 1;
        set_status("'%s' is no longer on the server; your copy is kept here", docname);
    } else if (sscanf(line, "OPENED %79s", docname) == 1) {
        if (want_doc && strcmp(docname, want_doc) == 0) want_doc = NULL;
        access_now = CAN_EDIT;         /* unless ACCESS follows */
        nusers = 0;
        send_line("WHO");
    } else if (sscanf(line, "JOIN %63s", a) == 1) {
        set_user(a, 0);
        set_status("%s joined", a);
    } else if (sscanf(line, "LEAVE %63s", a) == 1) {
        remove_user(a);
        set_status("%s left", a);
    } else if (sscanf(line, "RENAME %63s %63s", a, b) == 2) {
        User *u = find_user(a);
        if (u) snprintf(u->name, sizeof(u->name), "%s", b);
        set_status("%s is now %s", a, b);
    } else if (sscanf(line, "CURSOR %63s %d", a, &n) == 2) {
        set_user(a, n);
    } else if (sscanf(line, "USERS %d", &n) == 1) {
        nusers = 0;
        users_expect = n;
    } else if (strncmp(line, "SUGGEST ", 8) == 0) {
        snprintf(suggest_prefix, sizeof(suggest_prefix), "%s", asked_prefix);
        snprintf(suggestions, sizeof(suggestions), "%s", line + 8);
        for (char *p = suggestions; *p; p++) if (*p == ',') *p = ' ';
    } else if (strncmp(line, "ERR invalid line", 16) == 0) {
        /* a CURSOR we sent raced with an edit; harmless */
    } else if ((n = multiline_count(line)) >= 0) {
        ov_begin(line, n);
    } else {
        set_status("%s", line);                /* SNAPSHOT, RESTORED, CONFLICT, ERR, ... */
        if (refused && want_doc) want_doc = NULL;     /* stay where we are */
        if (missing && want_doc) {
            send_line("NEW %s", want_doc);     /* first time: create it */
            just_created = 1;
        }
    }
}

static int read_some(void);

/* Everything that has arrived, then 0; -1 if the connection is gone. */
static int read_server(void) {
    for (;;) {
        int r = read_some();
        if (r <= 0) return r;
    }
}

/* 1 after handling what one read brought, 0 when nothing is waiting, -1 when
 * the connection is gone. Encrypted data can wait inside OpenSSL where poll()
 * doesn't see it, so read_server reads until nothing is left. */
static int read_some(void) {
    ssize_t r = conn_recv_nowait(&cn, inbuf + inlen, sizeof(inbuf) - 1 - inlen);
    if (r == CONN_AGAIN) return 0;
    if (r <= 0) return -1;
    last_heard = time(NULL);
    inlen += (size_t)r;
    size_t start = 0;
    char *nl;
    while ((nl = memchr(inbuf + start, '\n', inlen - start)) != NULL) {
        *nl = '\0';
        handle_server_line(inbuf + start);
        start = (size_t)(nl - inbuf) + 1;
    }
    memmove(inbuf, inbuf + start, inlen - start);
    inlen -= start;
    if (inlen == sizeof(inbuf) - 1) inlen = 0;   /* absurdly long line: drop it */
    return 1;
}

/* ---------- drawing ---------- */

static void put_text(int y, int x, const char *s, int maxw) {
    for (int i = 0; s[i] && i < maxw; i++) {
        unsigned char ch = (unsigned char)s[i];
        mvaddch(y, x + i, (ch >= 32 && ch < 127) ? ch : '?');
    }
}

static void draw(void) {
    int H, W;
    getmaxyx(stdscr, H, W);
    erase();
    int rows = H - 3 > 1 ? H - 3 : 1;
    int textw = W - GUTTER > 1 ? W - GUTTER : 1;

    /* keep the cursor on screen */
    if (cy < top) top = cy;
    if (cy >= top + rows) top = cy - rows + 1;
    if (cx < left) left = cx;
    if (cx >= left + textw) left = cx - textw + 1;

    /* title bar */
    char title[512], who[256] = "";
    for (int i = 0; i < nusers; i++) {
        size_t l = strlen(who);
        snprintf(who + l, sizeof(who) - l, "%s%s", i ? ", " : "", users[i].name);
    }
    char state[64];
    int unsent = doc.npending + (doc.has_inflight ? 1 : 0);
    if (conn != ONLINE) snprintf(state, sizeof(state), "OFFLINE, %d unsent", unsent);
    else if (access_now < CAN_EDIT) snprintf(state, sizeof(state), "%s", access_now == CAN_READ ? "READ ONLY" : "NO ACCESS");
    else snprintf(state, sizeof(state), "%s", !sync_editable(&doc) ? "loading"
                  : doc.load_next_doc ? "merging" : unsent ? "saving..." : "saved");
    snprintf(title, sizeof(title), " CollabWrite | %s | rev %ld | %s | you: %s%s%s",
             docname, doc.rev, state, me, nusers ? " | here: " : "", who);
    attron(COLOR_PAIR(1) | A_BOLD);
    mvhline(0, 0, ' ', W);
    put_text(0, 0, title, W);
    attroff(COLOR_PAIR(1) | A_BOLD);

    /* text with line numbers and other people's cursors */
    for (int r = 0; r < rows; r++) {
        int i = top + r;
        if (i >= doc.n) {
            attron(A_DIM);
            mvaddch(1 + r, 0, '~');
            attroff(A_DIM);
            continue;
        }
        attron(A_DIM);
        mvprintw(1 + r, 0, "%4d", i);
        attroff(A_DIM);
        for (int u = 0; u < nusers; u++) {
            if (users[u].line == i) {
                attron(COLOR_PAIR(2) | A_BOLD);
                mvaddch(1 + r, 4, (chtype)toupper((unsigned char)users[u].name[0]));
                attroff(COLOR_PAIR(2) | A_BOLD);
                break;
            }
        }
        const char *l = doc.lines[i];
        if ((int)strlen(l) > left) put_text(1 + r, GUTTER, l + left, textw);
    }

    /* suggestions / hint */
    attron(COLOR_PAIR(3));
    mvhline(H - 2, 0, ' ', W);
    char hint[512];
    if (suggestions[0]) snprintf(hint, sizeof(hint), " Tab: %s", suggestions);
    else snprintf(hint, sizeof(hint), " Ctrl+G help   Ctrl+P command   Ctrl+S save version   Ctrl+Q quit");
    put_text(H - 2, 0, hint, W);
    attroff(COLOR_PAIR(3));

    /* status or prompt */
    int prompt_col = 0;
    if (prompting) {
        char shown[sizeof(prompt_buf)];
        snprintf(shown, sizeof(shown), "%s", prompt_buf);
        if (asking != ASK_COMMAND) memset(shown, '*', strlen(shown));
        prompt_col = (int)strlen(ask_label());
        put_text(H - 1, 0, ask_label(), W - 1);
        put_text(H - 1, prompt_col, shown, W - prompt_col - 1);
    } else {
        put_text(H - 1, 0, status_msg, W - 1);
    }

    /* overlay */
    if (ov_visible) {
        int bw = W - 6 > 20 ? W - 6 : W, bh = H - 4 > 5 ? H - 4 : H;
        int bx = (W - bw) / 2, by = (H - bh) / 2;
        int inner = bh - 3;
        attron(COLOR_PAIR(4));
        for (int y = by; y < by + bh; y++) mvhline(y, bx, ' ', bw);
        attron(A_BOLD);
        put_text(by, bx + 1, ov_title, bw - 2);
        attroff(A_BOLD);
        for (int k = 0; k < inner && ov_scroll + k < ov_n; k++)
            put_text(by + 1 + k, bx + 1, ov_lines[ov_scroll + k], bw - 2);
        put_text(by + bh - 1, bx + 1, "Up/Down/PgUp/PgDn scroll, any other key closes", bw - 2);
        attroff(COLOR_PAIR(4));
        curs_set(0);
    } else {
        curs_set(1);
        if (prompting) move(H - 1, prompt_col + prompt_len < W ? prompt_col + prompt_len : W - 1);
        else move(1 + cy - top, GUTTER + cx - left);
    }
    refresh();
}

/* ---------- keys ---------- */

/* Is this command cmd, with or without arguments? */
static int command_is(const char *line, const char *cmd) {
    size_t n = strlen(cmd);
    return strncmp(line, cmd, n) == 0 && (line[n] == '\0' || line[n] == ' ');
}

/* Enter was pressed in the prompt. Passwords are only ever typed hidden, so
 * commands that take one ask for it. */
static void prompt_entered(void) {
    if (asking != ASK_COMMAND && asking != ASK_LOGIN && !password_valid(prompt_buf) && asking != ASK_OLD) {
        set_status("Not changed: passwords are %d-%d characters without spaces", PASSWORD_MIN, PASSWORD_MAX);
        password_wipe(ask_old, sizeof(ask_old));
        return;
    }
    switch (asking) {
        case ASK_COMMAND:
            if (!need_server()) return;
            if (command_is(prompt_buf, "REGISTER")) {
                ask_old[0] = '\0';
                ask(ASK_NEW);
            } else if (command_is(prompt_buf, "PASSWD")) {
                ask(ASK_OLD);
            } else {
                if (command_is(prompt_buf, "LOGIN") && prompt_buf[5]) {    /* drop a visible password */
                    char *space = strchr(prompt_buf + 6, ' ');
                    if (space) *space = '\0';
                }
                send_line("%s", prompt_buf);
            }
            return;
        case ASK_LOGIN:
            if (strchr(prompt_buf, ' ') || (conn != ONLINE && conn != RESUMING)) {
                ask_wrong = 1;
                ask(ASK_LOGIN);
                return;
            }
            set_status("Logging in as %s...", ask_name);
            send_login(ask_name, prompt_buf);
            return;
        case ASK_OLD:
            snprintf(ask_old, sizeof(ask_old), "%s", prompt_buf);
            ask(ASK_NEW);
            return;
        case ASK_NEW:
            snprintf(ask_new, sizeof(ask_new), "%s", prompt_buf);
            ask(ASK_REPEAT);
            return;
        case ASK_REPEAT:
            if (strcmp(ask_new, prompt_buf) != 0) set_status("Not changed: the two passwords differ");
            else if (need_server()) {
                snprintf(new_password_name, sizeof(new_password_name), "%s", me);
                snprintf(new_password, sizeof(new_password), "%s", ask_new);
                if (ask_old[0]) send_line("PASSWD %s %s", ask_old, ask_new);
                else send_line("REGISTER %s", ask_new);
            }
            password_wipe(ask_old, sizeof(ask_old));
            password_wipe(ask_new, sizeof(ask_new));
            return;
    }
}

static int handle_key(int ch) {
    int H, W;
    getmaxyx(stdscr, H, W);
    (void)W;
    int page = H - 4 > 1 ? H - 4 : 1;

    if (ov_visible) {
        if (ch == KEY_UP && ov_scroll > 0) ov_scroll--;
        else if (ch == KEY_DOWN && ov_scroll + 1 < ov_n) ov_scroll++;
        else if (ch == KEY_PPAGE) ov_scroll = ov_scroll > page ? ov_scroll - page : 0;
        else if (ch == KEY_NPAGE) ov_scroll = ov_scroll + page < ov_n ? ov_scroll + page : ov_scroll;
        else if (ch != KEY_RESIZE) ov_visible = 0;
        return 0;
    }

    if (prompting) {
        if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
            prompting = 0;
            if (prompt_len > 0) prompt_entered();
            if (!prompting) password_wipe(prompt_buf, sizeof(prompt_buf));
        } else if (ch == 27 || ch == CTRL('c')) {
            prompting = 0;
            password_wipe(prompt_buf, sizeof(prompt_buf));
            if (asking == ASK_LOGIN) {
                set_status("Not logged in as %s; you are %s", ask_name, me);
                login_name[0] = '\0';
                open_waiting_document();
            }
        } else if ((ch == KEY_BACKSPACE || ch == 127 || ch == 8) && prompt_len > 0) {
            prompt_buf[--prompt_len] = '\0';
        } else if (ch >= 32 && ch < 127 && prompt_len < (asking == ASK_COMMAND ? (int)sizeof(prompt_buf) - 1 : PASSWORD_MAX)) {
            prompt_buf[prompt_len++] = (char)ch;
            prompt_buf[prompt_len] = '\0';
        }
        return 0;
    }

    if (ch != CTRL('q') && ch != CTRL('c')) quit_warned = 0;
    switch (ch) {
        case CTRL('q'): case CTRL('c'):
            if (conn == ONLINE || !sync_busy(&doc) || quit_warned) return 1;
            set_status("Offline with unsent changes. Ctrl+Q again quits and loses them.");
            quit_warned = 1;
            return 0;
        case KEY_UP:    cy--; clamp_cursor(); break;
        case KEY_DOWN:  if (cy + 1 < doc.n) cy++; clamp_cursor(); break;
        case KEY_LEFT:
            if (cx > 0) cx--;
            else if (cy > 0) { cy--; cx = (int)strlen(line_at(cy)); }
            break;
        case KEY_RIGHT:
            if (cx < (int)strlen(line_at(cy))) cx++;
            else if (cy + 1 < doc.n) { cy++; cx = 0; }
            break;
        case KEY_HOME: case CTRL('a'): cx = 0; break;
        case KEY_END:  case CTRL('e'): cx = (int)strlen(line_at(cy)); break;
        case KEY_PPAGE: cy -= page; clamp_cursor(); break;
        case KEY_NPAGE: cy += page; clamp_cursor(); break;
        case '\n': case '\r': case KEY_ENTER: key_enter(); break;
        case KEY_BACKSPACE: case 127: case 8: key_backspace(); break;
        case KEY_DC: key_delete(); break;
        case '\t': accept_suggestion(); break;
        case CTRL('k'): key_kill_line(); break;
        case CTRL('s'): if (need_server()) send_line("SNAP"); break;
        case CTRL('z'): if (need_server()) send_line("UNDO"); break;
        case CTRL('y'): if (need_server()) send_line("REDO"); break;
        case CTRL('w'):
            send_line("WHO");
            ov_begin("Who is here (line numbers start at 0)", 0);
            for (int i = 0; i < nusers; i++) {
                char row[96];
                snprintf(row, sizeof(row), "%-32s line %d", users[i].name, users[i].line);
                ov_add(row);
            }
            {
                char row[96];
                snprintf(row, sizeof(row), "%-32s line %d (you)", me, cy);
                ov_add(row);
            }
            break;
        case CTRL('p'): ask(ASK_COMMAND); break;
        case CTRL('g'): case KEY_F(1): show_help(); break;
        case KEY_RESIZE: break;
        case 27: {
            /* A key ncurses didn't recognise (ESC [ ... or ESC O ...): discard
             * the rest of the sequence instead of typing it into the text. */
            int next = getch();
            if (next == '[' || next == 'O') {
                int k;
                while ((k = getch()) != ERR && !(k >= 0x40 && k <= 0x7e)) { }
            }
            break;
        }
        default:
            if (ch >= 32 && ch < 127) {
                char s[2] = { (char)ch, 0 };
                insert_text(s);
            }
    }
    if (ch != '\t' && !(ch >= 32 && ch < 127) && ch != KEY_BACKSPACE && ch != 127 && ch != 8)
        suggestions[0] = asked_prefix[0] = '\0';
    clamp_cursor();
    return 0;
}

/* ---------- main ---------- */

int main(int argc, char **argv) {
    int opt, plain = 0;
    while ((opt = getopt(argc, argv, "Ph")) != -1) {
        if (opt == 'P') plain = 1;
        else {
            fprintf(stderr, "Usage: %s [-P] [server-ip] [user-name] [document]\n"
                            "  -P  connect without encryption (to a server started with -P)\n", argv[0]);
            return 2;
        }
    }
    argc -= optind - 1;
    argv += optind - 1;
    const char *ip = argc >= 2 ? argv[1] : "127.0.0.1";
    const char *name = argc >= 3 ? argv[2] : NULL;
    want_doc = argc >= 4 ? argv[3] : NULL;
    server_ip = ip;

    signal(SIGPIPE, SIG_IGN);
    conn_init(&cn);
    cn.send_timeout_ms = 3000;         /* a server that stops reading mustn't freeze us for long */
    if (!plain && !(tls = tls_client_context())) {
        fprintf(stderr, "Could not set up encryption: %s\n", tls_error());
        return 1;
    }
    sock = socket(AF_INET, SOCK_STREAM, 0);
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(PORT);
    if (inet_pton(AF_INET, ip, &server_addr.sin_addr) != 1) {
        fprintf(stderr, "Invalid server address: %s\n", ip);
        return 1;
    }
    if (sock < 0 || connect(sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        perror("connect");
        return 1;
    }
    conn_attach(&cn, sock);
    char first_note[1200] = "";
    if (tls) {
        if (tls_client_handshake(&cn, tls, 10000) < 0) {
            fprintf(stderr, "Could not set up an encrypted connection (%s).\n"
                            "If the server was started with -P, start the editor with -P too.\n", tls_error());
            return 1;
        }
        if (check_server_key(first_note, sizeof(first_note)) < 0) {
            fputs(key_problem[0] ? key_problem : "The server sent no usable certificate.\n", stderr);
            return 1;
        }
    }
    last_heard = time(NULL);
    make_session_id();
    sync_init(&doc);
    sync_follow_cursor(&doc, &cy, &cx);
    send_line("SESSION %s", session);
    if (name) send_line("LOGIN %s", name);
    if (want_doc) send_line("OPEN %s", want_doc);

    setlocale(LC_ALL, "");
    setenv("ESCDELAY", "25", 1);
    initscr();
    raw();                     /* Ctrl+Q/S/Z/C come to us as keys */
    {
        /* Ctrl+S / Ctrl+Q must not pause / resume the terminal's output. */
        struct termios t;
        if (tcgetattr(STDIN_FILENO, &t) == 0) {
            t.c_iflag &= ~(tcflag_t)(IXON | IXOFF | IXANY);
            tcsetattr(STDIN_FILENO, TCSANOW, &t);
        }
    }
    noecho();
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);
    if (has_colors()) {
        start_color();
        use_default_colors();
        init_pair(1, COLOR_BLACK, COLOR_CYAN);     /* title */
        init_pair(2, COLOR_YELLOW, -1);            /* other cursors */
        init_pair(3, COLOR_BLACK, COLOR_WHITE);    /* hint bar */
        init_pair(4, COLOR_WHITE, COLOR_BLUE);     /* overlay */
    }
    if (first_note[0]) set_status("%s", first_note);
    else set_status("Connected to %s%s. Ctrl+G for help.", ip, tls ? "" : " (not encrypted)");

    int quit = 0;
    time_t last_who = time(NULL);
    while (!quit) {
        check_connection();
        if (conn == ONLINE) send_edits();      /* the next, once the last is acknowledged */
        if (conn == ONLINE && access_now != NO_ACCESS && cy != last_cursor_sent && doc.loaded && !sync_busy(&doc) && doc.n > 0) {
            send_line("CURSOR %d", cy);
            last_cursor_sent = cy;
        }
        /* Refresh everyone's cursor; also keeps the connection alive while
         * opening our document waits for the password. */
        if (((conn == ONLINE && access_now != NO_ACCESS) || (conn == RESUMING && login_pending())) && time(NULL) - last_who >= 5) {
            send_line("WHO");
            last_who = time(NULL);
        }
        draw();

        short want = conn == CONNECTING || (conn == HANDSHAKING && hs_want_write) ? POLLOUT : POLLIN;
        struct pollfd fds[2] = { { 0, POLLIN, 0 }, { sock, want, 0 } };
        if (poll(fds, 2, 250) < 0 && errno != EINTR) break;
        if (conn == CONNECTING) {
            if (fds[1].revents) finish_connecting();
        } else if (conn == HANDSHAKING) {
            if (fds[1].revents) continue_handshake();
        } else if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (read_server() < 0) connection_lost();
        }
        if (key_problem[0]) break;     /* see below */
        int ch;
        while (!quit && (ch = getch()) != ERR) quit = handle_key(ch);
    }

    /* Quitting with edits still on their way: give them a moment to arrive. */
    time_t give_up = time(NULL) + 3;
    while (conn == ONLINE && !conn_failed && sync_busy(&doc) && time(NULL) < give_up) {
        send_edits();
        struct pollfd fd = { sock, POLLIN, 0 };
        if (poll(&fd, 1, 200) > 0 && read_server() < 0) conn_failed = 1;
    }

    endwin();
    int unsent = sync_busy(&doc);
    if (key_problem[0]) {
        /* Reconnecting found a server with another key. Keep what wasn't sent. */
        char path[128];
        fputs(key_problem, stderr);
        if (unsent && save_copy(path, sizeof(path)) == 0)
            fprintf(stderr, "Your copy of '%s' with the changes not sent is in %s\n", docname, path);
        else if (unsent) fprintf(stderr, "Your last changes could not be sent or saved.\n");
        conn_close(&cn);
        return 1;
    }
    if (conn != ONLINE || conn_failed) fprintf(stderr, "Disconnected from server.\n");
    if (unsent) fprintf(stderr, "Note: your last changes may not have reached the server.\n");
    conn_close(&cn);
    password_wipe(password, sizeof(password));
    sync_free(&doc);
    ov_clear();
    return unsent;
}
