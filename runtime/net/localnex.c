// The game's own server for bot matches (localnex.h): bros35-server's core, started inside the game the first time
// its online mode reaches for it, listening on this computer only. Here: whether this online session plays against
// bots, and how that server is set up.
#include "localnex.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../server/server.h"
#include "../paths.h"
#include "../rt.h"
#include "../settings.h"
#include "../hle/enemies.h"
#include "nextendo.h"
#include "tls.h"

#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

// Whether the game's online mode plays against bots now. Decided when the game looks up its game server (a new
// online session): Always / Never as set; Auto: bots when not signed in to Nextendo, or when nobody is playing Super
// Mario Bros. 35 on Nextendo's server right then. (test: LARECOMP_BOTS=1 / 0)
static int g_decided = -1;
// A battle against other players (a bros35 server, Nextendo Network): set as the game looks up its server, cleared
// as a Course Practice course starts (runtime/hle/practice.c). The Enemies setting stays out of those battles:
// the players' games replay each other's courses and must all have the courses' own enemies (hle/enemies.c).
bool g_match_online;
// The bot matches' recorded runs: <data root>/ghosts for normal enemies, ghosts/<mode> for each Enemies setting
// (a run replays right only on courses with the same enemies). g_ghost_base: as start_once set it ("": none).
static char g_ghost_base[600];
static void ghost_dir_for_enemies(void) {
    if (!g_ghost_base[0]) return;
    int m = g_settings.enemies;
    char dir[sizeof g_cfg.ghost_dir];
    if (m == ENEMIES_NORMAL) snprintf(dir, sizeof dir, "%s", g_ghost_base);
    else snprintf(dir, sizeof dir, "%s/%s", g_ghost_base, enemy_mode_key(m));
    if (strcmp(dir, g_cfg.ghost_dir)) {
        snprintf(g_cfg.ghost_dir, sizeof g_cfg.ghost_dir, "%s", dir);
        LOG("[bots] recorded runs for %s enemies: %s\n", enemy_mode_label(m), dir);
    }
}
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
    if (custom_server_active()) { g_decided = 0, g_match_online = true; return; }  // a bros35 server, not local bots
    const char *e = getenv("LARECOMP_BOTS");
    bool v;
    if (e && *e) v = *e != '0';
    else if (g_settings.bot_matches == BOTS_ALWAYS) v = true;
    else if (g_settings.bot_matches == BOTS_NEVER) v = false;
    else v = !nextendo_signed_in() || nobody_on_nextendo();
    if (v != (g_decided == 1)) LOG("[bots] this online session: %s\n", v ? "a bot match (local)" : "Nextendo Network");
    g_decided = v;
    g_match_online = !v;
    if (v) ghost_dir_for_enemies();
}
bool local_match_active(void) {
    if (custom_server_active()) return false;  // playing on a bros35 server, not local bots
    if (g_decided < 0) {  // (before the game looks up its server: as it would be decided now, without asking Nextendo)
        const char *e = getenv("LARECOMP_BOTS");
        if (e && *e) return *e != '0';
        if (g_settings.bot_matches != BOTS_AUTO) return g_settings.bot_matches == BOTS_ALWAYS;
        return !nextendo_signed_in();
    }
    return g_decided == 1;
}

// ---------------------------------------------------------------- the server
static void server_log(const char *line) { LOG("%s", line); }  // (its lines have their tags and end in a newline)
static void server_lobby(void) {
    extern void menu_notice(const char *text, double seconds);
    menu_notice(nextendo_signed_in() ? "Nobody else is playing right now: a match against 34 bots."
                                     : "A match against 34 bots (not signed in to Nextendo Network).", 6);
}

static int env_int(const char *name, int dflt) {
    const char *e = getenv(name);
    return e && *e ? atoi(e) : dflt;
}

// One player (this game) a match, no wait for others; the player's runs kept in <data folder>/ghosts for the bots to
// replay. (tests: LARECOMP_BOTS_FAST=1 - the bots all go out within half a minute; LARECOMP_BOTS_ENEMIES=<percent> -
// their enemy rate, 0 none; LARECOMP_BOTS_CREDIT=1 - every knockout the player's; LARECOMP_BOTS_SEED=<n> - the same
// dice; LARECOMP_BOTS_COURSE0=<world * 4 + stage - 5> - the match's first course; LARECOMP_GHOSTS=0 - no recorded
// runs; LARECOMP_GHOST_DIR=<folder> - the runs there, used every match. Scripted test runs, LARECOMP_INPUT, neither
// read nor write the player's own runs.)
static bool g_started;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void start_once(void) {
    net_host_init();
    SrvConfig *c = &g_cfg;
    c->port = c->relay_port = 0;  // (ports the system picks)
    snprintf(c->bind, sizeof c->bind, "127.0.0.1");
    c->lobby_wait_s = 0;
    c->max_players = 1;
    c->log_line = server_log;
    c->on_lobby = server_lobby;
    c->bots_fast = getenv("LARECOMP_BOTS_FAST") != NULL;
    c->credit_all = getenv("LARECOMP_BOTS_CREDIT") != NULL;
    c->enemies = env_int("LARECOMP_BOTS_ENEMIES", 100);
    const char *seed = getenv("LARECOMP_BOTS_SEED");
    if (seed && *seed) c->seed = strtoull(seed, NULL, 0);
    if (getenv("LARECOMP_BOTS_COURSE0")) c->course0 = env_int("LARECOMP_BOTS_COURSE0", 0) & 31;
    const char *gd = getenv("LARECOMP_GHOST_DIR"), *off = getenv("LARECOMP_GHOSTS");
    bool scripted = getenv("LARECOMP_INPUT") != NULL, ghosts = !(off && !atoi(off));
    c->ghost_dir[0] = 0;
    if (ghosts && gd && *gd) {
        snprintf(c->ghost_dir, sizeof c->ghost_dir, "%s", gd);
        if (scripted) c->ghost_percent = 100;
    } else if (ghosts && !scripted) snprintf(c->ghost_dir, sizeof c->ghost_dir, "%s/ghosts", rt_data_root());
    snprintf(g_ghost_base, sizeof g_ghost_base, "%s", c->ghost_dir);
    ghost_dir_for_enemies();
    g_started = srv_start();
}

bool local_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port) {
    (void)port;
    if (ip_net != LOCAL_NEX_IP && ip_net != LOCAL_RELAY_IP) return false;
    if (custom_server_active()) return false;  // (a bros35 server's addresses: nextendo.c custom_server_map_connect)
    if (ip_net == LOCAL_NEX_IP) {  // (the player's account: its Nextendo one when signed in)
        uint64_t pid = nextendo_account_id();
        g_cfg.login_pid = pid ? pid : 0x00B0535001ull;
    }
    pthread_once(&g_once, start_once);
    if (!g_started) return false;
    *real_ip = htonl(0x7F000001);
    *real_port = htons((uint16_t)(ip_net == LOCAL_NEX_IP ? g_cfg.port : g_cfg.relay_port));
    return true;
}
