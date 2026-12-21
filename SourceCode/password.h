#ifndef PASSWORD_H
#define PASSWORD_H

#include <stddef.h>

/*
 * Password storage. Only a salted hash is kept: PBKDF2-HMAC-SHA256 (RFC 8018),
 * made slow on purpose so that a stolen database is expensive to guess from.
 * Implemented here because neither macOS nor Linux offers it without an extra
 * library; tests/unit/test_password.c checks it against published results.
 */
#define PASSWORD_MIN 8
#define PASSWORD_MAX 128
#define PASSWORD_SALT_LEN 16
#define PASSWORD_HASH_LEN 32
#define PASSWORD_ITERATIONS 600000   /* for new passwords; stored with each one */

typedef struct {
    unsigned char salt[PASSWORD_SALT_LEN];
    unsigned char hash[PASSWORD_HASH_LEN];
    int iterations;
} PasswordHash;

/* 8-128 characters, no spaces or control characters (commands are split at spaces). */
int password_valid(const char *password);

/* Hash with a new random salt. 0 on success, -1 if no random numbers are available. */
int password_make(const char *password, PasswordHash *out);

/* 1 if the password matches, 0 if not. As slow as password_make. */
int password_check(const char *password, const PasswordHash *stored);

/* A random password for someone who forgot theirs. 0, or -1 without random numbers. */
#define PASSWORD_RANDOM_LEN 16
int password_random(char out[PASSWORD_RANDOM_LEN + 1]);

/* Overwrite memory that held a password; not optimised away. */
void password_wipe(void *p, size_t len);

/* Exposed for the tests. out is 32 bytes. */
void sha256(const void *data, size_t len, unsigned char *out);
void pbkdf2_sha256(const void *password, size_t password_len, const void *salt, size_t salt_len,
                   int iterations, unsigned char *out);

#endif
