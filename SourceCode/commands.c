/* Reading a command line and passing it to the function that carries it out. */

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ot.h"
#include "editoperation.h"
#include "server.h"
#include "storage.h"

/* If line starts with the command word cmd (followed by a space or end of line),
 * return a pointer to its arguments; otherwise NULL. */
char *match_cmd(char *line, const char *cmd) {
    size_t n = strlen(cmd);
    if (strncmp(line, cmd, n) != 0) return NULL;
    if (line[n] == '\0') return line + n;
    if (line[n] != ' ') return NULL;
    char *args = line + n;
    while (*args == ' ') args++;
    return args;
}

/* Parse a non-negative number at *p and advance *p past it (and any spaces). */
int parse_pos(char **p, int *pos) {
    char *end;
    errno = 0;
    long v = strtol(*p, &end, 10);
    if (end == *p || errno || v < 0 || v > INT_MAX) return -1;
    while (*end == ' ') end++;
    *pos = (int)v;
    *p = end;
    return 0;
}

/* Parse a line or column number of an edit. Exactly one space separates it from the
 * text, so text keeps its leading spaces (indentation). */
int parse_edit_pos(char **p, int *pos) {
    char *end;
    if (!isdigit((unsigned char)**p)) return -1;
    errno = 0;
    long v = strtol(*p, &end, 10);
    if (end == *p || errno || v < 0 || v > INT_MAX || (*end && *end != ' ')) return -1;
    if (*end == ' ') end++;
    *pos = (int)v;
    *p = end;
    return 0;
}

static void reply_owned(Client *c, char *text) {
    if (!text) {
        replyf(c, "ERR storage error\n");
        return;
    }
    client_send(c, text, strlen(text));
    free(text);
}

/* Commands that show something of the open document. Those that change it
 * check for themselves, holding its lock. */
static int needs_read_access(char *line) {
    static const char *commands[] = { "GET", "RESUME", "WHO", "CURSOR", "BLAME", "HISTORY", "VERSIONS",
                                      "DIFF", "RESTORE", "SHARES", "PRINT", NULL };
    for (int i = 0; commands[i]; i++)
        if (match_cmd(line, commands[i])) return 1;
    return 0;
}

void handle_command(Client *c, char *line) {
    size_t L = strlen(line);
    if (L && line[L - 1] == '\r') line[--L] = '\0';  /* tolerate CRLF (telnet, nc -C) */
    if (L == 0) return;

    Document *d = c->doc;   /* only this client's own thread changes c->doc */
    char *args;

    /* "@<rev> INS|DEL|UPD|CINS|CDEL|SPLIT|JOIN ...": an edit whose position refers to revision <rev>. */
    long base_rev = -1;
    if (line[0] == '@') {
        char *p = line + 1;
        int r;
        if (!isdigit((unsigned char)*p) || parse_pos(&p, &r) < 0 || p[-1] != ' ' ||
            !(match_cmd(p, "INS") || match_cmd(p, "DEL") || match_cmd(p, "UPD") ||
              match_cmd(p, "CINS") || match_cmd(p, "CDEL") || match_cmd(p, "SPLIT") || match_cmd(p, "JOIN"))) {
            replyf(c, "ERR usage: @<rev> INS|DEL|UPD|CINS|CDEL|SPLIT|JOIN ...\n");
            return;
        }
        base_rev = r;
        line = p;
    }

    if (needs_read_access(line) && !require_access(c, ACCESS_READ)) return;

    if ((args = match_cmd(line, "INS")))      edit_command(c, INSERT_OP, args, "INS <pos> <text>", base_rev);
    else if ((args = match_cmd(line, "DEL"))) edit_command(c, DELETE_OP, args, "DEL <pos>", base_rev);
    else if ((args = match_cmd(line, "UPD"))) edit_command(c, UPDATE_OP, args, "UPD <pos> <text>", base_rev);
    else if ((args = match_cmd(line, "CINS")))
        edit_command(c, CHAR_INSERT_OP, args, "CINS <line> <col> <text>", base_rev);
    else if ((args = match_cmd(line, "CDEL")))
        edit_command(c, CHAR_DELETE_OP, args, "CDEL <line> <col>", base_rev);
    else if ((args = match_cmd(line, "SPLIT")))
        edit_command(c, SPLIT_OP, args, "SPLIT <line> <col>", base_rev);
    else if ((args = match_cmd(line, "JOIN")))
        edit_command(c, JOIN_OP, args, "JOIN <line>", base_rev);
    else if (strcmp(line, "UNDO") == 0)       undo_redo_command(c, 1);
    else if (strcmp(line, "REDO") == 0)       undo_redo_command(c, 0);
    else if ((args = match_cmd(line, "NEW")))  open_command(c, args, DOC_CREATE);
    else if ((args = match_cmd(line, "OPEN"))) open_command(c, args, DOC_OPEN);
    else if (strcmp(line, "LIST") == 0)       reply_owned(c, storage_list_docs(c->verified ? c->user : NULL));
    else if ((args = match_cmd(line, "LOGIN")))  login_command(c, args);
    else if ((args = match_cmd(line, "REGISTER"))) register_command(c, args);
    else if ((args = match_cmd(line, "PASSWD")))   passwd_command(c, args);
    else if (strcmp(line, "CLAIM") == 0)      claim_command(c);
    else if ((args = match_cmd(line, "SHARE"))) share_command(c, args);
    else if ((args = match_cmd(line, "GIVE")))   give_command(c, args);
    else if ((args = match_cmd(line, "RENAME"))) rename_command(c, args);
    else if ((args = match_cmd(line, "DELETE"))) delete_command(c, args);
    else if (strcmp(line, "SHARES") == 0)     reply_owned(c, storage_list_shares(d->id));
    else if ((args = match_cmd(line, "SESSION"))) session_command(c, args);
    else if (strcmp(line, "RESUME") == 0)     resume_command(c);
    else if (strcmp(line, "WHO") == 0)        who_command(c);
    else if ((args = match_cmd(line, "CURSOR"))) cursor_command(c, args);
    else if (strcmp(line, "BLAME") == 0)      reply_owned(c, storage_blame(d->id));
    else if ((args = match_cmd(line, "HISTORY"))) {
        int n = 10;
        if (*args && (parse_pos(&args, &n) < 0 || n < 1)) {
            replyf(c, "ERR usage: HISTORY [count]\n");
            return;
        }
        if (n > 100) n = 100;
        reply_owned(c, storage_history(d->id, n));
    }
    else if ((args = match_cmd(line, "SNAP")))    snapshot_command(c, args);
    else if (strcmp(line, "VERSIONS") == 0)       reply_owned(c, storage_versions(d->id));
    else if ((args = match_cmd(line, "DIFF")))    diff_command(c, args);
    else if ((args = match_cmd(line, "RESTORE"))) restore_command(c, args);
    else if (strcmp(line, "GET") == 0) {
        /* One reply, sent while holding the lock: the text and its revision
         * match, and no APPLY can arrive in the middle of it or before it. */
        pthread_mutex_lock(&d->lock);
        if (!require_access(c, ACCESS_READ)) {
            pthread_mutex_unlock(&d->lock);
            return;
        }
        char *text = buffer_to_string(d->buf);
        replyf(c, "DOC %d rev %ld\n%s", d->buf->line_count, d->rev, text ? text : "");
        pthread_mutex_unlock(&d->lock);
        free(text);
    }
    else if (strcmp(line, "PRINT") == 0) {
        pthread_mutex_lock(&d->lock);
        printf("[SERVER] Document '%s':\n", d->name);
        printBuffer(d->buf);
        pthread_mutex_unlock(&d->lock);
        fflush(stdout);
    }
    else if ((args = match_cmd(line, "AUTOCOMPLETE"))) handle_autocomplete_request(c, args);
    else if ((args = match_cmd(line, "AUTOCORRECT")))  handle_autocorrect_request(c, args);
    else replyf(c, "ERR unknown command\n");
}
