// The game's network: bsd:u / bsd:s (sockets), sfdnsres (name lookups) and nsd:u / nsd:a (server names), answered
// with this PC's own sockets. Online play goes to Nextendo Network (runtime/net/nextendo.h): Nintendo's online host
// names are looked up as Nextendo's servers. Sockets keep the Switch's view: BSD-style addresses, Linux errno numbers.
// Guest threads are host threads, so a blocking call blocks only the game thread that made it.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../ipc.h"
#include "../net/localnex.h"
#include "../net/nextendo.h"
#include "../net/tls.h"
#include "net_fd.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET hsock;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#define host_errno() WSAGetLastError()
typedef WSAPOLLFD hpollfd;
#define host_poll WSAPoll
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int hsock;
#define BAD_SOCK (-1)
#define sock_close close
#define host_errno() errno
typedef struct pollfd hpollfd;
#define host_poll poll
#endif

// ---------------------------------------------------------------- Linux errno numbers (what the Switch reports)
enum {
    L_EPERM = 1, L_ENOENT = 2, L_EINTR = 4, L_EBADF = 9, L_EAGAIN = 11, L_ENOMEM = 12, L_EACCES = 13, L_EFAULT = 14,
    L_EINVAL = 22, L_EMFILE = 24, L_EPIPE = 32, L_ENOTSOCK = 88, L_EDESTADDRREQ = 89, L_EMSGSIZE = 90,
    L_EPROTOTYPE = 91, L_ENOPROTOOPT = 92, L_EPROTONOSUPPORT = 93, L_ESOCKTNOSUPPORT = 94, L_EOPNOTSUPP = 95,
    L_EPFNOSUPPORT = 96, L_EAFNOSUPPORT = 97, L_EADDRINUSE = 98, L_EADDRNOTAVAIL = 99, L_ENETDOWN = 100,
    L_ENETUNREACH = 101, L_ENETRESET = 102, L_ECONNABORTED = 103, L_ECONNRESET = 104, L_ENOBUFS = 105, L_EISCONN = 106,
    L_ENOTCONN = 107, L_ESHUTDOWN = 108, L_ETIMEDOUT = 110, L_ECONNREFUSED = 111, L_EHOSTDOWN = 112,
    L_EHOSTUNREACH = 113, L_EALREADY = 114, L_EINPROGRESS = 115,
};

static int lerr(int e) {
#ifdef _WIN32
    switch (e) {
    case WSAEINTR: return L_EINTR;
    case WSAEBADF: return L_EBADF;
    case WSAEACCES: return L_EACCES;
    case WSAEFAULT: return L_EFAULT;
    case WSAEINVAL: return L_EINVAL;
    case WSAEMFILE: return L_EMFILE;
    case WSAEWOULDBLOCK: return L_EAGAIN;
    case WSAEINPROGRESS: return L_EINPROGRESS;
    case WSAEALREADY: return L_EALREADY;
    case WSAENOTSOCK: return L_ENOTSOCK;
    case WSAEDESTADDRREQ: return L_EDESTADDRREQ;
    case WSAEMSGSIZE: return L_EMSGSIZE;
    case WSAEPROTOTYPE: return L_EPROTOTYPE;
    case WSAENOPROTOOPT: return L_ENOPROTOOPT;
    case WSAEPROTONOSUPPORT: return L_EPROTONOSUPPORT;
    case WSAESOCKTNOSUPPORT: return L_ESOCKTNOSUPPORT;
    case WSAEOPNOTSUPP: return L_EOPNOTSUPP;
    case WSAEPFNOSUPPORT: return L_EPFNOSUPPORT;
    case WSAEAFNOSUPPORT: return L_EAFNOSUPPORT;
    case WSAEADDRINUSE: return L_EADDRINUSE;
    case WSAEADDRNOTAVAIL: return L_EADDRNOTAVAIL;
    case WSAENETDOWN: return L_ENETDOWN;
    case WSAENETUNREACH: return L_ENETUNREACH;
    case WSAENETRESET: return L_ENETRESET;
    case WSAECONNABORTED: return L_ECONNABORTED;
    case WSAECONNRESET: return L_ECONNRESET;
    case WSAENOBUFS: return L_ENOBUFS;
    case WSAEISCONN: return L_EISCONN;
    case WSAENOTCONN: return L_ENOTCONN;
    case WSAESHUTDOWN: return L_ESHUTDOWN;
    case WSAETIMEDOUT: return L_ETIMEDOUT;
    case WSAECONNREFUSED: return L_ECONNREFUSED;
    case WSAEHOSTDOWN: return L_EHOSTDOWN;
    case WSAEHOSTUNREACH: return L_EHOSTUNREACH;
    default: return e ? L_EINVAL : 0;
    }
#elif defined(__APPLE__)
    switch (e) {
    case 35: return L_EAGAIN; case 36: return L_EINPROGRESS; case 37: return L_EALREADY; case 38: return L_ENOTSOCK;
    case 40: return L_EMSGSIZE; case 42: return L_ENOPROTOOPT; case 43: return L_EPROTONOSUPPORT;
    case 45: return L_EOPNOTSUPP; case 47: return L_EAFNOSUPPORT; case 48: return L_EADDRINUSE;
    case 49: return L_EADDRNOTAVAIL; case 50: return L_ENETDOWN; case 51: return L_ENETUNREACH;
    case 53: return L_ECONNABORTED; case 54: return L_ECONNRESET; case 55: return L_ENOBUFS; case 56: return L_EISCONN;
    case 57: return L_ENOTCONN; case 60: return L_ETIMEDOUT; case 61: return L_ECONNREFUSED; case 65: return L_EHOSTUNREACH;
    default: return e;
    }
#else
    return e;  // (Linux numbers already)
#endif
}

// ---------------------------------------------------------------- the descriptor table (shared with ssl.c: net_fd.h)
// A guest descriptor number points at a socket object; whoever uses the object (a call in progress, an SSL
// connection) holds a reference, so the game closing the number - and reusing it - never pulls a socket from under
// a user. The host socket closes with the last reference.
#define MAX_FD 256
struct Sock {
    int refs;
    hsock hs;
    int type;          // 1 stream, 2 datagram
    bool nonblock;     // the guest's mode (the host socket is always non-blocking: a blocking call waits in poll)
    int rcv_ms, snd_ms;  // SO_RCVTIMEO / SO_SNDTIMEO (-1: none)
    bool event;        // an eventfd: hs is a UDP socket connected to itself, readable while count > 0
    bool event_sem;
    uint64_t count;
    char host[128];    // the name it connected to, if known (logs, TLS name)
    bool plain;        // a local server's (a bot match): its "TLS" is plain bytes (runtime/services/ssl.c)
    bool relay;        // (plain) to a bros35 server's relay: the game's side adds its own messages (runtime/net/bots.c)
};
static Sock *g_slot[MAX_FD];
static pthread_mutex_t g_fd_lock = PTHREAD_MUTEX_INITIALIZER;

static void set_host_nonblock(hsock s, bool nb) {
#ifdef _WIN32
    u_long v = nb;
    ioctlsocket(s, FIONBIO, &v);
#else
    int f = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, nb ? (f | O_NONBLOCK) : (f & ~O_NONBLOCK));
#endif
}

// a new descriptor for a host socket (the lowest free number, as the Switch hands them out); -1 if the table is full
static int slot_new(hsock hs, int type, bool nonblock, Sock **out) {
    Sock *so = calloc(1, sizeof *so);
    so->refs = 1, so->hs = hs, so->type = type, so->nonblock = nonblock, so->rcv_ms = so->snd_ms = -1;
    set_host_nonblock(hs, true);
    pthread_mutex_lock(&g_fd_lock);
    int fd = -1;
    for (int i = 0; i < MAX_FD && fd < 0; i++)
        if (!g_slot[i]) fd = i;
    if (fd >= 0) g_slot[fd] = so;
    pthread_mutex_unlock(&g_fd_lock);
    if (fd < 0) free(so);
    else if (out) *out = so;
    return fd;
}

Sock *net_sock_get(int fd) {
    Sock *so = NULL;
    pthread_mutex_lock(&g_fd_lock);
    if (fd >= 0 && fd < MAX_FD && (so = g_slot[fd])) so->refs++;
    pthread_mutex_unlock(&g_fd_lock);
    return so;
}
void net_sock_put(Sock *so) {
    if (!so) return;
    pthread_mutex_lock(&g_fd_lock);
    bool last = --so->refs == 0;
    pthread_mutex_unlock(&g_fd_lock);
    if (last) sock_close(so->hs), free(so);
}
intptr_t net_sock_handle(Sock *so) { return (intptr_t)so->hs; }
bool net_sock_plain(Sock *so) { return so->plain; }
bool net_sock_relay(Sock *so) { return so->relay; }

// waits until the socket is ready for ev (POLLIN / POLLOUT); false on timeout (ms, -1 = none) or error
static bool wait_ready(hsock h, short ev, int ms) {
    hpollfd p;
    p.fd = h, p.events = ev, p.revents = 0;
    int r = host_poll(&p, 1, ms);
    return r > 0;
}
bool net_sock_wait(Sock *so, bool write, int ms) { return wait_ready(so->hs, write ? POLLOUT : POLLIN, ms); }
void net_sock_host(Sock *so, char *out, size_t n) {
    pthread_mutex_lock(&g_fd_lock);
    snprintf(out, n, "%s", so->host);
    pthread_mutex_unlock(&g_fd_lock);
}

// Close: the number is free at once; the socket goes with its last user
static int slot_close(int fd) {
    Sock *so = NULL;
    pthread_mutex_lock(&g_fd_lock);
    if (fd >= 0 && fd < MAX_FD) so = g_slot[fd], g_slot[fd] = NULL;
    pthread_mutex_unlock(&g_fd_lock);
    if (!so) return -1;
    net_sock_put(so);
    return 0;
}

RT_ON_RESET(net_reset) {
    for (int i = 0; i < MAX_FD; i++) slot_close(i);
}

// ---------------------------------------------------------------- names and addresses
// The names the game looked up, by address (for logs and the TLS name), and the address each port was last given
// (a game that loses the address on the way connects to 0.0.0.0 with the right port)
typedef struct { uint32_t ip; char host[128]; } NameOf;
static NameOf g_names[64];
static int g_nnames;
static uint32_t g_port_ip[65536 / 64][64];  // (sparse enough: written only for looked-up ports)
static pthread_mutex_t g_name_lock = PTHREAD_MUTEX_INITIALIZER;

static void remember_name(uint32_t ip, const char *host) {
    pthread_mutex_lock(&g_name_lock);
    int k = -1;
    for (int i = 0; i < g_nnames; i++)
        if (g_names[i].ip == ip) k = i;
    if (k < 0) k = g_nnames < 64 ? g_nnames++ : (int)(ip % 64);
    g_names[k].ip = ip;
    snprintf(g_names[k].host, sizeof g_names[k].host, "%s", host);
    pthread_mutex_unlock(&g_name_lock);
}
static bool name_of(uint32_t ip, char *out, size_t n) {
    bool ok = false;
    pthread_mutex_lock(&g_name_lock);
    for (int i = 0; i < g_nnames && !ok; i++)
        if (g_names[i].ip == ip) snprintf(out, n, "%s", g_names[i].host), ok = true;
    pthread_mutex_unlock(&g_name_lock);
    return ok;
}
bool net_name_of_ip(uint32_t ip_net_order, char *out, size_t n) { return name_of(ip_net_order, out, n); }

// guest sockaddr_in (len, family, port BE, addr BE) <-> host
static bool to_host_addr(const IpcBuf *b, struct sockaddr_in *sa) {
    memset(sa, 0, sizeof *sa);
    if (!b || !b->addr || b->size < 8) return false;
    const uint8_t *g = (const uint8_t *)(uintptr_t)b->addr;
    sa->sin_family = AF_INET;
    memcpy(&sa->sin_port, g + 2, 2);
    memcpy(&sa->sin_addr, g + 4, 4);
    if (!sa->sin_addr.s_addr) {  // (an address lost on the way: the one this port was looked up with)
        uint16_t port = ntohs(sa->sin_port);
        uint32_t ip = g_port_ip[port / 64][port % 64];
        if (ip) sa->sin_addr.s_addr = ip;
    }
    return true;
}
static uint32_t from_host_addr(const struct sockaddr *a, IpcBuf *b) {
    if (!b || !b->addr || b->size < 16) return 0;
    uint8_t *g = (uint8_t *)(uintptr_t)b->addr;
    memset(g, 0, 16);
    g[0] = 16, g[1] = 2;
    if (a && a->sa_family == AF_INET) {
        const struct sockaddr_in *sa = (const struct sockaddr_in *)a;
        memcpy(g + 2, &sa->sin_port, 2);
        memcpy(g + 4, &sa->sin_addr, 4);
    }
    return 16;
}
static const char *ip_text(uint32_t ip, char *buf) {
    const uint8_t *b = (const uint8_t *)&ip;
    sprintf(buf, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return buf;
}

// ---------------------------------------------------------------- replies
static void reply(IpcResp *resp, int ret, int err) {
    OUT(int32_t, 0) = err ? -1 : ret;
    OUT(uint32_t, 4) = (uint32_t)err;
    resp_size(resp, 8);
}
static void reply_len(IpcResp *resp, int ret, int err, uint32_t len) {
    reply(resp, ret, err);
    OUT(uint32_t, 8) = len;
    resp_size(resp, 12);
}

// a log line for the first few of each kind of failure
static void log_err(const char *what, int fd, int err) {
    static int count[8];
    static const char *const kinds[] = {"connect", "send", "recv", "bind", "poll", "socket", "sockopt", "other"};
    int k = 7;
    for (int i = 0; i < 7; i++)
        if (!strcmp(what, kinds[i])) k = i;
    if (count[k]++ < 20) LOG("[net] %s on socket %d: errno %d\n", what, fd, err);
}

// ---------------------------------------------------------------- socket options
static bool map_opt(int level, int name, int *hl, int *hn) {
    if (level == 0xFFFF) {
        *hl = SOL_SOCKET;
        switch (name) {
        case 4: case 0x200: *hn = SO_REUSEADDR; return true;
        case 8: *hn = SO_KEEPALIVE; return true;
        case 0x20: *hn = SO_BROADCAST; return true;
        case 0x80: *hn = SO_LINGER; return true;
        case 0x100: *hn = SO_OOBINLINE; return true;
        case 0x1001: *hn = SO_SNDBUF; return true;
        case 0x1002: *hn = SO_RCVBUF; return true;
        case 0x1005: *hn = SO_SNDTIMEO; return true;
        case 0x1006: *hn = SO_RCVTIMEO; return true;
        case 0x1007: *hn = SO_ERROR; return true;
        case 0x1008: *hn = SO_TYPE; return true;
        }
        return false;
    }
    if (level == 6 && name == 1) { *hl = IPPROTO_TCP, *hn = TCP_NODELAY; return true; }
    if (level == 0) {
        *hl = IPPROTO_IP;
        switch (name) {
        case 3: *hn = IP_TOS; return true;
        case 4: *hn = IP_TTL; return true;
        case 10: *hn = IP_MULTICAST_TTL; return true;
        case 11: *hn = IP_MULTICAST_LOOP; return true;
        }
    }
    return false;
}

static void set_sock_opt(Sock *f, int fd, IpcReq *req, IpcResp *resp) {
    int level = IN(int32_t, 4), name = IN(int32_t, 8), hl, hn;
    IpcBuf *v = in_buf(req, 0);
    const uint8_t *val = v && v->addr ? (const uint8_t *)(uintptr_t)v->addr : NULL;
    size_t len = v ? v->size : 0;
    if (!map_opt(level, name, &hl, &hn) || !val) { reply(resp, 0, 0); return; }  // (unknown options: accepted, as the
                                                                                 // Switch's do for this game's uses)
    int r;
    if (hn == SO_LINGER && len >= 8) {
        struct linger lg;
        int32_t on, sec;
        memcpy(&on, val, 4), memcpy(&sec, val + 4, 4);
        lg.l_onoff = (unsigned short)(on != 0), lg.l_linger = (unsigned short)sec;
        r = setsockopt(f->hs, hl, hn, (const char *)&lg, sizeof lg);
    } else if (hn == SO_RCVTIMEO || hn == SO_SNDTIMEO) {  // (a timeval {i64 sec, i64 usec}: the blocking calls' wait)
        int64_t sec = 0, usec = 0;
        if (len >= 16) memcpy(&sec, val, 8), memcpy(&usec, val + 8, 8);
        else if (len >= 4) { int32_t ms; memcpy(&ms, val, 4); sec = ms / 1000, usec = (ms % 1000) * 1000; }
        int ms = sec || usec ? (int)(sec * 1000 + (usec + 999) / 1000) : -1;
        pthread_mutex_lock(&g_fd_lock);
        if (hn == SO_RCVTIMEO) f->rcv_ms = ms;
        else f->snd_ms = ms;
        pthread_mutex_unlock(&g_fd_lock);
        r = 0;
    } else {
        int iv = 0;
        if (len >= 4) memcpy(&iv, val, 4);
        else if (len) iv = val[0];
        r = setsockopt(f->hs, hl, hn, (const char *)&iv, sizeof iv);
    }
    int e = r ? lerr(host_errno()) : 0;
    if (e) log_err("sockopt", fd, e), e = 0;  // (a host that doesn't take it: the game carries on, as if it had)
    reply(resp, 0, e);
}

static void get_sock_opt(Sock *f, IpcReq *req, IpcResp *resp) {
    int level = IN(int32_t, 4), name = IN(int32_t, 8), hl, hn;
    IpcBuf *o = out_buf(req, 0);
    uint8_t *out = o && o->addr ? (uint8_t *)(uintptr_t)o->addr : NULL;
    size_t cap = o ? o->size : 0;
    if (out && cap) memset(out, 0, cap);
    int32_t iv = 0;
    if (map_opt(level, name, &hl, &hn) && hn != SO_LINGER) {
        int v = 0;
        socklen_t vl = sizeof v;
        if (getsockopt(f->hs, hl, hn, (char *)&v, &vl) == 0) iv = hn == SO_ERROR ? lerr(v) : v;
        if (hn == SO_TYPE) iv = f->type;
    }
    if (out && cap >= 4) memcpy(out, &iv, 4);
    else if (out && cap) out[0] = (uint8_t)iv;
    reply_len(resp, 0, 0, cap >= 4 ? 4 : (uint32_t)cap);
}

// ---------------------------------------------------------------- poll / select
static short to_host_events(uint16_t g) {
    short h = 0;
    if (g & 1) h |= POLLIN;
    if (g & 4) h |= POLLOUT;
#ifndef _WIN32
    if (g & 2) h |= POLLPRI;  // (WSAPoll refuses POLLPRI)
#endif
    return h;
}
static uint16_t from_host_revents(short h) {
    uint16_t g = 0;
    if (h & (POLLIN | POLLHUP)) g |= 1;
    if (h & POLLOUT) g |= 4;
    if (h & POLLERR) g |= 8;
    if (h & POLLHUP) g |= 0x10;
    if (h & POLLNVAL) g |= 0x20;
    return g;
}

// waits on n host sockets (timeout ms, -1 = forever); returns the host poll's result
static int poll_hosts(hpollfd *p, int n, int timeout) {
    if (n == 0) {
        if (timeout > 0) {
            struct timespec ts = {timeout / 1000, (timeout % 1000) * 1000000L};
            nanosleep(&ts, NULL);
        }
        return 0;
    }
    return host_poll(p, (unsigned)n, timeout);
}

static void do_poll(IpcReq *req, IpcResp *resp) {
    int nfds = IN(int32_t, 0), timeout = IN(int32_t, 4);
    IpcBuf *ib = in_buf(req, 0), *ob = out_buf(req, 0);
    if (nfds < 0 || nfds > 1024 || !ib || ib->size < (uint64_t)nfds * 8) { reply(resp, -1, L_EINVAL); return; }
    const uint8_t *gin = (const uint8_t *)(uintptr_t)ib->addr;
    uint8_t *gout = ob && ob->addr ? (uint8_t *)(uintptr_t)ob->addr : NULL;
    hpollfd hp[1024];
    int map[1024], n = 0, bad = 0;
    Sock *held[1024];
    uint16_t rev[1024];
    for (int i = 0; i < nfds; i++) {
        int32_t fd;
        uint16_t ev;
        memcpy(&fd, gin + i * 8, 4), memcpy(&ev, gin + i * 8 + 4, 2);
        rev[i] = 0;
        if (fd < 0) continue;
        Sock *so = net_sock_get(fd);
        if (!so) { rev[i] = 0x20, bad++; continue; }
        held[n] = so;
        hp[n].fd = so->hs, hp[n].events = to_host_events(ev), hp[n].revents = 0;
        map[n++] = i;
    }
    int r = bad ? 0 : poll_hosts(hp, n, timeout);
    int ready = bad, err = 0;
    if (r < 0) err = lerr(host_errno());
    else
        for (int k = 0; k < n; k++)
            if ((rev[map[k]] = from_host_revents(hp[k].revents))) ready++;
    for (int k = 0; k < n; k++) net_sock_put(held[k]);
    if (gout) {
        if (gout != gin) memcpy(gout, gin, (size_t)nfds * 8);
        for (int i = 0; i < nfds; i++) memcpy(gout + i * 8 + 6, &rev[i], 2);
    }
    if (err) log_err("poll", -1, err);
    reply(resp, ready, err);
}

// Select: fd_set = bit n of byte n/8, as large as its buffer. In: u32 nfds, then a timeval {i64 sec, i64 usec} at 8
// and a "no timeout" flag at 0x18 (libnx's layout; a request without them waits for nothing)
static void do_select(IpcReq *req, IpcResp *resp) {
    int nfds = IN(int32_t, 0);
    int timeout = 0;
    if (req->data_size >= 0x19) {
        int64_t sec = IN(int64_t, 8), usec = IN(int64_t, 0x10);
        bool forever = IN(uint8_t, 0x18) != 0;
        timeout = forever ? -1 : (int)(sec * 1000 + (usec + 999) / 1000);
    }
    static int logged;
    if (!logged++) LOG("[net] select: %u bytes in, nfds %d, timeout %d ms\n", req->data_size, nfds, timeout);
    if (nfds < 0 || nfds > 1024) { reply(resp, -1, L_EINVAL); return; }
    const uint8_t *in[3];
    uint8_t *out[3];
    size_t len[3];
    for (int k = 0; k < 3; k++) {
        IpcBuf *ib = in_buf(req, k), *ob = out_buf(req, k);
        in[k] = ib && ib->addr && ib->size ? (const uint8_t *)(uintptr_t)ib->addr : NULL;
        len[k] = in[k] ? ib->size : 0;
        out[k] = ob && ob->addr && ob->size ? (uint8_t *)(uintptr_t)ob->addr : NULL;
    }
    hpollfd hp[1024];
    int fdof[1024], n = 0;
    Sock *held[1024];
    for (int fd = 0; fd < nfds; fd++) {
        short ev = 0;
        if (in[0] && (size_t)fd / 8 < len[0] && (in[0][fd / 8] >> (fd % 8) & 1)) ev |= POLLIN;
        if (in[1] && (size_t)fd / 8 < len[1] && (in[1][fd / 8] >> (fd % 8) & 1)) ev |= POLLOUT;
        bool ex = in[2] && (size_t)fd / 8 < len[2] && (in[2][fd / 8] >> (fd % 8) & 1);
        if (!ev && !ex) continue;
        Sock *so = net_sock_get(fd);
        if (!so) {
            for (int k = 0; k < n; k++) net_sock_put(held[k]);
            reply(resp, -1, L_EBADF);
            return;
        }
        held[n] = so;
        hp[n].fd = so->hs, hp[n].events = ev, hp[n].revents = 0, fdof[n++] = fd;
    }
    int r = poll_hosts(hp, n, timeout), ready = 0, err = r < 0 ? lerr(host_errno()) : 0;
    for (int k = 0; k < 3; k++)
        if (out[k]) memset(out[k], 0, len[k] ? len[k] : 0);
    for (int k = 0; k < n && !err; k++) {
        int fd = fdof[k];
        short h = hp[k].revents;
        if (out[0] && (h & (POLLIN | POLLHUP | POLLERR)) && (hp[k].events & POLLIN)) out[0][fd / 8] |= (uint8_t)(1 << fd % 8), ready++;
        if (out[1] && (h & (POLLOUT | POLLERR)) && (hp[k].events & POLLOUT)) out[1][fd / 8] |= (uint8_t)(1 << fd % 8), ready++;
    }
    for (int k = 0; k < n; k++) net_sock_put(held[k]);
    reply(resp, ready, err);
}

// ---------------------------------------------------------------- eventfd (a UDP socket connected to itself)
static int make_eventfd(uint64_t init, uint32_t flags) {
    hsock s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == BAD_SOCK) return -lerr(host_errno());
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000001);
    socklen_t al = sizeof a;
    if (bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)&a, &al) ||
        connect(s, (struct sockaddr *)&a, sizeof a)) {
        int e = lerr(host_errno());
        sock_close(s);
        return -e;
    }
    set_host_nonblock(s, true);
    Sock *so;
    int fd = slot_new(s, 2, (flags & 4) != 0, &so);
    if (fd < 0) { sock_close(s); return -L_EMFILE; }
    pthread_mutex_lock(&g_fd_lock);
    so->event = true, so->event_sem = flags & 1, so->count = init;
    pthread_mutex_unlock(&g_fd_lock);
    if (init) send(s, "e", 1, 0);
    return fd;
}
static void drain(hsock s) {
    char b[64];
    while (recv(s, b, sizeof b, 0) > 0) {}
}

// ---------------------------------------------------------------- bsd:u / bsd:s
static void bsd(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    net_host_init();
    int fd = req->data_size >= 4 ? IN(int32_t, 0) : -1;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = 0; resp_size(resp, 8); return;  // RegisterClient
    case 1: return;                                             // StartMonitoring
    case 2: case 3: {  // Socket / SocketExempt(domain, type|flags, protocol)
        int domain = IN(int32_t, 0), type = IN(int32_t, 4), proto = IN(int32_t, 8);
        bool nb = (type & 0x20000000) != 0;
        type &= 0x0FFFFFFF;
        if (domain != 2) { reply(resp, -1, domain == 28 ? L_EAFNOSUPPORT : L_EPROTONOSUPPORT); return; }
        if (type != 1 && type != 2) { reply(resp, -1, L_EPROTONOSUPPORT); return; }
        int hp = proto == 0 ? (type == 1 ? IPPROTO_TCP : IPPROTO_UDP) : proto;
        hsock h = socket(AF_INET, type == 1 ? SOCK_STREAM : SOCK_DGRAM, hp);
        if (h == BAD_SOCK) { int e = lerr(host_errno()); log_err("socket", -1, e); reply(resp, -1, e); return; }
        int nfd = slot_new(h, type, nb, NULL);
        if (nfd < 0) { sock_close(h); reply(resp, -1, L_EMFILE); return; }
        reply(resp, nfd, 0);
        return;
    }
    case 5: do_select(req, resp); return;
    case 6: do_poll(req, resp); return;
    case 7: reply(resp, -1, L_EOPNOTSUPP); return;  // Sysctl
    case 31: {  // EventFd(u64 initval, u32 flags) - the order as the SDK packs it: u64 first
        uint64_t init = IN(uint64_t, 0);
        uint32_t flags = req->data_size >= 12 ? IN(uint32_t, 8) : 0;
        int r = make_eventfd(init, flags);
        reply(resp, r >= 0 ? r : -1, r >= 0 ? 0 : -r);
        return;
    }
    case 23: reply(resp, 0, 0); return;  // ShutdownAllSockets
    }

    Sock *so = net_sock_get(fd);
    if (!so) { reply(resp, -1, L_EBADF); return; }
    hsock h = so->hs;
    Sock *const f = so;  // (its fields: under g_fd_lock when they change)
    switch (req->cmd) {
    case 8: case 9: case 25: {  // Recv / RecvFrom / Read
        int flags = req->cmd == 25 ? 0 : IN(int32_t, 4);
        IpcBuf *b = out_buf(req, 0);
        char *buf = b && b->addr ? (char *)(uintptr_t)b->addr : NULL;
        int cap = b ? (int)(b->size > 0x7FFFFFFF ? 0x7FFFFFFF : b->size) : 0;
        if (f->event) {  // eventfd read: the 8-byte count
            if (cap < 8) { reply(resp, -1, L_EINVAL); break; }
            pthread_mutex_lock(&g_fd_lock);
            uint64_t v = f->count;
            if (v) {
                if (f->event_sem) v = 1;
                f->count -= v;
            }
            uint64_t left = f->count;
            pthread_mutex_unlock(&g_fd_lock);
            if (!v) { reply(resp, -1, L_EAGAIN); break; }
            drain(h);
            if (left) send(h, "e", 1, 0);
            memcpy(buf, &v, 8);
            reply(resp, 8, 0);
            break;
        }
        int hf = 0;
        if (flags & 1) hf |= MSG_OOB;
        if (flags & 2) hf |= MSG_PEEK;
        if (flags & 0x40) hf |= MSG_WAITALL;
        bool wait = !f->nonblock && !(flags & 0x80);  // (MSG_DONTWAIT: only what's there now)
        bool all = wait && (flags & 0x40) && f->type == 1;  // (MSG_WAITALL: the whole buffer, or the end)
        hf &= ~MSG_WAITALL;
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        memset(&from, 0, sizeof from);
        int r, e, got = 0;
        for (;;) {
            r = req->cmd == 9 ? (int)recvfrom(h, buf + got, cap - got, hf, (struct sockaddr *)&from, &fl)
                              : (int)recv(h, buf + got, cap - got, hf);
            e = r < 0 ? lerr(host_errno()) : 0;
            if (r > 0 && all && got + r < cap) { got += r; continue; }
            if (r >= 0) { r += got; break; }
            if (e != L_EAGAIN || !wait) break;
            if (!wait_ready(h, POLLIN, f->rcv_ms)) break;  // (its receive timeout: EAGAIN, as Linux says)
        }
        if (r < 0 && got) r = got, e = 0;
#ifdef _WIN32
        if (r < 0 && e == L_EINVAL && WSAGetLastError() == WSAEMSGSIZE) r = cap, e = 0;  // (a datagram cut short)
#endif
        if (e && e != L_EAGAIN) log_err("recv", fd, e);
        if (req->cmd == 9) reply_len(resp, r, e, r >= 0 ? from_host_addr((struct sockaddr *)&from, out_buf(req, 1)) : 0);
        else reply(resp, r, e);
        break;
    }
    case 10: case 11: case 24: {  // Send / SendTo / Write
        int flags = req->cmd == 24 ? 0 : IN(int32_t, 4);
        IpcBuf *b = in_buf(req, 0);
        const char *buf = b && b->addr ? (const char *)(uintptr_t)b->addr : NULL;
        int len = b ? (int)b->size : 0;
        if (f->event) {  // eventfd write: add to the count
            uint64_t v = 0;
            if (len >= 8) memcpy(&v, buf, 8);
            if (len < 8 || v == ~0ull) { reply(resp, -1, L_EINVAL); break; }
            pthread_mutex_lock(&g_fd_lock);
            bool was0 = f->count == 0;
            f->count += v;
            pthread_mutex_unlock(&g_fd_lock);
            if (was0 && v) send(h, "e", 1, 0);
            reply(resp, 8, 0);
            break;
        }
        int hf = flags & 1 ? MSG_OOB : 0;
#ifdef MSG_NOSIGNAL
        hf |= MSG_NOSIGNAL;
#endif
        struct sockaddr_in to;
        if (req->cmd == 11 && !to_host_addr(in_buf(req, 1), &to)) { reply(resp, -1, L_EINVAL); break; }
        bool wait = !f->nonblock && !(flags & 0x80);
        int r, e, sent = 0;
        for (;;) {  // (blocking: all of it, as a blocking send does)
            r = req->cmd == 11 ? (int)sendto(h, buf + sent, len - sent, hf, (struct sockaddr *)&to, sizeof to)
                               : (int)send(h, buf + sent, len - sent, hf);
            e = r < 0 ? lerr(host_errno()) : 0;
            if (r >= 0 && wait && f->type == 1 && sent + r < len) { sent += r; continue; }
            if (r >= 0) { r += sent; break; }
            if (e != L_EAGAIN || !wait) break;
            if (!wait_ready(h, POLLOUT, f->snd_ms)) break;
        }
        if (r < 0 && sent) r = sent, e = 0;
        if (e && e != L_EAGAIN) log_err("send", fd, e);
        reply(resp, r, e);
        break;
    }
    case 12: {  // Accept
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        hsock c;
        while ((c = accept(h, (struct sockaddr *)&a, &al)) == BAD_SOCK && !f->nonblock && lerr(host_errno()) == L_EAGAIN)
            wait_ready(h, POLLIN, -1);
        if (c == BAD_SOCK) { reply(resp, -1, lerr(host_errno())); break; }
        int nfd = slot_new(c, 1, false, NULL);
        if (nfd < 0) { sock_close(c); reply(resp, -1, L_EMFILE); break; }
        reply_len(resp, nfd, 0, from_host_addr((struct sockaddr *)&a, out_buf(req, 0)));
        break;
    }
    case 13: {  // Bind
        struct sockaddr_in a;
        if (!to_host_addr(in_buf(req, 0), &a)) { reply(resp, -1, L_EINVAL); break; }
        int e = bind(h, (struct sockaddr *)&a, sizeof a) ? lerr(host_errno()) : 0;
        if (e) log_err("bind", fd, e);
        reply(resp, 0, e);
        break;
    }
    case 14: {  // Connect
        struct sockaddr_in a;
        if (!to_host_addr(in_buf(req, 0), &a)) { reply(resp, -1, L_EINVAL); break; }
        char name[128] = "", ipt[20];
        name_of(a.sin_addr.s_addr, name, sizeof name);
        pthread_mutex_lock(&g_fd_lock);
        snprintf(f->host, sizeof f->host, "%s", name);
        pthread_mutex_unlock(&g_fd_lock);
        {   // a bot match's servers (inside bros35, on this PC), or the bros35 server the player plays on: both
            // are reached plain (no TLS). local_map_connect remaps the 10.53.53.x bot server to a localhost port;
            // custom_server_map_connect sends the game's server and relay connections to the bros35 server's ports.
            uint32_t rip;
            uint16_t rport;
            bool relay = a.sin_addr.s_addr == LOCAL_RELAY_IP;
            if (relay && (local_match_active() || custom_server_active())) {
                bots_relay_connecting();  // (a new match)
                pthread_mutex_lock(&g_fd_lock);
                f->relay = true;
                pthread_mutex_unlock(&g_fd_lock);
            }
            if (local_map_connect(a.sin_addr.s_addr, a.sin_port, &rip, &rport)) {
                if (!name[0]) snprintf(name, sizeof name, "%s", a.sin_addr.s_addr == LOCAL_NEX_IP ? "local game server" : "local relay");
                a.sin_addr.s_addr = rip, a.sin_port = rport;
                pthread_mutex_lock(&g_fd_lock);
                f->plain = true;
                pthread_mutex_unlock(&g_fd_lock);
            } else if (custom_server_map_connect(a.sin_addr.s_addr, a.sin_port, &rip, &rport)) {
                if (!name[0]) snprintf(name, sizeof name, "bros35 server");
                a.sin_addr.s_addr = rip, a.sin_port = rport;
                pthread_mutex_lock(&g_fd_lock);
                f->plain = true;
                pthread_mutex_unlock(&g_fd_lock);
            }
        }
        int r = connect(h, (struct sockaddr *)&a, sizeof a), e = 0;
        if (r) {
            e = lerr(host_errno());
            if (e == L_EAGAIN) e = L_EINPROGRESS;  // (Windows: a non-blocking connect "would block")
            if (e == L_EINPROGRESS && !f->nonblock) {  // (blocking: wait for the outcome)
                if (!wait_ready(h, POLLOUT, f->snd_ms >= 0 ? f->snd_ms : 30000)) e = L_ETIMEDOUT;
                else {
                    int se = 0;
                    socklen_t sl = sizeof se;
                    getsockopt(h, SOL_SOCKET, SO_ERROR, (char *)&se, &sl);
                    e = lerr(se);
                }
            }
        }
        if (f->type == 1) {
            char errt[16] = "";  // (106, EISCONN: the game asking again about a connection that went through)
            if (e && e != L_EINPROGRESS) snprintf(errt, sizeof errt, "%d", e);
            LOG("[net] connect %s%s%s:%u (socket %d)%s%s\n", name, name[0] ? " " : "", ip_text(a.sin_addr.s_addr, ipt),
                ntohs(a.sin_port), fd, e == L_EINPROGRESS ? ": in progress" : e ? ": failed, errno " : "", errt);
        }
        reply(resp, 0, e);
        break;
    }
    case 15: case 16: {  // GetPeerName / GetSockName
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        memset(&a, 0, sizeof a);
        int r = req->cmd == 15 ? getpeername(h, (struct sockaddr *)&a, &al) : getsockname(h, (struct sockaddr *)&a, &al);
        if (r && req->cmd == 15) { reply(resp, -1, lerr(host_errno())); break; }
        reply_len(resp, 0, 0, from_host_addr((struct sockaddr *)&a, out_buf(req, 0)));
        break;
    }
    case 17: get_sock_opt(f, req, resp); break;
    case 18: reply(resp, 0, listen(h, IN(int32_t, 4)) ? lerr(host_errno()) : 0); break;
    case 19: {  // Ioctl: FIONREAD / FIONBIO (FreeBSD codes)
        uint32_t code = IN(uint32_t, 4);
        IpcBuf *o = out_buf(req, 0), *i = in_buf(req, 0);
        if (code == 0x4004667F) {  // FIONREAD
#ifdef _WIN32
            u_long n = 0;
            ioctlsocket(h, FIONREAD, &n);
#else
            int n = 0;
            ioctl(h, FIONREAD, &n);
#endif
            if (o && o->addr && o->size >= 4) { int32_t v = (int32_t)n; memcpy((void *)(uintptr_t)o->addr, &v, 4); }
            reply(resp, 0, 0);
        } else if (code == 0x8004667E) {  // FIONBIO
            int32_t v = 0;
            if (i && i->addr && i->size >= 4) memcpy(&v, (void *)(uintptr_t)i->addr, 4);
            pthread_mutex_lock(&g_fd_lock);
            f->nonblock = v != 0;
            pthread_mutex_unlock(&g_fd_lock);
            reply(resp, 0, 0);
        } else reply(resp, -1, L_EOPNOTSUPP);
        break;
    }
    case 20: {  // Fcntl(fd, cmd, arg): F_GETFL 3, F_SETFL 4; O_NONBLOCK 0x800
        int cmd = IN(int32_t, 4), arg = IN(int32_t, 8);
        if (cmd == 3) reply(resp, f->nonblock ? 0x800 : 0, 0);
        else if (cmd == 4) {
            bool nb = (arg & 0x800) != 0;
            pthread_mutex_lock(&g_fd_lock);
            f->nonblock = nb;
            pthread_mutex_unlock(&g_fd_lock);
            reply(resp, 0, 0);
        } else reply(resp, -1, L_EOPNOTSUPP);
        break;
    }
    case 21: set_sock_opt(f, fd, req, resp); break;
    case 22: {  // Shutdown(how)
        int how = IN(int32_t, 4);
        if (how < 0 || how > 2) { reply(resp, -1, L_EINVAL); break; }
        reply(resp, 0, shutdown(h, how) ? lerr(host_errno()) : 0);
        break;
    }
    case 26: net_sock_put(so); reply(resp, 0, slot_close(fd) ? L_EBADF : 0); return;  // Close
    case 27: reply(resp, -1, L_ENOENT); break;  // DuplicateSocket (bsd:s only on a Switch)
    default:
        LOG("[net] bsd cmd %u (not handled)\n", req->cmd);
        reply(resp, -1, L_EOPNOTSUPP);
    }
    net_sock_put(so);
}
SERVICE("bsd:u", bsd_u) { bsd(s, req, resp); }
SERVICE("bsd:s", bsd_s) { bsd(s, req, resp); }

// ---------------------------------------------------------------- nsd: server names ("%" = the environment, lp1)
static void nsd_resolve(const char *in, char *out, size_t n) {
    size_t k = 0;
    for (const char *p = in; *p && k + 1 < n; p++) {
        if (*p == '%') {
            for (const char *e = "lp1"; *e && k + 1 < n; e++) out[k++] = *e;
        } else out[k++] = *p;
    }
    out[k] = 0;
    if (!strcmp(out, "accounts.nintendo.com")) snprintf(out, n, "e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com");
}

static void nsd(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 10: case 11: {  // GetSettingName / GetEnvironmentIdentifier
        IpcBuf *o = out_buf(req, 0);
        if (o && o->addr && o->size) {
            memset((void *)(uintptr_t)o->addr, 0, o->size);
            if (req->cmd == 11) snprintf((char *)(uintptr_t)o->addr, o->size, "lp1");
        }
        break;
    }
    case 20: case 21: {  // Resolve / ResolveEx
        IpcBuf *i = in_buf(req, 0), *o = out_buf(req, 0);
        char name[256] = "", out[256];
        if (i && i->addr) snprintf(name, sizeof name, "%.*s", (int)(i->size < 255 ? i->size : 255), (const char *)(uintptr_t)i->addr);
        nsd_resolve(name, out, sizeof out);
        if (o && o->addr && o->size) {
            memset((void *)(uintptr_t)o->addr, 0, o->size);
            snprintf((char *)(uintptr_t)o->addr, o->size, "%s", out);
        }
        LOG("[net] nsd: %s -> %s\n", name, out);
        if (req->cmd == 21) OUT(uint32_t, 0) = 0, resp_size(resp, 4);
        break;
    }
    case 63: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;   // IsChangeEnvironmentIdentifierDisabled
    case 100: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;  // GetApplicationServerEnvironmentType: lp
    case 12: case 13: case 15: break;
    default: LOG("[net] nsd cmd %u (ok)\n", req->cmd);
    }
}
SERVICE("nsd:u", nsd_u) { nsd(s, req, resp); }
SERVICE("nsd:a", nsd_a) { nsd(s, req, resp); }

// ---------------------------------------------------------------- sfdnsres: name lookups
// The IPv4 addresses for host: Nintendo's online names go to Nextendo's servers; others are looked up. Returns the
// count (0: not found)
static int lookup(const char *host, uint32_t *ips, int max) {
    char ip[64];
    struct in_addr lit;
    if (inet_pton(AF_INET, host, &lit) == 1) { ips[0] = lit.s_addr; return 1; }
    if (nextendo_redirect(host, ip, sizeof ip)) {
        inet_pton(AF_INET, ip, &lit);
        ips[0] = lit.s_addr;
        return lit.s_addr ? 1 : 0;
    }
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    if (getaddrinfo(host, NULL, &hints, &res) || !res) return 0;
    int n = 0;
    for (struct addrinfo *a = res; a && n < max; a = a->ai_next)
        if (a->ai_family == AF_INET) ips[n++] = ((struct sockaddr_in *)a->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    return n;
}

static void put_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }

// The packed addrinfo list (big-endian fields; the sockaddr's port and address byte-reversed, as the guest's
// ntohs / ntohl expect): returns the size written, terminator included
static uint32_t pack_addrinfo(uint8_t *out, size_t cap, const uint32_t *ips, int n, uint16_t port, const char *canon) {
    size_t k = 0, cl = strlen(canon) + 1;
    for (int i = 0; i < n; i++) {
        if (k + 0x28 + cl + 4 > cap) break;
        uint8_t *e = out + k;
        put_be32(e, 0xBEEFCAFE), put_be32(e + 4, 0), put_be32(e + 8, 2), put_be32(e + 0xC, 0), put_be32(e + 0x10, 0);
        put_be32(e + 0x14, 16);
        uint8_t *sa = e + 0x18;
        memset(sa, 0, 16);
        sa[0] = 16, sa[1] = 2;
        sa[2] = (uint8_t)port, sa[3] = (uint8_t)(port >> 8);  // (port as a little-endian u16)
        const uint8_t *b = (const uint8_t *)&ips[i];
        sa[4] = b[3], sa[5] = b[2], sa[6] = b[1], sa[7] = b[0];  // (address byte-reversed)
        memcpy(e + 0x28, canon, cl);
        k += 0x28 + cl;
    }
    if (k + 4 <= cap) memset(out + k, 0, 4), k += 4;
    return (uint32_t)k;
}

static void sfdnsres(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    net_host_init();
    switch (req->cmd) {
    case 6: case 12: case 2: case 10: {  // GetAddrInfoRequest(WithOptions) / GetHostByNameRequest(WithOptions)
        bool nsd_bit = IN(uint32_t, 0) & 1;
        bool addrinfo = req->cmd == 6 || req->cmd == 12, with_opts = req->cmd >= 10;
        IpcBuf *hb = in_buf(req, 0), *sb = addrinfo ? in_buf(req, 1) : NULL, *ob = out_buf(req, 0);
        char host[256] = "", res[256], svc[32] = "";
        if (hb && hb->addr) snprintf(host, sizeof host, "%.*s", (int)(hb->size < 255 ? hb->size : 255), (const char *)(uintptr_t)hb->addr);
        if (sb && sb->addr && sb->size) snprintf(svc, sizeof svc, "%.*s", (int)(sb->size < 31 ? sb->size : 31), (const char *)(uintptr_t)sb->addr);
        if (nsd_bit) nsd_resolve(host, res, sizeof res);
        else snprintf(res, sizeof res, "%s", host);
        uint32_t ips[8];
        int n = res[0] ? lookup(res, ips, 8) : 0;
        uint16_t port = (uint16_t)atoi(svc);
        char ipt[20];
        LOG("[net] lookup %s%s%s -> %s%s\n", res, svc[0] ? ":" : "", svc, n ? ip_text(ips[0], ipt) : "not found",
            n && nextendo_is_online_name(res) ? " (Nextendo Network)" : "");
        for (int i = 0; i < n; i++) {
            remember_name(ips[i], res);
            if (port) g_port_ip[port / 64][port % 64] = ips[i];
        }
        uint8_t *out = ob && ob->addr ? (uint8_t *)(uintptr_t)ob->addr : NULL;
        size_t cap = ob ? ob->size : 0;
        uint32_t size = 0;
        if (out && cap && n) {
            if (addrinfo) size = pack_addrinfo(out, cap, ips, n, port, res);
            else {  // hostent: name, alias count (BE) + aliases, type, length, address count + addresses
                size_t k = 0, nl = strlen(res) + 1;
                if (nl + 4 + 4 + 4 + (size_t)n * 4 <= cap) {
                    memcpy(out, res, nl), k = nl;
                    put_be32(out + k, 0), k += 4;
                    out[k] = 0, out[k + 1] = 2, out[k + 2] = 0, out[k + 3] = 4, k += 4;
                    put_be32(out + k, (uint32_t)n), k += 4;
                    for (int i = 0; i < n; i++) {
                        const uint8_t *b = (const uint8_t *)&ips[i];
                        out[k++] = b[3], out[k++] = b[2], out[k++] = b[1], out[k++] = b[0];
                    }
                    size = (uint32_t)k;
                }
            }
        }
        int gai = n ? 0 : 7 /* EAI_NODATA */, herr = n ? 0 : 1 /* HOST_NOT_FOUND */;
        if (with_opts) {
            OUT(uint32_t, 0) = size, OUT(int32_t, 4) = gai, OUT(int32_t, 8) = herr, OUT(uint32_t, 0xC) = 0;
            resp_size(resp, 16);
        } else {
            OUT(int32_t, 0) = addrinfo ? gai : herr, OUT(int32_t, 4) = addrinfo ? herr : gai, OUT(uint32_t, 8) = size;
            resp_size(resp, 12);
        }
        break;
    }
    case 7: case 13: {  // GetNameInfoRequest(WithOptions): numeric only
        IpcBuf *ab = in_buf(req, 0), *hb = out_buf(req, 0), *pb = out_buf(req, 1);
        int gai = 4;
        if (ab && ab->addr && ab->size >= 8) {
            const uint8_t *g = (const uint8_t *)(uintptr_t)ab->addr;
            gai = 0;
            if (hb && hb->addr && hb->size) snprintf((char *)(uintptr_t)hb->addr, hb->size, "%u.%u.%u.%u", g[4], g[5], g[6], g[7]);
            if (pb && pb->addr && pb->size) snprintf((char *)(uintptr_t)pb->addr, pb->size, "%u", (unsigned)(g[2] << 8 | g[3]));
        }
        OUT(int32_t, 0) = gai, OUT(int32_t, 4) = 0, OUT(int32_t, 8) = 0;
        resp_size(resp, req->cmd == 13 ? 12 : 8);
        break;
    }
    case 3: case 11:  // GetHostByAddrRequest(WithOptions): not looked up
        if (req->cmd == 11) OUT(uint32_t, 0) = 0, OUT(int32_t, 4) = 7, OUT(int32_t, 8) = 1, resp_size(resp, 16);
        else OUT(int32_t, 0) = 1, OUT(int32_t, 4) = 7, OUT(uint32_t, 8) = 0, resp_size(resp, 12);
        break;
    case 4: case 5: {  // Get(Host|Gai)StringErrorRequest
        IpcBuf *o = out_buf(req, 0);
        if (o && o->addr && o->size) snprintf((char *)(uintptr_t)o->addr, o->size, "%s", "name lookup failed");
        break;
    }
    case 8: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetCancelHandleRequest
    case 9: break;                                            // CancelRequest
    case 14: OUT(int32_t, 0) = 0, OUT(int32_t, 4) = 0; resp_size(resp, 8); break;
    default: LOG("[net] sfdnsres cmd %u (ok)\n", req->cmd);
    }
}
SERVICE("sfdnsres", sfdnsres_svc) { sfdnsres(s, req, resp); }
