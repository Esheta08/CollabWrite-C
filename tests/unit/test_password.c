/* SHA-256, PBKDF2 and password checks against published and independently computed results. */
#include "password.h"

#include <stdio.h>
#include <string.h>

static int bad;

static void expect(const char *what, const unsigned char *got, const char *hex) {
    char s[65];
    for (int i = 0; i < 32; i++) snprintf(s + 2 * i, 3, "%02x", got[i]);
    int ok = strcmp(s, hex) == 0;
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) { printf("  got  %s\n  want %s\n", s, hex); bad++; }
}

static void yes(const char *what, int ok) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    bad += !ok;
}

int main(void) {
    unsigned char h[32];
    /* FIPS 180-4 examples */
    sha256("", 0, h);
    expect("sha256 of nothing", h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    sha256("abc", 3, h);
    expect("sha256 abc", h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256(two, strlen(two), h);
    expect("sha256 over two blocks", h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    /* RFC 7914, section 11 (first 32 bytes) */
    pbkdf2_sha256("passwd", 6, "salt", 4, 1, h);
    expect("pbkdf2, 1 round", h, "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc");
    pbkdf2_sha256("Password", 8, "NaCl", 4, 80000, h);
    expect("pbkdf2, 80000 rounds", h, "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56");
    /* Computed with Python hashlib: a key longer than a block, a salt across blocks,
     * and every padding length. */
    pbkdf2_sha256("kkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkk", 100, "ssssssssssssssssssssssssssssssssssssssssssssssssssssssssssssssssssssss", 70, 3, h);
    expect("pbkdf2, long password and salt", h, "30840d1cd1869d520bed71b5ec0596c01d66cf8eec8fe36cbb94ceaa1fb9aebd");
    unsigned char all[200 * 32], text[200];
    memset(text, 'a', sizeof(text));
    for (int n = 0; n < 200; n++) sha256(text, (size_t)n, all + 32 * n);
    sha256(all, sizeof(all), h);
    expect("sha256 of every length up to 199", h, "752c007f38611cfbf5fa42cb1cea3d8e086491c844d0cc4defd632cb81423506");
    yes("valid passwords", password_valid("12345678") && password_valid("correct-horse"));
    yes("too short, spaces, control characters refused",
        !password_valid("1234567") && !password_valid("") && !password_valid("with space") && !password_valid("tab\there12"));
    char longest[PASSWORD_MAX + 2];
    memset(longest, 'x', sizeof(longest));
    longest[PASSWORD_MAX] = '\0';
    int ok = password_valid(longest);
    longest[PASSWORD_MAX] = 'x';
    longest[PASSWORD_MAX + 1] = '\0';
    yes("longest password", ok && !password_valid(longest));

    PasswordHash a, b;
    yes("hashing works", password_make("open sesame", &a) == 0 && password_make("open sesame", &b) == 0);
    yes("same password, different salt and hash", memcmp(a.salt, b.salt, sizeof(a.salt)) && memcmp(a.hash, b.hash, sizeof(a.hash)));
    yes("right password accepted", password_check("open sesame", &a));
    yes("wrong passwords refused", !password_check("open sesamf", &a) && !password_check("", &a));
    return bad != 0;
}
