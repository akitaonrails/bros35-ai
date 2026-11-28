// The game's own server for bot matches (localnex.h): bros35-server's core, started inside the game the first time
// its online mode reaches for it, listening on this computer only. Here: whether this online session plays against
// bots, and how that server is set up.
#include "localnex.h"

#include <dirent.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

// ---------------------------------------------------------------- the bros35 server's runs and habits
// A match against bots on this computer replays recorded runs (server/ghosts.c) - the player's own (<data>/ghosts)
// and the ones the bros35 server keeps of the players there (<data>/ghosts/server: its GET /runs and GET /habits,
// server/conn.c) - so its bots move in their tiles, and play by real players' habits, from the first match on.
// Fetched in the background as such a match starts, when the last fetch is 6 hours old (its runs: the newest and
// longest of each course; replaced as a whole, never sent back). Only input and numbers come down: no names. None
// without a bros35 server set, nor in scripted tests (LARECOMP_INPUT) unless LARECOMP_SHARED_DIR names a folder.
static char g_shared[700];
static pthread_mutex_t g_fetch_lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_fetch_cv = PTHREAD_COND_INITIALIZER;
static bool g_fetching;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
static void shared_dir_init(void) {
    if (g_shared[0]) return;
    const char *e = getenv("LARECOMP_SHARED_DIR");
    if (e && *e) snprintf(g_shared, sizeof g_shared, "%s", e);
    else if (!getenv("LARECOMP_INPUT")) snprintf(g_shared, sizeof g_shared, "%s/ghosts/server", rt_data_root());
}
static bool run_name_ok(const char *n) {  // (a name the server gave: letters, digits, '-' and ".ghost" only)
    size_t l = strlen(n);
    if (l < 7 || l > 100 || strcmp(n + l - 6, ".ghost")) return false;
    for (size_t i = 0; i < l - 6; i++)
        if (!((n[i] >= '0' && n[i] <= '9') || (n[i] >= 'a' && n[i] <= 'z') || (n[i] >= 'A' && n[i] <= 'Z') || n[i] == '-'))
            return false;
    return true;
}
static void mkdirs(const char *path) {
    char p[700];
    snprintf(p, sizeof p, "%s", path);
    for (char *c = p + 1;; c++) {
        char k = *c;
        if (k == '/' || k == '\\' || !k) {
            *c = 0;
            mkdir(p, 0755);  // (Windows: runtime/platform/win_compat.h)
            if (!k) break;
            *c = k;
        }
    }
}
static bool write_file(const char *path, const char *d, size_t n) {
    char tmp[800];
    snprintf(tmp, sizeof tmp, "%s.part", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(d, 1, n, f) == n;
    ok &= fclose(f) == 0;
    if (ok) remove(path), ok = rename(tmp, path) == 0;
    if (!ok) remove(tmp);
    return ok;
}

static void *fetch_thread(void *arg) {
    (void)arg;
    uint64_t t0 = now_ms();
    mkdirs(g_shared);
    size_t n = 0, hn = 0;
    char *runs = online_server_get("/runs", &n, 2000, 5000, 8u << 20);
    int kept = 0, removed = 0;
    bool runs_ok = runs && !strncmp(runs, "# bros35 runs 1\n", 16);
    if (runs_ok) {
        static char names[400][104];
        int nn = 0;
        for (char *p = strstr(runs, "\n=== "); p && nn < 400;) {
            char name[128];
            long size = -1;
            p += 5;
            if (sscanf(p, "%127s %ld", name, &size) != 2 || size < 0) break;
            char *data = strchr(p, '\n');
            if (!data || (size_t)(data + 1 - runs) + (size_t)size > n) break;
            data++;
            if (run_name_ok(name)) {
                char path[800];
                snprintf(path, sizeof path, "%s/%s", g_shared, name);
                if (write_file(path, data, (size_t)size)) snprintf(names[nn++], sizeof names[0], "%s", name), kept++;
            }
            p = data + size - 1;  // (the next "=== " starts on the line after)
            p = strstr(p, "\n=== ");
        }
        DIR *d = opendir(g_shared);  // (the server's runs it no longer gives: gone here too)
        struct dirent *de;
        while (d && (de = readdir(d))) {
            if (!run_name_ok(de->d_name)) continue;
            bool keep = false;
            for (int i = 0; i < nn && !keep; i++) keep = !strcmp(names[i], de->d_name);
            if (keep) continue;
            char path[800];
            snprintf(path, sizeof path, "%s/%s", g_shared, de->d_name);
            removed += remove(path) == 0;
        }
        if (d) closedir(d);
    }
    char *hab = online_server_get("/habits", &hn, 2000, 5000, 2u << 20);
    int lines = 0;
    if (hab && !strncmp(hab, "# bros35 habits 1", 17)) {
        char path[800];
        snprintf(path, sizeof path, "%s/habits.txt", g_shared);
        for (const char *q = hab; (q = strstr(q, "\nh1 ")); q++) lines++;
        if (!write_file(path, hab, hn)) lines = -1;
    }
    char stamp[800];
    snprintf(stamp, sizeof stamp, "%s/%s", g_shared, runs_ok ? "fetched" : "tried");
    write_file(stamp, "1\n", 2);
    if (runs_ok)
        LOG("[bots] the bros35 server's recorded runs for bot matches here: %d (%d it no longer has removed), its "
            "players' habits: %d runs (%.1f s, %.0f KB)\n", kept, removed, lines, (double)(now_ms() - t0) / 1000.0,
            (double)(n + hn) / 1024.0);
    else
        LOG("[bots] the bros35 server's recorded runs couldn't be fetched (%s): bot matches here use the ones kept "
            "before, if any\n", runs ? "it answered something else" : "it can't be reached, or it's a server from "
            "before 2026-11-28, which doesn't give them");
    free(runs);
    free(hab);
    pthread_mutex_lock(&g_fetch_lk);
    g_fetching = false;
    pthread_cond_broadcast(&g_fetch_cv);
    pthread_mutex_unlock(&g_fetch_lk);
    return NULL;
}

static void shared_fetch_start(void) {
    if (!online_server_set()) return;
    shared_dir_init();
    if (!g_shared[0]) return;
    char stamp[800];
    snprintf(stamp, sizeof stamp, "%s/fetched", g_shared);
    struct stat st;
    if (!stat(stamp, &st) && time(NULL) - st.st_mtime < 6 * 3600) return;  // (fetched in the last 6 hours)
    snprintf(stamp, sizeof stamp, "%s/tried", g_shared);
    if (!stat(stamp, &st) && time(NULL) - st.st_mtime < 1800) return;  // (it failed in the last half hour)
    pthread_mutex_lock(&g_fetch_lk);
    bool start = !g_fetching;
    g_fetching = true;
    pthread_mutex_unlock(&g_fetch_lk);
    pthread_t t;
    if (start && pthread_create(&t, NULL, fetch_thread, NULL) == 0) pthread_detach(t);
    else if (start) {
        pthread_mutex_lock(&g_fetch_lk);
        g_fetching = false;
        pthread_mutex_unlock(&g_fetch_lk);
    }
}

// ---------------------------------------------------------------- the player's runs, to the bros35 server
// Every run the player makes in a bot match on this computer (kept in <data>/ghosts: 10 s or more) goes to the bros35
// server set (POST /runs, server/ghosts.c ghosts_upload), so the server's bots - and every game that fetches its
// runs - play like the players there, wherever they play. Sent as it's kept, and any not sent yet (no server then,
// or it couldn't be reached) as the next match against bots starts; the names sent are listed in
// <data>/ghosts/sent.txt. Only the run goes: the courses and the player's button presses and match messages - no
// name, no account. None without a bros35 server set, nor in scripted tests unless LARECOMP_SHARED_DIR is set.
static pthread_mutex_t g_send_lk = PTHREAD_MUTEX_INITIALIZER;
static bool g_sending, g_send_again;

static bool sent_before(const char *list, const char *name) {
    for (const char *p = list; p && (p = strstr(p, name)); p++)
        if ((p == list || p[-1] == '\n') && p[strlen(name)] == '\n') return true;
    return false;
}

static void *send_thread(void *arg) {
    (void)arg;
    char dir[700], listp[800];
    snprintf(dir, sizeof dir, "%s", g_cfg.ghost_dir);
    snprintf(listp, sizeof listp, "%s/sent.txt", dir);
    for (;;) {
        pthread_mutex_lock(&g_send_lk);
        g_send_again = false;
        pthread_mutex_unlock(&g_send_lk);
        size_t ln = 0;
        char *list = NULL;
        FILE *f = fopen(listp, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            list = malloc((size_t)(sz > 0 ? sz : 0) + 1);
            if (list) ln = fread(list, 1, (size_t)(sz > 0 ? sz : 0), f), list[ln] = 0;
            fclose(f);
        }
        static char todo[64][104];  // (the newest first: names sort by date)
        int nt = 0;
        DIR *d = opendir(dir);
        struct dirent *de;
        while (d && (de = readdir(d))) {
            size_t l = strlen(de->d_name);
            if (l < 7 || l > 100 || strcmp(de->d_name + l - 6, ".ghost") || sent_before(list, de->d_name)) continue;
            if (nt < 64) snprintf(todo[nt++], sizeof todo[0], "%s", de->d_name);
            else {  // (keep the 64 newest)
                int old = 0;
                for (int i = 1; i < 64; i++)
                    if (strcmp(todo[i], todo[old]) < 0) old = i;
                if (strcmp(de->d_name, todo[old]) > 0) snprintf(todo[old], sizeof todo[0], "%s", de->d_name);
            }
        }
        if (d) closedir(d);
        free(list);
        int sent = 0, kept = 0;
        const char *stop = NULL;
        for (int k = 0; k < nt && !stop && sent < 12; k++) {
            char path[900];
            snprintf(path, sizeof path, "%s/%s", dir, todo[k]);
            FILE *rf = fopen(path, "rb");
            if (!rf) continue;
            static char buf[256 * 1024];
            size_t n = fread(buf, 1, sizeof buf, rf);
            fclose(rf);
            size_t an = 0;
            int status = 0;
            char *ans = online_server_request("POST", "/runs", buf, n, &an, &status, 2000, 8000, 4096);
            if (!ans) stop = "the bros35 server can't be reached";
            else if (status == 404 || (status != 200 && status != 400 && status != 429))
                stop = "the bros35 server doesn't take runs (a server from before 2026-11-28)";
            else if (status == 429) stop = "the bros35 server takes no more this hour";
            else {  // (200 kept or already there, 400 refused: either way not sent again)
                sent++;
                kept += status == 200 && !strncmp(ans, "kept", 4);
                if (status == 400) LOG("[bots] the bros35 server refused the run %s: %s\n", todo[k], ans);
                FILE *lf = fopen(listp, "ab");
                if (lf) fprintf(lf, "%s\n", todo[k]), fclose(lf);
            }
            free(ans);
        }
        if (sent || stop)
            LOG("[bots] the player's runs to the bros35 server: %d sent (%d new there)%s%s%s\n", sent, kept,
                stop ? "; " : "", stop ? stop : "", stop && nt > sent ? ": the rest go later" : "");
        pthread_mutex_lock(&g_send_lk);
        bool again = g_send_again && !stop;
        if (!again) g_sending = false;
        pthread_mutex_unlock(&g_send_lk);
        if (!again) return NULL;
    }
}

static void runs_send_start(void) {
    if (!online_server_set() || !g_cfg.ghost_dir[0]) return;
    shared_dir_init();
    if (!g_shared[0]) return;  // (scripted tests: only with LARECOMP_SHARED_DIR)
    pthread_mutex_lock(&g_send_lk);
    bool start = !g_sending;
    g_sending = true, g_send_again = true;
    pthread_mutex_unlock(&g_send_lk);
    pthread_t t;
    if (start && pthread_create(&t, NULL, send_thread, NULL) == 0) pthread_detach(t);
    else if (start) {
        pthread_mutex_lock(&g_send_lk);
        g_sending = false;
        pthread_mutex_unlock(&g_send_lk);
    }
}
static void run_kept(const char *path) {  // (the server's core: the player's run was just kept)
    (void)path;
    runs_send_start();
}

// ---------------------------------------------------------------- Coin Ranking: the bros35 server's
// Coin Ranking is one for everyone: a match against bots here hands its ranking calls - the Coin Ranking screen's,
// and the player's score from its match report (server/nex.c round_report) - to the bros35 server set (POST
// /ranking/<method>?id=<the player's id>, server/conn.c), as the player its id names there. Without a server set, or
// while it can't be reached (tried again after a minute), the game's own server answers: the player's own scores.
static bool ranking_hand_on(uint32_t method, const uint8_t *body, size_t n, uint8_t **out, size_t *on, uint32_t *err) {
    static _Atomic uint64_t down_until;
    const char *id = online_player_id();
    if (!online_server_set() || !id || now_ms() < down_until) return false;
    char path[96];
    snprintf(path, sizeof path, "/ranking/%u?id=%s", method, id);
    size_t len = 0;
    int status = 0;
    char *b = online_server_request("POST", path, body, n, &len, &status, 2000, 4000, 1u << 20);
    if (!b || (status != 200 && status != 400)) {
        LOG("[ranking] the bros35 server's Coin Ranking %s: this computer's answers it for a minute\n",
            !b ? "can't be reached" : "isn't there (a server from before 2026-11-28)");
        free(b);
        down_until = now_ms() + 60000;
        return false;
    }
    *err = status == 400 ? (uint32_t)strtoul(b, NULL, 16) : 0;
    if (status == 400 && !*err) *err = 0x8001000A;
    *out = (uint8_t *)b, *on = len;
    return true;
}

// (the server's core, as a match plans its bots' runs: a fetch under way gets up to 4 s to finish)
static void shared_before_plan(void) {
    pthread_mutex_lock(&g_fetch_lk);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 4;
    while (g_fetching)
        if (pthread_cond_timedwait(&g_fetch_cv, &g_fetch_lk, &until)) break;
    bool late = g_fetching;
    pthread_mutex_unlock(&g_fetch_lk);
    if (late) LOG("[bots] the bros35 server's runs are still on their way: this match goes without the new ones\n");
}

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
    if (v) shared_fetch_start();  // (its bots replay the server's runs too)
    runs_send_start();             // (and the player's runs not sent yet go there)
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
    shared_dir_init();  // (the bros35 server's runs and habits, fetched: shared_fetch_start)
    if (ghosts && g_shared[0]) snprintf(c->shared_dir, sizeof c->shared_dir, "%s", g_shared);
    c->before_plan = shared_before_plan;
    c->on_run_kept = run_kept;
    c->ranking_call = ranking_hand_on;
    c->trace_calls = getenv("LARECOMP_NEX_CALLS") != NULL;  // (test: every call the game makes, in the log)
    g_started = srv_start();
    if (g_started) runs_send_start();  // (runs kept before and not sent yet)
}

bool local_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port) {
    (void)port;
    if (ip_net != LOCAL_NEX_IP && ip_net != LOCAL_RELAY_IP) return false;
    if (custom_server_active()) return false;  // (a bros35 server's addresses: online.c custom_server_map_connect)
    if (ip_net == LOCAL_NEX_IP) {  // (the player's account here: its account on bros35 servers - one Coin Ranking)
        uint64_t pid = online_player_pid();
        g_cfg.login_pid = pid ? pid : 0x00B0535001ull;
    }
    pthread_once(&g_once, start_once);
    if (!g_started) return false;
    *real_ip = htonl(0x7F000001);
    *real_port = htons((uint16_t)(ip_net == LOCAL_NEX_IP ? g_cfg.port : g_cfg.relay_port));
    return true;
}
