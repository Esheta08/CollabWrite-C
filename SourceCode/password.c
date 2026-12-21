#include "password.h"

#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

/* ---------- SHA-256 (FIPS 180-4) ---------- */

typedef struct {
    uint32_t h[8];
    uint64_t len;               /* bytes so far */
    unsigned char block[64];
} Sha256;

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void compress(uint32_t h[8], const unsigned char *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
               (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], x = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = x + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        x = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += x;
}

static void sha_init(Sha256 *s) {
    static const uint32_t start[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(s->h, start, sizeof(start));
    s->len = 0;
}

static void sha_add(Sha256 *s, const void *data, size_t len) {
    const unsigned char *p = data;
    while (len > 0) {
        size_t have = s->len % 64, take = 64 - have < len ? 64 - have : len;
        memcpy(s->block + have, p, take);
        s->len += take;
        p += take;
        len -= take;
        if (have + take == 64) compress(s->h, s->block);
    }
}

static void sha_end(Sha256 *s, unsigned char out[32]) {
    uint64_t bits = s->len * 8;
    unsigned char pad[72] = { 0x80 };
    size_t n = (s->len % 64 < 56 ? 56 : 120) - s->len % 64;
    for (int i = 0; i < 8; i++) pad[n + (size_t)i] = (unsigned char)(bits >> (56 - 8 * i));
    sha_add(s, pad, n + 8);
    for (int i = 0; i < 32; i++) out[i] = (unsigned char)(s->h[i / 4] >> (24 - 8 * (i % 4)));
}

void sha256(const void *data, size_t len, unsigned char *out) {
    Sha256 s;
    sha_init(&s);
    sha_add(&s, data, len);
    sha_end(&s, out);
}

/* ---------- PBKDF2 with HMAC-SHA256 ---------- */

/* HMAC with its two key blocks already hashed. */
static void hmac_end(Sha256 inner, const Sha256 *outer_start, unsigned char out[32]) {
    Sha256 outer = *outer_start;
    sha_end(&inner, out);
    sha_add(&outer, out, 32);
    sha_end(&outer, out);
}

void pbkdf2_sha256(const void *password, size_t password_len, const void *salt, size_t salt_len,
                   int iterations, unsigned char *out) {
    unsigned char key[64] = { 0 }, pad[64], u[32];
    if (password_len > 64) sha256(password, password_len, key);
    else memcpy(key, password, password_len);

    Sha256 inner, outer;
    for (int i = 0; i < 64; i++) pad[i] = key[i] ^ 0x36;
    sha_init(&inner);
    sha_add(&inner, pad, 64);
    for (int i = 0; i < 64; i++) pad[i] = key[i] ^ 0x5c;
    sha_init(&outer);
    sha_add(&outer, pad, 64);

    /* One block of output is all we need, so the block number is always 1. */
    static const unsigned char block_one[4] = { 0, 0, 0, 1 };
    Sha256 first = inner;
    sha_add(&first, salt, salt_len);
    sha_add(&first, block_one, 4);
    hmac_end(first, &outer, u);
    memcpy(out, u, 32);
    for (int i = 1; i < iterations; i++) {
        Sha256 next = inner;
        sha_add(&next, u, 32);
        hmac_end(next, &outer, u);
        for (int j = 0; j < 32; j++) out[j] ^= u[j];
    }
    password_wipe(key, sizeof(key));
    password_wipe(pad, sizeof(pad));
    password_wipe(&inner, sizeof(inner));
    password_wipe(&outer, sizeof(outer));
}

/* ---------- passwords ---------- */

void password_wipe(void *p, size_t len) {
    volatile unsigned char *v = p;
    while (len--) *v++ = 0;
}

int password_valid(const char *password) {
    size_t n = strlen(password);
    if (n < PASSWORD_MIN || n > PASSWORD_MAX) return 0;
    for (const unsigned char *p = (const unsigned char *)password; *p; p++)
        if (*p <= ' ' || *p == 127) return 0;
    return 1;
}

int password_make(const char *password, PasswordHash *out) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, out->salt, sizeof(out->salt));
    close(fd);
    if (n != (ssize_t)sizeof(out->salt)) return -1;
    out->iterations = PASSWORD_ITERATIONS;
    pbkdf2_sha256(password, strlen(password), out->salt, sizeof(out->salt), out->iterations, out->hash);
    return 0;
}

int password_random(char out[PASSWORD_RANDOM_LEN + 1]) {
    static const char letters[] = "abcdefghijkmnpqrstuvwxyz23456789";    /* 32, none alike */
    unsigned char r[PASSWORD_RANDOM_LEN];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, r, sizeof(r));
    close(fd);
    if (n != (ssize_t)sizeof(r)) return -1;
    for (int i = 0; i < PASSWORD_RANDOM_LEN; i++) out[i] = letters[r[i] % 32];
    out[PASSWORD_RANDOM_LEN] = '\0';
    return 0;
}

int password_check(const char *password, const PasswordHash *stored) {
    unsigned char h[PASSWORD_HASH_LEN];
    pbkdf2_sha256(password, strlen(password), stored->salt, sizeof(stored->salt), stored->iterations, h);
    /* Compare every byte, so the time taken says nothing about where they differ. */
    unsigned char diff = 0;
    for (size_t i = 0; i < sizeof(h); i++) diff |= h[i] ^ stored->hash[i];
    return diff == 0;
}
