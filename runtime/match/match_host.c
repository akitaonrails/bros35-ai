// Loopback listener startup & socket mapping for offline 35-Player Battle.
// Listens strictly on 127.0.0.1 ephemeral ports inside this process; zero external traffic.
#include "match_internal.h"

#ifndef MATCH_STANDALONE_TEST
#include "../paths.h"
#include "../rt.h"
#include "../settings.h"
#endif

LocalMatchCfg g_mcfg = {.enemies = 100, .course0 = -1, .solo_tier = -1};

static pthread_once_t g_net_once = PTHREAD_ONCE_INIT;
static void net_once(void) {
#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
#endif
}
void net_host_init(void) { pthread_once(&g_net_once, net_once); }

static bool ends_with_ci(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    if (a < b) return false;
    for (size_t i = 0; i < b; i++)
        if ((s[a - b + i] | 0x20) != (suffix[i] | 0x20)) return false;
    return true;
}

bool local_is_nintendo_host(const char *host) {
    if (!host || !*host) return false;
    static const char *const doms[] = {".nintendo.net", ".nintendo.com", ".nintendowifi.net", ".nintendo.co.jp"};
    for (size_t i = 0; i < sizeof doms / sizeof *doms; i++)
        if (ends_with_ci(host, doms[i])) return true;
    return false;
}

typedef struct { hsock ls; bool relay; } Listener;

static void *conn_thread(void *arg) {
    AcceptedLocal *a = arg;
    if (a->relay) relay_conn_thread(a);
    else nex_conn_thread(a);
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
        AcceptedLocal *x = calloc(1, sizeof *x);
        x->s = c;
        x->relay = l->relay;
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 256 << 10);
        if (pthread_create(&t, &at, conn_thread, x) == 0) pthread_detach(t);
        else sock_close(c), free(x);
        pthread_attr_destroy(&at);
    }
    return NULL;
}

static int listen_loopback(bool relay) {
    hsock ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == BAD_SOCK) return 0;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000001);
    a.sin_port = 0;
    socklen_t al = sizeof a;
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 16) || getsockname(ls, (struct sockaddr *)&a, &al)) {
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

static void *gc_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep_ms(250);
        local_match_tick_all();
    }
    return NULL;
}

static bool g_started;
static pthread_mutex_t g_start_lk = PTHREAD_MUTEX_INITIALIZER;

bool match_host_start(const char *data_dir, uint16_t *nex_port_out, uint16_t *relay_port_out) {
    net_host_init();
    pthread_mutex_lock(&g_start_lk);
    if (data_dir && *data_dir) snprintf(g_mcfg.data_dir, sizeof g_mcfg.data_dir, "%s", data_dir);
    if (!g_started) {
        if (!crypto_selftest()) {
            pthread_mutex_unlock(&g_start_lk);
            return false;
        }
        if (g_mcfg.seed) rnd_seed(g_mcfg.seed);
        int p = listen_loopback(false), r = p ? listen_loopback(true) : 0;
        if (p && r) {
            g_mcfg.port = p, g_mcfg.relay_port = r;
            pthread_t t;
            if (pthread_create(&t, NULL, gc_thread, NULL) == 0) pthread_detach(t);
            g_started = true;
            match_log("[match] local loopback host ready on 127.0.0.1:%d (relay %d)\n", p, r);
        }
    }
    if (nex_port_out) *nex_port_out = (uint16_t)g_mcfg.port;
    if (relay_port_out) *relay_port_out = (uint16_t)g_mcfg.relay_port;
    bool ok = g_started;
    pthread_mutex_unlock(&g_start_lk);
    return ok;
}

#ifndef MATCH_STANDALONE_TEST
static int env_int(const char *name, int dflt) {
    const char *e = getenv(name);
    return e && *e ? atoi(e) : dflt;
}
static void host_log_bridge(const char *line) { LOG("%s", line); }
static int host_ai_difficulty(void) { return g_settings.ai_difficulty; }
static void host_lobby_notice(void) {
    extern void menu_notice(const char *text, double seconds);
    menu_notice("35-Player Battle vs. 34 local AI players.", 4);
}
static pthread_once_t g_game_once = PTHREAD_ONCE_INIT;
static void start_for_game(void) {
    g_mcfg.log_line = host_log_bridge;
    g_mcfg.get_ai_difficulty = host_ai_difficulty;
    g_mcfg.on_lobby = host_lobby_notice;
    g_mcfg.bots_fast = getenv("LARECOMP_BOTS_FAST") != NULL;
    g_mcfg.bots_idle = getenv("LARECOMP_BOTS_IDLE") != NULL;
    g_mcfg.solo_test = getenv("LARECOMP_AI_SOLO") != NULL;
    if (getenv("LARECOMP_AI_SOLO_TIER")) g_mcfg.solo_tier = env_int("LARECOMP_AI_SOLO_TIER", -1);
    g_mcfg.credit_all = getenv("LARECOMP_BOTS_CREDIT") != NULL;
    g_mcfg.enemies = env_int("LARECOMP_BOTS_ENEMIES", g_mcfg.solo_test ? 0 : 100);
    const char *seed = getenv("LARECOMP_BOTS_SEED");
    if (seed && *seed) g_mcfg.seed = strtoull(seed, NULL, 0);
    if (getenv("LARECOMP_BOTS_COURSE0")) g_mcfg.course0 = env_int("LARECOMP_BOTS_COURSE0", 0) & 31;
    match_host_start(rt_data_root(), NULL, NULL);
}

bool local_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port) {
    (void)port;
    if (ip_net != LOCAL_NEX_IP && ip_net != LOCAL_RELAY_IP) return false;
    pthread_once(&g_game_once, start_for_game);
    if (!g_started) return false;
    *real_ip = htonl(0x7F000001);
    *real_port = htons((uint16_t)(ip_net == LOCAL_NEX_IP ? g_mcfg.port : g_mcfg.relay_port));
    return true;
}
#endif
