/* User names, passwords, sessions, and who is where. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "server.h"
#include "storage.h"

/*
 * Anyone may use any free name, unless it has been protected with REGISTER:
 * then LOGIN needs its password. Hashing takes a good fraction of a second, so
 * it is always done without holding a lock.
 */

/* Check a password. After a wrong one, wait a second and reply ERR; after
 * several, close the connection. */
static int password_ok(Client *c, const char *password, const PasswordHash *stored) {
    if (password_check(password, stored)) {
        c->wrong_passwords = 0;
        return 1;
    }
    sleep(1);
    replyf(c, "ERR wrong password\n");
    if (++c->wrong_passwords >= MAX_WRONG_PASSWORDS) {
        printf("[SERVER] %s: too many wrong passwords\n", c->addr);
        fflush(stdout);
        shutdown(c->sock, SHUT_RD);     /* ends client_thread's loop */
    }
    return 0;
}

/* LOGIN <name> [<password>]: choose a user name. Tells the room about the change. */
void login_command(Client *c, char *args) {
    char *name = args, *password = strchr(args, ' ');
    if (password) *password++ = '\0';
    if (!valid_name(name, USER_NAME_MAX)) {
        replyf(c, "ERR user names are 1-%d letters, digits, '_', '-' or '.'\n", USER_NAME_MAX);
        return;
    }
    if (strcmp(name, EVERYONE) == 0) {
        replyf(c, "ERR '%s' can't be a user name\n", name);
        return;
    }
    if (strcmp(name, c->user) == 0) {       /* already us: nothing to prove */
        replyf(c, "WELCOME %s\n", c->user);
        return;
    }

    PasswordHash stored;
    int has_password = storage_get_password(name, &stored);
    if (has_password < 0) {
        replyf(c, "ERR storage error\n");
        return;
    }
    if (has_password && !password) {
        replyf(c, "ERR password needed for '%s'\n", name);
        return;
    }
    if (!has_password && password) {
        replyf(c, "ERR '%s' has no password: use LOGIN %s, then REGISTER\n", name, name);
        return;
    }
    if (has_password && !password_ok(c, password, &stored)) return;

    char old[USER_NAME_MAX + 1];
    pthread_mutex_lock(&clients_mutex);
    const char *err = NULL;
    if (name_in_use(name, c)) err = "ERR name '%s' is already in use\n";
    /* Only the user holding a name can protect it, and nobody is now, so
     * this settles whether that happened since we looked. */
    else if (!has_password && storage_get_password(name, &stored) != 0) err = "ERR password needed for '%s'\n";
    if (!err) {
        snprintf(old, sizeof(old), "%s", c->user);
        snprintf(c->user, sizeof(c->user), "%s", name);
        c->verified = has_password;
    }
    pthread_mutex_unlock(&clients_mutex);
    if (err) {
        replyf(c, err, name);
        return;
    }
    replyf(c, "WELCOME %s\n", c->user);
    if (may(c, ACCESS_READ)) broadcast_docf(c->doc, c, "RENAME %s %s\n", old, c->user);
    /* The new name may have more, or less, access to the open document. */
    pthread_mutex_lock(&c->doc->lock);
    refresh_access(c->doc);
    pthread_mutex_unlock(&c->doc->lock);
}

/* REGISTER <password>: from now on, LOGIN as our current name needs it. */
void register_command(Client *c, const char *password) {
    PasswordHash pw;
    if (strncmp(c->user, "guest", 5) == 0) {     /* the server gives these names out itself */
        replyf(c, "ERR names starting with 'guest' can't have a password: choose one with LOGIN first\n");
        return;
    }
    int has_password = storage_get_password(c->user, &pw);
    if (has_password > 0)
        replyf(c, "ERR '%s' already has a password: use PASSWD <old> <new>\n", c->user);
    else if (!password_valid(password))
        replyf(c, "ERR passwords are %d-%d characters without spaces\n", PASSWORD_MIN, PASSWORD_MAX);
    else if (has_password < 0 || password_make(password, &pw) < 0 || storage_set_password(c->user, &pw) < 0)
        replyf(c, "ERR storage error\n");
    else {
        pthread_mutex_lock(&clients_mutex);
        c->verified = 1;
        pthread_mutex_unlock(&clients_mutex);
        replyf(c, "REGISTERED %s\n", c->user);
    }
}

/* PASSWD <old> <new> */
void passwd_command(Client *c, char *args) {
    PasswordHash pw;
    char *new_password = strchr(args, ' ');
    if (!new_password) {
        replyf(c, "ERR usage: PASSWD <old password> <new password>\n");
        return;
    }
    *new_password++ = '\0';
    int has_password = storage_get_password(c->user, &pw);
    if (has_password == 0)
        replyf(c, "ERR '%s' has no password: use REGISTER <password>\n", c->user);
    else if (!password_valid(new_password))
        replyf(c, "ERR passwords are %d-%d characters without spaces\n", PASSWORD_MIN, PASSWORD_MAX);
    else if (has_password < 0)
        replyf(c, "ERR storage error\n");
    else if (password_ok(c, args, &pw)) {
        if (password_make(new_password, &pw) < 0 || storage_set_password(c->user, &pw) < 0)
            replyf(c, "ERR storage error\n");
        else
            replyf(c, "PASSWORD changed\n");
    }
}

/* Shut out older connections of the same session: an editor that reconnects may
 * do so before the server notices its old connection is gone, and an edit still
 * on its way through that one must not be applied after the editor has asked
 * what was. Setting the flag under the document's lock means every edit is
 * either already applied or never will be. */
static void replace_old_connections(Client *c) {
    for (;;) {
        Document *d = NULL;
        pthread_mutex_lock(&clients_mutex);
        for (Client *o = clients; o && !d; o = o->next)
            if (o != c && !o->replaced && strcmp(o->session, c->session) == 0) d = o->doc;
        pthread_mutex_unlock(&clients_mutex);
        if (!d) return;

        pthread_mutex_lock(&d->lock);
        pthread_mutex_lock(&clients_mutex);
        char gone[USER_NAME_MAX + 1] = "";
        for (Client *o = clients; o; o = o->next) {
            if (o != c && !o->replaced && o->doc == d && strcmp(o->session, c->session) == 0) {
                o->replaced = 1;
                if (o->access > ACCESS_NONE) snprintf(gone, sizeof(gone), "%s", o->user);
                shutdown(o->sock, SHUT_RDWR);     /* its own thread cleans up */
                break;
            }
        }
        pthread_mutex_unlock(&clients_mutex);
        if (gone[0]) broadcast_docf(d, NULL, "LEAVE %s\n", gone);
        pthread_mutex_unlock(&d->lock);
    }
}

/* SESSION <id>: name this editor session, so that it can RESUME after losing
 * its connection. */
void session_command(Client *c, const char *id) {
    if (!valid_name(id, SESSION_MAX)) {
        replyf(c, "ERR session ids are 1-%d letters, digits, '_', '-' or '.'\n", SESSION_MAX);
        return;
    }
    pthread_mutex_lock(&clients_mutex);
    snprintf(c->session, sizeof(c->session), "%s", id);
    pthread_mutex_unlock(&clients_mutex);
    replace_old_connections(c);
    replyf(c, "SESSION ok\n");
}

/* RESUME: the document, preceded by the revision of the last @rev edit this
 * session made in it (0 if none). */
void resume_command(Client *c) {
    if (!c->session[0]) {
        replyf(c, "ERR send SESSION <id> first\n");
        return;
    }
    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    if (!require_access(c, ACCESS_READ)) {
        pthread_mutex_unlock(&d->lock);
        return;
    }
    long last = storage_last_session_rev(d->id, c->session);
    char *text = last >= 0 ? buffer_to_string(d->buf) : NULL;
    if (last < 0) replyf(c, "ERR storage error\n");
    else replyf(c, "RESUME %ld\nDOC %d rev %ld\n%s", last, d->buf->line_count, d->rev, text ? text : "");
    pthread_mutex_unlock(&d->lock);
    free(text);
}

/* WHO: everyone in this document and the line they are on. */
void who_command(Client *c) {
    size_t cap = 32, len = 0;
    int count = 0;
    pthread_mutex_lock(&clients_mutex);
    for (Client *o = clients; o; o = o->next)
        if (o->doc == c->doc && !o->replaced && o->access > ACCESS_NONE) cap += strlen(o->user) + 32;
    char *rows = malloc(cap);
    if (rows) {
        rows[0] = '\0';
        for (Client *o = clients; o; o = o->next) {
            if (o->doc != c->doc || o->replaced || o->access == ACCESS_NONE) continue;
            len += (size_t)snprintf(rows + len, cap - len, "%s line %d%s\n",
                                    o->user, o->cursor, o == c ? " (you)" : "");
            count++;
        }
    }
    pthread_mutex_unlock(&clients_mutex);
    if (!rows) return;
    replyf(c, "USERS %d\n%s", count, rows);
    free(rows);
}

/* CURSOR <line>: say which line you are on; the rest of the room is told. */
void cursor_command(Client *c, char *args) {
    int line;
    if (parse_pos(&args, &line) < 0) {
        replyf(c, "ERR usage: CURSOR <line>\n");
        return;
    }
    Document *d = c->doc;
    pthread_mutex_lock(&d->lock);
    int last = d->buf->line_count > 0 ? d->buf->line_count - 1 : 0;
    if (line > last) {
        pthread_mutex_unlock(&d->lock);
        replyf(c, "ERR invalid line %d\n", line);
        return;
    }
    pthread_mutex_lock(&clients_mutex);
    c->cursor = line;
    pthread_mutex_unlock(&clients_mutex);
    broadcast_docf(d, c, "CURSOR %s %d\n", c->user, line);
    pthread_mutex_unlock(&d->lock);
}
