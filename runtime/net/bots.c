// The game's side of a match against bots - its own (localnex.h) or a bros35 server's (server/, docs/server.md): what
// only the game can do. The bots are the server's; here, the game's handling of other players is helped along with
// bots that send no input, and a bot replaying a recorded run that dies in its tile - which only the games see - is
// reported to the server. Addresses: main, v1.0.2.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../rt.h"
#include "localnex.h"
#include "online.h"

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

// (a match on bros35's own server or a bros35 server: its bots send no input)
static bool server_match(void) { return custom_server_active() || local_match_active(); }

// ---------------------------------------------------------------- remote players that send no input
// How the game shows another player (main 0x4b5b0, 0x4ca60, 0x4cb70): it plays that player's input back as it
// arrives, one frame per frame after a half-second buffer, and only while input is queued; that player's other
// messages (Dead, Attack, ChangeTarget...) are queued with it and applied as the playback reaches their frame. The
// bots send no input: a Mario pressing nothing walks into the first enemy within seconds, and a player whose playback
// has died stops taking messages. So their tiles wait at the start like a lagging player's.
// Their messages apply anyway: the remote player's "waiting" check (vtable +0x60 of the class at 0x7000d8de68,
// 0x700004ca60 - only that class has it) says a player with no input queued waits, and while it waits its messages
// wait too. In a server's match, a player with no input queued whose next message is due now isn't waiting: that
// frame's step (vt+0x118, 0x700004cb20 -> 0x700004cb70) applies its messages for frame 0 - targets, attacks, its
// knockout - and its Mario stays where it is. A player that had input queued a moment ago (a real player, or a bot
// replaying a run, its next input on the way) waits as usual, so a real player's messages stay with its input.
#define REMOTE_WAITING 0x4ca60
#define REMOTE_WAITING_WORD 0x3942D008u  // (its first instruction: ldrb w8, [x0, #0xb4])
static GuestFn g_remote_waiting;
static _Atomic uint64_t g_match_mgr;     // (the game's match manager, from a remote player: the player's KO count)
static _Atomic uint64_t g_input_ms[35];  // (when each remote player last had input queued; mono_ms)
static _Atomic uint64_t g_reported, g_report;  // (tile deaths: reported this match; still to send - bit i: player i)

static uint64_t call_game(Cpu *c, uint64_t addr, uint64_t a0, uint64_t a1);
// A Mario that died (+0x189, the high byte of its flags u16 at +0x188): bit 3 knocked out (the kill, 0x408a0 - also
// what the game's own knockout does), bit 4 fallen below the screen (0x42050, from 0x38ad8). The game's own checks
// take either as dead (the remote player's waiting check 0x4ca60, its step 0x4cb20).
#define MARIO_DEAD 0x18
// the players still in, as the game counts them (the match manager +0x12c: each Dead applied takes one off, 0x8e00;
// below 2, the match is over and the one left wins), or -1
static int players_left(uint64_t mgr) { return mgr >= GUEST_LO && mgr < GUEST_HI ? (int)LD32(mgr + 0x12c) : -1; }
// A remote player whose Mario died plays its death on for about 2.6 s; then the game parks its course (+0xb4 set:
// waiting for good - nothing queued applies after that, its input or its messages). A real player's own Dead is in
// by then, on its death's frame. A bot replaying a recorded run whose Mario died in its tile gets its Dead from the
// server only once a game has reported the death (the report goes with that game's next message: up to 2 s later
// from a player who is out and watching), so that Dead can land in a parked queue - out on the server, still in
// here, and a player still in can't win. -> true: a Dead waited in the queue and was applied, as the queue's step
// (0x4cb70) applies a message (0x4cc80) and takes it out (freed: 0x4958d0; the rest move up).
#define REMOTE_APPLY 0x4cc80
#define REMOTE_EVENT_FREE 0x4958d0
static bool parked_dead(Cpu *c, uint64_t self) {
    for (uint64_t q = LD64(self + 0x210), end = LD64(self + 0x218); q && q < end; q += 8) {
        uint64_t ev = LD64(q);
        if (ev < GUEST_LO || ev >= GUEST_HI || LD8(ev) != 9) continue;  // (9: Dead)
        call_game(c, MAIN_BASE + REMOTE_APPLY, self, ev);
        end = LD64(self + 0x218);
        for (uint64_t k = q; k + 8 < end; k += 8) ST64(k, LD64(k + 8));
        ST64(self + 0x218, end - 8);
        call_game(c, MAIN_BASE + REMOTE_EVENT_FREE, ev, 0);
        return true;
    }
    return false;
}

// the player's KO count, as the game holds it (the match manager's player object +0x1e4: 0x700004bb00), or -1
static int player_kos(void) {
    uint64_t mgr = g_match_mgr;
    if (!mgr || mgr < GUEST_LO || mgr >= GUEST_HI) return -1;
    uint64_t me = LD64(mgr + 0x118);
    if (!me || me < GUEST_LO || me >= GUEST_HI) return -1;
    return (int)LD32(me + 0x1e4);
}

static void battle_presence(uint64_t mgr);
static void rt_remote_waiting(Cpu *c) {
    uint64_t self = c->x[0];
    g_remote_waiting(c);
    {   // (the Discord status: every 100 ms of a battle - this runs for each other player, each frame)
        static uint64_t at;
        uint64_t mgr = LD64(self + 0x190), t = mono_ms();
        if (t - at >= 100 && mgr >= GUEST_LO && mgr < GUEST_HI) at = t, battle_presence(mgr);
    }
    if (!server_match()) return;
    int id = LD8(self + 0x1f0);
    uint64_t mario = LD64(self + 0x28);
    if (id < 35 && mario >= GUEST_LO && mario < GUEST_HI) {
        // its Mario died in its tile (MARIO_DEAD) with its Dead not in (+0x158): a bot whose recorded run went another
        // way here - the server knocks it out (its own Dead for a real player follows by itself, and the server takes
        // this only for replaying bots)
        uint8_t how = LD8(mario + 0x189) & MARIO_DEAD;
        if (how && !LD8(self + 0x158)) {
            uint64_t bit = 1ull << id;
            if (!(atomic_fetch_or(&g_reported, bit) & bit)) {
                atomic_fetch_or(&g_report, bit);
                LOG("[bots] player %d's Mario %s in its tile, %u frames in, without its Dead: the server is told\n", id,
                    how & 0x08 ? "died" : "fell", LD32(self + 0x154));
            }
        }
        static int log = -1;  // (test: LARECOMP_GHOST_LOG=1 - each remote player's playback, every half second)
        if (log < 0) log = getenv("LARECOMP_GHOST_LOG") != NULL;
        static uint32_t frame_was[35];
        uint32_t fr = LD32(self + 0x154);
        if (log && fr / 30 != frame_was[id] / 30)
            LOG("[ghosts] player %d frame %u: Mario %02x %02x, waiting %d, dead %d\n", id, fr, LD8(mario + 0x188),
                LD8(mario + 0x189), (int)(c->x[0] & 1), LD8(self + 0x158));
        frame_was[id] = fr;
        static uint8_t dead_was[35], ko_was[35];
        uint8_t dd = LD8(self + 0x158), ko = how;
        if (log && (dd != dead_was[id] || ko != ko_was[id]))
            LOG("[ghosts] player %d frame %u: Dead taken %d, Mario knocked out %d\n", id, fr, dd, ko != 0);
        dead_was[id] = dd, ko_was[id] = ko;
        // its Mario dead without its Dead, and its course parked: the Dead, if it came, applies now
        if (ko && !dd && LD8(self + 0xb4) && parked_dead(c, self)) {
            LOG("[bots] player %d's Dead came after its course stopped (%u frames in): applied now (%d players left)\n",
                id, fr, players_left(LD64(self + 0x190)));
            if (log) LOG("[ghosts] player %d frame %u: Dead taken %d, Mario knocked out 1\n", id, fr, LD8(self + 0x158));
            dead_was[id] = LD8(self + 0x158);
        }
    }
    if (!(c->x[0] & 1)) return;
    if (LD8(self + 0xb4)) return;  // (not playing yet)
    g_match_mgr = LD64(self + 0x190);
    uint64_t now = mono_ms();
    static uint64_t kos_at;
    static int kos_was = -1;
    if (now - kos_at >= 500) {
        kos_at = now;
        int kos = player_kos();
        if (kos != kos_was && kos >= 0) LOG("[bots] the player's KOs: %d\n", kos);
        kos_was = kos;
    }
    if ((int32_t)LD32(self + 0x228) > 0) {  // (input queued: its buffer counts down as anyone's)
        if (id < 35) g_input_ms[id] = now;
        return;
    }
    if (id < 35 && g_input_ms[id] && now - g_input_ms[id] < 1500) return;  // (its next input is on the way)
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

// ---------------------------------------------------------------- spectating
// After a knockout the player may watch another player's course big (the match manager: main 0x7760 every frame;
// +0x2a8 its state, 10 while watching; +0x2ad the watched player's slot in the players at +0x110, +0x118 the player's
// own). The game picks whom at random among the players still in (0x7f60) and moves on only when that player is out
// and its playback has caught up. In a server's match most bots send no input, so their courses stand still: watching
// one showed a frozen picture until the server knocked it out. Here (tools/patches.py, both function entries):
// - rt_watch_choose: the pick prefers a player whose course is moving (its playback played a frame in the last
//   1.5 s); none moving: the game's own pick;
// - rt_spectate_frame: every frame, which courses move; a watched course that stood still for 3 s while another
//   moves is left for that one; and a bot replaying a run whose playback stopped though input waits (the tile check
//   sees knockouts and falls; this catches whatever else parks a course) is reported like a tile death.
// The server (server/match.c) also starts a recorded run on a watched bot that has none, when the match has runs.
#define REMOTE_VTABLE 0xd8de68
#define WATCH_SET 0x8120  // (manager, slot): watch that player
static _Atomic uint64_t g_moved_ms[35];  // when each player's playback last played a frame (mono_ms)
static uint32_t g_frame_seen[35];
static uint64_t g_watch_switch_ms;
static bool g_fresh_runs = true;  // (watching a course that hadn't started gets the server to start a run on it)
static uint64_t g_tiles_at;       // (the [bots] line on the other players' courses: every 15 s of a match)

static bool is_remote(uint64_t p) {
    return p >= GUEST_LO && p < GUEST_HI && LD64(p) == MAIN_BASE + REMOTE_VTABLE;
}
static int queued_input(uint64_t p) {  // input chunks waiting in a remote player's queue
    int n = 0;
    for (uint64_t q = LD64(p + 0x210), end = LD64(p + 0x218); q && q < end && n < 64; q += 8) {
        uint64_t ev = LD64(q);
        n += ev >= GUEST_LO && ev < GUEST_HI && LD8(ev) == 2;
    }
    return n;
}
// a game function called from a patch: arguments in, x0 back; every register as it was afterwards (one call may
// lead to another: a knockout applied can have the game pick whom to watch, rt_watch_choose)
static uint64_t call_game(Cpu *c, uint64_t addr, uint64_t a0, uint64_t a1) {
    Cpu save;
    memcpy(&save, c, sizeof save);
    c->x[0] = a0, c->x[1] = a1;
    guest_call(c, addr);
    uint64_t r = c->x[0];
    memcpy(c, &save, sizeof save);
    return r;
}
// whether slot i holds a player still in, other than the player's own (the game's own test: +0x19d, vt+0xe0 "out")
static bool watchable(Cpu *c, uint64_t mgr, int i) {
    uint64_t p = LD64(LD64(mgr + 0x110) + (uint64_t)i * 8);
    if (!p || p < GUEST_LO || p >= GUEST_HI || p == LD64(mgr + 0x118) || !LD8(p + 0x19d)) return false;
    return !(call_game(c, LD64(LD64(p) + 0xe0), p, 0) & 1);
}
static bool moving(int id, uint64_t now) { return id >= 0 && id < 35 && g_moved_ms[id] && now - g_moved_ms[id] < 1500; }

// a player still in whose course is moving (fresh: one whose course hasn't started - a bot the server can start a
// recorded run on), picked at random (-1: none)
static int pick_moving(Cpu *c, uint64_t mgr, int not_slot, uint64_t now, bool fresh) {
    int cand[35], n = 0;
    for (int i = 0; i < 35; i++) {
        if (i == not_slot) continue;
        uint64_t p = LD64(LD64(mgr + 0x110) + (uint64_t)i * 8);
        if (!is_remote(p)) continue;
        int id = LD8(p + 0x1f0);
        bool ok = fresh ? id < 35 && LD32(p + 0x154) < 90 && !moving(id, now) : moving(id, now);  // (idle: a few frames)
        if (ok && watchable(c, mgr, i)) cand[n++] = i;
    }
    return n ? cand[rand() % n] : -1;
}

int rt_watch_choose(Cpu *c) {  // (tools/patches.py: 0x7f60's entry; >= 0: its answer, -1: the game's own pick)
    // (only for spectating - its calls from 0x7760; the game picks at random elsewhere too, e.g. a Random target)
    if (!server_match() || (c->x[30] != MAIN_BASE + 0x7894 && c->x[30] != MAIN_BASE + 0x7aac)) return -1;
    uint64_t mgr = c->x[0], now = mono_ms();
    int i = pick_moving(c, mgr, -1, now, false);
    const char *why = "whose course is moving";
    if (i < 0) i = pick_moving(c, mgr, -1, now, true), why = "whose course hasn't started (the server may start a run)";
    if (i >= 0) LOG("[spectate] watching player %d, %s\n", LD8(LD64(LD64(mgr + 0x110) + (uint64_t)i * 8) + 0x1f0), why);
    else LOG("[spectate] no course is moving: the game picks whom to watch\n");
    return i;
}

// A battle as the Discord status tells it (runtime/discord.c; from rt_remote_waiting - each other player's course,
// each frame: 0x7760, the spectating step, didn't run in a bot match's play): seen just now, the players still in (the other
// players whose knockout has played back, +0x158, aren't; the player is while its course takes input), the player's
// KOs (its +0x1e4), watching another player (+0x2a8 state 10), the match over (+0x1c4)
static _Atomic uint64_t g_battle_ms;
static _Atomic int g_battle_left = -1, g_battle_kos = -1, g_battle_state;  // (state: 1 watching, 2 over)
bool bots_battle_presence(int *left, int *kos, bool *watching, bool *over) {
    uint64_t at = atomic_load(&g_battle_ms);
    if (!at || mono_ms() - at > 1500) return false;
    int st = atomic_load(&g_battle_state);
    *left = atomic_load(&g_battle_left), *kos = atomic_load(&g_battle_kos), *watching = st == 1, *over = st == 2;
    return true;
}
static void battle_presence(uint64_t mgr) {
    uint64_t players = LD64(mgr + 0x110), me = LD64(mgr + 0x118);
    if (players < GUEST_LO || players >= GUEST_HI) return;
    extern bool game_in_play(void);  // (runtime/hle/game.c)
    int left = game_in_play() ? 1 : 0;
    for (int i = 0; i < 35; i++) {
        uint64_t p = LD64(players + (uint64_t)i * 8);
        if (is_remote(p) && !LD8(p + 0x158)) left++;
    }
    atomic_store(&g_battle_left, left);
    atomic_store(&g_battle_kos, me >= GUEST_LO && me < GUEST_HI ? (int)LD32(me + 0x1e4) : -1);
    atomic_store(&g_battle_state, LD8(mgr + 0x1c4) ? 2 : LD32(mgr + 0x2a8) == 10 ? 1 : 0);
    atomic_store(&g_battle_ms, mono_ms());
}

void rt_spectate_frame(Cpu *c) {  // (tools/patches.py: 0x7760's entry, every frame of a match)
    if (!server_match()) return;
    uint64_t mgr = c->x[0], players = LD64(mgr + 0x110), now = mono_ms();
    if (!players || players < GUEST_LO || players >= GUEST_HI) return;
    for (int i = 0; i < 35; i++) {
        uint64_t p = LD64(players + (uint64_t)i * 8);
        if (!is_remote(p)) continue;
        int id = LD8(p + 0x1f0);
        if (id >= 35) continue;
        uint32_t fr = LD32(p + 0x154);
        if (fr != g_frame_seen[id]) {
            if (fr > g_frame_seen[id]) g_moved_ms[id] = now;
            g_frame_seen[id] = fr;
        }
        // a replay that stopped with input waiting: reported once (the server takes it only for a bot on a run)
        if (fr && g_moved_ms[id] && now - g_moved_ms[id] > 2500 && !LD8(p + 0x158) && queued_input(p) >= 2) {
            uint64_t bit = 1ull << id;
            if (!(atomic_fetch_or(&g_reported, bit) & bit)) {
                atomic_fetch_or(&g_report, bit);
                LOG("[bots] player %d's playback stopped at frame %u with input waiting: the server is told\n",
                    id, fr);
            }
        }
    }
    // 10 s into a match, then every 15 s: how many of the other players' courses move, stand still (a bot without a run: its tile waits at
    // the start), or are out - what a report of bots not showing in their tiles needs
    if (!g_tiles_at) g_tiles_at = now - 5000;
    else if (now - g_tiles_at >= 15000) {
        g_tiles_at = now;
        int mov = 0, still = 0, out = 0;
        for (int i = 0; i < 35; i++) {
            uint64_t p = LD64(players + (uint64_t)i * 8);
            if (!is_remote(p)) continue;
            int id = LD8(p + 0x1f0);
            if (LD8(p + 0x158)) out++;
            else if (moving(id, now)) mov++;
            else still++;
        }
        extern bool game_in_play(void);  // (runtime/hle/game.c)
        LOG("[bots] the other players' courses: %d moving, %d standing still, %d out; the player is %s; %d players "
            "left\n", mov, still, out, game_in_play() ? "playing" : LD32(mgr + 0x2a8) == 10 ? "watching" :
            "out or between courses", players_left(mgr));
    }
    // Watching (state 10): the watched player out for 1.5 s (the game moves on only once its playback has nothing
    // queued - a run's last input chunk can stay behind its knockout for good), or its course standing still for 3 s
    // while another moves or one hasn't started: watch another (moving, else not started, else the game's own pick).
    static int out_slot = -1, seen_slot = -1;
    static uint64_t out_since;
    if (LD32(mgr + 0x2a8) != 10) { out_slot = seen_slot = -1; return; }
    int slot = (int8_t)LD8(mgr + 0x2ad);
    if (slot < 0 || slot >= 35) return;
    if (slot != seen_slot) {  // (a player just picked: 5 s to get going - the game names it to the server every 2 s
                              // or so, and a run the server starts then plays after its first half second)
        seen_slot = slot, g_watch_switch_ms = now;
        return;
    }
    uint64_t w = LD64(players + (uint64_t)slot * 8);
    if (!is_remote(w)) return;
    int id = LD8(w + 0x1f0);
    if (id >= 35) return;
    bool out = LD8(w + 0x158);
    if (!out) out_slot = -1;
    else if (out_slot != slot) out_slot = slot, out_since = now;
    bool stuck = out && now - out_since >= 1500;
    bool still = !out && !(g_moved_ms[id] && now - g_moved_ms[id] < 3000);
    if ((!stuck && !still) || now - g_watch_switch_ms < (stuck ? 1500 : 5000)) return;
    g_watch_switch_ms = now;
    // (a course that hadn't started still hasn't after its 5 s: the server has no runs to start this match - no more
    // hopping between courses that stand still)
    if (still && LD32(w + 0x154) < 90 && g_fresh_runs) {
        g_fresh_runs = false;
        LOG("[spectate] no recorded runs start on watched bots this match\n");
    }
    int to = pick_moving(c, mgr, slot, now, false);
    if (to < 0 && (stuck || g_fresh_runs)) to = pick_moving(c, mgr, slot, now, true);
    if (to < 0 && stuck) {
        int pick = (int8_t)(uint8_t)call_game(c, MAIN_BASE + 0x7f60, mgr, 0);  // (the game's own: a player still in)
        if (pick >= 0 && pick < 35 && pick != slot) to = pick;
    }
    if (to < 0) return;
    LOG("[spectate] player %d%s: watching player %d instead\n", id, stuck ? " is out" : "'s course stands still",
        LD8(LD64(players + (uint64_t)to * 8) + 0x1f0));
    call_game(c, MAIN_BASE + WATCH_SET, mgr, (uint64_t)to);
}

// (debug) LARECOMP_SEND_TRACE=1: every match event the game sends (main 0x86b0, vt+0x20), its type and who called
static GuestFn g_send_event;
static void rt_send_event_trace(Cpu *c) {
    uint64_t ev = c->x[1];
    LOG("[trace] send event type %u bytes %02x %02x %02x %02x %02x from lr %llx\n", LD8(ev), LD8(ev), LD8(ev + 1),
        LD8(ev + 2), LD8(ev + 3), LD8(ev + 4), (unsigned long long)c->x[30]);
    g_send_event(c);
}

void bots_hooks_init(void) {  // (runtime/hle/game.c game_hooks_init: each boot, after dispatch_init)
    static bool hooked;
    if (hooked) return;
    if (getenv("LARECOMP_SEND_TRACE")) {
        g_send_event = dispatch_lookup(MAIN_BASE + 0x86b0);
        if (g_send_event) hle_override(MAIN_BASE + 0x86b0, rt_send_event_trace, "send event (trace)");
    }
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

// ---------------------------------------------------------------- the game's own message to the server
void bots_relay_connecting(void) {
    g_reported = 0, g_report = 0;
    for (int i = 0; i < 35; i++) g_input_ms[i] = 0, g_moved_ms[i] = 0, g_frame_seen[i] = 0;
    g_watch_switch_ms = 0, g_fresh_runs = true, g_tiles_at = 0;
}

// The game's relay connection is WebSocket frames, plain on a bros35 server (its own or one online): after the
// game's bytes, between two of its frames, the tile deaths still to report go in frames of their own - eagle to node
// 0 (the server), payload RPC_TILE_DEATH (server/match.h): the server's clock (any), the player id.
size_t bots_relay_sent(RelayTap *t, const uint8_t *p, size_t n, uint8_t *out, size_t outn) {
    for (size_t i = 0; i < n;) {
        if (t->http < 4) {  // (first the WebSocket upgrade request, up to its blank line)
            t->http = p[i++] == "\r\n\r\n"[t->http] ? t->http + 1 : p[i - 1] == '\r' ? 1 : 0;
            continue;
        }
        if (t->left) {  // (inside a frame's payload)
            uint64_t k = n - i < t->left ? n - i : t->left;
            t->left -= k, i += (size_t)k;
            continue;
        }
        t->hdr[t->hn++] = p[i++];
        if (t->hn == 2) {
            int l7 = t->hdr[1] & 127;
            t->need = 2 + (l7 == 126 ? 2 : l7 == 127 ? 8 : 0) + (t->hdr[1] & 0x80 ? 4 : 0);
        }
        if (t->hn >= 2 && t->hn == t->need) {
            int l7 = t->hdr[1] & 127;
            uint64_t len = (uint64_t)l7;
            if (l7 == 126) len = (uint64_t)t->hdr[2] << 8 | t->hdr[3];
            if (l7 == 127) {
                len = 0;
                for (int k = 0; k < 8; k++) len = len << 8 | t->hdr[2 + k];
            }
            t->left = len, t->hn = 0;
            if ((t->hdr[0] & 15) < 8) t->frag = !(t->hdr[0] & 0x80);  // (a data frame without FIN: more to come)
        }
    }
    if (t->http < 4 || t->hn || t->left || t->frag) return 0;  // (mid-frame or mid-message: next time)
    uint64_t due = atomic_exchange(&g_report, 0);
    size_t at = 0;
    for (int id = 0; id < 35 && due; id++) {
        if (!(due >> id & 1)) continue;
        if (at + 19 > outn) {  // (no room: the rest next time)
            atomic_fetch_or(&g_report, due & ~((1ull << id) - 1));
            break;
        }
        due &= ~(1ull << id);
        // eagle: relay type 1 (one node), payload, source node (the server takes the connection's), node 0; then
        // the clock and the player id
        uint8_t pk[13] = {0x40 | (RPC_TILE_DEATH_ID >> 2), (uint8_t)(RPC_TILE_DEATH_ID << 6), 0, 0};
        uint64_t now = mono_ms();
        for (int k = 0; k < 8; k++) pk[4 + k] = (uint8_t)(now >> (56 - 8 * k));
        pk[12] = (uint8_t)(id << 1);
        uint32_t key = (uint32_t)(now * 2654435761u) ^ 0x5A17C3E9u;  // (a client's frames are masked)
        out[at++] = 0x82;
        out[at++] = 0x80 | sizeof pk;
        for (int k = 0; k < 4; k++) out[at++] = (uint8_t)(key >> (8 * k));
        for (size_t k = 0; k < sizeof pk; k++) out[at++] = pk[k] ^ (uint8_t)(key >> (8 * (k & 3)));
    }
    return at;
}
