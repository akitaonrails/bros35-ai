// bros35-server: a match - the players of a closed lobby and the bots that fill it, on the relay (match.c), and what
// the server's own players say there (bots.c). Eagle 2.0.4: packets are bit streams (most significant bit first) - 2
// bits relay type, 8 payload id, 11 source node, the destination (relay type 1: 11-bit node; 2: 1024-bit mask), the
// payload byte-aligned. Nodes 1024 and 1025 mean everyone but the sender and everyone. Super Mario Bros. 35's match
// messages (RPCs 26-40): kinnay's NintendoClients wiki, "Eagle RPC (SMB35)", and bros35's runtime/net/bots.c.
#pragma once
#include "srv.h"

#define BOT_PID_BASE 0x00B05350000ull  // bots' accounts: BOT_PID_BASE + 1 + their place in the match's bot list
#define EG_N 11
#define EG_M 1024

enum { EG_ACCEPTED = 0, EG_LOGIN = 1, EG_LOGIN_RESULT = 2, EG_READY = 3, EG_PING = 4, EG_PONG = 5, EG_NODE = 8,
       EG_DISCONNECTED = 9, EG_RPC = 16 };
enum { RPC_COUNTER = 16, RPC_JOIN = 26, RPC_ACCEPT = 27, RPC_START = 28, RPC_29 = 29, RPC_ADD = 30, RPC_INPUT = 31,
       RPC_TARGET = 32, RPC_ATTACK = 33, RPC_POP = 34, RPC_ROULETTE = 35, RPC_ITEM = 36, RPC_HURRY = 37,
       RPC_DEAD = 38, RPC_FEAT = 39, RPC_WATCH = 40,
       // bros35's own, from a player's game to the server (node 0): a bot replaying a recorded run died in its tile
       // (7 bits: its id) - runtime/net/bots.c
       RPC_TILE_DEATH = 100 };

typedef struct {
    int id, node;
    uint64_t pid;
    char name[34];
    int level;
    uint32_t coins;
    int luigi, coin_level, unk16, item, unk1;
} Player;

typedef struct {  // a real player of the match
    uint64_t pid;
    char token[48];  // (its relay login, from its lobby hand-off)
    Conn *relay;     // its relay connection (NULL: not there)
    int node;        // its relay node (0: none yet)
    int id;          // its player id (-1: no JoinMatch yet)
    bool ready;      // (its relay connection is ready: messages go to it)
    bool left;       // (gone from the relay, or never came)
    bool out;        // (knocked out, or left mid-match)
    int counter_id;  // (the id the relay's counter 0 gave it: its JoinMatch must say that one; -1: none yet)
    int spoofed;     // (messages it sent as another player: dropped)
    uint64_t attack_window_ms;
    int attacks;     // (its enemies sent this second: what counts toward the bots' knockouts)
    int watching;    // (out, the player it watches: its ChangeWatch; -1 none)
} Human;

typedef struct Ghost Ghost;  // a recorded run (ghosts.c)
typedef struct {
    Ghost *g;
    int offset;       // idle frames first
    int chunk;        // the next input chunk to send
    uint64_t start;   // (mono_ms) when its first chunk's frames began
    bool active, dead_sent;
} GhostRun;
typedef struct GhostRec GhostRec;  // a player's run being recorded

enum { M_GATHER,     // the players reach the relay and say JoinMatch
       M_HANDSHAKE,  // the server, the match's host, accepts and announces everyone and starts the match
       M_STARTED,    // started: waiting for "GO!" (the first player's first input)
       M_PLAYING,
       M_OVER };

struct Match {
    struct Match *next;
    uint32_t gid;
    pthread_mutex_t lk;
    _Atomic int refs;
    uint64_t created_ms, go_ms;
    int state;
    bool decided;  // (one player is left: the winner - the match is over for everyone still in it)
    int n;         // the lobby's players
    Human h[MAX_PLAYERS];
    int nodes_given;   // (relay connections given a node so far: nodes 1, 2, ...)
    int human_at[36];  // the player (an index in h) on each node; -1: a bot's or nobody's
    uint64_t counters[32];
    uint64_t bot_pid[35];  // (the lobby announced the first 35 - n)
    Player p[35];          // the match's players, by player id
    bool taken[35], is_human[35];
    // the bots' play (bots.c)
    bool alive[35];
    int bots_left;
    int target[35];
    uint64_t next_attack[35], next_retarget[35], hit_ms[35], due_ko[35];
    int hits[35], hit_by[35], due_killer[35];
    bool bots_thread;
    bool no_bots;  // (real players only: the places nobody took are out at GO - bots.c bots_go; no runs replayed)
    // recorded runs (ghosts.c)
    Ghost *ghosts[34];
    int nghosts;
    GhostRun run[35];
    bool scripted[35];    // (replaying a run: the match's pace leaves it be)
    bool tile_dead[35];   // (a player's game saw its Mario die in its tile)
    GhostRec *rec[MAX_PLAYERS];  // each player's run, recorded from "GO!"
};

void match_ref(Match *m);
void match_unref(Match *m);
// a message from the server's player on from_node to the match's players (the lock held); to: one player's index
// in h, -1 everyone
void match_send(Match *m, int to, int from_node, int rpc, const Bw *w);
void match_send_raw(Match *m, int to, int from_node, int rpc, const uint8_t *p, size_t n);

// bots.c (the match's lock held)
void bots_handshake(Match *m);  // the server hosts: bots join, everyone is accepted and announced, the match starts
void bots_go(Match *m);         // "GO!": the bots start playing
void bots_attack_from(Match *m, int id, uint64_t mask);  // a player's enemies reaching bots
void bots_player_out(Match *m, int id);                  // a player is out
void bots_say_dead(Match *m, int id, int killer);        // (a player's Dead, said for it: one that left mid-match)
void bots_check_winner(Match *m);                        // (after a knockout: one left is the winner)
// a bot is out (its Dead: said here, or already sent when said); killer: a player id, 127 nobody
void bots_knocked_out(Match *m, int b, int killer, uint64_t now, bool said);
int bots_credit(const Match *m, int b, uint64_t now);  // whose knockout a bot's would be now (127: nobody's)
bool bots_player_in(const Match *m, int id);           // (a real player still playing)

// ghosts.c: recorded runs. Players' runs are kept (g_cfg.ghost_dir) and bots replay them in later matches.
typedef struct GhostPlan GhostPlan;
void ghosts_init(void);                       // (srv_start: runs a stopped server left half-written go)
GhostPlan *ghosts_prepare(int bots);          // (no lock) a course and the runs made on it, for a match (NULL: none)
void ghosts_apply(Match *m, GhostPlan *gp);   // the bots' courses rolled: the match starts on the plan's course and
                                              // its runs go to bots (gp: freed)
void ghosts_go(Match *m, uint64_t go);        // "GO!": the replays start, the players' runs are recorded
void ghosts_tick(Match *m, uint64_t now, int keep);  // (the bots' thread) input chunks as their frames pass; tile
                                                    // deaths (keep: bots that stay in - one, once no player is)
void ghosts_record(Match *m, int hk, int rpc, const uint8_t *p, size_t n);  // a player's message
void ghosts_record_end(Match *m, int hk);     // its run is over (kept if long enough)
void ghosts_tile_death(Match *m, int hk, int id);  // a player's game: bot id's Mario died in its tile
void ghosts_watched(Match *m, int id, uint64_t now);  // a player watches bot id: a run for it, if it has none
void ghosts_free(Match *m);                   // (the match is gone)
