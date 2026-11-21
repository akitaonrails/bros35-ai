// The local game server for bot matches: see localnex.h. What it answers follows a recording of the game against
// Nextendo Network's server and the protocol notes in kinnay's NintendoClients wiki (NEX, PRUDP Lite, eagle).
#include "localnex.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../rt.h"
#include "../settings.h"
#include "nexwire.h"
#include "nextendo.h"
#include "tls.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET hsock;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int hsock;
#define BAD_SOCK (-1)
#define sock_close close
#endif

#ifdef HAVE_OPENSSL
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#endif

#define SECURE_PID 2ull               // (the matchmaking server's account, as in the station URL)
#define RENDEZVOUS_PID 257049437023956657ull  // (Quazal Rendez-Vous: the sender of the relay hand-off)
#define LOBBY_GID 1u
#define ROUND_ID 1u
#define BOT_PID_BASE 0x00B05350000ull  // bots' accounts: BOT_PID_BASE + 1 .. 34

// Whether the game's online mode plays against bots now. Decided when the game looks up its game server (a new
// online session): Always / Never as set; Auto: bots when not signed in to Nextendo, or when nobody is playing Super
// Mario Bros. 35 on Nextendo's server right then. (test: LARECOMP_BOTS=1 / 0)
static int g_decided = -1;
static bool nobody_on_nextendo(void) {
    HttpResp r;
    char err[200];
    if (!nextendo_api_get("/api/online-counts", &r, err, sizeof err)) {
        LOG("[bots] Nextendo's player count isn't available (%s): a bot match\n", err);
        return true;
    }
    const char *k = r.status == 200 ? strstr(r.body, "\"0100277011f1a000\"") : NULL;
    int n = 0;
    if (k && (k = strchr(k, ':'))) n = atoi(k + 1);
    LOG("[bots] players on Nextendo's Super Mario Bros. 35 server: %d (HTTP %d)\n", n, r.status);
    http_resp_free(&r);
    return n <= 0;
}
void local_match_decide(void) {
    if (g_settings.host_online) { g_decided = 1; return; }  // hosting: a local match for friends to join
    if (custom_server_active()) { g_decided = 0; return; }  // joining a self-hosted server, not local bots
    const char *e = getenv("LARECOMP_BOTS");
    bool v;
    if (e && *e) v = *e != '0';
    else if (g_settings.bot_matches == BOTS_ALWAYS) v = true;
    else if (g_settings.bot_matches == BOTS_NEVER) v = false;
    else v = !nextendo_signed_in() || nobody_on_nextendo();
    if (v != (g_decided == 1)) LOG("[bots] this online session: %s\n", v ? "a bot match (local)" : "Nextendo Network");
    g_decided = v;
}
bool local_match_active(void) {
    if (g_settings.host_online) return true;   // hosting: run the local match for friends to join
    if (custom_server_active()) return false;  // joining a self-hosted server, not local bots
    if (g_decided < 0) {  // (before the game looks up its server: as it would be decided now, without asking Nextendo)
        const char *e = getenv("LARECOMP_BOTS");
        if (e && *e) return *e != '0';
        if (g_settings.bot_matches != BOTS_AUTO) return g_settings.bot_matches == BOTS_ALWAYS;
        return !nextendo_signed_in();
    }
    return g_decided == 1;
}

// ---------------------------------------------------------------- byte writer / reader (NEX: little-endian)
typedef struct { uint8_t *b; size_t n, cap; } Wr;
static void w_grow(Wr *w, size_t k) { if (w->n + k > w->cap) w->cap = (w->n + k) * 2 + 256, w->b = realloc(w->b, w->cap); }
static void w_bytes(Wr *w, const void *p, size_t k) { w_grow(w, k); memcpy(w->b + w->n, p, k); w->n += k; }
static void w_u8(Wr *w, uint8_t v) { w_bytes(w, &v, 1); }
static void w_u16(Wr *w, uint16_t v) { uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)}; w_bytes(w, b, 2); }
static void w_u32(Wr *w, uint32_t v) { uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)}; w_bytes(w, b, 4); }
static void w_u64(Wr *w, uint64_t v) { w_u32(w, (uint32_t)v); w_u32(w, (uint32_t)(v >> 32)); }
static void w_string(Wr *w, const char *s) { size_t l = strlen(s) + 1; w_u16(w, (uint16_t)l); w_bytes(w, s, l); }
static void w_buffer(Wr *w, const void *p, size_t k) { w_u32(w, (uint32_t)k); w_bytes(w, p, k); }
static size_t w_struct_begin(Wr *w, uint8_t version) { w_u8(w, version); size_t at = w->n; w_u32(w, 0); return at; }
static void w_struct_end(Wr *w, size_t at) {
    uint32_t len = (uint32_t)(w->n - at - 4);
    w->b[at] = (uint8_t)len, w->b[at + 1] = (uint8_t)(len >> 8), w->b[at + 2] = (uint8_t)(len >> 16), w->b[at + 3] = (uint8_t)(len >> 24);
}
static void w_free(Wr *w) { free(w->b); memset(w, 0, sizeof *w); }

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

// NEX DateTime: year << 26 | month << 22 | day << 17 | hour << 12 | minute << 6 | second
static uint64_t nex_now(void) {
    time_t t = time(NULL);
    struct tm g;
#ifdef _WIN32
    gmtime_s(&g, &t);
#else
    gmtime_r(&t, &g);
#endif
    return (uint64_t)(g.tm_year + 1900) << 26 | (uint64_t)(g.tm_mon + 1) << 22 | (uint64_t)g.tm_mday << 17 |
           (uint64_t)g.tm_hour << 12 | (uint64_t)g.tm_min << 6 | (uint64_t)g.tm_sec;
}

// ---------------------------------------------------------------- Kerberos (the login ticket: RC4, then HMAC-MD5)
static void rc4(const uint8_t *key, size_t kl, uint8_t *d, size_t n) {
    uint8_t s[256];
    for (int i = 0; i < 256; i++) s[i] = (uint8_t)i;
    for (int i = 0, j = 0; i < 256; i++) {
        j = (j + s[i] + key[i % kl]) & 255;
        uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
    }
    for (size_t k = 0, i = 0, j = 0; k < n; k++) {
        i = (i + 1) & 255, j = (j + s[i]) & 255;
        uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
        d[k] ^= s[(s[i] + s[j]) & 255];
    }
}
static void kerberos_encrypt(const uint8_t *key, size_t kl, Wr *data) {
    rc4(key, kl, data->b, data->n);
#ifdef HAVE_OPENSSL
    unsigned char mac[16];
    unsigned int ml = 16;
    HMAC(EVP_md5(), key, (int)kl, data->b, data->n, mac, &ml);
    w_bytes(data, mac, 16);
#endif
}

// ---------------------------------------------------------------- local listeners (127.0.0.1, any free port)
static uint16_t g_nex_port, g_relay_port;
static pthread_once_t g_listen_once = PTHREAD_ONCE_INIT;

typedef struct { hsock s; bool relay; } ConnArg;
static void *nex_conn_thread(void *arg);
static void *relay_conn_thread(void *arg);

typedef struct { hsock ls; bool relay; } ListenArg;
static void *listen_thread(void *arg) {
    ListenArg *la = arg;
    for (;;) {
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        hsock c = accept(la->ls, (struct sockaddr *)&a, &al);
        if (c == BAD_SOCK) continue;
        int one = 1;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
        ConnArg *ca = malloc(sizeof *ca);
        ca->s = c, ca->relay = la->relay;
        pthread_t t;
        if (pthread_create(&t, NULL, la->relay ? relay_conn_thread : nex_conn_thread, ca) == 0) pthread_detach(t);
        else sock_close(c), free(ca);
    }
    return NULL;
}
static uint16_t start_listener(bool relay) {
    hsock ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    // Hosting (docs/selfhost-server.md): bind to every interface on a fixed port so friends can reach it; otherwise
    // this is the in-process bot server, on localhost with any free port.
    bool host = g_settings.host_online;
    a.sin_addr.s_addr = host ? htonl(INADDR_ANY) : htonl(0x7F000001);
    if (host) a.sin_port = htons(relay ? HOST_RELAY_PORT : HOST_NEX_PORT);
    int one = 1;
    if (ls != BAD_SOCK) setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    socklen_t al = sizeof a;
    if (ls == BAD_SOCK || bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 8) || getsockname(ls, (struct sockaddr *)&a, &al)) {
        LOG("[bots] couldn't open a %s port for the %s%s\n", host ? "host" : "local", relay ? "relay" : "game server",
            host ? " (is another bros35 already hosting?)" : "");
        return 0;
    }
    ListenArg *la = malloc(sizeof *la);
    la->ls = ls, la->relay = relay;
    pthread_t t;
    pthread_create(&t, NULL, listen_thread, la);
    pthread_detach(t);
    return ntohs(a.sin_port);
}
static void listen_once(void) {
    net_host_init();
    g_nex_port = start_listener(false);
    g_relay_port = start_listener(true);
    LOG("[bots] %s game server on port %u, relay on port %u\n", g_settings.host_online ? "host" : "local",
        g_nex_port, g_relay_port);
    if (g_settings.host_online && g_nex_port) {
        uint32_t ip = net_local_ipv4();  // (runtime/net/tls.c)
        char ipt[20] = "this PC's IP";
        if (ip) { const uint8_t *b = (const uint8_t *)&ip; snprintf(ipt, sizeof ipt, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]); }
        LOG("[host] hosting a server: friends set Self-hosted server to %s:%u (open/forward ports %u and %u)\n",
            ipt, g_nex_port, g_nex_port, g_relay_port);
    }
}

bool local_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port) {
    (void)port;
    if (ip_net != LOCAL_NEX_IP && ip_net != LOCAL_RELAY_IP) return false;
    pthread_once(&g_listen_once, listen_once);
    *real_ip = htonl(0x7F000001);
    *real_port = htons(ip_net == LOCAL_NEX_IP ? g_nex_port : g_relay_port);
    return *real_port != 0;
}

// ---------------------------------------------------------------- WebSocket (server side)
static bool send_all(hsock s, const void *d, size_t n) {
    const char *p = d;
    while (n) {
        int k = (int)send(s, p, (int)(n > 65536 ? 65536 : n), 0);
        if (k <= 0) return false;
        p += k, n -= (size_t)k;
    }
    return true;
}
// reads the upgrade request and answers it; false if it isn't one
static bool ws_accept(hsock s, WsReader *r, char *path, size_t pn) {
    char req[4096];
    size_t n = 0;
    while (n < sizeof req - 1) {
        int k = (int)recv(s, req + n, (int)(sizeof req - 1 - n), 0);
        if (k <= 0) return false;
        n += (size_t)k;
        req[n] = 0;
        char *end = strstr(req, "\r\n\r\n");
        if (end) {
            size_t used = (size_t)(end + 4 - req);
            char key[128] = "";
            const char *kh = strstr(req, "Sec-WebSocket-Key:");
            if (!kh) kh = strstr(req, "sec-websocket-key:");
            if (kh) sscanf(kh + 18, " %127[^\r\n]", key);
            sscanf(req, "GET %255s", path);
            (void)pn;
            const char *ph = strstr(req, "Sec-WebSocket-Protocol:");
            char proto[64] = "";
            if (ph) sscanf(ph + 23, " %63[^\r\n,]", proto);
            unsigned char sha[20] = {0};
            char accept[64] = "";
#ifdef HAVE_OPENSSL
            char cat[256];
            snprintf(cat, sizeof cat, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
            SHA1((const unsigned char *)cat, strlen(cat), sha);
            EVP_EncodeBlock((unsigned char *)accept, sha, 20);
#endif
            char resp[400];
            int rl = snprintf(resp, sizeof resp,
                              "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                              "Sec-WebSocket-Accept: %s\r\n%s%s%s\r\n",
                              accept, proto[0] ? "Sec-WebSocket-Protocol: " : "", proto, proto[0] ? "\r\n" : "");
            if (!send_all(s, resp, (size_t)rl)) return false;
            ws_reader_init(r, false);
            if (n > used) ws_reader_feed(r, req + used, n - used);
            return true;
        }
    }
    return false;
}
static bool ws_send(hsock s, pthread_mutex_t *lk, const void *d, size_t n) {
    uint8_t stack[2048];
    uint8_t *f = n + 10 <= sizeof stack ? stack : malloc(n + 10);
    size_t fl = ws_frame(f, 2, d, n);
    if (lk) pthread_mutex_lock(lk);
    bool ok = send_all(s, f, fl);
    if (lk) pthread_mutex_unlock(lk);
    if (f != stack) free(f);
    return ok;
}
// the next binary message (blocking); false when the connection ends
static bool ws_recv(hsock s, WsReader *r, const uint8_t **d, size_t *n) {
    for (;;) {
        int op;
        if (ws_reader_next(r, &op, d, n)) {
            if (op == 8) return false;
            if (op == 2 || op == 1) return true;
            continue;
        }
        char buf[8192];
        int k = (int)recv(s, buf, sizeof buf, 0);
        if (k <= 0) return false;
        ws_reader_feed(r, buf, (size_t)k);
    }
}

// ---------------------------------------------------------------- NEX: PRUDP Lite connections and RMC calls
typedef struct {
    hsock s;
    pthread_mutex_t lock;
    uint8_t my_port, their_port, my_type, their_type;
    uint16_t seq;  // (my reliable data packets: 1, 2, ...)
    uint64_t pid;
} NexConn;

static NexConn *g_player_secure;  // (the player's matchmaking connection: notifications go there)
static uint64_t g_player_pid;
static uint8_t g_session_key[32];

static void prudp_send(NexConn *c, int type, int flags, uint16_t seq, uint8_t frag, const uint8_t *opts, size_t ol,
                       const uint8_t *payload, size_t pl) {
    PrudpPacket p = {0};
    p.src_type = c->my_type, p.dst_type = c->their_type;
    p.src_port = c->my_port, p.dst_port = c->their_port;
    p.type = (uint16_t)type, p.flags = (uint16_t)flags, p.seq = seq, p.fragment = frag;
    p.opts = opts, p.opts_len = ol, p.payload = payload, p.payload_len = pl;
    uint8_t buf[2000];
    size_t n = prudp_build(buf, sizeof buf, &p);
    if (n) ws_send(c->s, &c->lock, buf, n);
}
// reliable data (split into fragments: 1, 2, ..., 0 for the last)
static void prudp_send_data(NexConn *c, const uint8_t *d, size_t n) {
    const size_t max = 1300;
    pthread_mutex_lock(&c->lock);
    size_t parts = n ? (n + max - 1) / max : 1;
    uint16_t first = c->seq;
    c->seq = (uint16_t)(c->seq + parts);
    pthread_mutex_unlock(&c->lock);
    for (size_t i = 0; i < parts; i++) {
        size_t off = i * max, len = n - off < max ? n - off : max;
        uint8_t frag = i + 1 == parts ? 0 : (uint8_t)(i + 1);
        prudp_send(c, PRUDP_DATA, PRUDP_RELIABLE | PRUDP_NEED_ACK | PRUDP_HAS_SIZE, (uint16_t)(first + i), frag, NULL, 0, d + off, len);
    }
}
static void rmc_reply(NexConn *c, int proto, uint32_t call, uint32_t method, const Wr *body) {
    Wr w = {0};
    w_u32(&w, 0);
    w_u8(&w, (uint8_t)proto);
    w_u8(&w, 1);
    w_u32(&w, call);
    w_u32(&w, method | 0x8000);
    if (body && body->n) w_bytes(&w, body->b, body->n);
    uint32_t sz = (uint32_t)(w.n - 4);
    memcpy(w.b, &sz, 4);
    prudp_send_data(c, w.b, w.n);
    w_free(&w);
}
static void rmc_error(NexConn *c, int proto, uint32_t call, uint32_t code) {
    Wr w = {0};
    w_u32(&w, 0);
    w_u8(&w, (uint8_t)proto);
    w_u8(&w, 0);
    w_u32(&w, code);
    w_u32(&w, call);
    uint32_t sz = (uint32_t)(w.n - 4);
    memcpy(w.b, &sz, 4);
    prudp_send_data(c, w.b, w.n);
    w_free(&w);
}
static void rmc_request(NexConn *c, int proto, uint32_t method, const Wr *body) {
    static uint32_t call = 0xFFFF0000;
    Wr w = {0};
    w_u32(&w, 0);
    w_u8(&w, (uint8_t)(proto | 0x80));
    w_u32(&w, ++call);
    w_u32(&w, method);
    if (body && body->n) w_bytes(&w, body->b, body->n);
    uint32_t sz = (uint32_t)(w.n - 4);
    memcpy(w.b, &sz, 4);
    prudp_send_data(c, w.b, w.n);
    w_free(&w);
}

// NotificationEvent (revision 0, or 1 with a map of strings)
static void notify(NexConn *c, uint64_t source, uint32_t type, uint64_t p1, uint64_t p2, const char *str, uint64_t p3,
                   const char *const *map_kv, int map_n) {
    Wr w = {0};
    size_t at = w_struct_begin(&w, map_n ? 1 : 0);
    w_u64(&w, source);
    w_u32(&w, type);
    w_u64(&w, p1);
    w_u64(&w, p2);
    w_string(&w, str ? str : "");
    w_u64(&w, p3);
    if (map_n) {
        w_u32(&w, (uint32_t)map_n);
        for (int i = 0; i < map_n; i++) {
            w_string(&w, map_kv[i * 2]);
            w_u8(&w, 4);  // (Variant: string)
            w_string(&w, map_kv[i * 2 + 1]);
        }
    }
    w_struct_end(&w, at);
    rmc_request(c, 14, 1, &w);
    w_free(&w);
    LOG("[bots] notification %u to the game\n", type);
}

// ---- the calls
static void auth_login(NexConn *c, uint32_t call) {
    // ValidateAndRequestTicketWithParam: the player's account (any id token is fine here), a ticket for the matchmaking
    // server, and where it is
    uint64_t pid = nextendo_account_id();
    if (!pid) pid = 0x00B0535001ull;
    g_player_pid = pid;
    c->pid = pid;
    uint8_t source_key[32];
    tls_random(source_key, sizeof source_key);
    tls_random(g_session_key, sizeof g_session_key);
    Wr ticket = {0};
    w_bytes(&ticket, g_session_key, 32);
    w_u64(&ticket, SECURE_PID);
    uint8_t internal[16];
    tls_random(internal, sizeof internal);
    w_buffer(&ticket, internal, sizeof internal);
    kerberos_encrypt(source_key, sizeof source_key, &ticket);
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", source_key[i]);
    char url[200];
    snprintf(url, sizeof url, "prudp:/address=%s;port=60001;CID=1;PID=%llu;sid=1;stream=10;type=2", LOCAL_NEX_IP_TEXT,
             (unsigned long long)SECURE_PID);
    Wr w = {0};
    size_t at = w_struct_begin(&w, 1);
    w_u64(&w, pid);
    w_buffer(&w, ticket.b, ticket.n);
    w_string(&w, url);
    w_u64(&w, nex_now());
    w_string(&w, "bros35");
    w_string(&w, hex);
    w_struct_end(&w, at);
    rmc_reply(c, 10, call, 6, &w);
    w_free(&w), w_free(&ticket);
    LOG("[bots] the game logged in to the local server\n");
}

static void secure_register(NexConn *c, uint32_t call) {
    c->pid = g_player_pid;
    g_player_secure = c;
    Wr w = {0};
    w_u32(&w, 0x00010001);  // (success)
    w_u32(&w, 1);           // connection id
    char url[200];
    snprintf(url, sizeof url, "prudp:/address=127.0.0.1;port=1;Pl=3;Tpt=2;natf=0;natm=0;pmp=0;sid=%u;upnp=0;PID=%llu;RVCID=1;type=3",
             c->their_port, (unsigned long long)c->pid);
    w_string(&w, url);
    rmc_reply(c, 11, call, 1, &w);
    w_free(&w);
}

// the match settings the server hands the game (index 0: Nextendo's and kinnay's values; 10: none)
static void utility_integer_settings(NexConn *c, uint32_t call, uint32_t index) {
    static const int32_t s0[17] = {60, 30, 90, 1, 0, 0, 0, 0, 0, 0, 5, 3, 1, 30, 30, 180, 0};
    Wr w = {0};
    if (index == 0) {
        w_u32(&w, 17);
        for (int i = 0; i < 17; i++) w_u16(&w, (uint16_t)i), w_u32(&w, (uint32_t)s0[i]);
    } else w_u32(&w, 0);
    rmc_reply(c, 110, call, 7, &w);
    w_free(&w);
}

// The lobby owner's "participants_cnt" message (MessageDelivery: a BinaryMessage to the gathering), as the game sends
// it when it owns a lobby: [gathering id][1016][participants]. Here the bot owner sends it to the player.
static void send_participants(NexConn *c, uint32_t gid, uint32_t count) {
    static const char *const hex =
        "0e0042696e6172794d657373616765006c000000680000000000000000004b0000000000000000000000000000000000000000000000"
        "00000000000000000100000011007061727469636970616e74735f636e74000100000010000000020000000000000000000000a50000"
        "00000e0000000c00a5000000f803000001000000";
    uint8_t m[128];
    for (int i = 0; i < 128; i++) {
        unsigned v;
        sscanf(hex + i * 2, "%2x", &v);
        m[i] = (uint8_t)v;
    }
    memcpy(m + 0x69, &gid, 4);   // the recipient (the gathering)
    memcpy(m + 0x74, &gid, 4);   // its body: the gathering, 1016, the count
    memcpy(m + 0x7c, &count, 4);
    rmc_request(c, 27, 1, &(Wr){m, sizeof m, sizeof m});
    LOG("[bots] the lobby owner says %u participants\n", count);
}

typedef struct { NexConn *c; uint32_t gid; char url[100], token[200]; bool player_owns; } Handoff;
static void *handoff_thread(void *arg) {
    Handoff *h = arg;
    struct timespec ts = {1, 0};
    nanosleep(&ts, NULL);
    const char *kv[] = {"url", h->url, "token", h->token};
    notify(h->c, RENDEZVOUS_PID, 200000, h->gid, 0, "", 0, kv, 2);
    if (h->player_owns) {  // (the owner hears of each joining player: the 34 bots)
        notify(h->c, g_player_pid, 3001, h->gid, g_player_pid, "", 1, NULL, 0);
        for (int i = 2; i <= 35; i++) notify(h->c, BOT_PID_BASE + (uint64_t)i, 3001, h->gid, BOT_PID_BASE + (uint64_t)i, "", 1, NULL, 0);
        free(h);
        return NULL;
    }
    send_participants(h->c, h->gid, 35);
    // the lobby is full: its host (the first bot) starts the round
    nanosleep(&ts, NULL);
    notify(h->c, BOT_PID_BASE + 1, 116000, ROUND_ID, 0, "", 0, NULL, 0);
    free(h);
    return NULL;
}

// AutoMatchmakeWithParam_Postpone: the player joins the bots' lobby (a bot owns it and hosts the match); the reply is
// the game's own session with the lobby's ids, and the relay's address follows as a notification
static void auto_matchmake(NexConn *c, uint32_t call, const uint8_t *body, size_t n) {
    // AutoMatchmakeParam (header 5) { Gathering (header 5 + gid, owner, host, ...), MatchmakeSession (header 5 + ...) }
    if (n < 5 + 5 + 21 + 5) { rmc_error(c, 109, call, 0x8001000A); return; }
    size_t g = 5;                                  // the Gathering's header
    size_t glen = rd32(body + g + 1), m = g + 5 + glen;  // the MatchmakeSession's header
    size_t mlen = m + 5 <= n ? rd32(body + m + 1) : 0;
    if (m + 5 + mlen > n) { rmc_error(c, 109, call, 0x8001000A); return; }
    Wr w = {0};
    w_bytes(&w, body + g, 5 + glen);  // the Gathering, with the lobby's ids
    uint8_t *gc = w.b + 5;
    uint32_t gid = LOBBY_GID;
    // The player owns the lobby, as when it opens one alone and others join: the game then drives the match start
    // (it closes the lobby, starts the round, goes to the relay). (A lobby a bot owns only waits; test:
    // LARECOMP_BOTS_OWNER=bot.)
    bool player_owns = !(getenv("LARECOMP_BOTS_OWNER") && !strcmp(getenv("LARECOMP_BOTS_OWNER"), "bot"));
    uint64_t owner = player_owns ? g_player_pid : BOT_PID_BASE + 1;
    memcpy(gc, &gid, 4), memcpy(gc + 4, &owner, 8), memcpy(gc + 12, &owner, 8);
    // The MatchmakeSession as a server returns it: the game's own fields, with the participants counted, a session
    // key, the server's parameters (@SR, @GIR - Nextendo's values) and the time it started
    const uint8_t *s = body + m + 5, *se = s + mlen;
    size_t k = 4;                                    // game mode
    if (s + k + 4 > se) { w_free(&w); rmc_error(c, 109, call, 0x8001000A); return; }
    k += 4 + 4 * (size_t)rd32(s + k);                // attributes
    k += 1 + 4;                                      // open participation, matchmake system
    k += 4 + (size_t)rd32(s + k);                    // application buffer
    size_t pc = k;                                   // participation count
    k += 4 + 1;                                      // (+ progress score)
    size_t sk = k;                                   // session key buffer
    k += 4 + (size_t)rd32(s + k);
    k += 4;                                          // option
    size_t mp = k;                                   // MatchmakeParam (structure)
    if (s + mp + 5 > se) { w_free(&w); rmc_error(c, 109, call, 0x8001000A); return; }
    size_t after_mp = mp + 5 + rd32(s + mp + 1);
    size_t after_time = after_mp + 8;                // (started time)
    if (s + after_time > se) { w_free(&w); rmc_error(c, 109, call, 0x8001000A); return; }
    size_t mh = w_struct_begin(&w, s[-5]);
    w_bytes(&w, s, pc);
    w_u32(&w, 35);                                   // participants: the player and the 34 bots
    w_bytes(&w, s + pc + 4, 1);                      // progress score
    uint8_t key[32];
    tls_random(key, sizeof key);
    w_buffer(&w, key, sizeof key);
    (void)sk;
    w_bytes(&w, s + k - 4, 4);                       // option
    size_t ph = w_struct_begin(&w, s[mp]);
    w_u32(&w, 2);
    w_string(&w, "@SR"), w_u8(&w, 3), w_u8(&w, 1);
    w_string(&w, "@GIR"), w_u8(&w, 1), w_u64(&w, 3);
    w_struct_end(&w, ph);
    w_u64(&w, nex_now());
    w_bytes(&w, s + after_time, (size_t)(se - (s + after_time)));
    w_struct_end(&w, mh);
    // the relay: its address and a token (any: the local relay takes it)
    char url[100];
    snprintf(url, sizeof url, "wss://%s:443/%u", LOCAL_RELAY_IP_TEXT, gid);
    char token[200];
    unsigned char raw[24];
    tls_random(raw, sizeof raw);
    b64url(raw, sizeof raw, token, sizeof token);
    // (the reply first, the relay's address a second later: the game takes the address only for the gathering it's
    // in, which it stores when its update loop sees the reply - a hand-off that comes before then is dropped. Real
    // servers sent it once the relay was up, seconds later.)
    rmc_reply(c, 109, call, 40, &w);
    w_free(&w);
    Handoff *h = calloc(1, sizeof *h);
    h->c = c, h->gid = gid, h->player_owns = player_owns;
    snprintf(h->url, sizeof h->url, "%s", url);
    snprintf(h->token, sizeof h->token, "%s", token);
    pthread_t t;
    if (pthread_create(&t, NULL, handoff_thread, h) == 0) pthread_detach(t);
    LOG("[bots] the game joined the bots' lobby (relay %s)\n", url);
    extern void menu_notice(const char *text, double seconds);
    menu_notice(nextendo_signed_in() ? "Nobody else is playing right now: a match against 34 bots."
                                     : "A match against 34 bots (not signed in to Nextendo Network).", 6);
}

// the round's players (the host bot first, then the player, then the other bots)
static uint64_t round_pid(int i) { return i == 0 ? BOT_PID_BASE + 1 : i == 1 ? g_player_pid : BOT_PID_BASE + (uint64_t)i; }

// MatchmakeRefereeStartRoundParam {category, gid, pids, report summary mode, event id}
static void start_round_param(NexConn *c, uint32_t call) {
    Wr w = {0};
    size_t at = w_struct_begin(&w, 0);
    w_u32(&w, 0);
    w_u32(&w, LOBBY_GID);
    w_u32(&w, 35);
    for (int i = 0; i < 35; i++) w_u64(&w, round_pid(i));
    w_u8(&w, 0);
    w_u32(&w, 0);
    w_struct_end(&w, at);
    rmc_reply(c, 120, call, 2, &w);
    w_free(&w);
}

// GetDetailedParticipants: the player and the 34 bots
static void detailed_participants(NexConn *c, uint32_t call) {
    Wr w = {0};
    w_u32(&w, 35);
    for (int i = 0; i < 35; i++) {
        size_t at = w_struct_begin(&w, 0);
        w_u64(&w, round_pid(i));
        w_string(&w, "");
        w_string(&w, "");
        w_u16(&w, 1);
        w_struct_end(&w, at);
    }
    rmc_reply(c, 21, call, 15, &w);
    w_free(&w);
}

static void handle_rmc(NexConn *c, const uint8_t *d, size_t n) {
    RmcMessage m;
    if (!rmc_parse(d, n, &m) || !m.request) return;
    LOG("[bots] call %d/%u (%zu bytes)\n", m.protocol, m.method, m.body_len);
    Wr empty = {0};
    switch (m.protocol << 16 | m.method) {
    case 10 << 16 | 6: auth_login(c, m.call_id); break;
    case 11 << 16 | 1: secure_register(c, m.call_id); break;
    case 110 << 16 | 5: {  // GetAssociatedNexUniqueIdWithMyPrincipalId: UniqueIdInfo {u64 id, u64 password}
        Wr w = {0};
        size_t at = w_struct_begin(&w, 0);
        w_u64(&w, c->pid);
        w_u64(&w, 0x5B17A35C0FFEEull);
        w_struct_end(&w, at);
        rmc_reply(c, 110, m.call_id, 5, &w);
        w_free(&w);
        break;
    }
    case 110 << 16 | 7: utility_integer_settings(c, m.call_id, m.body_len >= 4 ? rd32(m.body) : 0); break;
    case 122 << 16 | 3: rmc_reply(c, 122, m.call_id, 3, &empty); break;  // Ranking2 PutCommonData
    case 109 << 16 | 40: auto_matchmake(c, m.call_id, m.body, m.body_len); break;
    case 21 << 16 | 15: detailed_participants(c, m.call_id); break;
    case 120 << 16 | 1: {  // StartRound (the player hosting: not in a bot match, but answered)
        Wr w = {0};
        w_u64(&w, ROUND_ID);
        rmc_reply(c, 120, m.call_id, 1, &w);
        w_free(&w);
        break;
    }
    case 120 << 16 | 2: start_round_param(c, m.call_id); break;
    case 120 << 16 | 3: case 120 << 16 | 4: case 120 << 16 | 5:  // EndRound(WithPartialReport / WithoutReport)
        rmc_reply(c, 120, m.call_id, m.method, &empty);
        break;
    case 120 << 16 | 6: {  // GetRoundParticipants
        Wr w = {0};
        w_u32(&w, 35);
        for (int i = 0; i < 35; i++) w_u64(&w, round_pid(i));
        rmc_reply(c, 120, m.call_id, 6, &w);
        w_free(&w);
        break;
    }
    case 27 << 16 | 1: rmc_request(c, 27, 1, &(Wr){(uint8_t *)m.body, m.body_len, m.body_len}); break;  // DeliverMessage: to the lobby (the player)
    case 27 << 16 | 2: break;  // DeliverMessageMultiTarget: to bots (lobby messages get no answer)
    case 109 << 16 | 1: rmc_reply(c, 109, m.call_id, 1, &empty); break;  // CloseParticipation(gid)
    case 50 << 16 | 1: {       // EndParticipation(gid, message) -> bool
        Wr w = {0};
        w_u8(&w, 1);
        rmc_reply(c, 50, m.call_id, 1, &w);
        w_free(&w);
        break;
    }
    default:
        LOG("[bots] call %d/%u isn't answered yet: an error for it\n", m.protocol, m.method);
        rmc_error(c, m.protocol, m.call_id, 0x80010002);  // Core::NotImplemented
    }
}

static void *nex_conn_thread(void *arg) {
    ConnArg *ca = arg;
    NexConn *c = calloc(1, sizeof *c);
    c->s = ca->s;
    free(ca);
    pthread_mutex_init(&c->lock, NULL);
    c->seq = 1;
    WsReader r;
    char path[256] = "";
    if (!ws_accept(c->s, &r, path, sizeof path)) { sock_close(c->s); free(c); return NULL; }
    uint8_t *frag = NULL;
    size_t frag_len = 0;
    const uint8_t *msg;
    size_t len;
    while (ws_recv(c->s, &r, &msg, &len)) {
        PrudpPacket p;
        for (size_t at = 0, used; at < len && (used = prudp_parse(msg + at, len - at, &p)); at += used) {
            c->my_port = p.dst_port, c->their_port = p.src_port, c->my_type = p.dst_type, c->their_type = p.src_type;
            if (p.flags & PRUDP_ACK || p.flags & PRUDP_MULTI_ACK) continue;  // (the game's acknowledgements)
            switch (p.type) {
            case PRUDP_SYN: {  // -> SYN/ACK: its supported functions back, and a connection signature
                uint8_t opts[24];
                size_t ol = 0, fl = 0;
                const uint8_t *f = prudp_option(&p, 0, &fl);
                opts[ol++] = 0, opts[ol++] = 4;
                if (f && fl == 4) memcpy(opts + ol, f, 4);
                else memset(opts + ol, 0, 4);
                ol += 4;
                opts[ol++] = 1, opts[ol++] = 16;
                tls_random(opts + ol, 16);
                ol += 16;
                prudp_send(c, PRUDP_SYN, PRUDP_ACK, 0, 0, opts, ol, NULL, 0);
                break;
            }
            case PRUDP_CONNECT: {
                uint8_t opts[6];
                size_t fl = 0;
                const uint8_t *f = prudp_option(&p, 0, &fl);
                opts[0] = 0, opts[1] = 4;
                if (f && fl == 4) memcpy(opts + 2, f, 4);
                else memset(opts + 2, 0, 4);
                prudp_send(c, PRUDP_CONNECT, PRUDP_ACK, p.seq, 0, opts, sizeof opts, NULL, 0);
                break;
            }
            case PRUDP_DATA:
                if (p.flags & PRUDP_NEED_ACK) prudp_send(c, PRUDP_DATA, PRUDP_ACK, p.seq, p.fragment, NULL, 0, NULL, 0);
                frag = realloc(frag, frag_len + p.payload_len + 1);
                memcpy(frag + frag_len, p.payload, p.payload_len);
                frag_len += p.payload_len;
                if (p.fragment == 0) handle_rmc(c, frag, frag_len), frag_len = 0;
                break;
            case PRUDP_PING:
                if (p.flags & PRUDP_NEED_ACK) prudp_send(c, PRUDP_PING, PRUDP_ACK, p.seq, 0, NULL, 0, NULL, 0);
                break;
            case PRUDP_DISCONNECT:
                for (int i = 0; i < 3; i++) prudp_send(c, PRUDP_DISCONNECT, PRUDP_ACK, p.seq, 0, NULL, 0, NULL, 0);
                break;
            }
        }
    }
    if (g_player_secure == c) g_player_secure = NULL;
    sock_close(c->s);
    ws_reader_free(&r);
    free(frag);
    // (c itself stays: a notification being sent may still hold it)
    return NULL;
}

// ---------------------------------------------------------------- the relay (eagle 2.0.4: N = 11, M = 1024)
// Packets are bit streams (most significant bit first): 2 relay type, 8 payload id, 11 source node, [destination],
// byte-aligned payload.
typedef struct { uint8_t *b; size_t bits, cap; } Bw;
static void bw_bits(Bw *w, uint64_t v, int n) {
    for (int i = n - 1; i >= 0; i--) {
        size_t byte = w->bits >> 3;
        if (byte >= w->cap) w->cap = w->cap * 2 + 64, w->b = realloc(w->b, w->cap), memset(w->b + byte, 0, w->cap - byte);
        if (v >> i & 1) w->b[byte] |= (uint8_t)(0x80 >> (w->bits & 7));
        w->bits++;
    }
}
static void bw_align(Bw *w) { while (w->bits & 7) bw_bits(w, 0, 1); }
static size_t bw_len(Bw *w) { return (w->bits + 7) >> 3; }
typedef struct { const uint8_t *b; size_t bits, len; } Br;
static uint64_t br_bits(Br *r, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) {
        size_t byte = r->bits >> 3;
        int bit = byte < r->len ? (r->b[byte] >> (7 - (r->bits & 7))) & 1 : 0;
        v = v << 1 | (uint64_t)bit;
        r->bits++;
    }
    return v;
}
static void br_align(Br *r) { r->bits = (r->bits + 7) & ~(size_t)7; }

enum { EG_ACCEPTED = 0, EG_LOGIN = 1, EG_LOGIN_RESULT = 2, EG_READY = 3, EG_PING = 4, EG_PONG = 5, EG_NODE = 8, EG_DISCONNECTED = 9, EG_RPC = 16 };
#define EG_N 11
#define EG_M 1024
#define PLAYER_NODE 1

struct LocalRelay {
    hsock s;
    pthread_mutex_t lock;
    uint64_t t0;
    uint64_t counters[32];  // (the relay's shared counters: RPC 17 set, 18 read, 19 raise)
};

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void eg_send(LocalRelay *r, int type, int source, const uint8_t *payload, size_t n) {
    Bw w = {0};
    bw_bits(&w, 0, 2);
    bw_bits(&w, (uint64_t)type, 8);
    bw_bits(&w, (uint64_t)source, EG_N);
    bw_align(&w);
    for (size_t i = 0; i < n; i++) bw_bits(&w, payload[i], 8);
    ws_send(r->s, &r->lock, w.b, bw_len(&w));
    free(w.b);
}

void local_relay_send_rpc(LocalRelay *r, int from_node, int rpc_id, const uint8_t *payload, size_t n) {
    Bw w = {0};
    bw_bits(&w, now_ms(), 64);
    for (size_t i = 0; i < n; i++) bw_bits(&w, payload[i], 8);
    eg_send(r, rpc_id, from_node, w.b, bw_len(&w));
    free(w.b);
}

extern void bots_relay_ready(LocalRelay *r);                                                      // runtime/net/bots.c
extern void bots_rpc_from_player(LocalRelay *r, int rpc_id, const int *targets, int nt, const uint8_t *p, size_t n);
extern void bots_relay_closed(LocalRelay *r);

static void *relay_conn_thread(void *arg) {
    ConnArg *ca = arg;
    LocalRelay *r = calloc(1, sizeof *r);
    r->s = ca->s;
    free(ca);
    pthread_mutex_init(&r->lock, NULL);
    r->counters[0] = 34;  // (each game raises counter 0 when it reaches the relay: the 34 bots already have)
    WsReader rd;
    char path[256] = "";
    if (!ws_accept(r->s, &rd, path, sizeof path)) { sock_close(r->s); free(r); return NULL; }
    LOG("[bots] the game connected to the relay (%s)\n", path);
    {   // Accepted: its node id and the server's clock
        Bw w = {0};
        bw_bits(&w, PLAYER_NODE, 16);
        bw_bits(&w, now_ms(), 64);
        eg_send(r, EG_ACCEPTED, 0, w.b, bw_len(&w));
        free(w.b);
    }
    const uint8_t *msg;
    size_t len;
    bool leaving = false;
    while (!leaving && ws_recv(r->s, &rd, &msg, &len)) {
        Br b = {msg, 0, len};
        int relay = (int)br_bits(&b, 2), type = (int)br_bits(&b, 8);
        (void)br_bits(&b, EG_N);  // (source: the player's node)
        int targets[64], nt = 0;
        if (relay == 1) targets[nt++] = (int)br_bits(&b, EG_N);
        else if (relay == 2)
            for (int i = 0; i < EG_M; i++)
                if (br_bits(&b, 1) && nt < 64) targets[nt++] = i;
        br_align(&b);
        const uint8_t *pl = msg + (b.bits >> 3);
        size_t pn = len - (b.bits >> 3);
        switch (type) {
        case EG_LOGIN: {
            int phase = (int)br_bits(&b, 7), last = (int)br_bits(&b, 1);
            if (phase == 1 && last) {  // -> Login result: no error, the player's id
                char uid[40];
                snprintf(uid, sizeof uid, "%016llx", (unsigned long long)g_player_pid);
                Bw w = {0};
                bw_bits(&w, 1, 32);
                bw_bits(&w, 0, 8);
                bw_bits(&w, strlen(uid) + 1, 16);
                for (size_t i = 0; i <= strlen(uid); i++) bw_bits(&w, (uint8_t)uid[i], 8);
                eg_send(r, EG_LOGIN_RESULT, 0, w.b, bw_len(&w));
                free(w.b);
                LOG("[bots] relay: the game logged in\n");
            }
            break;
        }
        case EG_READY: {
            // All nodes: the player (1) and the bots (2 .. 35)
            Bw w = {0};
            bw_bits(&w, 4, 8);
            for (int i = 0; i < EG_M; i++) bw_bits(&w, i >= PLAYER_NODE && i <= PLAYER_NODE + 34, 1);
            bw_bits(&w, now_ms(), 64);
            eg_send(r, EG_NODE, 0, w.b, bw_len(&w));
            free(w.b);
            LOG("[bots] relay: the game is ready; 35 nodes\n");
            bots_relay_ready(r);
            break;
        }
        case EG_PING: {
            uint64_t ct = br_bits(&b, 64);
            Bw w = {0};
            bw_bits(&w, now_ms(), 64);
            bw_bits(&w, ct, 64);
            eg_send(r, EG_PONG, 0, w.b, bw_len(&w));
            free(w.b);
            break;
        }
        case EG_DISCONNECTED: {  // (the game leaves the match, e.g. Main Menu on the ranking: it waits for the relay
                                 //  to close the connection, as eagle servers do)
            LOG("[bots] relay: the game is leaving the match\n");
            static const uint8_t bye[2] = {0x03, 0xE8};  // (WebSocket close, 1000 normal)
            uint8_t f[16];
            size_t fl = ws_frame(f, 8, bye, sizeof bye);
            pthread_mutex_lock(&r->lock);
            send_all(r->s, f, fl);
            pthread_mutex_unlock(&r->lock);
            leaving = true;
            break;
        }
        default:
            if (type >= 17 && type <= 19 && nt && targets[0] == 0 && pn >= 8 + 1) {  // the relay's own counters
                Br cb = {pl + 8, 0, pn - 8};
                int index = (int)br_bits(&cb, 8);
                uint64_t value = type == 18 ? 0 : br_bits(&cb, 64);
                if (index >= 0 && index < 32) {
                    pthread_mutex_lock(&r->lock);
                    if (type == 17) r->counters[index] = value;
                    else if (type == 19) r->counters[index] += value;
                    uint64_t now = r->counters[index];
                    pthread_mutex_unlock(&r->lock);
                    Bw w = {0};  // -> RPC 16 from the server: index, value, 16 unknown bits
                    bw_bits(&w, (uint64_t)index, 8);
                    bw_bits(&w, now, 64);
                    bw_bits(&w, 0, 16);
                    local_relay_send_rpc(r, 0, 16, w.b, bw_len(&w));
                    free(w.b);
                    LOG("[bots] relay: counter %d %s -> %llu\n", index, type == 17 ? "set" : type == 18 ? "read" : "raised",
                        (unsigned long long)now);
                }
            } else if (type >= EG_RPC && pn >= 8) bots_rpc_from_player(r, type, targets, nt, pl + 8, pn - 8);
            else LOG("[bots] relay: packet %d (%zu bytes)\n", type, len);
        }
    }
    LOG("[bots] the game left the relay\n");
    bots_relay_closed(r);
    sock_close(r->s);
    ws_reader_free(&rd);
    return NULL;
}
