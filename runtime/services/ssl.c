// ssl (ISslService -> ISslContext -> ISslConnection): local loopback passthrough only (no OpenSSL, no external TLS).
// Super Mario Bros. 35's 35-Player Battle mode talks to its NEX and Eagle endpoints through ISslConnection; in bros35,
// runtime/services/net.c routes those exclusively to 127.0.0.1 loopback sockets (runtime/match/), where plain bytes
// flow without external network traffic or TLS. Any non-local socket is refused with R_ABORT.
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

#include "../hle.h"
#include "../ipc.h"
#include "../match/match_host.h"
#include "net_fd.h"

#define SSL_R(desc) (123u | (uint32_t)(desc) << 9)
#define R_NO_SOCKET      SSL_R(103)
#define R_INVALID_SOCKET SSL_R(106)
#define R_INVALID_OPTION SSL_R(126)
#define R_IN_USE         SSL_R(203)
#define R_WOULD_BLOCK    SSL_R(204)
#define R_RESET          SSL_R(209)
#define R_ABORT          SSL_R(210)

typedef struct {
    Sock *sock;
    int guest_fd;
    char host[256];
    uint32_t verify, io_mode, version, cache_mode;
    bool do_not_close, chain, skip_verify, alpn_on, handshaken;
    unsigned char alpn[256];
    int alpn_len;
    int *ctx_count;
    RelayTap *tap;
} LocalSslConn;

typedef struct { uint32_t version; int connections; } Ctx;

static void conn_close(Service *s) {
    LocalSslConn *c = s->state;
    if (!c) return;
    if (c->sock) net_sock_put(c->sock);
    free(c->tap);
    if (c->ctx_count) (*c->ctx_count)--;
    free(c);
    s->state = NULL;
}

static int plain_io(LocalSslConn *c, bool write, void *buf, int len, uint32_t *res) {
    for (;;) {
        int r = write ? (int)send((int)net_sock_handle(c->sock), buf, len, 0)
                      : (int)recv((int)net_sock_handle(c->sock), buf, len, 0);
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

static void relay_extra(LocalSslConn *c, const void *sent, int n) {
    if (!c->tap && !(c->tap = calloc(1, sizeof *c->tap))) return;
    uint8_t out[700];
    size_t k = bots_relay_sent(c->tap, sent, (size_t)n, out, sizeof out), at = 0;
    for (int tries = 0; at < k && tries < 20;) {
        int r = (int)send((int)net_sock_handle(c->sock), (const char *)out + at, (int)(k - at), 0);
        if (r > 0) at += (size_t)r;
        else tries++, net_sock_wait(c->sock, true, 100);
    }
}

static uint32_t handshake(LocalSslConn *c) {
    if (!c->sock) return R_NO_SOCKET;
    if (c->handshaken) return 0;
    if (!net_sock_plain(c->sock)) return R_ABORT;
    c->handshaken = true;
    return 0;
}

static void connection(Service *s, IpcReq *req, IpcResp *resp) {
    LocalSslConn *c = s->state;
    switch (req->cmd) {
    case 0: {
        if (c->sock) { resp->result = R_IN_USE; break; }
        int fd = IN(int32_t, 0);
        c->sock = net_sock_get(fd);
        if (!c->sock) { resp->result = R_INVALID_SOCKET; break; }
        c->guest_fd = fd;
        OUT(int32_t, 0) = c->do_not_close ? -1 : fd;
        resp_size(resp, 4);
        break;
    }
    case 1: {
        IpcBuf *b = in_buf(req, 0);
        c->host[0] = 0;
        if (b && b->addr)
            snprintf(c->host, sizeof c->host, "%.*s", (int)(b->size < 255 ? b->size : 255), (const char *)(uintptr_t)b->addr);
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
    case 5: {
        IpcBuf *o = out_buf(req, 0);
        size_t n = strlen(c->host);
        if (o && o->addr && o->size) memcpy((void *)(uintptr_t)o->addr, c->host, n < o->size ? n : o->size);
        OUT(uint32_t, 0) = (uint32_t)n, resp_size(resp, 4);
        break;
    }
    case 6: OUT(uint32_t, 0) = c->verify, resp_size(resp, 4); break;
    case 7: OUT(uint32_t, 0) = c->io_mode, resp_size(resp, 4); break;
    case 8: resp->result = handshake(c); break;
    case 9: {
        uint32_t r = handshake(c);
        if (r) { resp->result = r; break; }
        OUT(uint32_t, 0) = 0, OUT(uint32_t, 4) = 0;
        resp_size(resp, 8);
        break;
    }
    case 10: case 11: {
        if (!c->sock) { resp->result = R_NO_SOCKET; break; }
        uint32_t r = handshake(c);
        if (r) { resp->result = r; break; }
        IpcBuf *b = req->cmd == 10 ? out_buf(req, 0) : in_buf(req, 0);
        if (!b || !b->addr || !b->size) { OUT(int32_t, 0) = 0, resp_size(resp, 4); break; }
        int len = b->size > 0x7FFFFFFF ? 0x7FFFFFFF : (int)b->size;
        uint32_t res = 0;
        int n = plain_io(c, req->cmd == 11, (void *)(uintptr_t)b->addr, len, &res);
        if (n < 0) resp->result = res;
        else {
            if (req->cmd == 11 && n > 0 && net_sock_relay(c->sock))
                relay_extra(c, (const void *)(uintptr_t)b->addr, n);
            OUT(int32_t, 0) = n, resp_size(resp, 4);
        }
        break;
    }
    case 12: OUT(int32_t, 0) = 0, resp_size(resp, 4); break;
    case 13: resp->result = R_WOULD_BLOCK; break;
    case 14: {
        uint32_t ev = IN(uint32_t, 0), ms = IN(uint32_t, 4), out = 0;
        if (!c->sock) { resp->result = R_NO_SOCKET; break; }
        if ((ev & 1) && net_sock_wait(c->sock, false, (int)ms)) out |= 1;
        if ((ev & 2) && net_sock_wait(c->sock, true, 0)) out |= 2;
        OUT(uint32_t, 0) = out, resp_size(resp, 4);
        break;
    }
    case 15: break;
    case 16: OUT(uint32_t, 0) = 0, resp_size(resp, 4); break;
    case 17: c->cache_mode = IN(uint32_t, 0); break;
    case 18: OUT(uint32_t, 0) = c->cache_mode, resp_size(resp, 4); break;
    case 19: case 20: break;
    case 21: OUT(uint32_t, 0) = 0, resp_size(resp, 4); break;
    case 22: {
        bool v = IN(uint8_t, 0) != 0;
        uint32_t opt = IN(uint32_t, 4);
        if (opt == 0) c->do_not_close = v;
        else if (opt == 1) c->chain = v;
        else if (opt == 2) c->skip_verify = v;
        else if (opt == 3) c->alpn_on = v;
        else resp->result = R_INVALID_OPTION;
        break;
    }
    case 23: {
        uint32_t opt = IN(uint32_t, 0);
        bool v = opt == 0 ? c->do_not_close : opt == 1 ? c->chain : opt == 2 ? c->skip_verify : opt == 3 ? c->alpn_on : false;
        if (opt > 3) resp->result = R_INVALID_OPTION;
        OUT(uint8_t, 0) = v, resp_size(resp, 1);
        break;
    }
    case 24: OUT(uint32_t, 0) = 0, OUT(uint32_t, 4) = 0, resp_size(resp, 8); break;
    case 25: {
        IpcBuf *o = out_buf(req, 0);
        if (o && o->addr && o->size >= 0x48) memset((void *)(uintptr_t)o->addr, 0, 0x48);
        break;
    }
    case 26: {
        IpcBuf *b = in_buf(req, 0);
        c->alpn_len = 0;
        if (b && b->addr && b->size && b->size <= sizeof c->alpn)
            memcpy(c->alpn, (void *)(uintptr_t)b->addr, b->size), c->alpn_len = (int)b->size;
        break;
    }
    case 27: OUT(uint32_t, 0) = 2, OUT(uint32_t, 4) = 0, resp_size(resp, 8); break;
    default: break;
    }
}

static void context(Service *s, IpcReq *req, IpcResp *resp) {
    Ctx *x = s->state;
    switch (req->cmd) {
    case 0: break;
    case 1: OUT(uint32_t, 0) = 0, resp_size(resp, 4); break;
    case 2: {
        LocalSslConn *c = calloc(1, sizeof *c);
        c->io_mode = 1, c->verify = 3, c->version = x ? x->version : 1, c->guest_fd = -1;
        if (x) x->connections++, c->ctx_count = &x->connections;
        Service *cs = service_new("ISslConnection", connection, c);
        cs->on_close = conn_close;
        ipc_return_object(resp, cs);
        break;
    }
    case 3: OUT(uint32_t, 0) = x ? (uint32_t)x->connections : 0, resp_size(resp, 4); break;
    case 4: case 5: case 8: case 12: {
        static uint64_t next_id = 1;
        OUT(uint64_t, 0) = next_id++, resp_size(resp, 8);
        break;
    }
    default: break;
    }
}

static void ctx_close(Service *s) { free(s->state), s->state = NULL; }

static void ssl_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 100: {
        Ctx *x = calloc(1, sizeof *x);
        x->version = IN(uint32_t, 0);
        Service *cs = service_new("ISslContext", context, x);
        cs->on_close = ctx_close;
        ipc_return_object(resp, cs);
        break;
    }
    case 1: OUT(uint32_t, 0) = 1, resp_size(resp, 4); break;
    case 2: case 3: OUT(uint32_t, 0) = 0, resp_size(resp, 4); break;
    case 102: OUT(uint64_t, 0) = 1, resp_size(resp, 8); break;
    default: break;
    }
}

SERVICE("ssl", ssl_u) { ssl_service(s, req, resp); }
SERVICE("ssl:s", ssl_s) { ssl_service(s, req, resp); }
