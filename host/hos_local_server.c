/* Built-in loopback offline responder for NPLN gRPC and FromSoftware HTTPS checks. */
#ifndef HOS_LOCAL_SERVER_STANDALONE
#include "hos.h"
#else
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
static void hos_log(const char *fmt, ...) { (void)fmt; }
#endif
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET ls_sock_t;
typedef int ls_socklen_t;
#define LS_INVALID_SOCK INVALID_SOCKET
#define ls_close closesocket
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int ls_sock_t;
typedef socklen_t ls_socklen_t;
#define LS_INVALID_SOCK (-1)
#define ls_close close
#endif
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

static volatile int s_active;
static volatile int s_tls_state; /* 0 = pending, 1 = ready, -1 = failed */
static int s_port;
static uint8_t s_ca_der[8192];
static size_t s_ca_len;
static SSL_CTX *s_ssl_ctx;
static ls_sock_t s_listen = LS_INVALID_SOCK;

static void ls_sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    usleep(ms * 1000u);
#endif
}

int hos_local_online_active(void) { return __atomic_load_n(&s_active, __ATOMIC_ACQUIRE); }
int hos_local_frontdoor_port(void) { return __atomic_load_n(&s_active, __ATOMIC_ACQUIRE) ? s_port : 0; }
const uint8_t *hos_local_server_ca(size_t *len) {
    if (!__atomic_load_n(&s_active, __ATOMIC_ACQUIRE)) return NULL;
    while (__atomic_load_n(&s_tls_state, __ATOMIC_ACQUIRE) == 0) ls_sleep_ms(1);
    if (__atomic_load_n(&s_tls_state, __ATOMIC_ACQUIRE) != 1 || !s_ca_len) return NULL;
    if (len) *len = s_ca_len;
    return s_ca_der;
}

static int ssl_write_all(SSL *ssl, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        int chunk = n > 65536 ? 65536 : (int)n;
        int w = SSL_write(ssl, p, chunk);
        if (w <= 0) return -1;
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

static int ssl_read_exact(SSL *ssl, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while (n > 0) {
        int r = SSL_read(ssl, p, n > 65536 ? 65536 : (int)n);
        if (r <= 0) return -1;
        p += (size_t)r;
        n -= (size_t)r;
    }
    return 0;
}

/* ---- TLS PKI (ephemeral in-memory CA + wildcard SAN leaf) ---- */

static int add_ext(X509 *cert, X509 *issuer, int nid, const char *val) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, issuer ? issuer : cert, cert, NULL, NULL, 0);
    X509_EXTENSION *ex = X509V3_EXT_conf_nid(NULL, &ctx, nid, (char *)val);
    if (!ex) return 0;
    int ok = X509_add_ext(cert, ex, -1);
    X509_EXTENSION_free(ex);
    return ok == 1;
}

static EVP_PKEY *gen_rsa_2048(void) {
    EVP_PKEY *pkey = NULL;
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    if (!ctx) return NULL;
    if (EVP_PKEY_keygen_init(ctx) <= 0 || EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) <= 0 ||
        EVP_PKEY_keygen(ctx, &pkey) <= 0) {
        EVP_PKEY_CTX_free(ctx);
        return NULL;
    }
    EVP_PKEY_CTX_free(ctx);
    return pkey;
}

static X509 *make_cert(EVP_PKEY *key, EVP_PKEY *sign_key, X509 *issuer, const char *cn, long serial, int is_ca) {
    X509 *x = X509_new();
    if (!x) return NULL;
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), serial);
    X509_gmtime_adj(X509_getm_notBefore(x), -86400L);
    X509_gmtime_adj(X509_getm_notAfter(x), 365L * 86400L);
    X509_set_pubkey(x, key);
    X509_NAME *name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)cn, -1, -1, 0);
    X509_set_issuer_name(x, issuer ? X509_get_subject_name(issuer) : name);
    int ok = 1;
    if (is_ca) {
        ok &= add_ext(x, NULL, NID_basic_constraints, "critical,CA:TRUE");
        ok &= add_ext(x, NULL, NID_key_usage, "critical,keyCertSign,cRLSign");
        ok &= add_ext(x, NULL, NID_subject_key_identifier, "hash");
    } else {
        ok &= add_ext(x, issuer, NID_basic_constraints, "CA:FALSE");
        ok &= add_ext(x, issuer, NID_subject_key_identifier, "hash");
        ok &= add_ext(x, issuer, NID_authority_key_identifier, "keyid:always,issuer");
        ok &= add_ext(x, issuer, NID_key_usage, "critical,digitalSignature,keyEncipherment");
        ok &= add_ext(x, issuer, NID_ext_key_usage, "serverAuth");
        ok &= add_ext(x, issuer, NID_subject_alt_name,
                      "DNS:*.fromsoftware-game.net,DNS:fromsoftware-game.net,"
                      "DNS:*.lp1.t.npln.srv.nintendo.net,DNS:*.t.npln.srv.nintendo.net,"
                      "DNS:*.npln.srv.nintendo.net,DNS:localhost,IP:127.0.0.1");
    }
    if (!ok || X509_sign(x, sign_key, EVP_sha256()) <= 0) {
        X509_free(x);
        return NULL;
    }
    return x;
}

static int alpn_select_cb(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                          const unsigned char *in, unsigned int inlen, void *arg) {
    (void)ssl; (void)arg;
    static const unsigned char h2[] = "h2";
    static const unsigned char h1[] = "http/1.1";
    for (unsigned int i = 0; i + 1 <= inlen;) {
        unsigned int plen = in[i++];
        if (i + plen > inlen) break;
        if (plen == 2 && memcmp(in + i, h2, 2) == 0) { *out = in + i; *outlen = 2; return SSL_TLSEXT_ERR_OK; }
        i += plen;
    }
    for (unsigned int i = 0; i + 1 <= inlen;) {
        unsigned int plen = in[i++];
        if (i + plen > inlen) break;
        if (plen == 8 && memcmp(in + i, h1, 8) == 0) { *out = in + i; *outlen = 8; return SSL_TLSEXT_ERR_OK; }
        i += plen;
    }
    return SSL_TLSEXT_ERR_NOACK;
}

static int init_tls_ctx(void) {
    EVP_PKEY *ca_key = gen_rsa_2048();
    EVP_PKEY *srv_key = gen_rsa_2048();
    X509 *ca = ca_key ? make_cert(ca_key, ca_key, NULL, "Afterglow Local", 1, 1) : NULL;
    X509 *leaf = (ca && srv_key) ? make_cert(srv_key, ca_key, ca, "fromsoftware-game.net", 2, 0) : NULL;
    SSL_CTX *ctx = leaf ? SSL_CTX_new(TLS_server_method()) : NULL;
    int ok = 0;
    if (ctx) {
        unsigned char *der = NULL;
        int dlen = i2d_X509(ca, &der);
        if (dlen > 0 && (size_t)dlen <= sizeof s_ca_der) {
            memcpy(s_ca_der, der, (size_t)dlen);
            s_ca_len = (size_t)dlen;
            SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
            if (SSL_CTX_use_certificate(ctx, leaf) == 1 && SSL_CTX_use_PrivateKey(ctx, srv_key) == 1 &&
                SSL_CTX_add_extra_chain_cert(ctx, ca) == 1) {
                ca = NULL; /* owned by ctx */
                SSL_CTX_set_alpn_select_cb(ctx, alpn_select_cb, NULL);
                s_ssl_ctx = ctx;
                ctx = NULL;
                ok = 1;
            }
        }
        OPENSSL_free(der);
    }
    if (ctx) SSL_CTX_free(ctx);
    if (leaf) X509_free(leaf);
    if (ca) X509_free(ca);
    if (srv_key) EVP_PKEY_free(srv_key);
    if (ca_key) EVP_PKEY_free(ca_key);
    return ok;
}

/* ---- HTTP/1.1 FromSoftware frontend/redirect/ping responder ---- */

static int eq_ci_prefix(const char *line, const char *key) {
    size_t n = strlen(key);
    for (size_t i = 0; i < n; i++) {
        if (!line[i] || tolower((unsigned char)line[i]) != tolower((unsigned char)key[i])) return 0;
    }
    return 1;
}

static int extract_json_type(const char *body, char *out, size_t cap) {
    const char *p = body;
    while ((p = strstr(p, "\"type\"")) != NULL) {
        p += 6;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != ':') continue;
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != '"') continue;
        p++;
        const char *e = strchr(p, '"');
        if (!e || (size_t)(e - p) >= cap) return 0;
        memcpy(out, p, (size_t)(e - p));
        out[e - p] = 0;
        return 1;
    }
    return 0;
}

static int send_http1_json(SSL *ssl, const char *extra_hdr, const char *json, int close_conn) {
    char hdr[512];
    size_t jlen = strlen(json);
    int n = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "Content-Length: %zu\r\n"
        "Connection: %s\r\n"
        "%s\r\n",
        jlen, close_conn ? "close" : "keep-alive", extra_hdr ? extra_hdr : "");
    if (n <= 0 || (size_t)n >= sizeof hdr) return -1;
    if (ssl_write_all(ssl, hdr, (size_t)n) < 0) return -1;
    return jlen ? ssl_write_all(ssl, json, jlen) : 0;
}

static uint8_t *find_crlf(uint8_t *p, size_t n) {
    for (size_t i = 0; i + 2 <= n; i++) {
        if (p[i] == '\r' && p[i + 1] == '\n') return p + i;
    }
    return NULL;
}

static int dispatch_http1(SSL *ssl, const char *target, const char *body, int close_conn) {
    char req_type[128] = "", json[2048] = "{}";
    const char *extra = NULL;
    if (strcmp(target, "/redirect") == 0) {
        snprintf(json, sizeof json, "{\"response\":{\"redirect\":\"nochange\"}}");
    } else if (strcmp(target, "/frontend/") == 0 && extract_json_type(body, req_type, sizeof req_type) &&
               strncmp(req_type, "Request", 7) == 0) {
        const char *rest = req_type + 7;
        if (strcmp(rest, "CreateSessionParams") == 0) {
            extra = "Set-Cookie: session-id=local1001; Path=/\r\n";
            snprintf(json, sizeof json,
                "{\"type\":\"ResponseCreateSessionParams\",\"value\":{\"player_id\":1001,"
                "\"player_id_with_signature\":{\"player_id_document\":\"eyJwbGF5ZXJfaWQiOjEwMDF9\","
                "\"signature_base64\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==\"},"
                "\"display_user_id\":\"LOCAL-1001\",\"user_id\":\"local-1001\",\"client_ip\":\"127.0.0.1\","
                "\"redirect_addr\":\"\",\"required_relogin_sec\":86400,\"environment_name\":\"local\","
                "\"show_environment_name_in_lobby\":false}}");
        } else if (strcmp(rest, "GetPingServerUrlsParams") == 0) {
            snprintf(json, sizeof json,
                "{\"type\":\"ResponseGetPingServerUrlsParams\",\"value\":{\"ping_servers\":["
                "{\"matching_region_id\":0,\"ping_server_url\":\"https://phx-ping-nt.fromsoftware-game.net\"},"
                "{\"matching_region_id\":1,\"ping_server_url\":\"https://phx-ping-nt.fromsoftware-game.net\"},"
                "{\"matching_region_id\":2,\"ping_server_url\":\"https://phx-ping-nt.fromsoftware-game.net\"},"
                "{\"matching_region_id\":3,\"ping_server_url\":\"https://phx-ping-nt.fromsoftware-game.net\"}]}}");
        } else if (strcmp(rest, "GetIngameNotificationsParams") == 0) {
            snprintf(json, sizeof json, "{\"type\":\"ResponseGetIngameNotificationsParams\",\"value\":{\"notifications\":[]}}");
        } else if (strcmp(rest, "GetAnnounceMessageListParams") == 0) {
            snprintf(json, sizeof json, "{\"type\":\"ResponseGetAnnounceMessageListParams\",\"value\":{\"to_all_msg\":[],\"to_player_msg\":[]}}");
        } else if (strcmp(rest, "GetPlayerRankParams") == 0) {
            snprintf(json, sizeof json, "{\"type\":\"ResponseGetPlayerRankParams\",\"value\":{\"rank\":0,\"point\":0,\"lower_limit_point\":0,\"upper_limit_point\":0,\"promotion_chance_count\":0}}");
        } else if (strcmp(rest, "CancelMatchingTicketParams") == 0) {
            snprintf(json, sizeof json, "{\"type\":\"ResponseCancelMatchingTicketParams\",\"value\":{\"matchable_player_num\":0}}");
        } else {
            snprintf(json, sizeof json, "{\"type\":\"Response%s\",\"value\":{}}", rest);
        }
    }
    return send_http1_json(ssl, extra, json, close_conn);
}

static void serve_http1(SSL *ssl, const uint8_t *pre, size_t pre_len) {
    size_t cap = 65536, len = pre_len;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return;
    if (pre_len) memcpy(buf, pre, pre_len);
    for (;;) {
        uint8_t *end = NULL;
        for (;;) {
            for (size_t i = 0; i + 4 <= len; i++) {
                if (memcmp(buf + i, "\r\n\r\n", 4) == 0) { end = buf + i + 4; break; }
            }
            if (end) break;
            if (len + 4096 > cap) {
                if (cap >= 1024 * 1024) goto done;
                cap *= 2;
                uint8_t *nb = (uint8_t *)realloc(buf, cap);
                if (!nb) goto done;
                buf = nb;
            }
            int r = SSL_read(ssl, buf + len, (int)(cap - len));
            if (r <= 0) goto done;
            len += (size_t)r;
        }
        size_t hdr_len = (size_t)(end - buf);
        char target[256] = "";
        size_t content_len = 0;
        int close_conn = 0, chunked = 0;
        buf[hdr_len - 1] = 0;
        char *line = (char *)buf;
        char *first_end = strstr(line, "\r\n");
        if (first_end) {
            *first_end = 0;
            const char *sp1 = strchr(line, ' ');
            const char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
            if (sp1 && sp2 && (size_t)(sp2 - (sp1 + 1)) < sizeof target) {
                memcpy(target, sp1 + 1, (size_t)(sp2 - (sp1 + 1)));
                target[sp2 - (sp1 + 1)] = 0;
            }
            line = first_end + 2;
        }
        while (line < (char *)buf + hdr_len - 1) {
            char *nl = strstr(line, "\r\n");
            if (nl) *nl = 0;
            if (eq_ci_prefix(line, "Content-Length:")) content_len = (size_t)strtoull(line + 15, NULL, 10);
            else if (eq_ci_prefix(line, "Connection:") && strstr(line + 11, "close")) close_conn = 1;
            else if (eq_ci_prefix(line, "Transfer-Encoding:") && strstr(line + 18, "chunked")) chunked = 1;
            if (!nl) break;
            line = nl + 2;
        }
        size_t body_off = hdr_len, body_len = 0;
        if (chunked) {
            size_t pos = hdr_len;
            uint8_t *outb = (uint8_t *)malloc(16384);
            size_t out_cap = 16384;
            if (!outb) goto done;
            for (;;) {
                uint8_t *crlf;
                while ((crlf = find_crlf(buf + pos, len - pos)) == NULL) {
                    if (len + 4096 > cap) {
                        cap *= 2;
                        uint8_t *nb = (uint8_t *)realloc(buf, cap);
                        if (!nb) { free(outb); goto done; }
                        buf = nb;
                    }
                    int r = SSL_read(ssl, buf + len, (int)(cap - len));
                    if (r <= 0) { free(outb); goto done; }
                    len += (size_t)r;
                }
                size_t csz = (size_t)strtoull((char *)(buf + pos), NULL, 16);
                if (csz > 4 * 1024 * 1024 || body_len + csz > 4 * 1024 * 1024) { free(outb); goto done; }
                pos = (size_t)(crlf - buf) + 2;
                while (len - pos < csz + 2) {
                    if (pos + csz + 2 > cap) {
                        while (cap < pos + csz + 2) cap *= 2;
                        uint8_t *nb = (uint8_t *)realloc(buf, cap);
                        if (!nb) { free(outb); goto done; }
                        buf = nb;
                    }
                    int r = SSL_read(ssl, buf + len, (int)(cap - len));
                    if (r <= 0) { free(outb); goto done; }
                    len += (size_t)r;
                }
                if (csz == 0) { pos += 2; break; }
                if (body_len + csz + 1 > out_cap) {
                    while (out_cap < body_len + csz + 1) out_cap *= 2;
                    uint8_t *no = (uint8_t *)realloc(outb, out_cap);
                    if (!no) { free(outb); goto done; }
                    outb = no;
                }
                memcpy(outb + body_len, buf + pos, csz);
                body_len += csz;
                pos += csz + 2;
            }
            outb[body_len] = 0;
            size_t rem = len - pos;
            if (rem) memmove(buf, buf + pos, rem);
            len = rem;
            int send_res = dispatch_http1(ssl, target, (char *)outb, close_conn);
            free(outb);
            if (send_res < 0 || close_conn) goto done;
            continue;
        }
        if (content_len > 4 * 1024 * 1024) goto done;
        if (body_off + content_len + 1 > cap) {
            while (cap < body_off + content_len + 1) cap *= 2;
            uint8_t *nb = (uint8_t *)realloc(buf, cap);
            if (!nb) goto done;
            buf = nb;
        }
        while (len - body_off < content_len) {
            int r = SSL_read(ssl, buf + len, (int)(cap - len));
            if (r <= 0) goto done;
            len += (size_t)r;
        }
        uint8_t saved = buf[body_off + content_len];
        buf[body_off + content_len] = 0;
        int send_res = dispatch_http1(ssl, target, (char *)(buf + body_off), close_conn);
        buf[body_off + content_len] = saved;
        size_t rem = len - (body_off + content_len);
        if (rem) memmove(buf, buf + body_off + content_len, rem);
        len = rem;
        if (send_res < 0 || close_conn) goto done;
    }
done:
    free(buf);
}

/* ---- HTTP/2 + RFC 7541 HPACK + NPLN gRPC responder ---- */

static const struct { uint32_t code; uint8_t bits; } HPACK_HUFF[256] = {
    {8184u, 13}, {8388568u, 23}, {268435426u, 28}, {268435427u, 28},
    {268435428u, 28}, {268435429u, 28}, {268435430u, 28}, {268435431u, 28},
    {268435432u, 28}, {16777194u, 24}, {1073741820u, 30}, {268435433u, 28},
    {268435434u, 28}, {1073741821u, 30}, {268435435u, 28}, {268435436u, 28},
    {268435437u, 28}, {268435438u, 28}, {268435439u, 28}, {268435440u, 28},
    {268435441u, 28}, {268435442u, 28}, {1073741822u, 30}, {268435443u, 28},
    {268435444u, 28}, {268435445u, 28}, {268435446u, 28}, {268435447u, 28},
    {268435448u, 28}, {268435449u, 28}, {268435450u, 28}, {268435451u, 28},
    {20u, 6}, {1016u, 10}, {1017u, 10}, {4090u, 12},
    {8185u, 13}, {21u, 6}, {248u, 8}, {2042u, 11},
    {1018u, 10}, {1019u, 10}, {249u, 8}, {2043u, 11},
    {250u, 8}, {22u, 6}, {23u, 6}, {24u, 6},
    {0u, 5}, {1u, 5}, {2u, 5}, {25u, 6},
    {26u, 6}, {27u, 6}, {28u, 6}, {29u, 6},
    {30u, 6}, {31u, 6}, {92u, 7}, {251u, 8},
    {32764u, 15}, {32u, 6}, {4091u, 12}, {1020u, 10},
    {8186u, 13}, {33u, 6}, {93u, 7}, {94u, 7},
    {95u, 7}, {96u, 7}, {97u, 7}, {98u, 7},
    {99u, 7}, {100u, 7}, {101u, 7}, {102u, 7},
    {103u, 7}, {104u, 7}, {105u, 7}, {106u, 7},
    {107u, 7}, {108u, 7}, {109u, 7}, {110u, 7},
    {111u, 7}, {112u, 7}, {113u, 7}, {114u, 7},
    {252u, 8}, {115u, 7}, {253u, 8}, {8187u, 13},
    {524272u, 19}, {8188u, 13}, {16380u, 14}, {34u, 6},
    {32765u, 15}, {3u, 5}, {35u, 6}, {4u, 5},
    {36u, 6}, {5u, 5}, {37u, 6}, {38u, 6},
    {39u, 6}, {6u, 5}, {116u, 7}, {117u, 7},
    {40u, 6}, {41u, 6}, {42u, 6}, {7u, 5},
    {43u, 6}, {118u, 7}, {44u, 6}, {8u, 5},
    {9u, 5}, {45u, 6}, {119u, 7}, {120u, 7},
    {121u, 7}, {122u, 7}, {123u, 7}, {32766u, 15},
    {2044u, 11}, {16381u, 14}, {8189u, 13}, {268435452u, 28},
    {1048550u, 20}, {4194258u, 22}, {1048551u, 20}, {1048552u, 20},
    {4194259u, 22}, {4194260u, 22}, {4194261u, 22}, {8388569u, 23},
    {4194262u, 22}, {8388570u, 23}, {8388571u, 23}, {8388572u, 23},
    {8388573u, 23}, {8388574u, 23}, {16777195u, 24}, {8388575u, 23},
    {16777196u, 24}, {16777197u, 24}, {4194263u, 22}, {8388576u, 23},
    {16777198u, 24}, {8388577u, 23}, {8388578u, 23}, {8388579u, 23},
    {8388580u, 23}, {2097116u, 21}, {4194264u, 22}, {8388581u, 23},
    {4194265u, 22}, {8388582u, 23}, {8388583u, 23}, {16777199u, 24},
    {4194266u, 22}, {2097117u, 21}, {1048553u, 20}, {4194267u, 22},
    {4194268u, 22}, {8388584u, 23}, {8388585u, 23}, {2097118u, 21},
    {8388586u, 23}, {4194269u, 22}, {4194270u, 22}, {16777200u, 24},
    {2097119u, 21}, {4194271u, 22}, {8388587u, 23}, {8388588u, 23},
    {2097120u, 21}, {2097121u, 21}, {4194272u, 22}, {2097122u, 21},
    {8388589u, 23}, {4194273u, 22}, {8388590u, 23}, {8388591u, 23},
    {1048554u, 20}, {4194274u, 22}, {4194275u, 22}, {4194276u, 22},
    {8388592u, 23}, {4194277u, 22}, {4194278u, 22}, {8388593u, 23},
    {67108832u, 26}, {67108833u, 26}, {1048555u, 20}, {524273u, 19},
    {4194279u, 22}, {8388594u, 23}, {4194280u, 22}, {33554412u, 25},
    {67108834u, 26}, {67108835u, 26}, {67108836u, 26}, {134217694u, 27},
    {134217695u, 27}, {67108837u, 26}, {16777201u, 24}, {33554413u, 25},
    {524274u, 19}, {2097123u, 21}, {67108838u, 26}, {134217696u, 27},
    {134217697u, 27}, {67108839u, 26}, {134217698u, 27}, {16777202u, 24},
    {2097124u, 21}, {2097125u, 21}, {67108840u, 26}, {67108841u, 26},
    {268435453u, 28}, {134217699u, 27}, {134217700u, 27}, {134217701u, 27},
    {1048556u, 20}, {16777203u, 24}, {1048557u, 20}, {2097126u, 21},
    {4194281u, 22}, {2097127u, 21}, {2097128u, 21}, {8388595u, 23},
    {4194282u, 22}, {4194283u, 22}, {33554414u, 25}, {33554415u, 25},
    {16777204u, 24}, {16777205u, 24}, {67108842u, 26}, {8388596u, 23},
    {67108843u, 26}, {134217702u, 27}, {67108844u, 26}, {67108845u, 26},
    {134217703u, 27}, {134217704u, 27}, {134217705u, 27}, {134217706u, 27},
    {134217707u, 27}, {268435454u, 28}, {134217708u, 27}, {134217709u, 27},
    {134217710u, 27}, {134217711u, 27}, {134217712u, 27}, {67108846u, 26},
};

static const struct { const char *name; const char *val; } HPACK_STATIC[61] = {
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""},
};

typedef struct {
    char name[128];
    char val[512];
} HpackEntry;

typedef struct {
    HpackEntry entries[128];
    size_t count;
    size_t cur_bytes;
    size_t max_bytes;
} HpackDyn;

static void hpack_dyn_evict(HpackDyn *d) {
    while (d->count > 0 && d->cur_bytes > d->max_bytes) {
        d->count--;
        d->cur_bytes -= strlen(d->entries[d->count].name) + strlen(d->entries[d->count].val) + 32;
    }
}

static void hpack_dyn_push(HpackDyn *d, const char *name, const char *val) {
    size_t esz = strlen(name) + strlen(val) + 32;
    if (esz > d->max_bytes) { d->count = 0; d->cur_bytes = 0; return; }
    while (d->count > 0 && (d->cur_bytes + esz > d->max_bytes || d->count >= 128)) {
        d->count--;
        d->cur_bytes -= strlen(d->entries[d->count].name) + strlen(d->entries[d->count].val) + 32;
    }
    if (d->count > 0) memmove(&d->entries[1], &d->entries[0], d->count * sizeof(HpackEntry));
    snprintf(d->entries[0].name, sizeof d->entries[0].name, "%s", name);
    snprintf(d->entries[0].val, sizeof d->entries[0].val, "%s", val);
    d->count++;
    d->cur_bytes += esz;
}

static int hpack_lookup(const HpackDyn *d, uint32_t idx, const char **name, const char **val) {
    if (idx >= 1 && idx <= 61) {
        *name = HPACK_STATIC[idx - 1].name;
        *val = HPACK_STATIC[idx - 1].val;
        return 1;
    }
    if (idx >= 62 && (size_t)(idx - 62) < d->count) {
        const HpackEntry *e = &d->entries[idx - 62];
        *name = e->name;
        *val = e->val;
        return 1;
    }
    return 0;
}

static int hpack_decode_int(const uint8_t **p, const uint8_t *end, int prefix_bits, uint32_t *out) {
    if (*p >= end) return 0;
    uint32_t mask = (1u << prefix_bits) - 1u;
    uint32_t v = (*(*p)++) & mask;
    if (v < mask) { *out = v; return 1; }
    uint32_t m = 0;
    while (*p < end) {
        uint8_t b = *(*p)++;
        if (m >= 28) return 0;
        v += (uint32_t)(b & 0x7f) << m;
        m += 7;
        if (!(b & 0x80)) { *out = v; return 1; }
    }
    return 0;
}

static int hpack_huff_decode(const uint8_t *src, size_t len, char *out, size_t cap) {
    uint64_t acc = 0;
    int bits = 0;
    size_t oi = 0;
    for (size_t i = 0; i < len; i++) {
        if (bits > 32) return 0;
        acc = (acc << 8) | src[i];
        bits += 8;
        while (bits >= 5) {
            int matched = 0;
            for (int sym = 0; sym < 256; sym++) {
                int bl = HPACK_HUFF[sym].bits;
                if (bl <= bits) {
                    uint64_t mask = (1ULL << bl) - 1ULL;
                    if ((uint32_t)((acc >> (bits - bl)) & mask) == HPACK_HUFF[sym].code) {
                        if (oi + 1 >= cap) return 0;
                        out[oi++] = (char)sym;
                        bits -= bl;
                        matched = 1;
                        break;
                    }
                }
            }
            if (!matched) break;
        }
    }
    if (bits > 7) return 0;
    if (bits > 0 && (acc & ((1ULL << bits) - 1ULL)) != ((1ULL << bits) - 1ULL)) return 0;
    out[oi] = 0;
    return 1;
}

static int hpack_decode_str(const uint8_t **p, const uint8_t *end, char *out, size_t cap) {
    if (*p >= end) return 0;
    int huff = (**p & 0x80) != 0;
    uint32_t slen = 0;
    if (!hpack_decode_int(p, end, 7, &slen) || (size_t)(end - *p) < slen) return 0;
    const uint8_t *s = *p;
    *p += slen;
    if (huff) return hpack_huff_decode(s, slen, out, cap);
    size_t copy = slen < cap - 1 ? slen : cap - 1;
    memcpy(out, s, copy);
    out[copy] = 0;
    return 1;
}

static void hpack_parse_headers(HpackDyn *d, const uint8_t *blk, size_t len, char *path_out, size_t path_cap) {
    const uint8_t *p = blk, *end = blk + len;
    while (p < end) {
        uint8_t b = *p;
        char name[128] = "", val[512] = "";
        if (b & 0x80) {
            uint32_t idx = 0;
            if (!hpack_decode_int(&p, end, 7, &idx)) break;
            const char *kn = NULL, *kv = NULL;
            if (hpack_lookup(d, idx, &kn, &kv)) {
                snprintf(name, sizeof name, "%s", kn);
                snprintf(val, sizeof val, "%s", kv);
            }
        } else if ((b & 0xc0) == 0x40) {
            uint32_t idx = 0;
            if (!hpack_decode_int(&p, end, 6, &idx)) break;
            if (idx == 0) { if (!hpack_decode_str(&p, end, name, sizeof name)) break; }
            else {
                const char *kn = NULL, *kv = NULL;
                if (hpack_lookup(d, idx, &kn, &kv)) snprintf(name, sizeof name, "%s", kn);
            }
            if (!hpack_decode_str(&p, end, val, sizeof val)) break;
            hpack_dyn_push(d, name, val);
        } else if ((b & 0xe0) == 0x20) {
            uint32_t nsz = 0;
            if (!hpack_decode_int(&p, end, 5, &nsz)) break;
            d->max_bytes = nsz > 4096 ? 4096 : nsz;
            hpack_dyn_evict(d);
            continue;
        } else {
            uint32_t idx = 0;
            if (!hpack_decode_int(&p, end, 4, &idx)) break;
            if (idx == 0) { if (!hpack_decode_str(&p, end, name, sizeof name)) break; }
            else {
                const char *kn = NULL, *kv = NULL;
                if (hpack_lookup(d, idx, &kn, &kv)) snprintf(name, sizeof name, "%s", kn);
            }
            if (!hpack_decode_str(&p, end, val, sizeof val)) break;
        }
        if (strcmp(name, ":path") == 0) snprintf(path_out, path_cap, "%s", val);
    }
}

/* Minimal protobuf wire encoder & field-1 reader. */

static size_t pb_varint(uint8_t *out, uint64_t v) {
    size_t n = 0;
    do {
        uint8_t b = (uint8_t)(v & 0x7f);
        v >>= 7;
        if (v) b |= 0x80;
        out[n++] = b;
    } while (v);
    return n;
}

static size_t pb_bytes_field(uint8_t *out, int fno, const void *data, size_t len) {
    size_t n = pb_varint(out, ((uint64_t)fno << 3) | 2u);
    n += pb_varint(out + n, len);
    if (len) memcpy(out + n, data, len);
    return n + len;
}

static size_t pb_str_field(uint8_t *out, int fno, const char *s) {
    return pb_bytes_field(out, fno, s, strlen(s));
}

static int pb_read_first_str(const uint8_t *p, size_t len, int target_fno, char *out, size_t cap) {
    size_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0, shift = 0;
        while (pos < len) {
            uint8_t b = p[pos++];
            tag |= (uint64_t)(b & 0x7f) << shift;
            shift += 7;
            if (!(b & 0x80)) break;
        }
        int fno = (int)(tag >> 3), wire = (int)(tag & 7);
        if (wire == 0) {
            while (pos < len && (p[pos++] & 0x80)) {}
        } else if (wire == 1) {
            pos += 8;
        } else if (wire == 2) {
            uint64_t flen = 0; shift = 0;
            while (pos < len) {
                uint8_t b = p[pos++];
                flen |= (uint64_t)(b & 0x7f) << shift;
                shift += 7;
                if (!(b & 0x80)) break;
            }
            if (flen > (uint64_t)(len - pos)) break;
            if (fno == target_fno) {
                size_t copy = flen < cap - 1 ? (size_t)flen : cap - 1;
                memcpy(out, p + pos, copy);
                out[copy] = 0;
                return 1;
            }
            pos += (size_t)flen;
        } else if (wire == 5) {
            pos += 4;
        } else break;
    }
    return 0;
}

static int h2_send_frame(SSL *ssl, uint8_t type, uint8_t flags, uint32_t sid, const void *pay, size_t len) {
    uint8_t hdr[9];
    hdr[0] = (uint8_t)((len >> 16) & 0xff);
    hdr[1] = (uint8_t)((len >> 8) & 0xff);
    hdr[2] = (uint8_t)(len & 0xff);
    hdr[3] = type;
    hdr[4] = flags;
    hdr[5] = (uint8_t)((sid >> 24) & 0x7f);
    hdr[6] = (uint8_t)((sid >> 16) & 0xff);
    hdr[7] = (uint8_t)((sid >> 8) & 0xff);
    hdr[8] = (uint8_t)(sid & 0xff);
    if (ssl_write_all(ssl, hdr, 9) < 0) return -1;
    return len ? ssl_write_all(ssl, pay, len) : 0;
}

static size_t hpack_lit(uint8_t *out, const char *name, const char *val) {
    size_t nl = strlen(name), vl = strlen(val), pos = 0;
    out[pos++] = 0x00;
    pos += pb_varint(out + pos, nl);
    memcpy(out + pos, name, nl); pos += nl;
    pos += pb_varint(out + pos, vl);
    memcpy(out + pos, val, vl); pos += vl;
    return pos;
}

static int grpc_send_unary(SSL *ssl, uint32_t sid, const uint8_t *pb, size_t pb_len) {
    uint8_t h1[128], h2b[128];
    size_t p1 = 0, p2 = 0;
    h1[p1++] = 0x88; /* :status 200 */
    p1 += hpack_lit(h1 + p1, "content-type", "application/grpc");
    if (h2_send_frame(ssl, 1, 0x04, sid, h1, p1) < 0) return -1;
    uint8_t *frame = (uint8_t *)malloc(5 + pb_len);
    if (!frame) return -1;
    frame[0] = 0;
    frame[1] = (uint8_t)((pb_len >> 24) & 0xff);
    frame[2] = (uint8_t)((pb_len >> 16) & 0xff);
    frame[3] = (uint8_t)((pb_len >> 8) & 0xff);
    frame[4] = (uint8_t)(pb_len & 0xff);
    if (pb_len) memcpy(frame + 5, pb, pb_len);
    int r = h2_send_frame(ssl, 0, 0x00, sid, frame, 5 + pb_len);
    free(frame);
    if (r < 0) return -1;
    p2 += hpack_lit(h2b + p2, "grpc-status", "0");
    p2 += hpack_lit(h2b + p2, "grpc-message", "");
    return h2_send_frame(ssl, 1, 0x05, sid, h2b, p2);
}

static int grpc_send_stream_open(SSL *ssl, uint32_t sid) {
    uint8_t h1[128], empty[5] = {0, 0, 0, 0, 0};
    size_t p1 = 0;
    h1[p1++] = 0x88;
    p1 += hpack_lit(h1 + p1, "content-type", "application/grpc");
    if (h2_send_frame(ssl, 1, 0x04, sid, h1, p1) < 0) return -1;
    return h2_send_frame(ssl, 0, 0x00, sid, empty, sizeof empty);
}

static int build_auth_reply(const uint8_t *req_pb, size_t req_len, uint8_t *out, size_t cap, size_t *out_len) {
    char raw[128] = "", uname[192];
    pb_read_first_str(req_pb, req_len, 1, raw, sizeof raw);
    if (strncmp(raw, "tenants/", 8) == 0 && strstr(raw, "/users/")) snprintf(uname, sizeof uname, "%s", raw);
    else if (strncmp(raw, "tenants/", 8) == 0) snprintf(uname, sizeof uname, "%s/users/local-1001", raw);
    else snprintf(uname, sizeof uname, "tenants/t-2812e67e-lp1/users/local-1001");
    static const char jwt[] = "eyJhbGciOiJub25lIn0.eyJzdWIiOiJsb2NhbC0xMDAxIiwiZXhwIjo0MTAyNDQ0ODAwfQ.";
    uint8_t ts[16], dur[16], usr[512], tok[512];
    size_t ts_len = 0, dur_len = 0, usr_len = 0, tok_len = 0;
    ts[ts_len++] = 0x08; ts_len += pb_varint(ts + ts_len, 1700000000ULL);
    dur[dur_len++] = 0x08; dur_len += pb_varint(dur + dur_len, 86400ULL);
    usr_len += pb_str_field(usr + usr_len, 1, uname);
    usr_len += pb_str_field(usr + usr_len, 2, "E");
    usr_len += pb_bytes_field(usr + usr_len, 3, ts, ts_len);
    usr_len += pb_bytes_field(usr + usr_len, 4, ts, ts_len);
    tok_len += pb_str_field(tok + tok_len, 1, uname);
    tok_len += pb_str_field(tok + tok_len, 2, jwt);
    tok_len += pb_str_field(tok + tok_len, 3, "refresh-local-1001");
    tok_len += pb_bytes_field(tok + tok_len, 4, dur, dur_len);
    size_t n = 0;
    if (20 + usr_len + tok_len > cap) return 0;
    n += pb_bytes_field(out + n, 1, usr, usr_len);
    n += pb_bytes_field(out + n, 2, tok, tok_len);
    *out_len = n;
    return 1;
}

static int dispatch_grpc(SSL *ssl, uint32_t sid, const char *path, const uint8_t *buf, size_t len) {
    const uint8_t *pb = (len >= 5) ? (buf + 5) : buf;
    size_t pb_len = (len >= 5) ? (len - 5) : 0;
    uint32_t msg_len = (len >= 5) ? (((uint32_t)buf[1] << 24) | ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 8) | buf[4]) : 0;
    if (msg_len <= pb_len) pb_len = msg_len;
    if (strstr(path, "SubscribeFriendUsers") || strstr(path, "SubscribePresences") || strstr(path, "SubscribeMaintenance")) {
        return grpc_send_stream_open(ssl, sid);
    }
    if (strstr(path, "IssuePrearrangedUserToken") || strstr(path, "RefreshToken")) {
        uint8_t reply[1200];
        size_t rlen = 0;
        if (!build_auth_reply(pb, pb_len, reply, sizeof reply, &rlen)) return -1;
        return grpc_send_unary(ssl, sid, reply, rlen);
    }
    return grpc_send_unary(ssl, sid, (const uint8_t *)"", 0);
}

#define H2_MAX_STREAMS 64
#define H2_MAX_BUF (1024u * 1024u)
typedef struct {
    uint32_t sid;
    char path[256];
    uint8_t *hdr_buf;
    size_t hdr_len;
    uint8_t *data_buf;
    size_t data_len, data_cap;
    int active;
    int pending_end_stream;
} H2Stream;

static H2Stream *h2_stream_get(H2Stream *streams, uint32_t sid, int create) {
    H2Stream *free_slot = NULL;
    for (int i = 0; i < H2_MAX_STREAMS; i++) {
        if (streams[i].active && streams[i].sid == sid) return &streams[i];
        if (!streams[i].active && !free_slot) free_slot = &streams[i];
    }
    if (!create || !free_slot) return NULL;
    memset(free_slot, 0, sizeof *free_slot);
    free_slot->sid = sid;
    free_slot->active = 1;
    return free_slot;
}

static void h2_stream_free(H2Stream *s) {
    free(s->hdr_buf);
    free(s->data_buf);
    memset(s, 0, sizeof *s);
}

static void serve_http2(SSL *ssl, const uint8_t *pre, size_t pre_len) {
    static const char PREFACE[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    uint8_t pref[24];
    if (pre_len >= 24) memcpy(pref, pre, 24);
    else {
        memcpy(pref, pre, pre_len);
        if (ssl_read_exact(ssl, pref + pre_len, 24 - pre_len) < 0) return;
    }
    if (memcmp(pref, PREFACE, 24) != 0) return;
    uint8_t init_settings[12] = {
        0x00, 0x03, 0x00, 0x00, 0x00, 0x64,
        0x00, 0x04, 0x00, 0x10, 0x00, 0x00,
    };
    if (h2_send_frame(ssl, 4, 0, 0, init_settings, sizeof init_settings) < 0) return;
    uint8_t win_inc[4] = {0x00, 0x0f, 0x00, 0x01};
    if (h2_send_frame(ssl, 8, 0, 0, win_inc, 4) < 0) return;

    HpackDyn *dyn = (HpackDyn *)calloc(1, sizeof *dyn);
    H2Stream *streams = (H2Stream *)calloc(H2_MAX_STREAMS, sizeof *streams);
    if (!dyn || !streams) { free(dyn); free(streams); return; }
    dyn->max_bytes = 4096;

    size_t extra_off = pre_len > 24 ? 24 : pre_len;
    size_t extra_len = pre_len > 24 ? pre_len - 24 : 0;
    uint32_t cont_sid = 0;

    for (;;) {
        uint8_t fhdr[9];
        if (extra_len >= 9) {
            memcpy(fhdr, pre + extra_off, 9);
            extra_off += 9; extra_len -= 9;
        } else {
            if (extra_len) memcpy(fhdr, pre + extra_off, extra_len);
            if (ssl_read_exact(ssl, fhdr + extra_len, 9 - extra_len) < 0) break;
            extra_len = 0;
        }
        uint32_t flen = ((uint32_t)fhdr[0] << 16) | ((uint32_t)fhdr[1] << 8) | fhdr[2];
        uint8_t ftype = fhdr[3], fflags = fhdr[4];
        uint32_t sid = (((uint32_t)fhdr[5] << 24) | ((uint32_t)fhdr[6] << 16) | ((uint32_t)fhdr[7] << 8) | fhdr[8]) & 0x7fffffffu;
        if (flen > 2 * 1024 * 1024) break;
        uint8_t *pay = flen ? (uint8_t *)malloc(flen) : NULL;
        if (flen && !pay) break;
        if (flen) {
            size_t take = extra_len < flen ? extra_len : flen;
            if (take) { memcpy(pay, pre + extra_off, take); extra_off += take; extra_len -= take; }
            if (take < flen && ssl_read_exact(ssl, pay + take, flen - take) < 0) { free(pay); break; }
        }

        if (ftype == 4) {
            if (!(fflags & 0x01) && h2_send_frame(ssl, 4, 0x01, 0, NULL, 0) < 0) { free(pay); break; }
        } else if (ftype == 6) {
            if (!(fflags & 0x01) && flen == 8 && h2_send_frame(ssl, 6, 0x01, 0, pay, 8) < 0) { free(pay); break; }
        } else if (ftype == 7) {
            free(pay); break;
        } else if (ftype == 3) {
            H2Stream *s = h2_stream_get(streams, sid, 0);
            if (s) h2_stream_free(s);
        } else if (ftype == 1 || ftype == 9) {
            uint32_t use_sid = ftype == 9 ? cont_sid : sid;
            H2Stream *s = h2_stream_get(streams, use_sid, ftype == 1);
            if (s) {
                size_t off = 0, end = flen;
                if (ftype == 1) {
                    if ((fflags & 0x08) && off < end) { uint8_t pad = pay[off++]; if (pad <= end - off) end -= pad; else end = off; }
                    if ((fflags & 0x20) && off + 5 <= end) off += 5;
                    if (fflags & 0x01) s->pending_end_stream = 1;
                }
                if (end > off) {
                    size_t chunk = end - off;
                    if (chunk > H2_MAX_BUF - s->hdr_len) { free(pay); break; }
                    uint8_t *nh = (uint8_t *)realloc(s->hdr_buf, s->hdr_len + chunk);
                    if (!nh) { free(pay); break; }
                    s->hdr_buf = nh;
                    memcpy(s->hdr_buf + s->hdr_len, pay + off, chunk);
                    s->hdr_len += chunk;
                }
                cont_sid = (fflags & 0x04) ? 0 : use_sid;
                if (fflags & 0x04) {
                    hpack_parse_headers(dyn, s->hdr_buf, s->hdr_len, s->path, sizeof s->path);
                    free(s->hdr_buf); s->hdr_buf = NULL; s->hdr_len = 0;
                    if (s->pending_end_stream) {
                        int r = dispatch_grpc(ssl, use_sid, s->path, s->data_buf, s->data_len);
                        if (!strstr(s->path, "Subscribe")) h2_stream_free(s);
                        if (r < 0) { free(pay); break; }
                    }
                }
            }
        } else if (ftype == 0 && sid > 0) {
            size_t off = 0, end = flen;
            if ((fflags & 0x08) && off < end) { uint8_t pad = pay[off++]; if (pad <= end - off) end -= pad; else end = off; }
            H2Stream *s = h2_stream_get(streams, sid, 0);
            if (s && end > off) {
                size_t dlen = end - off;
                if (dlen > H2_MAX_BUF - s->data_len) { free(pay); break; }
                if (s->data_len + dlen > s->data_cap) {
                    size_t ncap = s->data_cap ? s->data_cap * 2 : 4096;
                    while (ncap < s->data_len + dlen) ncap *= 2;
                    uint8_t *nd = (uint8_t *)realloc(s->data_buf, ncap);
                    if (!nd) { free(pay); break; }
                    s->data_buf = nd;
                    s->data_cap = ncap;
                }
                if (s->data_len + dlen <= s->data_cap) { memcpy(s->data_buf + s->data_len, pay + off, dlen); s->data_len += dlen; }
                uint8_t wu[4] = {(uint8_t)((dlen >> 24) & 0x7f), (uint8_t)((dlen >> 16) & 0xff), (uint8_t)((dlen >> 8) & 0xff), (uint8_t)(dlen & 0xff)};
                (void)h2_send_frame(ssl, 8, 0, 0, wu, 4);
                (void)h2_send_frame(ssl, 8, 0, sid, wu, 4);
            }
            if (s && (fflags & 0x01)) {
                int r = dispatch_grpc(ssl, sid, s->path, s->data_buf, s->data_len);
                if (!strstr(s->path, "Subscribe")) h2_stream_free(s);
                if (r < 0) { free(pay); break; }
            }
        }
        free(pay);
    }
    for (int i = 0; i < H2_MAX_STREAMS; i++) if (streams[i].active) h2_stream_free(&streams[i]);
    free(streams);
    free(dyn);
}

/* ---- TLS listener and worker threads ---- */

static void handle_client(ls_sock_t fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    SSL *ssl = SSL_new(s_ssl_ctx);
    if (!ssl) { ls_close(fd); return; }
    SSL_set_fd(ssl, (int)fd);
    if (SSL_accept(ssl) == 1) {
        const unsigned char *proto = NULL;
        unsigned int plen = 0;
        SSL_get0_alpn_selected(ssl, &proto, &plen);
        if (proto && plen == 2 && memcmp(proto, "h2", 2) == 0) {
            serve_http2(ssl, NULL, 0);
        } else {
            uint8_t first[24];
            int n = SSL_read(ssl, first, sizeof first);
            if (n > 0) {
                if ((size_t)n >= 4 && memcmp(first, "PRI ", 4) == 0) serve_http2(ssl, first, (size_t)n);
                else serve_http1(ssl, first, (size_t)n);
            }
        }
    } else {
        ERR_clear_error();
    }
    SSL_shutdown(ssl);
    SSL_free(ssl);
    ls_close(fd);
}

static int ensure_tls_ready(void) {
    int ok = init_tls_ctx();
    __atomic_store_n(&s_tls_state, ok ? 1 : -1, __ATOMIC_RELEASE);
    if (!ok) {
        hos_log("net: offline local server TLS setup failed");
        __atomic_store_n(&s_active, 0, __ATOMIC_RELEASE);
        ls_sock_t ls = s_listen;
        s_listen = LS_INVALID_SOCK;
        if (ls != LS_INVALID_SOCK) ls_close(ls);
    }
    return ok;
}

#ifdef _WIN32
static DWORD WINAPI client_thread(LPVOID arg) { handle_client((ls_sock_t)(uintptr_t)arg); return 0; }
static DWORD WINAPI accept_thread(LPVOID arg) {
    (void)arg;
    if (!ensure_tls_ready()) return 0;
    for (;;) {
        ls_sock_t c = accept(s_listen, NULL, NULL);
        if (c == LS_INVALID_SOCK) break;
        HANDLE h = CreateThread(NULL, 0, client_thread, (LPVOID)(uintptr_t)c, 0, NULL);
        if (h) CloseHandle(h); else ls_close(c);
    }
    return 0;
}
#else
static void *client_thread(void *arg) { handle_client((ls_sock_t)(intptr_t)arg); return NULL; }
static void *accept_thread(void *arg) {
    (void)arg;
    if (!ensure_tls_ready()) return NULL;
    for (;;) {
        ls_sock_t c = accept(s_listen, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR) continue;
            break;
        }
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &a, client_thread, (void *)(intptr_t)c) != 0) ls_close(c);
        pthread_attr_destroy(&a);
    }
    return NULL;
}
#endif

static int non_empty_env(const char *k) {
    const char *v = getenv(k);
    return v && *v;
}

int hos_local_server_init(void) {
    static int inited;
    if (__atomic_exchange_n(&inited, 1, __ATOMIC_ACQ_REL)) return hos_local_online_active();
    const char *knob = getenv("HOS_LOCAL_SERVER");
    if (knob && *knob == '0') return 0;
    if (non_empty_env("HOS_FORCE_ONLINE") || non_empty_env("HOS_NPLN_CA") ||
        non_empty_env("HOS_FRONTDOOR_PORT") || non_empty_env("EDEN_NX2_PLUGIN")) {
        return 0;
    }
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
#endif
    ls_sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == LS_INVALID_SOCK) return 0;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 16) != 0) {
        ls_close(fd);
        hos_log("net: offline local server bind failed");
        return 0;
    }
    ls_socklen_t alen = sizeof addr;
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) { ls_close(fd); return 0; }
    s_port = ntohs(addr.sin_port);
    s_listen = fd;
    __atomic_store_n(&s_active, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    HANDLE th = CreateThread(NULL, 0, accept_thread, NULL, 0, NULL);
    if (!th) { __atomic_store_n(&s_active, 0, __ATOMIC_RELEASE); ls_close(fd); s_listen = LS_INVALID_SOCK; return 0; }
    CloseHandle(th);
#else
    pthread_t th;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &a, accept_thread, NULL) != 0) {
        __atomic_store_n(&s_active, 0, __ATOMIC_RELEASE);
        pthread_attr_destroy(&a);
        ls_close(fd);
        s_listen = LS_INVALID_SOCK;
        return 0;
    }
    pthread_attr_destroy(&a);
#endif
    hos_log("net: offline local server listening on 127.0.0.1:%d (no external online server configured)", s_port);
    return 1;
}
