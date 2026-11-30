// Guest-side hooks for local 35-Player Battle (addresses: Super Mario Bros. 35 Switch v1.0.2 main):
// - rt_remote_waiting: observes each opponent's CRemotePlayer & CMario state in guest memory, detects tile knockouts
//   (MARIO_DEAD), applies parked Dead events, and allows zero-input bots' events to apply cleanly.
// - rt_watch_choose & rt_spectate_frame: prefers moving AI tiles when spectating after a knockout.
// - bots_battle_presence: live survivor/KO counts for Discord Rich Presence.
// - bots_relay_sent: appends RPC_TILE_DEATH frames onto the local loopback WebSocket stream between guest frames.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../rt.h"
#include "match_host.h"

static uint64_t tile_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

#define REMOTE_WAITING      0x4ca60
#define REMOTE_WAITING_WORD 0x3942D008u  // ldrb w8, [x0, #0xb4]
#define REMOTE_VTABLE       0xd8de68
#define REMOTE_APPLY        0x4cc80
#define REMOTE_EVENT_FREE   0x4958d0
#define WATCH_SET           0x8120
#define MARIO_DEAD          0x18

static GuestFn g_remote_waiting;
static _Atomic uint64_t g_match_mgr;
static _Atomic uint64_t g_input_ms[35];
static _Atomic uint64_t g_reported, g_report;

static uint64_t call_game(Cpu *c, uint64_t addr, uint64_t a0, uint64_t a1) {
    Cpu save;
    memcpy(&save, c, sizeof save);
    c->x[0] = a0, c->x[1] = a1;
    guest_call(c, addr);
    uint64_t r = c->x[0];
    memcpy(c, &save, sizeof save);
    return r;
}

static bool parked_dead(Cpu *c, uint64_t self) {
    for (uint64_t q = LD64(self + 0x210), end = LD64(self + 0x218); q && q < end; q += 8) {
        uint64_t ev = LD64(q);
        if (ev < GUEST_LO || ev >= GUEST_HI || LD8(ev) != 9) continue;
        call_game(c, MAIN_BASE + REMOTE_APPLY, self, ev);
        end = LD64(self + 0x218);
        for (uint64_t k = q; k + 8 < end; k += 8) ST64(k, LD64(k + 8));
        ST64(self + 0x218, end - 8);
        call_game(c, MAIN_BASE + REMOTE_EVENT_FREE, ev, 0);
        return true;
    }
    return false;
}

static int player_kos(void) {
    uint64_t mgr = g_match_mgr;
    if (!mgr || mgr < GUEST_LO || mgr >= GUEST_HI) return -1;
    uint64_t me = LD64(mgr + 0x118);
    if (!me || me < GUEST_LO || me >= GUEST_HI) return -1;
    return (int)LD32(me + 0x1e4);
}

static bool is_remote(uint64_t p) {
    return p >= GUEST_LO && p < GUEST_HI && LD64(p) == MAIN_BASE + REMOTE_VTABLE;
}

static _Atomic uint64_t g_battle_ms;
static _Atomic int g_battle_left = -1, g_battle_kos = -1, g_battle_state;

bool bots_battle_presence(int *left, int *kos, bool *watching, bool *over) {
    uint64_t at = atomic_load(&g_battle_ms);
    if (!at || tile_now_ms() - at > 1500) return false;
    int st = atomic_load(&g_battle_state);
    *left = atomic_load(&g_battle_left), *kos = atomic_load(&g_battle_kos), *watching = st == 1, *over = st == 2;
    return true;
}

static void battle_presence(uint64_t mgr) {
    uint64_t players = LD64(mgr + 0x110), me = LD64(mgr + 0x118);
    if (players < GUEST_LO || players >= GUEST_HI) return;
    extern bool game_in_play(void);
    int left = game_in_play() ? 1 : 0;
    for (int i = 0; i < 35; i++) {
        uint64_t p = LD64(players + (uint64_t)i * 8);
        if (is_remote(p) && !LD8(p + 0x158)) left++;
    }
    atomic_store(&g_battle_left, left);
    atomic_store(&g_battle_kos, me >= GUEST_LO && me < GUEST_HI ? (int)LD32(me + 0x1e4) : -1);
    atomic_store(&g_battle_state, LD8(mgr + 0x1c4) ? 2 : LD32(mgr + 0x2a8) == 10 ? 1 : 0);
    atomic_store(&g_battle_ms, tile_now_ms());
}

static void rt_remote_waiting(Cpu *c) {
    uint64_t self = c->x[0];
    g_remote_waiting(c);
    {
        static uint64_t at;
        uint64_t mgr = LD64(self + 0x190), t = tile_now_ms();
        if (t - at >= 100 && mgr >= GUEST_LO && mgr < GUEST_HI) at = t, battle_presence(mgr);
    }
    int id = LD8(self + 0x1f0);
    uint64_t mario = LD64(self + 0x28);
    if (id < 35 && mario >= GUEST_LO && mario < GUEST_HI) {
        uint8_t how = LD8(mario + 0x189) & MARIO_DEAD;
        if (how && !LD8(self + 0x158)) {
            uint64_t bit = 1ull << id;
            if (!(atomic_fetch_or(&g_reported, bit) & bit)) {
                atomic_fetch_or(&g_report, bit);
                LOG("[ai] bot %d's Mario %s in its tile at frame %u\n", id, how & 0x08 ? "died" : "fell",
                    LD32(self + 0x154));
            }
        }
        if (how && !LD8(self + 0x158) && LD8(self + 0xb4)) parked_dead(c, self);
    }
    if (!(c->x[0] & 1)) return;
    if (LD8(self + 0xb4)) return;
    g_match_mgr = LD64(self + 0x190);
    uint64_t now = tile_now_ms();
    static uint64_t kos_at;
    static int kos_was = -1;
    if (now - kos_at >= 500) {
        kos_at = now;
        int kos = player_kos();
        if (kos != kos_was && kos >= 0) LOG("[ai] player KOs: %d\n", kos);
        kos_was = kos;
    }
    if ((int32_t)LD32(self + 0x228) > 0) {
        if (id < 35) g_input_ms[id] = now;
        return;
    }
    if (id < 35 && g_input_ms[id] && now - g_input_ms[id] < 1500) return;
    uint64_t q = LD64(self + 0x210), end = LD64(self + 0x218);
    uint8_t frame = LD8(self + 0x188);
    for (; q && q < end; q += 8) {
        uint64_t ev = LD64(q);
        if (ev && LD8(ev) != 2 && LD8(ev + 3) == frame) {
            c->x[0] = 0;
            return;
        }
    }
}

static _Atomic uint64_t g_moved_ms[35];
static uint32_t g_frame_seen[35];
static uint64_t g_watch_switch_ms;

static int queued_input(uint64_t p) {
    int n = 0;
    for (uint64_t q = LD64(p + 0x210), end = LD64(p + 0x218); q && q < end && n < 64; q += 8) {
        uint64_t ev = LD64(q);
        n += ev >= GUEST_LO && ev < GUEST_HI && LD8(ev) == 2;
    }
    return n;
}

static bool watchable(Cpu *c, uint64_t mgr, int i) {
    uint64_t p = LD64(LD64(mgr + 0x110) + (uint64_t)i * 8);
    if (!p || p < GUEST_LO || p >= GUEST_HI || p == LD64(mgr + 0x118) || !LD8(p + 0x19d)) return false;
    return !(call_game(c, LD64(LD64(p) + 0xe0), p, 0) & 1);
}

static bool moving(int id, uint64_t now) { return id >= 0 && id < 35 && g_moved_ms[id] && now - g_moved_ms[id] < 1500; }

static int pick_moving(Cpu *c, uint64_t mgr, int not_slot, uint64_t now) {
    int cand[35], n = 0;
    for (int i = 0; i < 35; i++) {
        if (i == not_slot) continue;
        uint64_t p = LD64(LD64(mgr + 0x110) + (uint64_t)i * 8);
        if (!is_remote(p)) continue;
        int id = LD8(p + 0x1f0);
        if (moving(id, now) && watchable(c, mgr, i)) cand[n++] = i;
    }
    return n ? cand[rand() % n] : -1;
}

int rt_watch_choose(Cpu *c) {
    if (c->x[30] != MAIN_BASE + 0x7894 && c->x[30] != MAIN_BASE + 0x7aac) return -1;
    uint64_t mgr = c->x[0], now = tile_now_ms();
    return pick_moving(c, mgr, -1, now);
}

void rt_spectate_frame(Cpu *c) {
    uint64_t mgr = c->x[0], players = LD64(mgr + 0x110), now = tile_now_ms();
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
        if (fr && g_moved_ms[id] && now - g_moved_ms[id] > 2500 && !LD8(p + 0x158) && queued_input(p) >= 2) {
            uint64_t bit = 1ull << id;
            if (!(atomic_fetch_or(&g_reported, bit) & bit)) atomic_fetch_or(&g_report, bit);
        }
    }
    static int out_slot = -1, seen_slot = -1;
    static uint64_t out_since;
    if (LD32(mgr + 0x2a8) != 10) { out_slot = seen_slot = -1; return; }
    int slot = (int8_t)LD8(mgr + 0x2ad);
    if (slot < 0 || slot >= 35) return;
    if (slot != seen_slot) { seen_slot = slot, g_watch_switch_ms = now; return; }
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
    int to = pick_moving(c, mgr, slot, now);
    if (to < 0 && stuck) {
        int pick = (int8_t)(uint8_t)call_game(c, MAIN_BASE + 0x7f60, mgr, 0);
        if (pick >= 0 && pick < 35 && pick != slot) to = pick;
    }
    if (to >= 0) call_game(c, MAIN_BASE + WATCH_SET, mgr, (uint64_t)to);
}

void bots_hooks_init(void) {
    static bool hooked;
    if (hooked) return;
    uint64_t a = MAIN_BASE + REMOTE_WAITING;
    g_remote_waiting = dispatch_lookup(a);
    if (!g_remote_waiting || LD32(a) != REMOTE_WAITING_WORD) return;
    hle_override(a, rt_remote_waiting, "remote player: waiting");
    hooked = true;
}

void bots_relay_connecting(void) {
    g_reported = 0, g_report = 0;
    for (int i = 0; i < 35; i++) g_input_ms[i] = 0, g_moved_ms[i] = 0, g_frame_seen[i] = 0;
    g_watch_switch_ms = 0;
}

size_t bots_relay_sent(RelayTap *t, const uint8_t *p, size_t n, uint8_t *out, size_t outn) {
    for (size_t i = 0; i < n;) {
        if (t->http < 4) {
            t->http = p[i++] == "\r\n\r\n"[t->http] ? t->http + 1 : p[i - 1] == '\r' ? 1 : 0;
            continue;
        }
        if (t->left) {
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
            if ((t->hdr[0] & 15) < 8) t->frag = !(t->hdr[0] & 0x80);
        }
    }
    if (t->http < 4 || t->hn || t->left || t->frag) return 0;
    uint64_t due = atomic_exchange(&g_report, 0);
    size_t at = 0;
    for (int id = 0; id < 35 && due; id++) {
        if (!(due >> id & 1)) continue;
        if (at + 19 > outn) {
            atomic_fetch_or(&g_report, due & ~((1ull << id) - 1));
            break;
        }
        due &= ~(1ull << id);
        uint8_t pk[13] = {0x40 | (RPC_TILE_DEATH_ID >> 2), (uint8_t)(RPC_TILE_DEATH_ID << 6), 0, 0};
        uint64_t now = tile_now_ms();
        for (int k = 0; k < 8; k++) pk[4 + k] = (uint8_t)(now >> (56 - 8 * k));
        pk[12] = (uint8_t)(id << 1);
        uint32_t key = (uint32_t)(now * 2654435761u) ^ 0x5A17C3E9u;
        out[at++] = 0x82;
        out[at++] = 0x80 | sizeof pk;
        for (int k = 0; k < 4; k++) out[at++] = (uint8_t)(key >> (8 * k));
        for (size_t k = 0; k < sizeof pk; k++) out[at++] = pk[k] ^ (uint8_t)(key >> (8 * (k & 3)));
    }
    return at;
}
