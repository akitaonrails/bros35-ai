// bros35-server's core (server.h): the two listeners - the game server and the relay - and the lobby thread. The
// program (main.c) and the game's own bot matches (runtime/net/localnex.c) both start it here.
#include "match.h"

SrvConfig g_cfg = {.port = 42400, .lobby_wait_s = 20, .max_players = MAX_PLAYERS, .ghost_percent = -1, .enemies = 100,
                   .course0 = -1};

#define CONN_MAX 1024  // (connections at once: past this, new ones are turned away)
// (from one address: a game keeps three - its login, its matchmaking connection, the relay - so this is a household
// of eight players, or players behind a shared address)
#define CONN_PER_ADDRESS 24
static _Atomic int g_conns;

typedef struct { hsock ls; bool relay; } Listener;

static pthread_mutex_t g_addr_lk = PTHREAD_MUTEX_INITIALIZER;
static struct { char ip[48]; int n; } g_addr[CONN_MAX];
static bool address_take(const char *ip) {  // false: that address has as many as it may
    pthread_mutex_lock(&g_addr_lk);
    int free_at = -1, at = -1;
    for (int i = 0; i < CONN_MAX && at < 0; i++) {
        if (g_addr[i].n && !strcmp(g_addr[i].ip, ip)) at = i;
        else if (!g_addr[i].n && free_at < 0) free_at = i;
    }
    bool ok = true;
    if (at >= 0) ok = g_addr[at].n < CONN_PER_ADDRESS, g_addr[at].n += ok;
    else if (free_at >= 0) snprintf(g_addr[free_at].ip, sizeof g_addr[free_at].ip, "%s", ip), g_addr[free_at].n = 1;
    pthread_mutex_unlock(&g_addr_lk);
    return ok;
}
static void address_give(const char *ip) {
    pthread_mutex_lock(&g_addr_lk);
    for (int i = 0; i < CONN_MAX; i++)
        if (g_addr[i].n && !strcmp(g_addr[i].ip, ip)) {
            g_addr[i].n--;
            break;
        }
    pthread_mutex_unlock(&g_addr_lk);
}

static void *conn_thread(void *arg) {
    Accepted *a = arg;
    char ip[sizeof a->peer];
    snprintf(ip, sizeof ip, "%s", a->peer);
    char *colon = strrchr(ip, ':');
    if (colon) *colon = 0;
    if (a->relay) relay_conn_thread(a);
    else nex_conn_thread(a);
    address_give(ip);
    atomic_fetch_sub(&g_conns, 1);
    return NULL;
}

static void *accept_thread(void *arg) {
    Listener *l = arg;
    for (;;) {
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        hsock c = accept(l->ls, (struct sockaddr *)&a, &al);
        if (c == BAD_SOCK) {
            sleep_ms(10);
            continue;
        }
        if (atomic_fetch_add(&g_conns, 1) >= CONN_MAX) {
            atomic_fetch_sub(&g_conns, 1);
            sock_close(c);
            static uint64_t said;
            if (mono_ms() - said > 10000) said = mono_ms(), LOG("[server] too many connections: new ones turned away\n");
            continue;
        }
        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
        if (!address_take(ip)) {
            atomic_fetch_sub(&g_conns, 1);
            sock_close(c);
            static uint64_t said;
            if (mono_ms() - said > 10000) said = mono_ms(), LOG("[server] %s has too many connections: new ones turned away\n", ip);
            continue;
        }
        Accepted *x = calloc(1, sizeof *x);
        x->s = c;
        snprintf(x->peer, sizeof x->peer, "%s:%u", ip, ntohs(a.sin_port));
        x->relay = l->relay;
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 256 << 10);
        if (pthread_create(&t, &at, conn_thread, x) == 0) pthread_detach(t);
        else sock_close(c), free(x), address_give(ip), atomic_fetch_sub(&g_conns, 1);
        pthread_attr_destroy(&at);
    }
    return NULL;
}

// listens on port (0: one the system picks) -> the port, or 0
static int listen_on(int port, bool relay) {
    hsock ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == BAD_SOCK) return 0;
#ifndef _WIN32  // (on Windows SO_REUSEADDR would let another program take the port too)
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
#endif
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (g_cfg.bind[0] && inet_pton(AF_INET, g_cfg.bind, &a.sin_addr) != 1) {
        LOG("[server] the address to listen on (%s) isn't an IPv4 address\n", g_cfg.bind);
        sock_close(ls);
        return 0;
    }
    a.sin_port = htons((uint16_t)port);
    socklen_t al = sizeof a;
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 64) || getsockname(ls, (struct sockaddr *)&a, &al)) {
        sock_close(ls);
        return 0;
    }
    Listener *l = malloc(sizeof *l);
    l->ls = ls, l->relay = relay;
    pthread_t t;
    if (pthread_create(&t, NULL, accept_thread, l)) {
        sock_close(ls), free(l);
        return 0;
    }
    pthread_detach(t);
    return ntohs(a.sin_port);
}

bool srv_start(void) {
#ifdef _WIN32
    WSADATA wsa;  // (counted: the game's own start is no matter)
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) { LOG("[server] Winsock didn't start\n"); return false; }
#endif
    if (!crypto_selftest()) { LOG("[server] the built-in cryptography fails its test vectors: not starting\n"); return false; }
    if (g_cfg.seed) rnd_seed(g_cfg.seed);
    if (g_cfg.max_players < 1) g_cfg.max_players = 1;
    if (g_cfg.max_players > MAX_PLAYERS) g_cfg.max_players = MAX_PLAYERS;
    ghosts_init();
    habits_init();
    ghosts_habits_backfill();
    int want = g_cfg.port, want_relay = g_cfg.relay_port ? g_cfg.relay_port : g_cfg.port ? g_cfg.port + 1 : 0;
    int port = listen_on(want, false), relay = port ? listen_on(want_relay, true) : 0;
    if (!port || !relay) {
        LOG("[server] couldn't listen on TCP port %d%s%d (another server running?)\n", want, want ? " and " : "",
            want_relay);
        return false;
    }
    g_cfg.port = port, g_cfg.relay_port = relay;
    LOG("[server] bros35-server %s: the game server on TCP port %d, the relay on %d%s%s\n", SRV_VERSION, port, relay,
        g_cfg.bind[0] ? ", on " : "", g_cfg.bind);
    LOG("[server] lobbies wait %d s; up to %d player(s) a match; recorded runs: %s (players' habits: %d runs)%s%s%s\n",
        g_cfg.lobby_wait_s, g_cfg.max_players, g_cfg.ghost_dir[0] ? "on" : "off", habits_count(), g_cfg.bots_fast ? "; (test) fast bots" : "",
        g_cfg.bots_idle ? "; (test) idle bots" : "", g_cfg.seed ? "; (test) seeded dice" : "");
    lobby_start();
    return true;
}
