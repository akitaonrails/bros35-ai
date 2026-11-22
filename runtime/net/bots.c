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
#include "nextendo.h"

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

// the player's KO count, as the game holds it (the match manager's player object +0x1e4: 0x700004bb00), or -1
static int player_kos(void) {
    uint64_t mgr = g_match_mgr;
    if (!mgr || mgr < GUEST_LO || mgr >= GUEST_HI) return -1;
    uint64_t me = LD64(mgr + 0x118);
    if (!me || me < GUEST_LO || me >= GUEST_HI) return -1;
    return (int)LD32(me + 0x1e4);
}

static void rt_remote_waiting(Cpu *c) {
    uint64_t self = c->x[0];
    g_remote_waiting(c);
    if (!server_match()) return;
    int id = LD8(self + 0x1f0);
    uint64_t mario = LD64(self + 0x28);
    if (id < 35 && mario >= GUEST_LO && mario < GUEST_HI) {
        // its Mario died in its tile (Mario +0x189 bit 3, which the game's own knockout sets too) with its Dead not in
        // (+0x158): a bot whose recorded run went another way here - the server knocks it out (its own Dead for a
        // real player follows by itself, and the server takes this only for replaying bots)
        if ((LD8(mario + 0x189) & 0x08) && !LD8(self + 0x158)) {
            uint64_t bit = 1ull << id;
            if (!(atomic_fetch_or(&g_reported, bit) & bit)) {
                atomic_fetch_or(&g_report, bit);
                LOG("[bots] player %d's Mario died in its tile, %u frames in, without its Dead: the server is told\n",
                    id, LD32(self + 0x154));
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

// ---------------------------------------------------------------- the game's own message to the server
void bots_relay_connecting(void) {
    g_reported = 0, g_report = 0;
    for (int i = 0; i < 35; i++) g_input_ms[i] = 0;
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
