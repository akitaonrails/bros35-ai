// TLS on the host: see tls.h.
#include "tls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET hsock;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#else
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int hsock;
#define BAD_SOCK (-1)
#define sock_close close
#endif

#include <pthread.h>

extern const char *rt_version(void);  // runtime/ui/launcher.mm

static pthread_once_t g_net_once = PTHREAD_ONCE_INIT;
static void net_once(void) {
#ifdef _WIN32
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w)) LOG("[net] Winsock didn't start (%d)\n", WSAGetLastError());
#endif
}
void net_host_init(void) { pthread_once(&g_net_once, net_once); }

uint32_t net_local_ipv4(void) {
    net_host_init();
    hsock s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == BAD_SOCK) return 0;
    struct sockaddr_in to = {0}, me = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(9);
    to.sin_addr.s_addr = htonl(0x33B21DC2);  // (any public address: a UDP "connect" only picks the route)
    socklen_t ml = sizeof me;
    uint32_t ip = 0;
    if (connect(s, (struct sockaddr *)&to, sizeof to) == 0 && getsockname(s, (struct sockaddr *)&me, &ml) == 0)
        ip = me.sin_addr.s_addr;
    sock_close(s);
    return ip;
}

size_t b64url(const unsigned char *in, size_t n, char *out, size_t outn) {
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t k = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)in[i] << 16 | (i + 1 < n ? (unsigned)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        int chars = i + 2 < n ? 4 : i + 1 < n ? 3 : 2;
        for (int c = 0; c < chars; c++)
            if (k + 1 < outn) out[k++] = t[(v >> (18 - 6 * c)) & 63];
    }
    if (outn) out[k < outn ? k : outn - 1] = 0;
    return k;
}

// (a TCP connection to host:port, with send/receive time limits; BAD_SOCK and err on failure)
static hsock tcp_connect(const char *host, int port, int timeout_s, char *err, size_t errn) {
    net_host_init();
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", port);
    int g = getaddrinfo(host, ps, &hints, &res);
    if (g || !res) {
        snprintf(err, errn, "couldn't find %s (no internet connection?)", host);
        return BAD_SOCK;
    }
    hsock s = BAD_SOCK;
    for (struct addrinfo *a = res; a && s == BAD_SOCK; a = a->ai_next) {
        s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s == BAD_SOCK) continue;
#ifdef _WIN32
        DWORD ms = (DWORD)timeout_s * 1000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&ms, sizeof ms);
#else
        struct timeval tv = {timeout_s, 0};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
        if (connect(s, a->ai_addr, (int)a->ai_addrlen) != 0) sock_close(s), s = BAD_SOCK;
    }
    freeaddrinfo(res);
    if (s == BAD_SOCK) snprintf(err, errn, "couldn't connect to %s", host);
    return s;
}

#ifdef HAVE_OPENSSL
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

bool tls_available(void) { return true; }

// the system's trusted roots: the Windows certificate store, else OpenSSL's default places and the usual bundle files
static void load_system_roots(SSL_CTX *ctx) {
#ifdef _WIN32
    if (SSL_CTX_load_verify_store(ctx, "org.openssl.winstore:") == 1) return;
#endif
    SSL_CTX_set_default_verify_paths(ctx);
    static const char *const bundles[] = {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
                                          "/etc/ssl/cert.pem", "/etc/ssl/ca-bundle.pem"};
    for (size_t i = 0; i < sizeof bundles / sizeof *bundles; i++) SSL_CTX_load_verify_locations(ctx, bundles[i], NULL);
    ERR_clear_error();
}

static SSL_CTX *g_web_ctx;
static pthread_once_t g_web_once = PTHREAD_ONCE_INIT;
static void web_ctx_once(void) {
    g_web_ctx = SSL_CTX_new(TLS_client_method());
    if (!g_web_ctx) return;
    SSL_CTX_set_min_proto_version(g_web_ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(g_web_ctx, SSL_VERIFY_PEER, NULL);
    load_system_roots(g_web_ctx);
}

// "chunked" transfer coding, decoded in place; returns the new length
static size_t unchunk(char *b, size_t n) {
    size_t r = 0, w = 0;
    while (r < n) {
        size_t len = (size_t)strtoul(b + r, NULL, 16);
        char *nl = memchr(b + r, '\n', n - r);
        if (!nl) break;
        r = (size_t)(nl - b) + 1;
        if (!len || r + len > n) break;
        memmove(b + w, b + r, len);
        w += len, r += len;
        while (r < n && (b[r] == '\r' || b[r] == '\n')) r++;
    }
    b[w] = 0;
    return w;
}

bool https_request(const char *method, const char *host, const char *path, const char *bearer, const char *extra,
                   const char *ctype, const char *body, HttpResp *r, char *err, size_t errn) {
    memset(r, 0, sizeof *r);
    pthread_once(&g_web_once, web_ctx_once);
    if (!g_web_ctx) { snprintf(err, errn, "TLS isn't available"); return false; }
    hsock s = tcp_connect(host, 443, 20, err, errn);
    if (s == BAD_SOCK) return false;
    SSL *ssl = SSL_new(g_web_ctx);
    bool ok = false;
    char *req = NULL, *buf = NULL;
    if (!ssl) goto done;
    SSL_set_tlsext_host_name(ssl, host);
    SSL_set1_host(ssl, host);
    SSL_set_fd(ssl, (int)s);
    if (SSL_connect(ssl) != 1) {
        long v = SSL_get_verify_result(ssl);
        if (v != X509_V_OK) snprintf(err, errn, "%s's certificate didn't check out (%s)", host, X509_verify_cert_error_string(v));
        else snprintf(err, errn, "the secure connection to %s failed", host);
        goto done;
    }
    size_t blen = body ? strlen(body) : 0;
    size_t cap = 1024 + blen + (bearer ? strlen(bearer) : 0) + (extra ? strlen(extra) : 0);
    req = malloc(cap);
    int hl = snprintf(req, cap,
                      "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: bros35/%s\r\nAccept: application/json\r\n"
                      "Connection: close\r\n%s%s%s%s%s%s%s",
                      method, path, host, rt_version(), bearer ? "Authorization: Bearer " : "", bearer ? bearer : "",
                      bearer ? "\r\n" : "", body ? "Content-Type: " : "", body ? (ctype ? ctype : "application/json") : "",
                      body ? "\r\n" : "", extra ? extra : "");
    hl += snprintf(req + hl, cap - (size_t)hl, "Content-Length: %zu\r\n\r\n", blen);
    if (body) memcpy(req + hl, body, blen), hl += (int)blen;
    if (SSL_write(ssl, req, hl) != hl) { snprintf(err, errn, "couldn't send to %s", host); goto done; }
    size_t n = 0, bcap = 16384;
    buf = malloc(bcap);
    for (;;) {
        if (n + 4096 + 1 > bcap) {
            if (bcap >= (8u << 20)) break;  // (an answer this big isn't the account API's)
            buf = realloc(buf, bcap *= 2);
        }
        int got = SSL_read(ssl, buf + n, (int)(bcap - n - 1));
        if (got <= 0) break;
        n += (size_t)got;
    }
    buf[n] = 0;
    char *hend = strstr(buf, "\r\n\r\n");
    if (strncmp(buf, "HTTP/", 5) || !hend) { snprintf(err, errn, "%s gave no answer", host); goto done; }
    const char *sp = strchr(buf, ' ');
    r->status = sp ? atoi(sp + 1) : 0;
    *hend = 0;
    bool chunked = false;
    for (char *h = buf; (h = strchr(h, '\n')); h++)
        if (!strncasecmp(h + 1, "transfer-encoding:", 18) && strstr(h, "chunked")) chunked = true;
    size_t off = (size_t)(hend + 4 - buf);
    r->len = n - off;
    r->body = malloc(r->len + 1);
    memcpy(r->body, buf + off, r->len);
    r->body[r->len] = 0;
    if (chunked) r->len = unchunk(r->body, r->len);
    ok = true;
done:
    if (ssl) SSL_shutdown(ssl), SSL_free(ssl);
    sock_close(s);
    free(req);
    free(buf);
    ERR_clear_error();
    return ok;
}

#include <openssl/rand.h>
bool tls_random(void *out, size_t n) { return RAND_bytes(out, (int)n) == 1; }
bool tls_sha256(const void *in, size_t n, unsigned char out[32]) {
    unsigned int ol = 32;
    return EVP_Digest(in, n, out, &ol, EVP_sha256(), NULL) == 1;
}

static EVP_PKEY *g_jwt_key;
static pthread_once_t g_jwt_once = PTHREAD_ONCE_INIT;
static void jwt_key_once(void) { g_jwt_key = EVP_PKEY_Q_keygen(NULL, NULL, "RSA", (size_t)2048); }

bool jwt_rs256(const char *header_json, const char *payload_json, char *out, size_t n) {
    pthread_once(&g_jwt_once, jwt_key_once);
    if (!g_jwt_key) return false;
    size_t hl = strlen(header_json), pl = strlen(payload_json);
    char *msg = malloc((hl + pl) * 2 + 16);
    size_t k = b64url((const unsigned char *)header_json, hl, msg, hl * 2 + 8);
    msg[k++] = '.';
    k += b64url((const unsigned char *)payload_json, pl, msg + k, pl * 2 + 8);
    unsigned char sig[512];
    size_t sl = sizeof sig;
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    bool ok = md && EVP_DigestSignInit(md, NULL, EVP_sha256(), NULL, g_jwt_key) == 1 &&
              EVP_DigestSign(md, sig, &sl, (const unsigned char *)msg, k) == 1;
    EVP_MD_CTX_free(md);
    if (ok) {
        char s64[700];
        b64url(sig, sl, s64, sizeof s64);
        ok = snprintf(out, n, "%.*s.%s", (int)k, msg, s64) < (int)n;
    }
    free(msg);
    ERR_clear_error();
    return ok;
}

char *tls_fetch_root_pem(const char *host, const char *sni, char *err, size_t errn) {
    hsock s = tcp_connect(host, 443, 15, err, errn);
    if (s == BAD_SOCK) return NULL;
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL *ssl = ctx ? SSL_new(ctx) : NULL;
    char *pem = NULL;
    if (ssl) {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);  // (only to see the chain: nothing is sent)
        SSL_set_tlsext_host_name(ssl, sni);
        SSL_set_fd(ssl, (int)s);
        if (SSL_connect(ssl) == 1) {
            STACK_OF(X509) *chain = SSL_get_peer_cert_chain(ssl);
            for (int i = 0; chain && i < sk_X509_num(chain) && !pem; i++) {
                X509 *c = sk_X509_value(chain, i);
                if (X509_check_issued(c, c) != X509_V_OK) continue;  // (the self-signed one: the root)
                BIO *b = BIO_new(BIO_s_mem());
                if (b && PEM_write_bio_X509(b, c)) {
                    char *d;
                    long l = BIO_get_mem_data(b, &d);
                    pem = malloc((size_t)l + 1);
                    memcpy(pem, d, (size_t)l);
                    pem[l] = 0;
                }
                BIO_free(b);
            }
            if (!pem) snprintf(err, errn, "%s showed no certificate authority", host);
        } else snprintf(err, errn, "the secure connection to %s failed", host);
        SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    SSL_CTX_free(ctx);
    sock_close(s);
    ERR_clear_error();
    return pem;
}

#else  // no OpenSSL in this build

bool tls_available(void) { return false; }
bool https_request(const char *method, const char *host, const char *path, const char *bearer, const char *extra,
                   const char *ctype, const char *body, HttpResp *r, char *err, size_t errn) {
    (void)method, (void)host, (void)path, (void)bearer, (void)body, (void)extra, (void)ctype;
    memset(r, 0, sizeof *r);
    snprintf(err, errn, "this build has no TLS");
    return false;
}
bool jwt_rs256(const char *h, const char *p, char *out, size_t n) { (void)h, (void)p, (void)out, (void)n; return false; }
bool tls_random(void *out, size_t n) { (void)out, (void)n; return false; }
bool tls_sha256(const void *in, size_t n, unsigned char out[32]) { (void)in, (void)n, (void)out; return false; }
char *tls_fetch_root_pem(const char *host, const char *sni, char *err, size_t errn) {
    (void)host, (void)sni;
    snprintf(err, errn, "this build has no TLS");
    return NULL;
}
static hsock (*const unused_connect)(const char *, int, int, char *, size_t) __attribute__((unused)) = tcp_connect;
#endif

bool https_json(const char *method, const char *host, const char *path, const char *bearer, const char *body,
                HttpResp *r, char *err, size_t errn) {
    return https_request(method, host, path, bearer, NULL, NULL, body, r, err, errn);
}

void http_resp_free(HttpResp *r) {
    free(r->body);
    memset(r, 0, sizeof *r);
}
