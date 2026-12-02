// Internal structures for the single-player local match host (runtime/match/).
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
#define SEND_FLAGS 0
#endif
#endif

#include "match_host.h"
#include "nexwire.h"

#define BOT_PID_BASE   0x00B05350000ull
#define RENDEZVOUS_PID 257049437023956657ull
#define EG_N           11
#define EG_M           1024

enum {
    EG_ACCEPTED = 0, EG_LOGIN = 1, EG_LOGIN_RESULT = 2, EG_READY = 3,
    EG_PING = 4, EG_PONG = 5, EG_NODE = 8, EG_DISCONNECTED = 9, EG_RPC = 16
};

enum {
    RPC_COUNTER = 16, RPC_JOIN = 26, RPC_ACCEPT = 27, RPC_START = 28, RPC_29 = 29, RPC_ADD = 30,
    RPC_INPUT = 31, RPC_TARGET = 32, RPC_ATTACK = 33, RPC_POP = 34, RPC_ROULETTE = 35,
    RPC_ITEM = 36, RPC_HURRY = 37, RPC_DEAD = 38, RPC_FEAT = 39, RPC_WATCH = 40,
    RPC_TILE_DEATH = 100
};

typedef struct {
    int port;
    int relay_port;
    char data_dir[700];
    int enemies;      // enemy send rate percent (default 100, 0 = none)
    int ai_difficulty;
    bool bots_fast;   // test: fast knockouts
    bool bots_idle;   // test: idle bots
    bool solo_test;   // test: run a single live AI instance (slot 0) to benchmark full course clears
    int solo_tier;    // >= 0: override AI_TIER_* for solo_test slot 0
    bool credit_all;  // test: credit all KOs to human
    uint64_t seed;
    int course0;      // >= 0: force initial course (0..31)
    int (*get_ai_difficulty)(void);
    void (*log_line)(const char *line);
    void (*on_lobby)(void);
} LocalMatchCfg;

extern LocalMatchCfg g_mcfg;

// match_util.c
void match_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void make_dir(const char *path);
uint64_t mono_ms(void);
void sleep_ms(int ms);
void rand_bytes(void *out, size_t n);
uint32_t rnd(void);
void rnd_seed(uint64_t seed);
int rnd_in(int lo, int hi);
bool chance(int percent);

void sha1(const void *d, size_t n, uint8_t out[20]);
void hmac_md5(const uint8_t *key, size_t kl, const uint8_t *d, size_t n, uint8_t out[16]);
void rc4(const uint8_t *key, size_t kl, uint8_t *d, size_t n);
size_t base64(const uint8_t *in, size_t n, char *out, size_t outn, bool url);
bool crypto_selftest(void);

// Little-endian NEX byte writer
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
static inline uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// MSB-first Eagle bit writer / reader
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

// match_ws.c
typedef struct WsConn WsConn;
WsConn *ws_conn_start(hsock s);
bool ws_conn_accept(WsConn *c, char *path, size_t pn);
bool ws_conn_recv(WsConn *c, const uint8_t **d, size_t *n);
void ws_conn_send(WsConn *c, const void *d, size_t n);
void ws_conn_send_close(WsConn *c);
void ws_conn_end(WsConn *c);
void ws_conn_ref(WsConn *c);
void ws_conn_unref(WsConn *c);

// match_ranking.c
uint32_t ranking_call(uint64_t pid, uint32_t method, const uint8_t *body, size_t n, Wr *out);
int32_t ranking_season(void);

// match_nex.c & match_session.c
typedef struct { hsock s; bool relay; } AcceptedLocal;
void *nex_conn_thread(void *arg);
void *relay_conn_thread(void *arg);

typedef struct {
    int id, node;
    uint64_t pid;
    char name[34];
    int level;
    uint32_t coins;
    int luigi, coin_level, unk16, item, unk1;
} MatchPlayer;

enum { M_GATHER, M_HANDSHAKE, M_STARTED, M_PLAYING, M_OVER };

typedef struct LocalMatch {
    struct LocalMatch *next;
    uint32_t gid;
    pthread_mutex_t lk;
    _Atomic int refs;
    uint64_t created_ms, go_ms;
    int state;
    bool decided;

    // The single local human player
    uint64_t human_pid;
    char human_token[48];
    WsConn *human_relay;
    int human_node;
    int human_id;
    int human_counter_id;
    bool human_ready, human_left, human_out;
    int human_watching;
    uint64_t human_attack_window_ms;
    int human_attacks;

    uint64_t counters[32];
    uint64_t bot_pid[35];
    MatchPlayer p[35];
    bool taken[35], is_human[35];

    // Bot match state (driven by match_bots.c / runtime/ai/)
    bool alive[35];
    int bots_left;
    int target[35];
    uint64_t target_mask[35];
    int target_mode[35];
    uint64_t next_attack[35], next_retarget[35], hit_ms[35], due_ko[35];
    int hits[35], hit_by[35], due_killer[35];
    int sent, sent_players;
    bool handshake_busy;
    bool bots_thread;
    void *ai_ctx;  // runtime/ai/ per-match context
} LocalMatch;

int local_match_create(uint32_t gid, uint64_t human_pid, const char *token, uint64_t bot_pids[34]);
int local_match_pids(uint32_t gid, uint64_t out[35]);
bool local_match_is_active(uint32_t gid);
void local_match_cancel(uint32_t gid);
void local_match_cancel_if_unjoined(uint32_t gid);
void local_match_cancel_all(void);
int local_match_count(void);
void local_match_tick_all(void);

void local_match_ref(LocalMatch *m);
void local_match_unref(LocalMatch *m);
void local_match_send(LocalMatch *m, int from_node, int rpc, const Bw *w);
void local_match_send_raw(LocalMatch *m, int from_node, int rpc, const uint8_t *p, size_t n);

// Bot / AI lifecycle hooks on LocalMatch (match->lk held on entry)
void bots_handshake(LocalMatch *m);
void bots_go(LocalMatch *m);
void bots_attack_from(LocalMatch *m, int from_id, uint64_t mask, uint32_t kind);
void bots_player_target(LocalMatch *m, int from_id, int mode, uint64_t mask);
void bots_player_out(LocalMatch *m, int id);
void bots_tile_death(LocalMatch *m, int bot_id);
void bots_watched(LocalMatch *m, int bot_id);
void bots_say_dead(LocalMatch *m, int id, int killer);
void bots_cleanup(LocalMatch *m);
