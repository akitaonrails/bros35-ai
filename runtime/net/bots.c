// The 34 bots of a local match (runtime/net/localnex.h): they speak Super Mario Bros. 35's match messages (RPCs over
// the relay) as other players' games would. Message names and layouts: kinnay's NintendoClients wiki, "Eagle RPC
// (SMB35)"; what the fields mean, from the game's own handling of them (addresses in main, v1.0.2). Bit streams, most
// significant bit first.
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "../paths.h"
#include "../rt.h"
#include "localnex.h"

#define BOT_PID_BASE 0x00B05350000ull  // (as runtime/net/localnex.c's)
#define PLAYER_NODE 1

enum { RPC_JOIN = 26, RPC_ACCEPT = 27, RPC_START = 28, RPC_29 = 29, RPC_ADD = 30, RPC_INPUT = 31, RPC_TARGET = 32,
       RPC_ATTACK = 33, RPC_POP = 34, RPC_ROULETTE = 35, RPC_ITEM = 36, RPC_HURRY = 37, RPC_DEAD = 38, RPC_FEAT = 39,
       RPC_WATCH = 40 };

static const char *rpc_name(int id) {
    static const char *const n[] = {"JoinMatch", "AcceptMatch", "StartMatch", "29?", "AddPlayer", "InputKey",
                                    "ChangeTarget", "Attack", "PopEnemy", "UseRoulette", "UseItem", "HurryUp",
                                    "Dead", "Feat", "ChangeWatch"};
    return id >= 26 && id <= 40 ? n[id - 26] : "?";
}

// ---------------------------------------------------------------- bits
typedef struct { uint8_t b[512]; size_t bits; } Bits;
static void put(Bits *w, uint64_t v, int n) {
    for (int i = n - 1; i >= 0; i--) {
        size_t byte = w->bits >> 3;
        if (byte >= sizeof w->b) return;
        if (!(w->bits & 7)) w->b[byte] = 0;
        if (v >> i & 1) w->b[byte] |= (uint8_t)(0x80 >> (w->bits & 7));
        w->bits++;
    }
}
static size_t bits_len(const Bits *w) { return (w->bits + 7) >> 3; }
typedef struct { const uint8_t *b; size_t n, bits; } Rd;
static uint64_t get(Rd *r, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++, r->bits++) {
        size_t byte = r->bits >> 3;
        v = v << 1 | (byte < r->n ? (uint64_t)(r->b[byte] >> (7 - (r->bits & 7)) & 1) : 0);
    }
    return v;
}

// ---------------------------------------------------------------- the match
typedef struct {
    int id, node;
    uint64_t pid;
    char name[34];
    int level;
    uint32_t coins;
    int luigi, coin_level, unk16, item, unk1;
} Player;

static Player g_p[35];
static int g_player_id = -1;
static bool g_alive[35], g_player_out;
static int g_left;                 // bots still in
static int g_target[35];           // whom each bot sends its enemies to (a player id; -1: nobody yet)
static uint64_t g_next_attack[35], g_next_retarget[35];  // (mono_ms)
static uint64_t g_hit_ms[35];      // when the player's enemies last reached each bot
static int g_hits[35];             // how many of them, lately
static uint64_t g_due_ko[35];      // a knockout the player's enemies caused, due then (0: none)
static bool g_scripted[35];        // bots replaying a recorded run (ghost_thread): the match's pace leaves them be
static uint64_t g_go_ms;           // the match's "GO!" (mono_ms; 0 before)
static _Atomic bool g_sim_dead[35]; // a replaying bot's Mario died in its tile, its Dead not in (rt_remote_waiting)
static bool g_ghost_bot[35];       // bots given a recorded run this match (ghosts_plan)
static FILE *g_rec;                // the player's run being recorded (rec_start)
static LocalRelay *g_await_go;     // (a started match whose bots wait for the player's first input: its "GO!")
static LocalRelay *g_relay;
static _Atomic bool g_bot_match;   // (a bot match's relay is up: the remote players' waiting check below)
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

// The bots' dice. Not rand(): the C runtime keeps its state per thread on Windows, starting each new thread from the
// same seed - every match knocked the same bots out in the same order. Seeded per match (setup_bots).
static _Atomic uint64_t g_rng;
static uint32_t rnd(void) {
    uint64_t z = atomic_fetch_add(&g_rng, 0x9E3779B97F4A7C15ull) + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return (uint32_t)((z ^ (z >> 31)) >> 32);
}
static int rnd_in(int lo, int hi) { return hi > lo ? lo + (int)(rnd() % (uint32_t)(hi - lo + 1)) : lo; }
static bool chance(int percent) { return (int)(rnd() % 100) < percent; }

static int env_int(const char *name, int dflt) {
    const char *e = getenv(name);
    return e && *e ? atoi(e) : dflt;
}
static int steps(void) {  // (test: LARECOMP_BOTS_STEPS=<bits> - which handshake steps the bots take; default all)
    const char *e = getenv("LARECOMP_BOTS_STEPS");
    return e ? (int)strtol(e, NULL, 0) : 0xFF;
}

static void send_to_player(int from_node, int rpc, const Bits *w) {
    if (g_relay) local_relay_send_rpc(g_relay, from_node, rpc, w->b, bits_len(w));
}

static void put_name(Bits *w, const char *name) {
    for (int i = 0; i < 33; i++) put(w, i < (int)strlen(name) ? (uint8_t)name[i] : 0, 8);
}

static void join_match(const Player *p) {
    Bits w = {0};
    put(&w, (uint64_t)p->id, 7);
    put(&w, (uint64_t)p->level, 8);
    put(&w, p->coins, 32);
    put(&w, (uint64_t)p->luigi, 1);
    put(&w, p->pid, 64);
    put_name(&w, p->name);
    put(&w, (uint64_t)p->coin_level, 16);
    put(&w, (uint64_t)p->unk16, 16);
    put(&w, (uint64_t)p->item, 2);
    put(&w, (uint64_t)p->unk1, 1);
    send_to_player(p->node, RPC_JOIN, &w);
}
static void accept_match(int host_node, const Player *p) {
    Bits w = {0};
    put(&w, (uint64_t)p->id, 7);
    put(&w, (uint64_t)p->level, 8);
    put(&w, p->coins, 32);
    put(&w, (uint64_t)p->luigi, 1);
    send_to_player(host_node, RPC_ACCEPT, &w);
}
static void add_player(int host_node, const Player *p) {
    Bits w = {0};
    put(&w, (uint64_t)p->id, 7);
    put(&w, (uint64_t)p->node, 16);
    put(&w, p->pid, 64);
    put_name(&w, p->name);
    put(&w, (uint64_t)p->coin_level, 16);
    put(&w, (uint64_t)p->unk16, 16);
    put(&w, (uint64_t)p->item, 2);
    put(&w, (uint64_t)p->unk1, 1);
    send_to_player(host_node, RPC_ADD, &w);
}
static void start_match(int host_node) {
    Bits w = {0};
    put(&w, 0, 32);
    for (int i = 0; i < 35; i++) put(&w, (uint64_t)g_p[i].level, 8);
    for (int i = 0; i < 35; i++) put(&w, 0, 1);
    send_to_player(host_node, RPC_START, &w);
}

static void sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}
static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

// A player's event messages end in 5 bits: the frame, within that player's next InputKey chunk, they happened in
// (the game applies them as its playback of that player reaches it). The bots send no input (see the waiting check
// below), so theirs all happen at frame 0.
#define BOT_FRAME 0

// Dead: player id, who knocked it out (a player id; 127: nobody - fell, time ran out), two values (the game passes
// them on: 0x700004bf70), the frame. The game (0x7000008e00) shows the knockout on the tile, and when the killer is
// the player: one more KO for the player and a reward of the knocked-out player's coins + 50.
static void bot_dead(int i, int killer) {
    Bits w = {0};
    put(&w, (uint64_t)i, 7);
    put(&w, (uint64_t)killer, 7);
    put(&w, 0, 32);
    put(&w, 0, 16);
    put(&w, BOT_FRAME, 5);
    send_to_player(g_p[i].node, RPC_DEAD, &w);
}

// ChangeTarget: whom a player sends its enemies to (bit i: player i); the 8 bits before it are 0 in the game's own.
// The game (0x7000008ce0) tells every player object, which is how it counts the players targeting the player.
static void bot_target(int i, uint64_t mask) {
    Bits w = {0};
    put(&w, (uint64_t)i, 7);
    put(&w, 0, 8);
    put(&w, mask, 35);
    put(&w, BOT_FRAME, 5);
    send_to_player(g_p[i].node, RPC_TARGET, &w);
}

// Attack: a player defeated an enemy and sends it on - to the players in the mask (bit i: player i), the enemy's kind.
// The game (0x7000008d50) draws it flying from tile to tile, and one sent to the player goes into the player's course
// (its player object's vtable +0x190), which then sends PopEnemy as it appears.
static void bot_attack(int i, uint64_t mask, uint32_t kind) {
    Bits w = {0};
    put(&w, (uint64_t)i, 7);
    put(&w, mask, 35);
    put(&w, kind, 32);
    put(&w, BOT_FRAME, 5);
    send_to_player(g_p[i].node, RPC_ATTACK, &w);
}

// The enemies the bots send: the game's enemy kinds, as its incoming-enemy notices name them (the table at
// 0x7000d8fa90: kind, effect) - 3 Goomba (Kuribo), 4-6 Koopa Troopa (Nokonoko), 7-10 Paratroopa (Patapata), 11 Spiny
// (Togezo), 12 Piranha Plant (Pakkun), 13 Buzzy Beetle (Metto), 14 Bullet Bill (Killer), 15 Blooper (Gesso), 16
// Lakitu (Jugemu), 17 Hammer Bro, 18 Podoboo (Baburu), 19-23 Cheep Cheep (Pukupuku), 24-26 Bowser (Kuppa); a player's
// own attack (a Koopa it stomped) came as 5. Weighted as players meet them: mostly Goombas and Koopas.
static uint32_t pick_enemy(uint64_t since_go_ms) {
    static const struct { uint8_t kind, weight; } k[] = {
        {3, 34}, {4, 16}, {5, 8}, {7, 8}, {13, 6}, {11, 5}, {14, 5}, {19, 4}, {17, 4}, {15, 3}, {16, 2}, {24, 1},
    };
    int total = 0;
    for (size_t i = 0; i < sizeof k / sizeof *k; i++) total += k[i].weight;
    for (;;) {
        int r = (int)(rnd() % (uint32_t)total);
        for (size_t i = 0; i < sizeof k / sizeof *k; i++) {
            if (r < k[i].weight) {
                if (k[i].kind == 24 && since_go_ms < 90000) break;  // (Bowser comes from a castle: not in the first minutes)
                return k[i].kind;
            }
            r -= k[i].weight;
        }
    }
}

// ---------------------------------------------------------------- the game's side: bots that send no input
// How the game shows another player (main 0x4b5b0, 0x4ca60, 0x4cb70): it plays that player's input back as it
// arrives, one frame per frame after a half-second buffer, and only while input is queued; that player's other
// messages (Dead, Attack, ChangeTarget...) are queued with it and applied as the playback reaches their frame. The
// bots send no input: a Mario pressing nothing walks into the first enemy within seconds, and a player whose playback
// has died stops taking messages. So their tiles wait at the start like a lagging player's.
// Their messages apply anyway: the remote player's "waiting" check (vtable +0x60 of the class at 0x7000d8de68,
// 0x700004ca60 - only that class has it) says a player with no input queued waits, and while it waits its messages
// wait too. In a bot match, a player with no input queued whose next message is due now isn't waiting: that frame's
// step (vt+0x118, 0x700004cb20 -> 0x700004cb70) applies its messages for frame 0 - targets, attacks, its knockout -
// and its Mario stays where it is.
#define REMOTE_WAITING 0x4ca60
#define REMOTE_WAITING_WORD 0x3942D008u  // (its first instruction: ldrb w8, [x0, #0xb4])
static GuestFn g_remote_waiting;
static _Atomic uint64_t g_match_mgr;  // (the game's match manager, from a remote player: the player's KO count)

static void rt_remote_waiting(Cpu *c) {
    uint64_t self = c->x[0];
    g_remote_waiting(c);
    if (g_bot_match) {  // (a bot replaying a run: its Mario, as its tile plays it)
        int id = LD8(self + 0x1f0);
        uint64_t mario = LD64(self + 0x28);
        if (id < 35 && g_ghost_bot[id] && mario >= GUEST_LO && mario < GUEST_HI) {
            // died in its tile (Mario +0x189 bit 3, which the game's own knockout sets too) with its Dead not in
            // (+0x158): its run went another way - ghost_thread knocks it out
            if ((LD8(mario + 0x189) & 0x08) && !LD8(self + 0x158)) g_sim_dead[id] = true;
            static int log = -1;
            if (log < 0) log = getenv("LARECOMP_GHOST_LOG") != NULL;
            static uint32_t frame_was[35];
            uint32_t fr = LD32(self + 0x154);
            if (log && fr / 30 != frame_was[id] / 30)
                LOG("[ghosts] bot %d frame %u: Mario %02x %02x, waiting %d, dead %d\n", id, fr, LD8(mario + 0x188),
                    LD8(mario + 0x189), (int)(c->x[0] & 1), LD8(self + 0x158));
            frame_was[id] = fr;
        }
    }
    if (!(c->x[0] & 1) || !g_bot_match) return;
    if (LD8(self + 0xb4)) return;                    // (not playing yet)
    g_match_mgr = LD64(self + 0x190);
    if ((int32_t)LD32(self + 0x228) > 0) return;     // (input queued: its buffer counts down as anyone's)
    uint64_t q = LD64(self + 0x210), end = LD64(self + 0x218);
    uint8_t frame = LD8(self + 0x188);
    for (; q && q < end; q += 8) {
        uint64_t ev = LD64(q);
        if (ev && LD8(ev) != 2 && LD8(ev + 3) == frame) {  // (2: input)
            c->x[0] = 0;
            return;
        }
    }
}

void bots_hooks_init(void) {  // (runtime/hle/game.c game_hooks_init: each boot, after dispatch_init)
    static bool hooked;
    if (hooked) return;
    uint64_t a = MAIN_BASE + REMOTE_WAITING;
    g_remote_waiting = dispatch_lookup(a);
    if (!g_remote_waiting || LD32(a) != REMOTE_WAITING_WORD) {
        LOG("[bots] the remote player's waiting check isn't where expected (another game version?): bots' messages "
            "will wait\n");
        return;
    }
    hle_override(a, rt_remote_waiting, "remote player: waiting");
    hooked = true;
}

// the player's KO count, as the game holds it (the match manager's player object +0x1e4: 0x700004bb00), or -1
static int player_kos(void) {
    uint64_t mgr = g_match_mgr;
    if (!mgr || mgr < GUEST_LO || mgr >= GUEST_HI) return -1;
    uint64_t me = LD64(mgr + 0x118);
    if (!me || me < GUEST_LO || me >= GUEST_HI) return -1;
    return (int)LD32(me + 0x1e4);
}

// ---------------------------------------------------------------- the bots' play
static int pace(bool fast) {  // the wait before the match's next knockout: short while the field is big
    int base = fast ? 50 : g_player_out ? 2000 : g_left > 24 ? 6000 : g_left > 10 ? 12000 : 22000;
    return base / 2 + rnd_in(0, base - 1);
}

static void choose_target(int b, uint64_t now) {
    int cand[35], n = 0;
    for (int i = 0; i < 35; i++)
        if (i != b && i != g_player_id && g_alive[i]) cand[n++] = i;
    bool player_in = !g_player_out && g_player_id >= 0;
    int t = -1;
    // (the player: as likely as 1.5 others - about one or two bots on it at a time - at most every other bot)
    int p_player = player_in ? (n + 1 > 3 ? 150 / (n + 1) : 50) : 0;
    if (player_in && (n == 0 || chance(p_player))) t = g_player_id;
    else if (n > 0) t = cand[rnd() % (uint32_t)n];
    g_next_retarget[b] = now + (uint64_t)rnd_in(15000, 40000);
    if (t == g_target[b]) return;
    g_target[b] = t;
    if (t >= 0) bot_target(b, 1ull << t);
}

static void knock_out(int b, int killer, uint64_t now) {
    g_alive[b] = false;
    g_left--;
    g_due_ko[b] = 0;
    bot_dead(b, killer);
    for (int i = 0; i < 35; i++)
        if (g_target[i] == b) g_next_retarget[i] = now;  // (their target is gone: a new one next tick)
    LOG("[bots] player %d is out%s (%d bots left)\n", b, killer == g_player_id ? ", knocked out by the player" : "",
        g_left);
}

// The match, from the player's "GO!": the bots get knocked out over its length - many early, the last few holding on -
// until the player is the last one; the ones the player's enemies reach go out sooner, credited to the player. Once
// the player is out, the rest plays out faster (the ranking fills in, Spectate has something to show) until one bot
// is left, the winner. Meanwhile each bot targets a player now and then and sends it enemies: the player's targeted
// count, enemies flying between the tiles, and enemies in the player's course.
// (tests: LARECOMP_BOTS_FAST=1 - all knocked out within half a minute; LARECOMP_BOTS_ENEMIES=<percent> - how often
// the bots send enemies, 100 by default, 0: none; LARECOMP_BOTS_CREDIT=1 - every knockout credited to the player)
static void *match_thread(void *arg) {
    LocalRelay *match = arg;
    bool fast = getenv("LARECOMP_BOTS_FAST") != NULL, credit_all = getenv("LARECOMP_BOTS_CREDIT") != NULL;
    int enemies = env_int("LARECOMP_BOTS_ENEMIES", 100);
    uint64_t go = mono_ms(), rate = (uint64_t)(enemies > 0 ? enemies : 100);
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < 35; i++) {
        g_target[i] = -1;
        g_next_retarget[i] = go + (uint64_t)rnd_in(1000, 6000);
        g_next_attack[i] = go + (uint64_t)rnd_in(8000, 20000) * 100 / rate;  // (a player's first defeated enemies take a while)
        g_hit_ms[i] = 0, g_hits[i] = 0, g_due_ko[i] = 0;
    }
    uint64_t next_ko = go + (uint64_t)(fast ? 1500 : 3000) + (uint64_t)pace(fast);
    pthread_mutex_unlock(&g_lock);
    int kos_was = -1;
    bool out_was = false;
    for (;;) {
        sleep_ms(100);
        uint64_t now = mono_ms();
        pthread_mutex_lock(&g_lock);
        int keep = g_player_out ? 1 : 0;  // (bots left at the end: one wins once the player is out)
        if (!match || g_relay != match || g_left <= keep) {
            pthread_mutex_unlock(&g_lock);
            break;
        }
        if (g_player_out && !out_was) next_ko = now + (uint64_t)pace(fast);  // (the faster pace starts now)
        out_was = g_player_out;
        // the knockouts the player's enemies caused
        for (int b = 0; b < 35 && g_left > keep; b++)
            if (g_due_ko[b] && now >= g_due_ko[b] && g_alive[b] && b != g_player_id && !g_scripted[b])
                knock_out(b, g_player_out ? 127 : g_player_id, now);
        // the match's pace: a bot goes out - more likely one the player's enemies reached lately (then it's the
        // player's knockout), otherwise by a fall or the clock, or another bot's enemies
        if (now >= next_ko && g_left > keep) {
            int pick = -1, total = 0;
            for (int i = 0; i < 35; i++) {
                if (i == g_player_id || !g_alive[i] || g_scripted[i]) continue;
                int w = g_hit_ms[i] && now - g_hit_ms[i] < 15000 ? 4 : 1;
                total += w;
                if ((int)(rnd() % (uint32_t)total) < w) pick = i;
            }
            if (pick >= 0) {
                bool by_player = !g_player_out && (credit_all || (g_hit_ms[pick] && now - g_hit_ms[pick] < 15000));
                int killer = by_player ? g_player_id : 127;
                if (!by_player && chance(40)) {  // (another bot's enemies: one that had it targeted)
                    for (int i = 0; i < 35; i++)
                        if (i != g_player_id && g_alive[i] && g_target[i] == pick) { killer = i; break; }
                }
                knock_out(pick, killer, now);
            }
            next_ko = now + (uint64_t)pace(fast);
        }
        // targets and enemies
        for (int b = 0; b < 35; b++) {
            if (b == g_player_id || !g_alive[b]) continue;
            if (now >= g_next_retarget[b] || (g_target[b] >= 0 && g_target[b] != g_player_id && !g_alive[g_target[b]]) ||
                (g_target[b] == g_player_id && g_player_out))
                choose_target(b, now);
            if (g_scripted[b] || now < g_next_attack[b]) continue;  // (a replaying bot: the enemies its run stomps)
            int t = g_target[b];
            // (a defeated enemy every 6-14 s; the last ten, better players, every 4-10 s)
            int lo = g_left > 10 ? 6000 : 4000, hi = g_left > 10 ? 14000 : 10000;
            g_next_attack[b] = now + (uint64_t)rnd_in(lo, hi) * 100 / rate;
            if (t < 0 || enemies <= 0) continue;
            uint32_t kind = pick_enemy(now - go);
            bot_attack(b, 1ull << t, kind);
            if (t == g_player_id) LOG("[bots] bot %d sends the player an enemy (kind %u)\n", b, kind);
        }
        pthread_mutex_unlock(&g_lock);
        int kos = player_kos();
        if (kos != kos_was && kos >= 0) LOG("[bots] the player's KOs: %d\n", kos);
        kos_was = kos;
    }
    pthread_mutex_lock(&g_lock);
    int left = g_left;
    pthread_mutex_unlock(&g_lock);
    if (left == 0) LOG("[bots] every bot is out: the player is the last one standing\n");
    else if (left == 1) LOG("[bots] one bot is left: the match is over\n");
    return NULL;
}

// the player's own enemies reaching bots: each may knock its bot out a few seconds later (more likely the more of
// them it got lately), and a bot the player's enemies reached is likelier to go out at the match's pace
static void player_attack(uint64_t mask) {
    uint64_t now = mono_ms();
    pthread_mutex_lock(&g_lock);
    for (int b = 0; b < 35; b++) {
        if (!(mask >> b & 1) || b == g_player_id || !g_alive[b]) continue;
        g_hits[b] = g_hit_ms[b] && now - g_hit_ms[b] < 20000 ? g_hits[b] + 1 : 1;
        g_hit_ms[b] = now;
        int p = 12 + 6 * (g_hits[b] - 1);
        if (!g_due_ko[b] && chance(p > 60 ? 60 : p)) g_due_ko[b] = now + (uint64_t)rnd_in(2000, 6000);
    }
    pthread_mutex_unlock(&g_lock);
}

// ---------------------------------------------------------------- recorded runs ("ghosts")
// Tiles that move: bots replay the player's own runs from earlier bot matches. The game plays other players back from
// their input and their other messages alone, frame for frame - a recorded run sent again as a bot's shows that run
// again in its tile, down to the frame its Mario died (tested on 7-1: a replay without the Dead message still died
// at the recorded frame, in a match with other courses and another seed). So each bot match the player plays is kept
// (<data folder>/ghosts/*.ghost: the courses asked for, then the player's messages from "GO!" on, "<ms> <rpc> <hex>"
// a line), and a match starts, mostly, on a course there are runs for: bots replay them. A run is good for the first
// course (the same start for everyone); past it, a run made with other courses goes another way and its Mario soon
// dies - the bot is out there, as a player would be. A run used by more than one bot starts a moment later in the
// others (idle frames first), so the enemies and platforms meet it at other times and the copies part ways.
// (tests: LARECOMP_GHOST_DIR=<folder> - scripted test runs neither read nor write the player's own otherwise;
// LARECOMP_GHOSTS=0 - none; LARECOMP_GHOST_LOG=1 - each replaying bot's playback, every half second)
#define GHOST_MAX_FRAMES (60 * 60 * 15)
#define GHOST_KEEP 300  // (the newest runs kept)
typedef struct { uint32_t frame; uint8_t rpc, n; uint8_t p[32]; } GhostEv;
typedef struct {
    uint8_t courses[35];
    uint8_t *in;           // the run's input: a 6-bit value a frame
    int nin;
    GhostEv *ev;           // its other messages, at the frames they happened
    int nev;
} Ghost;
typedef struct {
    Ghost *g;
    int offset;            // idle frames first
    int chunk;             // the next input chunk to send
    uint64_t start;        // (mono_ms) when its first chunk's frames began
    bool active, dead_sent;
} GhostRun;
static Ghost *g_ghosts[34];
static int g_nghosts;
static GhostRun g_run[35];
static _Atomic bool g_ghost_thread_on;
static char g_rec_path[600];
static int g_rec_frames, g_rec_tail;  // (frames recorded; chunks still to record after the player's knockout)

static bool ghosts_on(void) {
    const char *e = getenv("LARECOMP_GHOSTS");
    if (e && !atoi(e)) return false;
    return getenv("LARECOMP_GHOST_DIR") || !getenv("LARECOMP_INPUT");  // (scripted tests: only with their own folder)
}
static void ghost_dir(char *out, size_t n) {
    const char *d = getenv("LARECOMP_GHOST_DIR");
    if (d && *d) snprintf(out, n, "%s", d);
    else snprintf(out, n, "%s/ghosts", rt_data_root());
}

static uint32_t getb(const uint8_t *p, size_t n, int off, int width) {
    Rd r = {p, n, (size_t)off};
    return (uint32_t)get(&r, width);
}
static void setb(uint8_t *p, int off, int width, uint64_t v) {
    for (int i = 0; i < width; i++) {
        int bit = off + i;
        uint8_t m = (uint8_t)(0x80 >> (bit & 7));
        if (v >> (width - 1 - i) & 1) p[bit >> 3] |= m;
        else p[bit >> 3] &= (uint8_t)~m;
    }
}
// a message's length in bits (the frame it happened in is its last 5), 0: not replayed
static int msg_bits(int rpc) {
    switch (rpc) {
    case RPC_ATTACK: return 7 + 35 + 32 + 5;
    case RPC_POP: return 7 + 7 + 32 + 5;
    case RPC_ROULETTE: case RPC_ITEM: return 7 + 8 + 5;
    case RPC_HURRY: return 7 + 5;
    case RPC_DEAD: return 7 + 7 + 32 + 16 + 5;
    case RPC_FEAT: return 7 + 32 + 16 + 5;
    default: return 0;  // (ChangeTarget, ChangeWatch: they named that match's players)
    }
}

static void ghost_free(Ghost *g) {
    if (!g) return;
    free(g->in);
    free(g->ev);
    free(g);
}

static Ghost *ghost_load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    Ghost *g = calloc(1, sizeof *g);
    int cap_ev = 64;
    g->in = malloc(GHOST_MAX_FRAMES);
    g->ev = malloc(sizeof *g->ev * (size_t)cap_ev);
    char line[2048];
    bool courses = false;
    while (g->in && g->ev && fgets(line, sizeof line, f)) {
        if (!strncmp(line, "# courses", 9)) {
            char *s = line + 9;
            for (int i = 0; i < 35; i++) g->courses[i] = (uint8_t)strtol(s, &s, 10);
            courses = true;
            continue;
        }
        unsigned long long ms;
        int rpc;
        char hex[200];
        if (line[0] == '#' || sscanf(line, "%llu %d %199s", &ms, &rpc, hex) != 3) continue;
        uint8_t p[32];
        size_t n = 0;
        for (const char *h = hex; h[0] && h[1] && n < sizeof p; h += 2) {
            unsigned v;
            if (sscanf(h, "%2x", &v) != 1) break;
            p[n++] = (uint8_t)v;
        }
        if (rpc == RPC_INPUT) {
            int count = (int)getb(p, n, 7, 5);
            for (int i = 0; i < count && g->nin < GHOST_MAX_FRAMES; i++) g->in[g->nin++] = (uint8_t)getb(p, n, 12 + 6 * i, 6);
            continue;
        }
        int bits = msg_bits(rpc);
        if (!bits || n * 8 < (size_t)bits) continue;
        if (g->nev == cap_ev) {
            GhostEv *more = realloc(g->ev, sizeof *g->ev * (size_t)(cap_ev *= 2));
            if (!more) break;
            g->ev = more;
        }
        GhostEv *e = &g->ev[g->nev++];
        e->frame = (uint32_t)g->nin + getb(p, n, bits - 5, 5);  // (the frame, in the input chunk sent next)
        e->rpc = (uint8_t)rpc;
        e->n = (uint8_t)n;
        memcpy(e->p, p, n);
    }
    fclose(f);
    if (!courses || !g->in || !g->ev || g->nin < 300) {
        ghost_free(g);
        return NULL;
    }
    return g;
}

// the courses a run was made with (its file's first lines), false: not a run
static bool ghost_courses(const char *path, uint8_t courses[35]) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[400];
    bool ok = false;
    for (int i = 0; i < 3 && !ok && fgets(line, sizeof line, f); i++)
        if (!strncmp(line, "# courses", 9)) {
            char *s = line + 9;
            for (int k = 0; k < 35; k++) courses[k] = (uint8_t)strtol(s, &s, 10);
            ok = true;
        }
    fclose(f);
    return ok;
}

typedef struct { char name[128]; uint8_t first; uint8_t courses[35]; } GhostEntry;

static int list_ghosts(GhostEntry **out) {
    char dir[600];
    ghost_dir(dir, sizeof dir);
    int n = 0, cap = 0;
    *out = NULL;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        const char *name = de->d_name;
        size_t len = strlen(name);
        if (len < 7 || len >= 128 || strcmp(name + len - 6, ".ghost")) continue;
        char path[800];
        snprintf(path, sizeof path, "%s/%s", dir, name);
        uint8_t c[35];
        if (!ghost_courses(path, c)) continue;
        if (n == cap) {
            GhostEntry *more = realloc(*out, sizeof **out * (size_t)(cap = cap ? cap * 2 : 64));
            if (!more) break;
            *out = more;
        }
        snprintf((*out)[n].name, sizeof (*out)[n].name, "%s", name);
        memcpy((*out)[n].courses, c, 35);
        (*out)[n].first = c[0];
        n++;
    }
    closedir(d);
    return n;
}

// Before the match (setup_bots, the lock held, the bots' courses rolled): mostly, the match starts on a course there
// are recorded runs for - one run's first courses are the match's, and the runs made on that first course go to bots
// (each to up to three, the copies a moment later).
static void ghosts_plan(void) {
    for (int i = 0; i < 35; i++) g_run[i] = (GhostRun){0}, g_ghost_bot[i] = false;
    if (!g_ghost_thread_on)  // (the last match's replays are over: their runs can go)
        for (int i = 0; i < g_nghosts; i++) ghost_free(g_ghosts[i]), g_ghosts[i] = NULL;
    else
        for (int i = 0; i < g_nghosts; i++) g_ghosts[i] = NULL;  // (still in use: left alone)
    g_nghosts = 0;
    if (!ghosts_on()) return;
    GhostEntry *all;
    int n = list_ghosts(&all);
    // (how often: more the more courses there are runs of - with one or two, most matches would start on the same
    // course - and a course without runs now and then, for new runs)
    bool seen[32] = {0};
    int courses = 0;
    for (int i = 0; i < n; i++)
        if (all[i].first < 32 && !seen[all[i].first]) seen[all[i].first] = true, courses++;
    int percent = 25 + 10 * courses > 80 ? 80 : 25 + 10 * courses;
    if (getenv("LARECOMP_GHOST_DIR") && getenv("LARECOMP_INPUT")) percent = 100;  // (tests: always)
    if (n == 0 || !chance(percent)) {
        LOG("[ghosts] %d recorded runs of %d courses; this match's bots wait at the start\n", n, courses);
        free(all);
        return;
    }
    int nth = (int)(rnd() % (uint32_t)courses), first = 0;  // (a course with runs, each as likely)
    for (int c = 0; c < 32; c++)
        if (seen[c] && nth-- == 0) { first = c; break; }
    int leads[GHOST_KEEP], nl = 0;
    for (int i = 0; i < n && nl < GHOST_KEEP; i++)
        if (all[i].first == first) leads[nl++] = i;
    const GhostEntry *lead = &all[leads[rnd() % (uint32_t)nl]];
    for (int i = 0; i < 4 && i < 35; i++)
        if (i != g_player_id) g_p[i].level = lead->courses[i];
    int pick[34], np = 0;  // (the runs made on that course, in a random order)
    for (int i = 0; i < n; i++)
        if (all[i].first == first) {
            if (np < 34) pick[np++] = i;
            else if (rnd() % (uint32_t)(np + 1) < 34) pick[rnd() % 34] = i;
        }
    for (int i = np - 1; i > 0; i--) {
        int j = (int)(rnd() % (uint32_t)(i + 1)), t = pick[i];
        pick[i] = pick[j], pick[j] = t;
    }
    int bots[34], nb = 0;
    for (int i = 0; i < 35; i++)
        if (i != g_player_id) bots[nb++] = i;
    for (int i = nb - 1; i > 0; i--) {
        int j = (int)(rnd() % (uint32_t)(i + 1)), t = bots[i];
        bots[i] = bots[j], bots[j] = t;
    }
    char dir[600];
    ghost_dir(dir, sizeof dir);
    int used = 0, copies = np >= 12 ? 1 : np >= 6 ? 2 : 3;
    for (int k = 0; k < np && used < nb; k++) {
        char path[800];
        snprintf(path, sizeof path, "%s/%s", dir, all[pick[k]].name);
        Ghost *g = ghost_load(path);
        if (!g) continue;
        g_ghosts[g_nghosts++] = g;
        for (int c = 0; c < copies && used < nb; c++) {
            int b = bots[used++];
            g_run[b] = (GhostRun){.g = g, .offset = c == 0 ? 0 : rnd_in(c * 20, c * 60), .active = true};
            g_scripted[b] = g_ghost_bot[b] = true;
        }
    }
    LOG("[ghosts] %d recorded runs, %d of %d-%d: %d bots replay them\n", n, np, first / 4 + 1, first % 4 + 1, used);
    free(all);
}

// one input chunk of a bot's run (and the messages in its frames before it), as that bot's
static void ghost_send_chunk(int b, uint64_t now) {
    GhostRun *r = &g_run[b];
    const Ghost *g = r->g;
    int total = r->offset + g->nin, from = r->chunk * 30;
    if (from >= total) {
        r->active = false;
        g_scripted[b] = false;  // (the run is over with the bot still in: it waits there; the match's pace takes it)
        LOG("[ghosts] bot %d's run is over (%d frames); it waits there\n", b, g->nin);
        return;
    }
    int count = total - from < 30 ? total - from : 30;
    bool last = from + count >= total;
    for (int i = 0; i < g->nev; i++) {
        const GhostEv *e = &g->ev[i];
        int at = (int)e->frame + r->offset;
        if (at < from || (at >= from + 30 && !last)) continue;
        uint8_t p[32];
        memcpy(p, e->p, e->n);
        int bits = msg_bits(e->rpc);
        setb(p, 0, 7, (uint64_t)b);
        setb(p, bits - 5, 5, (uint64_t)(at - from < 30 ? at - from : 29));
        if (e->rpc == RPC_ATTACK) {  // (the enemy it stomped goes to its target now)
            if (g_target[b] < 0) continue;
            setb(p, 7, 35, 1ull << g_target[b]);
        }
        if (e->rpc == RPC_POP) {  // (who sent it - a player of that match: here, anyone but the bot itself)
            int from_id = (int)getb(p, e->n, 7, 7);
            if (from_id == b || from_id >= 35) {
                from_id = (b + 1) % 35;
                if (from_id == g_player_id) from_id = (from_id + 1) % 35;
                setb(p, 7, 7, (uint64_t)from_id);
            }
        }
        if (e->rpc == RPC_DEAD) {
            // (only the run as it was: in a copy that started later the game decides - its Mario may die elsewhere
            // or not at all - and ghost_thread knocks it out where it does)
            if (r->offset || r->dead_sent || !g_alive[b]) continue;
            bool credit = !g_player_out && g_hit_ms[b] && now - g_hit_ms[b] < 15000;
            setb(p, 7, 7, credit ? (uint64_t)g_player_id : 127);
            r->dead_sent = true;
            g_alive[b] = false;
            g_left--;
            for (int t = 0; t < 35; t++)
                if (g_target[t] == b) g_next_retarget[t] = now;
            LOG("[ghosts] bot %d is out where its run ended%s (%d bots left)\n", b,
                credit ? ", knocked out by the player" : "", g_left);
        }
        local_relay_send_rpc(g_relay, g_p[b].node, e->rpc, p, e->n);
    }
    Bits w = {0};
    put(&w, (uint64_t)b, 7);
    put(&w, (uint64_t)count, 5);
    for (int f = from; f < from + count; f++) put(&w, f < r->offset ? 0 : g->in[f - r->offset], 6);
    send_to_player(g_p[b].node, RPC_INPUT, &w);
    r->chunk++;
    if (r->dead_sent) r->active = false;  // (the rest after its knockout isn't played)
}

// The replays, from "GO!": each run's chunks go out as their frames pass (the game plays them back half a second
// behind, as anyone's), and a bot whose Mario died in its tile - its run went another way - is out there.
static void *ghost_thread(void *arg) {
    LocalRelay *match = arg;
    uint64_t go = mono_ms();
    pthread_mutex_lock(&g_lock);
    for (int b = 0; b < 35; b++)
        if (g_run[b].active) g_run[b].start = go + (uint64_t)rnd_in(0, 300), g_sim_dead[b] = false;
    pthread_mutex_unlock(&g_lock);
    for (;;) {
        sleep_ms(50);
        uint64_t now = mono_ms();
        pthread_mutex_lock(&g_lock);
        bool any = false;
        if (match && g_relay == match) {
            int keep = g_player_out ? 1 : 0;
            for (int b = 0; b < 35; b++) {
                GhostRun *r = &g_run[b];
                // (a bot that had a run - over or not - and is still in: its Mario may yet die in its tile, e.g.
                // over a pit as its input ran out)
                if (!r->g || r->dead_sent || b == g_player_id || !g_alive[b]) { r->active = false; continue; }
                any = true;
                if (g_sim_dead[b] && g_left > keep) {
                    bool credit = !g_player_out && g_hit_ms[b] && now - g_hit_ms[b] < 15000;
                    r->active = false;
                    r->dead_sent = true;
                    g_scripted[b] = false;
                    knock_out(b, credit ? g_player_id : 127, now);
                    LOG("[ghosts] (bot %d's Mario died in its tile, %d frames into its run)\n", b, r->chunk * 30 - r->offset);
                    continue;
                }
                while (r->active && now >= r->start + (uint64_t)(r->chunk + 1) * 500) ghost_send_chunk(b, now);
            }
        }
        pthread_mutex_unlock(&g_lock);
        if (!any) break;
    }
    g_ghost_thread_on = false;
    return NULL;
}

// Recording the player's run (bots_rpc_from_player): from "GO!" to the end of the match, kept when it played at least
// 10 seconds; the oldest go past GHOST_KEEP.
static void hex_line(char *out, size_t size, const uint8_t *p, size_t n) {
    size_t at = 0;
    out[0] = 0;
    for (size_t i = 0; i < n && at + 3 < size; i++) at += (size_t)snprintf(out + at, size - at, "%02x", p[i]);
}

static void rec_start(void) {  // (the lock held)
    const char *test = getenv("LARECOMP_BOTS_RECORD");  // (test: this file, whatever the match)
    if (g_rec || (!test && !ghosts_on())) return;
    char dir[600];
    ghost_dir(dir, sizeof dir);
    if (test) snprintf(g_rec_path, sizeof g_rec_path, "%s", test);
    else {
        mkdir(dir, 0755);
        time_t t = time(NULL);
        struct tm tm;
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        snprintf(g_rec_path, sizeof g_rec_path, "%s/%04d%02d%02d-%02d%02d%02d.ghost.part", dir, tm.tm_year + 1900,
                 tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
    if (!test) {  // (runs left unfinished by a session that ended mid-match)
        DIR *d = opendir(dir);
        struct dirent *de;
        while (d && (de = readdir(d))) {
            size_t len = strlen(de->d_name);
            if (len > 11 && !strcmp(de->d_name + len - 11, ".ghost.part")) {
                char old[800];
                snprintf(old, sizeof old, "%s/%s", dir, de->d_name);
                remove(old);
            }
        }
        if (d) closedir(d);
    }
    g_rec = fopen(g_rec_path, "w");
    g_rec_tail = 0;
    if (!g_rec) return;
    g_rec_frames = 0;
    fprintf(g_rec, "# bros35 ghost 1: the player's run in a bot match (runtime/net/bots.c)\n# courses");
    for (int i = 0; i < 35; i++) fprintf(g_rec, " %d", g_p[i].level);
    fprintf(g_rec, "\n");
}

static void rec_end(void) {  // (the lock held)
    if (!g_rec) return;
    fclose(g_rec);
    g_rec = NULL;
    if (getenv("LARECOMP_BOTS_RECORD")) return;
    size_t len = strlen(g_rec_path);
    if (len < 6 || strcmp(g_rec_path + len - 5, ".part")) return;
    if (g_rec_frames < 600) {  // (too short to be worth replaying)
        remove(g_rec_path);
        return;
    }
    char done[600];
    snprintf(done, sizeof done, "%.*s", (int)(len - 5), g_rec_path);
    remove(done);
    if (rename(g_rec_path, done) != 0) return;
    LOG("[ghosts] the player's run is kept for the bots (%d frames)\n", g_rec_frames);
    GhostEntry *all;  // (the oldest go: names sort by date)
    int n = list_ghosts(&all);
    if (n > GHOST_KEEP) {
        char dir[600];
        ghost_dir(dir, sizeof dir);
        for (int k = 0; k < n - GHOST_KEEP; k++) {
            int old = -1;
            for (int i = 0; i < n; i++)
                if (all[i].name[0] && (old < 0 || strcmp(all[i].name, all[old].name) < 0)) old = i;
            if (old < 0) break;
            char path[800];
            snprintf(path, sizeof path, "%s/%s", dir, all[old].name);
            remove(path);
            all[old].name[0] = 0;
        }
    }
    free(all);
}


// the handshake, once the player's JoinMatch is in
static void *handshake_thread(void *arg) {
    (void)arg;
    int st = steps();
    int host = g_p[0].node;
    sleep_ms(300);
    if (st & 1) {  // the bots' own JoinMatch
        for (int i = 0; i < 35; i++)
            if (i != g_player_id) join_match(&g_p[i]);
        LOG("[bots] 34 bots sent JoinMatch\n");
    }
    sleep_ms(300);
    if (st & 2) {  // the host accepts the player
        accept_match(host, &g_p[g_player_id]);
        LOG("[bots] the host (player 0) accepted player %d\n", g_player_id);
    }
    if (st & 4) {  // the host announces everyone
        for (int i = 0; i < 35; i++) add_player(host, &g_p[i]);
        LOG("[bots] the host announced 35 players\n");
    }
    sleep_ms(1500);
    if (st & 8) {
        start_match(host);
        LOG("[bots] the host started the match\n");
        pthread_mutex_lock(&g_lock);
        g_await_go = g_relay;  // (the match starts with the player's first InputKey)
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

static void setup_bots(void) {
    // (test: LARECOMP_BOTS_SEED=<n> - the same dice every match: the same courses for the same course asked for)
    const char *seed = getenv("LARECOMP_BOTS_SEED");
    g_rng = seed ? strtoull(seed, NULL, 0) : (uint64_t)plat_now_ns() ^ (uint64_t)time(NULL) << 32;
    g_go_ms = 0;
    memset(g_scripted, 0, sizeof g_scripted);
    for (int i = 0; i < 35; i++) {
        Player *p = &g_p[i];
        if (i == g_player_id) continue;
        memset(p, 0, sizeof *p);
        p->id = i;
        p->node = i < g_player_id ? i + 2 : i + 1;  // (nodes 2 .. 35; the player is node 1)
        p->pid = BOT_PID_BASE + 2 + (uint64_t)i;
        snprintf(p->name, sizeof p->name, "Bot %02d", i + 1);
        p->level = rnd_in(0, 31);
        p->coin_level = 1;
    }
    // (test: LARECOMP_BOTS_COURSE0=<world*4 + stage - 5> - the course bot 0 asks for: the match's first)
    if (getenv("LARECOMP_BOTS_COURSE0") && g_player_id != 0) g_p[0].level = env_int("LARECOMP_BOTS_COURSE0", 0) & 31;
    ghosts_plan();
    {
        char list[35 * 5 + 1] = "";
        for (int i = 0; i < 35; i++)
            snprintf(list + strlen(list), sizeof list - strlen(list), "%s%d-%d", i ? " " : "", g_p[i].level / 4 + 1,
                     g_p[i].level % 4 + 1);
        LOG("[bots] the courses asked for (players 0-34): %s\n", list);
    }
    for (int i = 0; i < 35; i++) g_alive[i] = true, g_target[i] = -1;
    g_left = 34;
    g_player_out = false;
}

void bots_relay_ready(LocalRelay *r) {
    pthread_mutex_lock(&g_lock);
    g_relay = r;
    g_player_id = -1;
    pthread_mutex_unlock(&g_lock);
    g_bot_match = true;
    LOG("[bots] the relay is up: waiting for the game's first message\n");
}

void bots_rpc_from_player(LocalRelay *r, int rpc_id, const int *targets, int nt, const uint8_t *p, size_t n) {
    // (the relay's echo: a message to everyone including its sender comes back to it)
    for (int i = 0; i < nt; i++)
        if (targets[i] == 1025 || targets[i] == PLAYER_NODE) {
            local_relay_send_rpc(r, PLAYER_NODE, rpc_id, p, n);
            break;
        }
    static int counts[256];
    if (rpc_id < 256 && counts[rpc_id]++ < 6) {
        char hex[3 * 40 + 1] = "";
        for (size_t i = 0; i < n && i < 40; i++) snprintf(hex + i * 3, 4, "%02x ", p[i]);
        LOG("[bots] the game sends %s (%d) to %d node(s)%s%d, %zu bytes: %s\n", rpc_name(rpc_id), rpc_id, nt,
            nt ? " first " : "", nt ? targets[0] : -1, n, hex);
    }
    if (rpc_id == RPC_INPUT) {
        pthread_mutex_lock(&g_lock);
        LocalRelay *match = g_await_go == r ? r : NULL;  // (the thread ends with this match: the game leaving its relay)
        if (match) {
            g_await_go = NULL;
            g_go_ms = mono_ms();
            rec_start();
        }
        bool runs = false;
        for (int i = 0; i < 35 && match; i++) runs |= g_run[i].active;
        pthread_mutex_unlock(&g_lock);
        if (match) {
            LOG("[bots] GO: the player's first input is in; the bots start playing\n");
            pthread_t t;
            if (pthread_create(&t, NULL, match_thread, match) == 0) pthread_detach(t);
            if (runs && !g_ghost_thread_on) {
                g_ghost_thread_on = true;
                if (pthread_create(&t, NULL, ghost_thread, match) == 0) pthread_detach(t);
                else g_ghost_thread_on = false;
            }
        }
    }
    pthread_mutex_lock(&g_lock);
    if (g_rec && g_go_ms && rpc_id >= RPC_INPUT && rpc_id <= RPC_WATCH) {
        char hex[1601];
        hex_line(hex, sizeof hex, p, n);
        fprintf(g_rec, "%llu %d %s\n", (unsigned long long)(mono_ms() - g_go_ms), rpc_id, hex);
        fflush(g_rec);
        if (rpc_id == RPC_INPUT && n >= 2) g_rec_frames += (int)getb(p, n, 7, 5);
        // (the player is out: the run ends with the input chunk its Dead happened in)
        if (rpc_id == RPC_DEAD) g_rec_tail = 1;
        else if (rpc_id == RPC_INPUT && g_rec_tail > 0 && --g_rec_tail == 0) rec_end();
    }
    pthread_mutex_unlock(&g_lock);
    if (rpc_id == RPC_ATTACK && n >= 6) {  // the player defeated an enemy: who it goes to
        Rd rd = {p, n, 0};
        get(&rd, 7);
        uint64_t mask = get(&rd, 35);
        uint32_t kind = (uint32_t)get(&rd, 32);
        static int logged;
        if (logged++ < 20) LOG("[bots] the player sends an enemy (kind %u) to %#llx\n", kind, (unsigned long long)mask);
        player_attack(mask);
    }
    if (rpc_id == RPC_POP && n >= 6) {  // an enemy appears in the player's course: one the bots sent
        Rd rd = {p, n, 0};
        get(&rd, 7);
        int from = (int)get(&rd, 7);
        uint32_t kind = (uint32_t)get(&rd, 32);
        static int logged;
        if (logged++ < 40) LOG("[bots] an enemy from %d appears in the player's course (kind %u)\n", from, kind);
    }
    if (rpc_id == RPC_DEAD) {
        pthread_mutex_lock(&g_lock);
        g_player_out = true;
        pthread_mutex_unlock(&g_lock);
        LOG("[bots] the player is out\n");
    }
    if (rpc_id == RPC_JOIN && n >= 52) {
        Rd rd = {p, n, 0};
        Player me = {0};
        me.id = (int)get(&rd, 7);
        me.level = (int)get(&rd, 8);
        me.coins = (uint32_t)get(&rd, 32);
        me.luigi = (int)get(&rd, 1);
        me.pid = get(&rd, 64);
        for (int i = 0; i < 33; i++) me.name[i] = (char)get(&rd, 8);
        me.coin_level = (int)get(&rd, 16);
        me.unk16 = (int)get(&rd, 16);
        me.item = (int)get(&rd, 2);
        me.unk1 = (int)get(&rd, 1);
        me.node = PLAYER_NODE;
        LOG("[bots] the player joins as %d: course %d, %u coins, %s, coin level %d, unknown %d, item %d, unknown %d\n",
            me.id, me.level, me.coins, me.luigi ? "Luigi" : "Mario", me.coin_level, me.unk16, me.item, me.unk1);
        if (me.id < 0 || me.id >= 35) return;
        pthread_mutex_lock(&g_lock);
        bool first = g_player_id < 0;
        g_player_id = me.id;
        g_p[me.id] = me;
        if (first) setup_bots();
        pthread_mutex_unlock(&g_lock);
        if (first) {
            pthread_t t;
            if (pthread_create(&t, NULL, handshake_thread, NULL) == 0) pthread_detach(t);
        }
    }
}

void bots_relay_closed(LocalRelay *r) {
    pthread_mutex_lock(&g_lock);
    if (g_relay == r) g_relay = NULL;
    rec_end();
    bool any = g_relay != NULL;
    pthread_mutex_unlock(&g_lock);
    if (!any) g_bot_match = false;
}
