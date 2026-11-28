// bros35-server's core, as a program (server/main.c) or inside the game for its bot matches (runtime/net/localnex.c):
// docs/server.md. One copy of the server: what a match against bots plays on this computer is what a bros35 server
// plays online.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SRV_VERSION "0.3.0"

typedef struct {
    int port;              // the game server's port (0: one the system picks; srv_start sets it)
    int relay_port;        // the relay's (0: port + 1, or one the system picks when port is 0)
    char bind[64];         // the IPv4 address to listen on (empty: every one)
    int lobby_wait_s;      // how long a lobby waits for more players before bots fill it
    int max_players;       // real players in one match (1 .. 34; the 35th place is the server's own)
    char ghost_dir[600];   // the players' recorded runs, which bots replay, and what they show of the players' habits
                           // (habits.txt) - empty: none recorded or replayed
    int ghost_percent;     // (test) how often a match starts on a course there are runs of (-1: always, when any are)
    int enemies;           // the bots' enemies, in percent of their usual rate (0: none)
    bool bots_fast;        // (test) the bots all go out within half a minute
    bool bots_idle;        // (test) the bots only stand in: no knockouts, no enemies, no replays
    bool credit_all;       // (test) every bot's knockout is a player's
    uint64_t seed;         // (test) the dice's seed (0: the system's)
    int course0;           // (test) the course bot 0 asks for - the match's first (world * 4 + stage - 5; -1: any)
    // a game's own server for its bot matches
    uint64_t login_pid;                  // every login is this account (0: a new one each)
    void (*log_line)(const char *line);  // the log's lines go here (NULL: the console and logs/ next to the program)
    void (*on_lobby)(void);              // (a player asks for a match)
    char shared_dir[600];                // runs and habits a bros35 server gave this game: read as ghost_dir's are,
                                         // never written (empty: none)
    void (*before_plan)(void);           // (a match is about to read the runs for its bots: a fetch of a server's
                                         // runs still under way may finish first)
    void (*on_run_kept)(const char *path);  // (the player's run was just kept: the game sends it to its bros35 server)
} SrvConfig;
extern SrvConfig g_cfg;  // (the defaults: the program's)

// starts the server as g_cfg says (its ports: set there), in threads of its own; false: it couldn't listen
bool srv_start(void);

#ifdef __cplusplus
}
#endif
