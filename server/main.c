// bros35-server: the program - its options, then the core (core.c).
#include "srv.h"

#include <signal.h>

static void usage(void) {
    printf("bros35-server %s - an online server for bros35's 35-Player Battle (docs/server.md)\n\n"
           "  --port N          the game server's port (default 42400); the relay uses the next one\n"
           "  --bind ADDRESS    listen on this IPv4 address only (default: all; 127.0.0.1: this computer)\n"
           "  --lobby-wait S    seconds a lobby waits for more players before bots fill it (default 20)\n"
           "  --max-players N   real players in one match, 1 to %d (default %d)\n"
           "  --ghosts DIR      where the players' recorded runs are kept, which bots replay (default: ghosts/\n"
           "                    next to this program)\n"
           "  --no-ghosts       no recorded runs: bots wait at the start of their courses\n"
           "  --no-log-files    log to the console only, not logs/ (under systemd: the journal keeps it)\n"
           "  --selftest        check the built-in cryptography and exit\n"
           "  --version         print the version and exit\n\n"
           "Players set their game's F1 > Gameplay > Online > bros35 server to this computer's address (and the\n"
           "port if it isn't 42400). Open TCP ports N and N+1 (42400 and 42401) to the internet for players outside\n"
           "this network. Logs: logs/ next to this program.\n",
           SRV_VERSION, MAX_PLAYERS, MAX_PLAYERS);
}

static int arg_int(int argc, char **argv, int *i, int lo, int hi) {
    if (*i + 1 >= argc) { fprintf(stderr, "%s needs a number\n", argv[*i]); exit(2); }
    char *end;
    long v = strtol(argv[++*i], &end, 10);
    if (*end || v < lo || v > hi) { fprintf(stderr, "%s: %s isn't a number from %d to %d\n", argv[*i - 1], argv[*i], lo, hi); exit(2); }
    return (int)v;
}

int main(int argc, char **argv) {
    bool ghosts = true, log_files = true;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--port")) g_cfg.port = arg_int(argc, argv, &i, 1, 65534);
        else if (!strcmp(a, "--bind") && i + 1 < argc) snprintf(g_cfg.bind, sizeof g_cfg.bind, "%s", argv[++i]);
        else if (!strcmp(a, "--lobby-wait")) g_cfg.lobby_wait_s = arg_int(argc, argv, &i, 0, 120);
        else if (!strcmp(a, "--max-players")) g_cfg.max_players = arg_int(argc, argv, &i, 1, MAX_PLAYERS);
        else if (!strcmp(a, "--ghosts") && i + 1 < argc) snprintf(g_cfg.ghost_dir, sizeof g_cfg.ghost_dir, "%s", argv[++i]);
        else if (!strcmp(a, "--no-ghosts")) ghosts = false;
        else if (!strcmp(a, "--no-log-files")) log_files = false;
        // (tests)
        else if (!strcmp(a, "--bots-fast")) g_cfg.bots_fast = true;
        else if (!strcmp(a, "--bots-idle")) g_cfg.bots_idle = true;
        else if (!strcmp(a, "--ghosts-always")) g_cfg.ghost_percent = 100;
        else if (!strcmp(a, "--seed")) g_cfg.seed = (uint64_t)arg_int(argc, argv, &i, 1, 0x7FFFFFFF);
        else if (!strcmp(a, "--course0")) g_cfg.course0 = arg_int(argc, argv, &i, 0, 31);
        else if (!strcmp(a, "--selftest")) {
            bool ok = crypto_selftest();
            printf("selftest: %s\n", ok ? "ok" : "FAILED");
            return ok ? 0 : 1;
        } else if (!strcmp(a, "--version")) {
            printf("bros35-server %s\n", SRV_VERSION);
            return 0;
        } else {
            usage();
            return strcmp(a, "--help") && strcmp(a, "-h") ? 2 : 0;
        }
    }
    if (!ghosts) g_cfg.ghost_dir[0] = 0;
    else if (!g_cfg.ghost_dir[0]) snprintf(g_cfg.ghost_dir, sizeof g_cfg.ghost_dir, "%s/ghosts", exe_dir());
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    if (log_files) log_open();
    LOG("[server] bros35-server %s (built %s)\n", SRV_VERSION, __DATE__);
    if (!srv_start()) return 1;
    for (;;) sleep_ms(60000);
}
