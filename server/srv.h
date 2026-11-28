// bros35-server: a dedicated online server for bros35 (Super Mario Bros. 35 recompiled), docs/server.md. Players'
// games log in to it, are matched together, and play their 35-Player Battle through its relay; bots take the places
// nobody took. It speaks what the game spoke to Nintendo's servers - NEX (WebSocket, PRUDP Lite, RMC) for logins and
// matchmaking, eagle for the match - plain, without TLS: the game reaches it through its "bros35 server" setting.
#pragma once
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET hsock;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#define SHUT_BOTH SD_BOTH
#define SEND_FLAGS 0
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int hsock;
#define BAD_SOCK (-1)
#define sock_close close
#define SHUT_BOTH SHUT_RDWR
#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0  // (macOS: SO_NOSIGPIPE on each socket instead, conn.c)
#endif
#endif

#include "../runtime/net/nexwire.h"
#include "server.h"

#define MAX_PLAYERS 34  // real players in one match: the 35th place is the server's own (player 0, the match's host)
#define MAX_WAIT_S 300  // the longest a player's own wait for others can be (its login: nex.c login_wait)

// ---------------------------------------------------------------- util.c
// a log line: to the console and the log file, with the clock time and the seconds since the start (or to
// g_cfg.log_line: the game's log)
void srv_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG srv_log
void log_open(void);  // logs/ next to the program: one file per run, the newest 10 kept
const char *exe_dir(void);
void make_dir(const char *path);

uint64_t mono_ms(void);
void sleep_ms(int ms);
void rand_bytes(void *out, size_t n);  // (the system's: for keys and tokens)
uint32_t rnd(void);                    // dice
void rnd_seed(uint64_t seed);          // (test: the same dice every run)
int rnd_in(int lo, int hi);
bool chance(int percent);

void sha1(const void *d, size_t n, uint8_t out[20]);
void hmac_md5(const uint8_t *key, size_t kl, const uint8_t *d, size_t n, uint8_t out[16]);
void rc4(const uint8_t *key, size_t kl, uint8_t *d, size_t n);
size_t base64(const uint8_t *in, size_t n, char *out, size_t outn, bool url);
bool crypto_selftest(void);

// NEX values: little-endian
typedef struct { uint8_t *b; size_t n, cap; } Wr;
static inline void w_bytes(Wr *w, const void *p, size_t k) {
    if (w->n + k > w->cap) w->cap = (w->n + k) * 2 + 256, w->b = realloc(w->b, w->cap);
    memcpy(w->b + w->n, p, k);
    w->n += k;
}
static inline void w_u8(Wr *w, uint8_t v) { w_bytes(w, &v, 1); }
static inline void w_u16(Wr *w, uint16_t v) { uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)}; w_bytes(w, b, 2); }
static inline void w_u32(Wr *w, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    w_bytes(w, b, 4);
}
static inline void w_u64(Wr *w, uint64_t v) { w_u32(w, (uint32_t)v); w_u32(w, (uint32_t)(v >> 32)); }
static inline void w_string(Wr *w, const char *s) { size_t l = strlen(s) + 1; w_u16(w, (uint16_t)l); w_bytes(w, s, l); }
static inline void w_buffer(Wr *w, const void *p, size_t k) { w_u32(w, (uint32_t)k); w_bytes(w, p, k); }
static inline size_t w_struct_begin(Wr *w, uint8_t version) { w_u8(w, version); size_t at = w->n; w_u32(w, 0); return at; }
static inline void w_struct_end(Wr *w, size_t at) {
    uint32_t len = (uint32_t)(w->n - at - 4);
    for (int i = 0; i < 4; i++) w->b[at + i] = (uint8_t)(len >> (8 * i));
}
static inline void w_free(Wr *w) { free(w->b); memset(w, 0, sizeof *w); }
static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// eagle values: bit streams, most significant bit first
typedef struct { uint8_t *b; size_t bits, cap; } Bw;
static inline void bw_put(Bw *w, uint64_t v, int n) {
    for (int i = n - 1; i >= 0; i--) {
        size_t byte = w->bits >> 3;
        if (byte >= w->cap) {
            size_t was = w->cap;
            w->cap = w->cap * 2 + 64, w->b = realloc(w->b, w->cap);
            memset(w->b + was, 0, w->cap - was);
        }
        if (v >> i & 1) w->b[byte] |= (uint8_t)(0x80 >> (w->bits & 7));
        w->bits++;
    }
}
static inline void bw_align(Bw *w) { while (w->bits & 7) bw_put(w, 0, 1); }
static inline size_t bw_len(const Bw *w) { return (w->bits + 7) >> 3; }
static inline void bw_free(Bw *w) { free(w->b); memset(w, 0, sizeof *w); }
typedef struct { const uint8_t *b; size_t len, bits; } Br;
static inline uint64_t br_get(Br *r, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++, r->bits++) {
        size_t byte = r->bits >> 3;
        v = v << 1 | (byte < r->len ? (uint64_t)(r->b[byte] >> (7 - (r->bits & 7)) & 1) : 0);
    }
    return v;
}
static inline void br_align(Br *r) { r->bits = (r->bits + 7) & ~(size_t)7; }

// ---------------------------------------------------------------- conn.c: a WebSocket connection
// The thread that accepted it reads; a writer thread of its own sends what anyone queues, so a slow player never
// holds up the others. Counted references: whoever keeps one beyond the reader's (a lobby, a match) takes its own.
typedef struct Conn Conn;
Conn *conn_start(hsock s, const char *peer);  // (one reference: the reader's)
// what it may send: messages a second (on average; burst at once), the largest message - past them its messages are
// dropped, and a flood ends the connection
void conn_limit(Conn *c, int per_s, int burst, size_t max_msg);
bool conn_ws_accept(Conn *c, char *path, size_t pn);
bool conn_recv(Conn *c, const uint8_t **d, size_t *n);  // the next whole binary message; false: the connection ended
void conn_send(Conn *c, const void *d, size_t n);       // a binary message
void conn_send_close(Conn *c);                          // a WebSocket close (code 1000)
void conn_end(Conn *c);                                 // (the reader's last call: the writer stops, the socket closes)
void conn_ref(Conn *c);
void conn_unref(Conn *c);
const char *conn_peer(const Conn *c);  // "address:port"
void conn_ip(const Conn *c, char *out, size_t n);

// ---------------------------------------------------------------- nex.c: the game server (logins, matchmaking)
typedef struct NexConn NexConn;
typedef struct { hsock s; char peer[64]; bool relay; } Accepted;
void *nex_conn_thread(void *arg);  // (arg: an Accepted, freed)
void nex_ref(NexConn *c);
void nex_unref(NexConn *c);
uint64_t nex_pid(const NexConn *c);
bool nex_players_only(const NexConn *c);  // the player wants real players only (its login): no bots in its lobby
int nex_wait_s(const NexConn *c);  // the player's own wait for others (its login), seconds; 0: the server's own
// a NotificationEvent to the game (revision 1 with a map of strings when kv_n)
void nex_notify(NexConn *c, uint64_t source, uint32_t type, uint64_t p1, uint64_t p2, const char *str, uint64_t p3,
                const char *const *kv, int kv_n);

// ---------------------------------------------------------------- ranking.c: Coin Ranking (NEX Ranking2, 122)
// A Ranking2 call by player pid: its answer's body in out -> 0, or a NEX error code (who: for the log)
uint32_t ranking_call(uint64_t pid, uint32_t method, const uint8_t *body, size_t n, Wr *out, const char *who);
int32_t ranking_season(void);  // (this week's: seasons run Monday to Monday, 00:00 UTC)
bool ranking_http_allowed(const char *ip);  // (POST /ranking: at most 120 calls a minute from one address)

// ---------------------------------------------------------------- lobby.c: players waiting for a match
#define RENDEZVOUS_PID 257049437023956657ull  // (Quazal Rendez-Vous: the sender of the relay hand-off)
uint32_t lobby_join(NexConn *c);                 // the open lobby (a new one if none): its gathering id
void lobby_leave(NexConn *c, bool disconnected);  // (a player that leaves the lobby before its match)
int gathering_pids(uint32_t gid, uint64_t out[35]);  // a gathering's participants: so far, or the match's 35
int lobby_waiting(void);  // players in a lobby still taking others (conn.c's status answer)
void lobby_start(void);                          // (the thread that hands players off and closes lobbies)

// ---------------------------------------------------------------- match.c: the relay and the matches on it
typedef struct Match Match;
void *relay_conn_thread(void *arg);  // (arg: an Accepted, freed)
// a match for a closed lobby's players (pids, relay tokens); out: the bots' accounts, how many
// (no_bots: real players only - the other places are out at GO, nothing played for them)
int match_create(uint32_t gid, int n, const uint64_t *pids, const char (*tokens)[48], uint64_t *bot_pids, bool no_bots);
int match_pids(uint32_t gid, uint64_t out[35]);  // the match's 35 players (0: no such match)
void match_tick_all(void);                       // (lobby.c, every 100 ms: start handshakes, end matches)
