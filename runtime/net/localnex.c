// The game's own server for bot matches (localnex.h): bros35-server's core, started inside the game the first time
// its online mode reaches for it, listening on this computer only. Here: whether this online session plays against
// bots, and how that server is set up.
#include "localnex.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../server/server.h"
#include "../paths.h"
#include "../rt.h"
#include "../settings.h"
#include "online.h"

#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

// Whether the game's online mode plays against bots on this computer (Settings > Gameplay > Online): always with no
// bros35 server set; else as Bot matches says - Always: here; Never: the server; Auto: the server when someone is
// waiting for a match there, here when nobody is (no waiting alone) or it can't be reached. Decided as the game looks
// up its game server (a new online session; 1 here, 0 the server); until then, Always alone counts as here.
static int g_decided = -1;
static char g_why[120];  // (the decision's reason, for the notice as a match against bots starts)
// (The bot matches' recorded runs were kept per Enemies setting - ghosts/<mode> - until that setting went,
// 2026-11-27: <data root>/ghosts only; runs in its old subfolders aren't read.)
void local_match_decide(void) {
    // (the game looks its server up twice as a battle starts: the first look decides - no second status request,
    // which costs up to 3 s when the server can't be reached)
    static time_t at;
    time_t now = time(NULL);
    if (g_decided >= 0 && now - at < 20) return;
    at = now;
    bool v;
    if (!online_server_set()) v = true, snprintf(g_why, sizeof g_why, "no bros35 server set");
    else if (g_settings.bot_matches == BOTS_ALWAYS) v = true, snprintf(g_why, sizeof g_why, "Bot matches: Always");
    else if (g_settings.bot_matches == BOTS_NEVER) v = false, snprintf(g_why, sizeof g_why, "Bot matches: Never");
    else if (g_settings.bot_matches == BOTS_PLAYERS) v = false, snprintf(g_why, sizeof g_why, "Bot matches: Players only");
    else {
        int w = online_server_waiting();
        v = w == -2 || w == 0;
        if (w == -2) snprintf(g_why, sizeof g_why, "the bros35 server can't be reached");
        else if (w == 0) snprintf(g_why, sizeof g_why, "nobody is waiting on the bros35 server");
        else if (w > 0) snprintf(g_why, sizeof g_why, "%d player%s waiting on the bros35 server", w, w == 1 ? "" : "s");
        else snprintf(g_why, sizeof g_why, "the bros35 server doesn't say who's waiting");
    }
    LOG("[bots] this online session: %s (%s)\n", v ? "a match against bots on this computer" : "the bros35 server", g_why);
    g_decided = v;
}
bool local_match_active(void) {
    if (!online_server_set()) return true;
    if (g_decided >= 0) return g_decided == 1;
    return g_settings.bot_matches == BOTS_ALWAYS;
}

// ---------------------------------------------------------------- the server
static void server_log(const char *line) { LOG("%s", line); }  // (its lines have their tags and end in a newline)
static void server_lobby(void) {
    extern void menu_notice(const char *text, double seconds);
    char t[200];
    snprintf(t, sizeof t, "A match against 34 bots on this computer (%s).", g_why[0] ? g_why : "no bros35 server set");
    menu_notice(t, 6);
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
    g_started = srv_start();
}

bool local_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port) {
    (void)port;
    if (ip_net != LOCAL_NEX_IP && ip_net != LOCAL_RELAY_IP) return false;
    if (custom_server_active()) return false;  // (a bros35 server's addresses: online.c custom_server_map_connect)
    if (ip_net == LOCAL_NEX_IP) g_cfg.login_pid = 0x00B0535001ull;  // (the player's account here)
    pthread_once(&g_once, start_once);
    if (!g_started) return false;
    *real_ip = htonl(0x7F000001);
    *real_port = htons((uint16_t)(ip_net == LOCAL_NEX_IP ? g_cfg.port : g_cfg.relay_port));
    return true;
}
