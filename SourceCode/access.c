/* Who may read and change a document: owners and sharing. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server.h"
#include "storage.h"

/*
 * A document made by someone who logged in with a password is theirs: at first
 * only they can open it, and they decide with SHARE who else may read or edit.
 * A document without an owner is open to everyone, until someone takes it with
 * CLAIM. Only names with a password count, since anyone can use the others.
 *
 * c->access is what client c may do with its open document. When it changes
 * (SHARE, LOGIN), it is set while holding the document's lock, so every edit
 * comes either before the change or is refused. A client that may no longer
 * read the document receives nothing more about it, and has to OPEN another.
 */

/* Caller holds d->lock. */
static int access_level(const Document *d, const char *user, int verified) {
    if (d->deleted) return ACCESS_NONE;
    if (verified && d->owner[0] && strcmp(d->owner, user) == 0) return ACCESS_OWNER;
    int shared = verified ? storage_get_share(d->id, user) : ACCESS_NONE;
    return shared > d->everyone ? shared : d->everyone;
}

/* What c may do with d (which it may not have open). Caller holds d->lock. */
int client_access(const Client *c, const Document *d) {
    return access_level(d, c->user, c->verified);
}

/* Work out again what everyone in d may do, and tell those for whom it changed.
 * Someone shut out stays so until they OPEN the document again. Caller holds d->lock. */
void refresh_access(Document *d) {
    for (;;) {
        char gone[USER_NAME_MAX + 1] = "";
        pthread_mutex_lock(&clients_mutex);
        for (Client *c = clients; c && !gone[0]; c = c->next) {
            if (c->doc != d || c->access == ACCESS_NONE) continue;
            int level = access_level(d, c->user, c->verified);
            if (level == c->access) continue;
            c->access = level;
            replyf(c, "ACCESS %s %s\n", access_name(level), d->name);
            if (level == ACCESS_NONE && !c->replaced) snprintf(gone, sizeof(gone), "%s", c->user);
        }
        pthread_mutex_unlock(&clients_mutex);
        if (!gone[0]) return;
        broadcast_docf(d, NULL, "LEAVE %s\n", gone);
    }
}

/* May c do this with its open document? For edits, call with d->lock held. */
int may(const Client *c, int level) {
    pthread_mutex_lock(&clients_mutex);
    int ok = c->access >= level;
    pthread_mutex_unlock(&clients_mutex);
    return ok;
}

/* The same, replying with an error if not. */
int require_access(Client *c, int level) {
    if (may(c, level)) return 1;
    /* RENAME changes the name holding clients_mutex: callers needn't hold d->lock. */
    char name[DOC_NAME_MAX + 1];
    pthread_mutex_lock(&clients_mutex);
    snprintf(name, sizeof(name), "%s", c->doc->name);
    pthread_mutex_unlock(&clients_mutex);
    if (!may(c, ACCESS_READ)) replyf(c, "ERR no access to '%s'\n", name);
    else if (level == ACCESS_EDIT) replyf(c, "ERR you can only read '%s'\n", name);
    else replyf(c, "ERR only the owner of '%s' can do that\n", name);
    return 0;
}

/* CLAIM: become the owner of a document nobody owns. Others keep their access. */
void claim_command(Client *c) {
    Document *d = c->doc;
    if (!c->verified) {
        replyf(c, "ERR only names with a password can own documents: use REGISTER first\n");
        return;
    }
    if (strcmp(d->name, DEFAULT_DOC) == 0) {
        replyf(c, "ERR '%s' belongs to everyone\n", d->name);
        return;
    }
    pthread_mutex_lock(&d->lock);
    if (d->owner[0]) {
        if (require_access(c, ACCESS_READ)) replyf(c, "ERR '%s' already belongs to %s\n", d->name, d->owner);
    } else if (storage_set_owner(d->id, c->user) < 0) {
        replyf(c, "ERR storage error\n");
    } else {
        snprintf(d->owner, sizeof(d->owner), "%s", c->user);
        replyf(c, "CLAIMED %s\n", d->name);
        refresh_access(d);
    }
    pthread_mutex_unlock(&d->lock);
}

/* SHARE <user|everyone> <none|read|edit> */
void share_command(Client *c, const char *args) {
    char who[USER_NAME_MAX + 1], what[8], extra;
    int level = -1;
    if (sscanf(args, "%32s %7s %c", who, what, &extra) == 2)
        for (int i = ACCESS_NONE; i <= ACCESS_EDIT; i++)
            if (strcmp(what, access_name(i)) == 0) level = i;
    if (level < 0) {
        replyf(c, "ERR usage: SHARE <user|everyone> <none|read|edit>\n");
        return;
    }
    int everyone = strcmp(who, EVERYONE) == 0;

    Document *d = c->doc;
    PasswordHash unused;
    pthread_mutex_lock(&d->lock);
    if (require_access(c, ACCESS_OWNER)) {
        if (!everyone && strcmp(who, d->owner) == 0)
            replyf(c, "ERR you are the owner\n");
        /* Otherwise whoever registers that name first would get in. */
        else if (!everyone && level != ACCESS_NONE && storage_get_password(who, &unused) != 1)
            replyf(c, "ERR '%s' has no password yet: they need to REGISTER first\n", who);
        else if ((everyone ? storage_set_everyone(d->id, level) : storage_set_share(d->id, who, level)) < 0)
            replyf(c, "ERR storage error\n");
        else {
            if (everyone) d->everyone = level;
            refresh_access(d);
            replyf(c, "SHARED %s %s %s\n", d->name, who, what);
        }
    }
    pthread_mutex_unlock(&d->lock);
}

/* GIVE <user>: make someone else the owner. The old owner may still edit. */
void give_command(Client *c, const char *user) {
    Document *d = c->doc;
    PasswordHash unused;
    if (!valid_name(user, USER_NAME_MAX)) {
        replyf(c, "ERR usage: GIVE <user>\n");
        return;
    }
    pthread_mutex_lock(&d->lock);
    if (require_access(c, ACCESS_OWNER)) {
        if (strcmp(user, d->owner) == 0)
            replyf(c, "ERR '%s' is already yours\n", d->name);
        else if (storage_get_password(user, &unused) != 1)   /* else whoever registers it first gets it */
            replyf(c, "ERR '%s' has no password yet: they need to REGISTER first\n", user);
        else if (storage_give_doc(d->id, d->owner, user) < 0)
            replyf(c, "ERR storage error\n");
        else {
            snprintf(d->owner, sizeof(d->owner), "%s", user);
            replyf(c, "GAVE %s %s\n", d->name, user);
            refresh_access(d);
        }
    }
    pthread_mutex_unlock(&d->lock);
}
