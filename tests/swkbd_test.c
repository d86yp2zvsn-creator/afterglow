/* Pure tests for host/swkbd_text.h: the nn::swkbd string helpers and their buffer caps.
   Built and run by tests/test_swkbd.py; no HLE, GP or GDI fakes are needed. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "swkbd_text.h"

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

static void test_cap(void) {
    CHECK(swkbd_u16_cap(0) == 0u);
    CHECK(swkbd_u16_cap(1) == 0u);
    CHECK(swkbd_u16_cap(2) == 1u);
    CHECK(swkbd_u16_cap(3) == 1u);
    CHECK(swkbd_u16_cap(0x1000) == SWKBD_MAX_U16);
    CHECK(swkbd_u16_cap(0x2000) == SWKBD_MAX_U16);

    uint16_t u[4];
    for (size_t i = 0; i < sizeof u / sizeof u[0]; i++) u[i] = 0xAAAAu;
    CHECK(swkbd_utf8_to_utf16("A", u, 0) == 0u);
    CHECK(u[0] == 0xAAAAu && u[1] == 0xAAAAu && u[2] == 0xAAAAu && u[3] == 0xAAAAu);

    char s[4];
    memset(s, 0x7F, sizeof s);
    swkbd_utf16_to_utf8((const uint16_t[]){0x41u, 0u}, 1, s, 0);
    CHECK((unsigned char)s[0] == 0x7Fu);
}

static void test_roundtrip(void) {
    static const uint16_t u1[] = {0x41u, 0u};
    static const uint16_t u2[] = {0xE9u, 0u};
    static const uint16_t u3[] = {0x20ACu, 0u};
    static const uint16_t u4[] = {0xD83Du, 0xDE00u, 0u};
    static const uint16_t u5[] = {0xDBFFu, 0xDFFFu, 0u};
    static const struct {
        const char *utf8;
        const uint16_t *units;
        size_t n;
    } cases[] = {
        {"A", u1, 1},
        {"\xC3\xA9", u2, 1},                 /* U+00E9, 2-byte UTF-8 */
        {"\xE2\x82\xAC", u3, 1},             /* U+20AC, 3-byte UTF-8 */
        {"\xF0\x9F\x98\x80", u4, 2},         /* U+1F600, surrogate pair */
        {"\xF4\x8F\xBF\xBF", u5, 2},         /* U+10FFFF, surrogate pair */
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint16_t u[8];
        char s[16];
        memset(u, 0xAA, sizeof u);
        const size_t n = swkbd_utf8_to_utf16(cases[i].utf8, u, sizeof u / sizeof u[0]);
        CHECK(n == cases[i].n);
        CHECK(memcmp(u, cases[i].units, (cases[i].n + 1) * sizeof u[0]) == 0);
        swkbd_utf16_to_utf8(cases[i].units, cases[i].n, s, sizeof s);
        CHECK(strcmp(s, cases[i].utf8) == 0);
    }
}

static void test_unpaired_surrogates(void) {
    static const uint16_t high[] = {0xD800u, 0u};
    static const uint16_t low[] = {0xDC00u, 0u};
    static const uint16_t mixed[] = {0xD800u, 0x41u, 0xDC00u, 0u};
    char s[16];

    swkbd_utf16_to_utf8(high, 1, s, sizeof s);
    CHECK(strcmp(s, "\xEF\xBF\xBD") == 0);
    swkbd_utf16_to_utf8(low, 1, s, sizeof s);
    CHECK(strcmp(s, "\xEF\xBF\xBD") == 0);
    swkbd_utf16_to_utf8(mixed, 3, s, sizeof s);
    CHECK(strcmp(s, "\xEF\xBF\xBD" "A" "\xEF\xBF\xBD") == 0);
}

static void test_surrogate_boundary(void) {
    static const uint16_t pair[] = {0xD83Du, 0xDE00u, 0u};
    uint16_t u[6];
    char s[8];

    for (size_t i = 0; i < sizeof u / sizeof u[0]; i++) u[i] = 0xAAAAu;
    CHECK(swkbd_utf8_to_utf16("\xF0\x9F\x98\x80", u, 2) == 0u);
    CHECK(u[0] == 0u);
    CHECK(u[1] == 0xAAAAu && u[2] == 0xAAAAu);

    for (size_t i = 0; i < sizeof u / sizeof u[0]; i++) u[i] = 0xAAAAu;
    CHECK(swkbd_utf8_to_utf16("\xF0\x9F\x98\x80", u, 3) == 2u);
    CHECK(u[0] == 0xD83Du && u[1] == 0xDE00u && u[2] == 0u);
    CHECK(u[3] == 0xAAAAu);

    memset(s, 0x7F, sizeof s);
    swkbd_utf16_to_utf8(pair, 2, s, 4);
    CHECK(s[0] == 0);
    CHECK((unsigned char)s[1] == 0x7Fu && (unsigned char)s[2] == 0x7Fu);

    memset(s, 0x7F, sizeof s);
    swkbd_utf16_to_utf8(pair, 2, s, 5);
    CHECK(memcmp(s, "\xF0\x9F\x98\x80", 4) == 0);
    CHECK(s[4] == 0);
    CHECK((unsigned char)s[5] == 0x7Fu);
}

static void test_invalid_utf8(void) {
    static const char *const bad[] = {
        "\xC0\x80",             /* overlong 2-byte U+0000 */
        "\xC1\xBF",             /* overlong 2-byte U+007F */
        "\xE0\x80\x80",         /* overlong 3-byte U+0000 */
        "\xE0\x9F\xBF",         /* overlong 3-byte U+07FF */
        "\xF0\x80\x80\x80",     /* overlong 4-byte U+0000 */
        "\xF0\x8F\xBF\xBF",     /* overlong 4-byte U+FFFF */
        "\xED\xA0\x80",         /* UTF-8 surrogate U+D800 */
        "\xED\xBF\xBF",         /* UTF-8 surrogate U+DFFF */
        "\xF4\x90\x80\x80",     /* > U+10FFFF */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        uint16_t u[4];
        for (size_t k = 0; k < sizeof u / sizeof u[0]; k++) u[k] = 0xAAAAu;
        CHECK(swkbd_utf8_to_utf16(bad[i], u, sizeof u / sizeof u[0]) == 1u);
        CHECK(u[0] == 0xFFFDu);
        CHECK(u[1] == 0u);
        CHECK(u[2] == 0xAAAAu);
    }
}

static void test_truncation(void) {
    static const uint16_t ab[] = {0x41u, 0x42u, 0u};
    static const uint16_t euro[] = {0x20ACu, 0u};
    uint16_t u[4];
    char s[8];

    for (size_t i = 0; i < sizeof u / sizeof u[0]; i++) u[i] = 0xAAAAu;
    CHECK(swkbd_utf8_to_utf16("AB", u, 1) == 0u);
    CHECK(u[0] == 0u && u[1] == 0xAAAAu);

    for (size_t i = 0; i < sizeof u / sizeof u[0]; i++) u[i] = 0xAAAAu;
    CHECK(swkbd_utf8_to_utf16("AB", u, 2) == 1u);
    CHECK(u[0] == 0x41u && u[1] == 0u && u[2] == 0xAAAAu);

    for (size_t i = 0; i < sizeof u / sizeof u[0]; i++) u[i] = 0xAAAAu;
    CHECK(swkbd_utf8_to_utf16("AB", u, 3) == 2u);
    CHECK(u[0] == 0x41u && u[1] == 0x42u && u[2] == 0u && u[3] == 0xAAAAu);

    for (size_t i = 0; i < sizeof u / sizeof u[0]; i++) u[i] = 0xAAAAu;
    CHECK(swkbd_utf8_to_utf16("\xE2\x82\xAC", u, 1) == 0u);
    CHECK(u[0] == 0u && u[1] == 0xAAAAu);

    memset(s, 0x7F, sizeof s);
    swkbd_utf16_to_utf8(ab, 2, s, 1);
    CHECK(s[0] == 0 && (unsigned char)s[1] == 0x7Fu);
    memset(s, 0x7F, sizeof s);
    swkbd_utf16_to_utf8(ab, 2, s, 2);
    CHECK(strcmp(s, "A") == 0);
    CHECK((unsigned char)s[2] == 0x7Fu);
    memset(s, 0x7F, sizeof s);
    swkbd_utf16_to_utf8(euro, 1, s, 3);
    CHECK(s[0] == 0 && (unsigned char)s[1] == 0x7Fu);
    memset(s, 0x7F, sizeof s);
    swkbd_utf16_to_utf8(euro, 1, s, 4);
    CHECK(strcmp(s, "\xE2\x82\xAC") == 0);
    CHECK((unsigned char)s[4] == 0x7Fu);
}

static void test_fit(void) {
    CHECK(swkbd_utf8_fit("abc", 5) == 3u);
    CHECK(swkbd_utf8_fit("abc", 2) == 2u);
    CHECK(swkbd_utf8_fit("a\xE2\x82\xAC", 3) == 1u);   /* cuts inside the euro: back to before it */
    CHECK(swkbd_utf8_fit("a\xE2\x82\xAC", 4) == 4u);
    CHECK(swkbd_utf8_fit("\xF0\x9F\x98\x80", 1) == 0u);
    CHECK(swkbd_utf8_fit(NULL, 4) == 0u);
    CHECK(swkbd_utf8_fit("\xF0\x9F\x98\x80" "b", 4) == 4u);
    CHECK(swkbd_utf8_fit("a\x80\x80", 2) == 2u);   /* stray continuations are one U+FFFD each */
    CHECK(swkbd_utf8_fit("abc", 0) == 0u);
}

static void test_units(void) {
    CHECK(swkbd_utf8_units("a\xE2\x82\xAC\xF0\x9F\x98\x80") == 4u);
    CHECK(swkbd_utf8_units("a\x80\x80") == 3u);
    CHECK(swkbd_utf8_units("\xF8\x88") == 2u);   /* 0xF8 is no lead: two U+FFFD, as the converter makes */
    CHECK(swkbd_utf8_units(NULL) == 0u);
}

static void test_seq(void) {
    CHECK(swkbd_seq_ok(3, 3));
    CHECK(!swkbd_seq_ok(4, 3));   /* a late finish of canceled request 3 while 4 is open */
    CHECK(!swkbd_seq_ok(0, 3));
    CHECK(!swkbd_seq_ok(0, 0));
}

static void test_constants(void) {
    CHECK(SWKBD_RESULT_CANCELED == 0x29Fu);
    CHECK(SWKBD_MAX_U16 == 1024u);
}

static void test_pad_drop(void) {
    int had = 0;
    CHECK(!swkbd_pad_drop(1, 1, &had) && !swkbd_pad_drop(1, 0, &had) && had == 0);   /* the box ignores pads */
    had = 0;
    CHECK(!swkbd_pad_drop(0, 0, &had) && !swkbd_pad_drop(0, 0, &had));   /* never saw a pad */
    had = 0;
    CHECK(!swkbd_pad_drop(0, 1, &had) && swkbd_pad_drop(0, 0, &had));    /* 1 -> 0 */
    had = 0;
    CHECK(!swkbd_pad_drop(0, 2, &had) && !swkbd_pad_drop(0, 1, &had));   /* 2 -> 1 */
    had = 0;
    CHECK(!swkbd_pad_drop(0, 0, &had) && !swkbd_pad_drop(0, 1, &had) && swkbd_pad_drop(0, 0, &had));   /* 0 -> 1 -> 0 */
}

int main(void) {
    test_cap();
    test_roundtrip();
    test_unpaired_surrogates();
    test_surrogate_boundary();
    test_invalid_utf8();
    test_truncation();
    test_fit();
    test_seq();
    test_units();
    test_constants();
    test_pad_drop();
    if (failures) {
        printf("swkbd_text: %d failure(s)\n", failures);
        return 1;
    }
    printf("swkbd_text: all ok\n");
    return 0;
}
