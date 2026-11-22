// ssl (ISslService -> ISslContext -> ISslConnection): the game's TLS connections, made with OpenSSL over the
// game's own sockets (runtime/services/net.c). Certificates are checked here, not with the certificates the game
// imports: a connection to one of Nintendo's online names (which go to Nextendo Network, runtime/net/nextendo.h) must
// show a certificate from Nextendo's own authority for that name; any other must check out against this PC's
// trusted roots. (LARECOMP_SSL_NO_VERIFY=1: no checks, for debugging.)
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "../hle.h"
#include "../ipc.h"
#include "../net/localnex.h"
#include "../net/nextendo.h"
#include "../net/nexwire.h"
#include "../net/tls.h"
#include "net_fd.h"

#define SSL_R(desc) (123u | (uint32_t)(desc) << 9)
#define R_NO_SOCKET SSL_R(103)
#define R_INVALID_SOCKET SSL_R(106)
#define R_INVALID_OPTION SSL_R(126)
#define R_BUF_TOO_SMALL SSL_R(202)
#define R_IN_USE SSL_R(203)
#define R_WOULD_BLOCK SSL_R(204)
#define R_TIMEOUT SSL_R(205)
#define R_RESET SSL_R(209)
#define R_ABORT SSL_R(210)

#ifdef HAVE_OPENSSL
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

typedef struct {
    Sock *sock;
    int guest_fd;
    SSL *ssl;
    char host[256];
    uint32_t verify, io_mode, version, cache_mode;
    bool do_not_close, chain, skip_verify, alpn_on, handshaken;
    unsigned char alpn[256];
    int alpn_len;
    int *ctx_count;
    uint64_t sent, received;
    NexTrace *trace;  // (LARECOMP_NEX_TRACE=<folder>: the calls on this connection, logged and saved there)
    RelayTap *tap;    // (a bros35 server's relay: where the game's frames end, for bros35's own)
} Conn;

typedef struct { uint32_t version; int connections; } Ctx;

// ---------------------------------------------------------------- the trust settings
static SSL_CTX *g_ctx_nextendo, *g_ctx_system, *g_ctx_none;
static pthread_mutex_t g_ctx_lock = PTHREAD_MUTEX_INITIALIZER;

static SSL_CTX *new_ctx(void) {
    SSL_CTX *c = SSL_CTX_new(TLS_client_method());
    if (!c) return NULL;
    SSL_CTX_set_min_proto_version(c, TLS1_VERSION);
    SSL_CTX_set_mode(c, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    SSL_CTX_set_security_level(c, 0);  // (old servers' ciphers: the game's own SDK accepts them)
    return c;
}

// which: 0 Nextendo's authority, 1 this PC's roots, 2 none
static SSL_CTX *ctx_for(int which) {
    pthread_mutex_lock(&g_ctx_lock);
    SSL_CTX **slot = which == 0 ? &g_ctx_nextendo : which == 1 ? &g_ctx_system : &g_ctx_none;
    if (!*slot && (*slot = new_ctx())) {
        if (which == 2) SSL_CTX_set_verify(*slot, SSL_VERIFY_NONE, NULL);
        else {
            SSL_CTX_set_verify(*slot, SSL_VERIFY_PEER, NULL);
            if (which == 0) {
                X509_STORE *st = SSL_CTX_get_cert_store(*slot);
                const char *pem = nextendo_ca_pem();
                BIO *b = pem ? BIO_new_mem_buf(pem, -1) : NULL;
                X509 *ca = b ? PEM_read_bio_X509(b, NULL, NULL, NULL) : NULL;
                if (ca) X509_STORE_add_cert(st, ca), X509_free(ca);
                BIO_free(b);
            } else {
#ifdef _WIN32
                if (SSL_CTX_load_verify_store(*slot, "org.openssl.winstore:") != 1)
#endif
                    SSL_CTX_set_default_verify_paths(*slot);
#ifndef _WIN32
                // (OpenSSL is linked in statically on Linux: its own default places are the build machine's - the
                // usual bundle files of Debian / Ubuntu, Fedora, Arch and SteamOS, openSUSE)
                static const char *const bundles[] = {"/etc/ssl/certs/ca-certificates.crt",
                                                      "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem",
                                                      "/etc/ssl/ca-bundle.pem"};
                for (size_t i = 0; i < sizeof bundles / sizeof *bundles; i++)
                    SSL_CTX_load_verify_locations(*slot, bundles[i], NULL);
#endif
            }
        }
    }
    SSL_CTX *c = *slot;
    pthread_mutex_unlock(&g_ctx_lock);
    ERR_clear_error();
    return c;
}

// ---------------------------------------------------------------- the connection
static void conn_name(Conn *c, char *out, size_t n);
static void conn_close(Service *s) {
    Conn *c = s->state;
    if (!c) return;
    if (c->handshaken) {
        char name[256];
        conn_name(c, name, sizeof name);
        LOG("[ssl] %s: closed after %llu bytes sent, %llu received\n", name[0] ? name : "(no name)",
            (unsigned long long)c->sent, (unsigned long long)c->received);
    }
    if (c->ssl) {
        if (c->handshaken) SSL_shutdown(c->ssl);
        SSL_free(c->ssl);
    }
    if (c->sock) net_sock_put(c->sock);
    if (c->trace) nex_trace_free(c->trace), free(c->trace);
    free(c->tap);
    if (c->ctx_count) (*c->ctx_count)--;
    free(c);
    s->state = NULL;
    ERR_clear_error();
}

// the name for SNI and the certificate check: the game's, else the one it looked up for the socket's peer
static void conn_name(Conn *c, char *out, size_t n) {
    if (c->host[0]) { snprintf(out, n, "%s", c->host); return; }
    net_sock_host(c->sock, out, n);
    if (out[0]) return;
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    if (getpeername((int)net_sock_handle(c->sock), (struct sockaddr *)&a, &al) == 0) net_name_of_ip(a.sin_addr.s_addr, out, n);
}

static int log_budget = 40;  // (a line per connection, the first few dozen)

// runs SSL op until it finishes, waiting on the socket when it must (blocking mode, or a handshake always)
// returns the op's result (> 0 bytes / 1 done; 0 closed) or -1 with *res set
static int run(Conn *c, int (*op)(SSL *, void *, int), void *buf, int len, bool always_block, uint32_t *res) {
    for (;;) {
        ERR_clear_error();
        int r = op(c->ssl, buf, len);
        if (r > 0) return r;
        int e = SSL_get_error(c->ssl, r);
        if (e == SSL_ERROR_ZERO_RETURN) return 0;
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            if (!always_block && c->io_mode == 2) { *res = R_WOULD_BLOCK; return -1; }
            if (!net_sock_wait(c->sock, e == SSL_ERROR_WANT_WRITE, always_block ? 30000 : -1)) { *res = R_TIMEOUT; return -1; }
            continue;
        }
        if (e == SSL_ERROR_SYSCALL && r == 0) return 0;  // (the peer closed without a TLS goodbye)
        *res = e == SSL_ERROR_SYSCALL ? R_RESET : R_ABORT;
        return -1;
    }
}
static int op_connect(SSL *s, void *b, int n) { (void)b, (void)n; return SSL_connect(s); }

// A local server's connection (a bot match): plain bytes, no TLS. Read / write as the TLS ones would.
static int plain_io(Conn *c, bool write, void *buf, int len, uint32_t *res) {
    for (;;) {
        int r = write ? (int)send((int)net_sock_handle(c->sock), buf, len, 0) : (int)recv((int)net_sock_handle(c->sock), buf, len, 0);
        if (r >= 0) return r;
#ifdef _WIN32
        bool again = WSAGetLastError() == WSAEWOULDBLOCK;
#else
        bool again = errno == EAGAIN || errno == EWOULDBLOCK;
#endif
        if (!again) { *res = R_RESET; return -1; }
        if (c->io_mode == 2) { *res = R_WOULD_BLOCK; return -1; }
        net_sock_wait(c->sock, write, -1);
    }
}
// After the game's bytes to a bros35 server's relay: bros35's own frames, when some are due (runtime/net/bots.c).
// Sent whole, or the stream would break: they are small, and a socket that takes none of them in 2 s is broken.
static void relay_extra(Conn *c, const void *sent, int n) {
    if (!c->tap && !(c->tap = calloc(1, sizeof *c->tap))) return;
    uint8_t out[700];
    size_t k = bots_relay_sent(c->tap, sent, (size_t)n, out, sizeof out), at = 0;
    for (int tries = 0; at < k && tries < 20;) {
        int r = (int)send((int)net_sock_handle(c->sock), (const char *)out + at, (int)(k - at), 0);
        if (r > 0) at += (size_t)r;
        else tries++, net_sock_wait(c->sock, true, 100);
    }
}
static int op_read(SSL *s, void *b, int n) { return SSL_read(s, b, n); }
static int op_write(SSL *s, void *b, int n) { return SSL_write(s, b, n); }

static uint32_t handshake(Conn *c) {
    if (!c->sock) return R_NO_SOCKET;
    if (c->handshaken) return 0;
    if (net_sock_plain(c->sock)) {  // (a bot match's local server: no TLS)
        c->handshaken = true;
        char name[256];
        conn_name(c, name, sizeof name);
        LOG("[ssl] %s: local server, no TLS\n", name);
        return 0;
    }
    char name[256];
    conn_name(c, name, sizeof name);
    // No name, or an address (the online servers hand the game their next server as an IP: its secure server, its
    // relays) - online, those are Nextendo's servers: their authority, no name check (a certificate names hosts), and
    // no server name sent (TLS doesn't take an address as one).
    struct in_addr lit;
    bool by_address = !name[0] || inet_pton(AF_INET, name, &lit) == 1;
    int which = getenv("LARECOMP_SSL_NO_VERIFY") ? 2
              : nextendo_is_online_name(name) || by_address ? (nextendo_ca_pem() ? 0 : 2) : 1;
    SSL_CTX *ctx = ctx_for(which);
    if (!ctx) return R_ABORT;
    if (!c->ssl) {
        c->ssl = SSL_new(ctx);
        if (!c->ssl) return R_ABORT;
        SSL_set_fd(c->ssl, (int)net_sock_handle(c->sock));
        if (name[0] && !by_address) {
            SSL_set_tlsext_host_name(c->ssl, name);
            if (which != 2) SSL_set1_host(c->ssl, name);
        }
        if (c->alpn_on || c->alpn_len) {
            // only HTTP/1.1 (the online servers' websockets are an HTTP/1.1 upgrade)
            static const unsigned char h11[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
            SSL_set_alpn_protos(c->ssl, h11, sizeof h11);
        }
    }
    uint32_t res = 0;
    int r = run(c, op_connect, NULL, 0, true, &res);
    if (r == 1) {
        c->handshaken = true;
        if (log_budget > 0 && log_budget--)
            LOG("[ssl] %s: %s, %s\n", name[0] ? name : "(no name)", SSL_get_version(c->ssl),
                which == 0 ? "certificate from Nextendo's authority" : which == 1 ? "certificate checked" :
                nextendo_is_online_name(name) ? "not checked (Nextendo's authority isn't known: sign in again)" : "not checked");
        return 0;
    }
    long v = SSL_get_verify_result(c->ssl);
    unsigned long ee = ERR_peek_last_error();
    char eb[160] = "";
    if (ee) ERR_error_string_n(ee, eb, sizeof eb);
    LOG("[ssl] %s: the secure connection failed%s%s%s%s\n", name[0] ? name : "(no name)",
        v != X509_V_OK ? " - certificate: " : "", v != X509_V_OK ? X509_verify_cert_error_string(v) : "", eb[0] ? " - " : "", eb);
    return res ? res : R_ABORT;
}

static IpcBuf *buf_in(IpcReq *req) { return in_buf(req, 0); }

static void connection(Service *s, IpcReq *req, IpcResp *resp) {
    Conn *c = s->state;
    switch (req->cmd) {
    case 0: {  // SetSocketDescriptor(fd) -> fd (-1 with DoNotCloseSocket)
        if (c->sock) { resp->result = R_IN_USE; break; }
        int fd = IN(int32_t, 0);
        c->sock = net_sock_get(fd);
        if (!c->sock) { resp->result = R_INVALID_SOCKET; break; }
        c->guest_fd = fd;
        OUT(int32_t, 0) = c->do_not_close ? -1 : fd;
        resp_size(resp, 4);
        break;
    }
    case 1: {  // SetHostName
        IpcBuf *b = buf_in(req);
        c->host[0] = 0;
        if (b && b->addr) snprintf(c->host, sizeof c->host, "%.*s", (int)(b->size < 255 ? b->size : 255), (const char *)(uintptr_t)b->addr);
        break;
    }
    case 2: c->verify = IN(uint32_t, 0); break;
    case 3:
        if (!c->sock) { resp->result = R_NO_SOCKET; break; }
        c->io_mode = IN(uint32_t, 0);
        break;
    case 4:
        if (!c->sock) { resp->result = R_NO_SOCKET; break; }
        OUT(int32_t, 0) = c->guest_fd, resp_size(resp, 4);
        break;
    case 5: {  // GetHostName
        IpcBuf *o = out_buf(req, 0);
        size_t n = strlen(c->host);
        if (o && o->addr && o->size) memcpy((void *)(uintptr_t)o->addr, c->host, n < o->size ? n : o->size);
        OUT(uint32_t, 0) = (uint32_t)n, resp_size(resp, 4);
        break;
    }
    case 6: OUT(uint32_t, 0) = c->verify, resp_size(resp, 4); break;
    case 7: OUT(uint32_t, 0) = c->io_mode, resp_size(resp, 4); break;
    case 8: resp->result = handshake(c); break;
    case 9: {  // DoHandshakeGetServerCert -> u32 size, u32 count (the server's certificate, DER)
        uint32_t r = handshake(c);
        if (r) { resp->result = r; break; }
        IpcBuf *o = out_buf(req, 0);
        X509 *x = c->ssl ? SSL_get1_peer_certificate(c->ssl) : NULL;  // (a local server's: none)
        unsigned char *der = NULL;
        int n = x ? i2d_X509(x, &der) : 0;
        if (n > 0 && o && o->addr && (uint64_t)n <= o->size) {
            memcpy((void *)(uintptr_t)o->addr, der, (size_t)n);
            OUT(uint32_t, 0) = (uint32_t)n, OUT(uint32_t, 4) = 1;
        } else if (n > 0 && o && o->size) resp->result = R_BUF_TOO_SMALL;
        else OUT(uint32_t, 0) = 0, OUT(uint32_t, 4) = 0;
        resp_size(resp, 8);
        OPENSSL_free(der);
        X509_free(x);
        break;
    }
    case 10: case 11: {  // Read / Write -> i32 bytes
        if (!c->sock) { resp->result = R_NO_SOCKET; break; }
        uint32_t r = handshake(c);
        if (r) { resp->result = r; break; }
        IpcBuf *b = req->cmd == 10 ? out_buf(req, 0) : buf_in(req);
        if (!b || !b->addr || !b->size) { OUT(int32_t, 0) = 0, resp_size(resp, 4); break; }
        int len = b->size > 0x7FFFFFFF ? 0x7FFFFFFF : (int)b->size;
        uint32_t res = 0;
        int n = net_sock_plain(c->sock) ? plain_io(c, req->cmd == 11, (void *)(uintptr_t)b->addr, len, &res)
                                        : run(c, req->cmd == 10 ? op_read : op_write, (void *)(uintptr_t)b->addr, len, false, &res);
        if (n < 0) resp->result = res;
        else {
            if (req->cmd == 11 && n > 0 && net_sock_plain(c->sock) && net_sock_relay(c->sock))
                relay_extra(c, (const void *)(uintptr_t)b->addr, n);
            OUT(int32_t, 0) = n, resp_size(resp, 4);
            if (req->cmd == 10) c->received += (uint64_t)n;
            else c->sent += (uint64_t)n;
            // (online play's calls and replies in the log, names only - which call, in which order: e.g. the relay
            // hand-off against the matchmaking reply; LARECOMP_NEX_TRACE=<folder> also saves their contents, never
            // the login's; LARECOMP_NO_NEX_LOG=1: none. Only real servers: the bot matches' local one isn't logged)
            const char *td = getenv("LARECOMP_NEX_TRACE");
            static int light = -1;
            if (light < 0) light = !getenv("LARECOMP_NO_NEX_LOG");
            if (n > 0 && (td || (light && !net_sock_plain(c->sock)))) {
                static int ids;
                if (!c->trace) c->trace = malloc(sizeof *c->trace), nex_trace_init(c->trace, ++ids);
                nex_trace_feed(c->trace, req->cmd == 10, (const void *)(uintptr_t)b->addr, (size_t)n, td);
            }
        }
        break;
    }
    case 12: OUT(int32_t, 0) = c->ssl ? SSL_pending(c->ssl) : 0, resp_size(resp, 4); break;  // Pending (plain: 0)
    case 13: {  // Peek: what's there now, without taking it
        IpcBuf *o = out_buf(req, 0);
        if (!c->ssl || !c->handshaken) { resp->result = R_WOULD_BLOCK; break; }
        int n = 0;
        if (SSL_pending(c->ssl) > 0 || net_sock_wait(c->sock, false, 0)) {
            ERR_clear_error();
            n = SSL_peek(c->ssl, (void *)(uintptr_t)o->addr, o->size > 0x7FFFFFFF ? 0x7FFFFFFF : (int)o->size);
            if (n <= 0) {
                int e = SSL_get_error(c->ssl, n);
                if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) { resp->result = R_WOULD_BLOCK; break; }
                n = 0;
            }
        } else { resp->result = R_WOULD_BLOCK; break; }
        OUT(int32_t, 0) = n, resp_size(resp, 4);
        break;
    }
    case 14: {  // Poll(u32 events, u32 timeout ms) -> u32 events (1 read, 2 write)
        uint32_t ev = IN(uint32_t, 0), ms = IN(uint32_t, 4), out = 0;
        if (!c->sock) { resp->result = R_NO_SOCKET; break; }
        if ((ev & 1) && c->ssl && SSL_pending(c->ssl) > 0) out |= 1;
        else if ((ev & 1) && net_sock_wait(c->sock, false, out ? 0 : (int)ms)) out |= 1;
        if ((ev & 2) && net_sock_wait(c->sock, true, 0)) out |= 2;
        OUT(uint32_t, 0) = out, resp_size(resp, 4);
        break;
    }
    case 15: break;  // GetVerifyCertError: none
    case 16: {       // GetNeededServerCertBufferSize
        X509 *x = c->ssl ? SSL_get1_peer_certificate(c->ssl) : NULL;
        OUT(uint32_t, 0) = x ? (uint32_t)i2d_X509(x, NULL) : 0, resp_size(resp, 4);
        X509_free(x);
        break;
    }
    case 17: c->cache_mode = IN(uint32_t, 0); break;
    case 18: OUT(uint32_t, 0) = c->cache_mode, resp_size(resp, 4); break;
    case 19: case 20: break;  // FlushSessionCache, SetRenegotiationMode
    case 21: OUT(uint32_t, 0) = 0, resp_size(resp, 4); break;
    case 22: {  // SetOption(bool value, u32 option)
        bool v = IN(uint8_t, 0) != 0;
        uint32_t opt = IN(uint32_t, 4);
        if (opt == 0) c->do_not_close = v;
        else if (opt == 1) c->chain = v;
        else if (opt == 2) c->skip_verify = v;
        else if (opt == 3) c->alpn_on = v;
        else resp->result = R_INVALID_OPTION;
        break;
    }
    case 23: {  // GetOption(u32 option) -> bool
        uint32_t opt = IN(uint32_t, 0);
        bool v = opt == 0 ? c->do_not_close : opt == 1 ? c->chain : opt == 2 ? c->skip_verify : opt == 3 ? c->alpn_on : false;
        if (opt > 3) resp->result = R_INVALID_OPTION;
        OUT(uint8_t, 0) = v, resp_size(resp, 1);
        break;
    }
    case 24: OUT(uint32_t, 0) = 0, OUT(uint32_t, 4) = 0, resp_size(resp, 8); break;  // GetVerifyCertErrors: none
    case 25: {  // GetCipherInfo -> {char cipher[0x40], char version[8]}
        IpcBuf *o = out_buf(req, 0);
        if (o && o->addr && o->size >= 0x48) {
            char *p = (char *)(uintptr_t)o->addr;
            memset(p, 0, 0x48);
            if (c->ssl) {
                snprintf(p, 0x40, "%s", SSL_get_cipher_name(c->ssl));
                snprintf(p + 0x40, 8, "%s", SSL_get_version(c->ssl));
            }
        }
        break;
    }
    case 26: {  // SetNextAlpnProto (wire format)
        IpcBuf *b = buf_in(req);
        c->alpn_len = 0;
        if (b && b->addr && b->size && b->size <= sizeof c->alpn) memcpy(c->alpn, (void *)(uintptr_t)b->addr, b->size), c->alpn_len = (int)b->size;
        break;
    }
    case 27: {  // GetNextAlpnProto -> u32 state (1 negotiated, 2 no overlap), u32 size
        const unsigned char *p = NULL;
        unsigned n = 0;
        if (c->ssl) SSL_get0_alpn_selected(c->ssl, &p, &n);
        IpcBuf *o = out_buf(req, 0);
        if (p && n && o && o->addr && o->size >= n) memcpy((void *)(uintptr_t)o->addr, p, n);
        OUT(uint32_t, 0) = n ? 1 : 2, OUT(uint32_t, 4) = n, resp_size(resp, 8);
        break;
    }
    default: LOG("[ssl] connection cmd %u (ok)\n", req->cmd);
    }
}

static void context(Service *s, IpcReq *req, IpcResp *resp) {
    Ctx *x = s->state;
    switch (req->cmd) {
    case 0: break;                                             // SetOption
    case 1: OUT(uint32_t, 0) = 0, resp_size(resp, 4); break;  // GetOption
    case 2: {                                                  // CreateConnection
        Conn *c = calloc(1, sizeof *c);
        c->io_mode = 1, c->verify = 3, c->version = x ? x->version : 1, c->guest_fd = -1;
        if (x) x->connections++, c->ctx_count = &x->connections;
        Service *cs = service_new("ISslConnection", connection, c);
        cs->on_close = conn_close;
        ipc_return_object(resp, cs);
        break;
    }
    case 3: OUT(uint32_t, 0) = x ? (uint32_t)x->connections : 0, resp_size(resp, 4); break;
    case 4: case 5: case 8: case 12: {  // ImportServerPki / ImportClientPki / RegisterInternalPki /
                                        // ImportClientCertKeyPki -> u64 id (the certificates aren't used)
        static uint64_t next_id = 1;
        OUT(uint64_t, 0) = next_id++, resp_size(resp, 8);
        break;
    }
    default: break;  // RemovePki, AddPolicyOid, CRLs: accepted
    }
}

static void ctx_close(Service *s) { free(s->state), s->state = NULL; }

static void ssl_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 100: {  // CreateContext(u32 version, u64 pid)
        Ctx *x = calloc(1, sizeof *x);
        x->version = IN(uint32_t, 0);
        Service *cs = service_new("ISslContext", context, x);
        cs->on_close = ctx_close;
        ipc_return_object(resp, cs);
        break;
    }
    case 1: OUT(uint32_t, 0) = 1, resp_size(resp, 4); break;  // GetContextCount
    case 2: case 3: OUT(uint32_t, 0) = 0, resp_size(resp, 4); break;  // GetCertificates / GetCertificateBufSize: none
    case 102: OUT(uint64_t, 0) = 1, resp_size(resp, 8); break;
    default: break;  // SetInterfaceVersion, debug options, ...
    }
}

#else  // no OpenSSL: no TLS connections (the game's online modes stay off: runtime/hle/offline.c)
static void ssl_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s, (void)req;
    resp->result = R_ABORT;
}
#endif

SERVICE("ssl", ssl_u) { ssl_service(s, req, resp); }
SERVICE("ssl:s", ssl_s) { ssl_service(s, req, resp); }
