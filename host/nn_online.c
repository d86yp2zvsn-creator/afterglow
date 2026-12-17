/* The front door without a plugin (nn_online.h). Callers: nn_socket.c (the door and the preface), nn_ssl.c (the CA),
   nn_applet.c (the identity), nn_nifm.c and hos_main.c (online instead of the built-in offline server). */
#include "hos.h"
#include "hos_paths.h"
#include "hos_plugin.h"
#include "nn_online.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef INIT_ONCE pthread_once_t;
#define PTHREAD_ONCE_INIT INIT_ONCE_STATIC_INIT
static BOOL CALLBACK once_call(PINIT_ONCE o, PVOID fn, PVOID *ctx) { (void)o, (void)ctx; ((void (*)(void))fn)(); return TRUE; }
static void pthread_once(pthread_once_t *o, void (*fn)(void)) { InitOnceExecuteOnce(o, once_call, (PVOID)fn, NULL); }
#else
#include <pthread.h>
#endif

#define ONLINE_PATH_MAX 512
#define ONLINE_PASS_MAX 1024

static pthread_once_t s_once = PTHREAD_ONCE_INIT, s_ident_once = PTHREAD_ONCE_INIT;
static int s_real, s_have_ident;
static uint8_t s_ip[4] = {127, 0, 0, 1};
static uint16_t s_port;
static char s_ca[ONLINE_PATH_MAX], s_code[16], s_secret[40], s_nsa[20];

int hos_online_parse_door(const char *s, uint8_t ip[4], uint16_t *port) {
    unsigned a, b, c, d, p;
    char tail;
    if (sscanf(s, "%3u.%3u.%3u.%3u:%5u%c", &a, &b, &c, &d, &p, &tail) != 5) return 0;
    if (a > 255 || b > 255 || c > 255 || d > 255 || p < 1 || p > 65535) return 0;
    ip[0] = (uint8_t)a, ip[1] = (uint8_t)b, ip[2] = (uint8_t)c, ip[3] = (uint8_t)d, *port = (uint16_t)p;
    return 1;
}

int hos_online_door_allowed(const uint8_t ip[4]) {
    const char *own = getenv("AG_PLUGIN_REAL_NET");
    return ip[0] == 127 || (own && *own == '1');
}

static void online_load(void) {
    char v[ONLINE_PATH_MAX];
    if (!hos_ini_text("online", v, sizeof v) || !strcmp(v, "off")) return;
    if (strcmp(v, "real")) { hos_log("online: online=%s is not off|real: off", v); return; }
    const char *plugin = getenv("EDEN_NX2_PLUGIN");
    if (plugin && *plugin) { hos_log("online: online=real ignored: the plugin has the connection (EDEN_NX2_PLUGIN)"); return; }
    s_port = (uint16_t)hos_frontdoor_port();
    if (hos_ini_text("online_frontdoor", v, sizeof v) && v[0]) {
        uint8_t ip[4];
        uint16_t port;
        if (!hos_online_parse_door(v, ip, &port)) hos_log("online: online_frontdoor is not <ipv4>:<port>: ignored");
        else if (!hos_online_door_allowed(ip))
            hos_log("online: online_frontdoor is not on this PC: ignored (AG_PLUGIN_REAL_NET=1 is the owner's knob)");
        else memcpy(s_ip, ip, 4), s_port = port;
    }
    if (!hos_ini_text("online_ca", s_ca, sizeof s_ca)) s_ca[0] = 0;
    s_real = 1;
    hos_log("online: online=real, front door %s:%u", s_ip[0] == 127 ? "on this PC" : "off this PC", (unsigned)s_port);
}

int hos_online_real(void) {
    pthread_once(&s_once, online_load);
    return s_real;
}

void hos_online_door(uint8_t ip[4], uint16_t *port) {
    if (!hos_online_real()) return;
    memcpy(ip, s_ip, 4);
    *port = s_port;
}

const char *hos_online_ca_path(void) { return hos_online_real() && s_ca[0] ? s_ca : NULL; }

/* a small file, whole; 0 = no file, empty or larger than the buffer */
static size_t read_file(const char *path, char *out, size_t size) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    const size_t n = fread(out, 1, size, f);
    fclose(f);
    return n < size ? n : 0;
}

int hos_online_ticket(const char *path, char out[33]) {
    char t[128];
    size_t n = read_file(path, t, sizeof t), b = 0;
    while (b < n && strchr(" \t\r\n", t[b]) && t[b]) b++;
    while (n > b && strchr(" \t\r\n", t[n - 1]) && t[n - 1]) n--;
    size_t hex = b;
    while (hex < n && ((t[hex] >= '0' && t[hex] <= '9') || (t[hex] >= 'a' && t[hex] <= 'f'))) hex++;
    if (n - b != 32 || hex != n) return 0;
    memcpy(out, t + b, 32), out[32] = 0;
    return 1;
}

size_t hos_online_preface(char *out, size_t size) {
    char path[ONLINE_PATH_MAX], t[33];
    static int said;
    if (!hos_online_real()) return 0;
    if (!hos_ini_text("online_console", path, sizeof path) || !hos_online_ticket(path, t)) {
        if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
            hos_log("online: no console ticket of 32 lowercase hex digits (online_console): no preface");
        return 0;
    }
    const int w = snprintf(out, size, "DUSKC1 %s\n", t);
    return w > 0 && (size_t)w < size ? (size_t)w : 0;
}

static int hmac256(const char *key, size_t key_len, const char *label, unsigned char out[32]) {
    unsigned int len = 0;
    return HMAC(EVP_sha256(), key, (int)key_len, (const unsigned char *)label, strlen(label), out, &len) && len == 32;
}

static const char HEX[] = "0123456789abcdef";

static void hex_of(const unsigned char *b, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) out[2 * i] = HEX[b[i] >> 4], out[2 * i + 1] = HEX[b[i] & 15];
    out[2 * n] = 0;
}

/* the launcher's identity() labels and encodings: the server compares the results */
static int derive_identity(const char *pass, size_t pass_len, char code[16], char secret[40], char nsa[20]) {
    unsigned char a[32], b[32], c[32];
    if (!hmac256(pass, pass_len, "afterglow-npln-code-v1", a) || !hmac256(pass, pass_len, "afterglow-npln-secret-v1", b) ||
        !hmac256(pass, pass_len, "afterglow-nsa-id-v1", c))
        return 0;
    unsigned long long n = 0;
    for (int i = 0; i < 8; i++) n = (n << 8) | a[i];
    snprintf(code, 16, "%012llu", 100000000000ULL + n % 900000000000ULL);
    hex_of(b, 16, secret);
    nsa[0] = '0', nsa[1] = '1';
    hex_of(c, 7, nsa + 2);
    return 1;
}

/* the pass in the file: its length, at *at of buf; 0 = none */
static size_t read_pass(const char *path, char *pass, size_t size, size_t *at) {
    const size_t n = read_file(path, pass, size);
    size_t b = n >= 3 && !memcmp(pass, "\xEF\xBB\xBF", 3) ? 3 : 0, e = b;   /* (as the launcher's line_of: first line, trimmed) */
    while (e < n && pass[e] != '\n') e++;
    while (b < e && (pass[b] == ' ' || pass[b] == '\t' || pass[b] == '\r')) b++;
    while (e > b && (pass[e - 1] == ' ' || pass[e - 1] == '\t' || pass[e - 1] == '\r')) e--;
    *at = b;
    return e - b;
}

int hos_online_pass_ok(const char *path) {
    char pass[ONLINE_PASS_MAX];
    size_t at;
    return read_pass(path, pass, sizeof pass, &at) > 0;
}

static void identity_load(void) {
    char path[ONLINE_PATH_MAX], pass[ONLINE_PASS_MAX];
    if (!hos_online_real()) return;
    size_t b = 0;
    const size_t n = hos_ini_text("online_pass", path, sizeof path) ? read_pass(path, pass, sizeof pass, &b) : 0;
    s_have_ident = n && derive_identity(pass + b, n, s_code, s_secret, s_nsa);
    hos_log("online: %s", s_have_ident ? "identity from online_pass" : "no usable online_pass: the default identity");
}

int hos_online_identity(char code[16], char secret[40], char nsa[20]) {
    pthread_once(&s_ident_once, identity_load);
    if (!s_have_ident) return 0;
    strcpy(code, s_code), strcpy(secret, s_secret), strcpy(nsa, s_nsa);
    return 1;
}
