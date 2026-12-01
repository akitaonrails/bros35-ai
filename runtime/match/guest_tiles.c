// Guest-side hooks for local 35-Player Battle (addresses: Super Mario Bros. 35 Switch v1.0.2 main):
// - rt_remote_waiting: observes each opponent's CRemotePlayer & CMario state in guest memory, detects tile knockouts
//   (MARIO_DEAD), applies parked Dead events, and allows zero-input bots' events to apply cleanly.
// - rt_watch_choose & rt_spectate_frame: prefers moving AI tiles when spectating after a knockout.
// - bots_battle_presence: live survivor/KO counts for Discord Rich Presence.
// - bots_relay_sent: appends RPC_TILE_DEATH frames onto the local loopback WebSocket stream between guest frames.
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../ai/ai_sim.h"
#include "../hle.h"
#include "../rt.h"
#include "match_host.h"

extern void local_match_cancel_all(void);

static uint64_t tile_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

#define REMOTE_WAITING_WORD 0x3942D008u  // ldrb w8, [x0, #0xb4]
#define WATCH_SET           0x8120
#define MARIO_DEAD          0x18

typedef struct {
    uint32_t waiting;
    uint32_t apply;
    uint32_t event_free;
    uint32_t vtable;
} TileAddrs;

static const TileAddrs k_addrs_102 = {0x4ca60, 0x4cc80, 0x4958d0, 0xd8de68};
static const TileAddrs k_addrs_100 = {0x4c590, 0x4c7b0, 0x494980, 0xd8cde8};
static const TileAddrs *g_ta = &k_addrs_102;

static GuestFn g_remote_waiting;
static GuestFn g_lobby_update;
static uint64_t g_net_mgr_got;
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
        call_game(c, MAIN_BASE + g_ta->apply, self, ev);
        end = LD64(self + 0x218);
        for (uint64_t k = q; k + 8 < end; k += 8) ST64(k, LD64(k + 8));
        ST64(self + 0x218, end - 8);
        call_game(c, MAIN_BASE + g_ta->event_free, ev, 0);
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
    return p >= GUEST_LO && p < GUEST_HI && LD64(p) == MAIN_BASE + g_ta->vtable;
}

static inline bool guest_ok(uint64_t p, uint64_t align_mask) {
    return p >= GUEST_LO && p < GUEST_HI && (p & align_mask) == 0;
}

static inline float ld_f32(uint64_t addr) {
    uint32_t bits = LD32(addr);
    float v;
    memcpy(&v, &bits, sizeof v);
    return isfinite(v) ? v : 0.0f;
}

typedef struct {
    _Atomic uint32_t seq;
    uint64_t updated_ms;
    int32_t queued_packets;
    AiGuestSyncState state;
} GuestBotSlotSnap;

static GuestBotSlotSnap g_guest_snaps[35];
static uint64_t g_prev_grid[35];
static float g_prev_x[35], g_prev_y[35];
static uint32_t g_prev_fr[35];
static float g_cached_ground[35][AI_SIM_MAP_COLS];
static float g_cached_obst[35][AI_SIM_MAP_COLS];
static float g_cached_ceil[35][AI_SIM_MAP_COLS];
static float g_cached_goal_x[35];

typedef struct {
    uint64_t ptr;
    float x, y;
    uint32_t fr;
} GuestEntTrack;

static GuestEntTrack g_ent_hist[35][12];

static uint8_t guest_entity_kind(uint64_t ent, uint8_t fallback) {
    uint64_t vt = LD64(ent);
    if (vt < MAIN_BASE || vt >= MAIN_BASE + 0x1500000ull || (vt & 7)) return fallback;
    uint64_t fn = LD64(vt + 0x40);
    if (fn < MAIN_BASE || fn >= MAIN_BASE + 0xa80000ull || (fn & 3)) return fallback;
    uint32_t w0 = LD32(fn), w1 = LD32(fn + 4);
    if (w1 == 0xd65f03c0u && (w0 & 0xffe0001fu) == 0x52800000u) {
        uint32_t eid = (w0 >> 5) & 0xffffu;
        if (eid >= 1 && eid <= 30) return (uint8_t)eid;
    }
    return fallback;
}

static inline bool tile_is_solid(uint8_t b0, uint8_t b1) {
    if (b0 == 0x02u) return false;                    // Floating / ground coins (02/0c) are collectible, not solid
    if (b0 == 0x00u && b1 != 0x08u) return false;     // Hidden 1-UP / coin blocks (00/70) are air from the side/top
    return (b1 & 0x08u) != 0 || b1 == 0x04u;          // Ground, pipes, stone, ?-blocks, treetops (&0x08), bricks (==0x04)
}

static inline bool cell_solid(uint64_t tiles, uint32_t gw, uint32_t gh, uint32_t c, uint32_t ty) {
    if (ty >= gh) return false;
    uint64_t off = (uint64_t)(ty * gw + c) * 2u;
    return tile_is_solid(LD8(tiles + off), LD8(tiles + off + 1u));
}

static void extract_world_columns(int id, uint64_t grid) {
    uint32_t gh = LD32(grid + 0x00);
    uint32_t gw = LD32(grid + 0x04);
    uint64_t tiles = LD64(grid + 0x08);
    if (gh < 8 || gh > 32 || gw < 16 || gw > 1024 || !guest_ok(tiles, 1)) return;

    int cols = (int)gw < AI_SIM_MAP_COLS ? (int)gw : AI_SIM_MAP_COLS;
    for (int c = 0; c < AI_SIM_MAP_COLS; c++) {
        g_cached_ground[id][c] = 192.0f;
        g_cached_obst[id][c] = 0.0f;
        g_cached_ceil[id][c] = 0.0f;
    }

    float prev_surf_y = 192.0f;
    for (int c = 0; c < cols; c++) {
        uint32_t uc = (uint32_t)c;
        bool base0 = cell_solid(tiles, gw, gh, uc, 0);
        bool base1 = cell_solid(tiles, gw, gh, uc, 1);
        if (base0 || base1) {
            int top_ty = base1 ? 1 : 0;
            int h_above = 0;
            for (uint32_t ty = (uint32_t)(top_ty + 1); ty < gh && ty <= 8; ty++) {
                if (!cell_solid(tiles, gw, gh, uc, ty)) break;
                h_above++;
            }
            g_cached_ground[id][c] = (top_ty == 1) ? 192.0f : 208.0f;
            float obst_h = (float)(h_above * 16);
            g_cached_obst[id][c] = obst_h;
            prev_surf_y = g_cached_ground[id][c] - obst_h;

            // Detect overhead ?-blocks, brick rows, and low ceilings so ai_planner models head-bonk trajectories
            for (uint32_t ty = (uint32_t)(top_ty + h_above + 2); ty < gh && ty <= 8; ty++) {
                if (cell_solid(tiles, gw, gh, uc, ty)) {
                    g_cached_ceil[id][c] = 224.0f - (float)(ty * 16);
                    break;
                }
            }
        } else {
            // Open bottom (pit or lava): accept elevated treetop / bridge / stone islands only when they have >= 2 tiles
            // of headroom directly above (rejecting castle/underground ceilings) and are reachable from prev_surf_y
            // (rejecting high brick/?-block rows floating high over ground pits such as 1-1 col 86..87).
            int bridge_ty = -1;
            for (uint32_t ty = 1; ty < gh && ty <= 10; ty++) {
                if (!cell_solid(tiles, gw, gh, uc, ty)) continue;
                if (cell_solid(tiles, gw, gh, uc, ty + 1) || cell_solid(tiles, gw, gh, uc, ty + 2)) continue;
                float cand_y = 224.0f - (float)((ty + 1) * 16);
                if (prev_surf_y - cand_y <= 68.0f) {
                    bridge_ty = (int)ty;
                    break;
                }
            }
            if (bridge_ty >= 1) {
                g_cached_ground[id][c] = 224.0f - (float)((bridge_ty + 1) * 16);
                g_cached_obst[id][c] = 0.0f;
                prev_surf_y = g_cached_ground[id][c];
            } else {
                g_cached_ground[id][c] = 320.0f;  // Open pit / lava
                g_cached_obst[id][c] = 0.0f;
            }
        }
    }
    g_cached_goal_x[id] = (float)((cols > 10 ? cols - 8 : cols) * 16);
    g_prev_grid[id] = grid;
}

static void capture_guest_bot(uint64_t self, int id, uint64_t now) {
    if (id < 0 || id >= 35) return;
    uint64_t mario = LD64(self + 0x28);
    uint64_t world = LD64(self + 0x20);
    if (!guest_ok(mario, 7) || !guest_ok(world, 7)) return;

    uint32_t fr = LD32(self + 0x154);
    GuestBotSlotSnap *slot = &g_guest_snaps[id];
    if (fr == g_prev_fr[id] && now - slot->updated_ms < 45) return;

    uint64_t grid = LD64(world + 0x08);
    if (guest_ok(grid, 7) && grid != g_prev_grid[id]) {
        extract_world_columns(id, grid);
    }

    // [mario + 0x30] / [mario + 0x34] are Mario's world coordinates (1 NES px = 4.0 units; standing on 2-tile base
    // ground gives raw_y = 156.0 -> 39.0 px, so 231.0 - raw_y * 0.25 == 192.0 == BASE_GROUND_Y).
    float raw_x = ld_f32(mario + 0x30);
    float raw_y = ld_f32(mario + 0x34);
    float mx = raw_x * 0.25f;
    float my = 231.0f - raw_y * 0.25f;

    float vx = 0.0f, vy = 0.0f;
    if (g_prev_fr[id] > 0 && fr > g_prev_fr[id] && fr - g_prev_fr[id] <= 30) {
        float inv_dt = 1.0f / (float)(fr - g_prev_fr[id]);
        vx = (mx - g_prev_x[id]) * inv_dt;
        vy = (my - g_prev_y[id]) * inv_dt;
        if (vx < -4.5f) vx = -4.5f;
        if (vx > 4.5f) vx = 4.5f;
        if (vy < -8.0f) vy = -8.0f;
        if (vy > 8.0f) vy = 8.0f;
    }
    g_prev_x[id] = mx;
    g_prev_y[id] = my;
    g_prev_fr[id] = fr;

    uint8_t mflags_hi = LD8(mario + 0x189);
    int32_t msize = (int32_t)LD32(mario + 0x18c);
    int powerup = (mflags_hi & 0x04) ? AI_POWER_STAR
                : (mflags_hi & 0x01) ? AI_POWER_FIRE
                : (msize == 1)       ? AI_POWER_SUPER
                                     : AI_POWER_SMALL;
    bool dead = LD8(self + 0x158) || ((mflags_hi & MARIO_DEAD) != 0);

    int mcol = (int)(mx / 16.0f);
    if (mcol < 0) mcol = 0;
    if (mcol >= AI_SIM_MAP_COLS) mcol = AI_SIM_MAP_COLS - 1;
    float surf_y = (g_cached_ground[id][mcol] > 240.0f)
                 ? 320.0f
                 : (g_cached_ground[id][mcol] - g_cached_obst[id][mcol]);
    bool on_ground = LD8(mario + 0x210) != 0 ||
                     (surf_y < 240.0f && fabsf(my - surf_y) <= 3.5f && vy >= -0.45f && vy <= 0.65f);
    if (on_ground && surf_y < 240.0f && fabsf(my - surf_y) <= 3.5f) {
        my = surf_y;
    }

    AiGuestEnemy ents[AI_SIM_MAX_ENEMIES];
    GuestEntTrack next_hist[12] = {0};
    int nhist = 0;
    int nents = 0;
    static const uint32_t k_lists[3] = {0x58, 0x68, 0x78};
    static const uint8_t k_fallbacks[3] = {AI_ENEMY_GOOMBA, AI_ENEMY_HAMMER_PROJ, AI_ENEMY_PIRANHA};
    for (int li = 0; li < 3 && nents < AI_SIM_MAX_ENEMIES; li++) {
        uint64_t node = LD64(self + k_lists[li]);
        for (int guard = 0; guard < 32 && guest_ok(node, 7) && nents < AI_SIM_MAX_ENEMIES; guard++) {
            uint64_t ent = LD64(node + 0x18);
            node = LD64(node + 0x08);
            if (!guest_ok(ent, 7) || ent == mario || LD8(ent + 9) != 0) continue;
            uint64_t col = LD64(ent + 0x38);
            if (guest_ok(col, 7) && LD8(col + 8) == 0) continue;  // collider disabled (squished Goomba / retracted Piranha)

            float ex = ld_f32(ent + 0x30) * 0.25f;
            float ey = 231.0f - ld_f32(ent + 0x34) * 0.25f - 8.0f;
            if (ex < mx - 96.0f || ex > mx + 240.0f) continue;

            uint8_t kind = (li == 1) ? AI_ENEMY_HAMMER_PROJ : guest_entity_kind(ent, k_fallbacks[li]);
            float evx = (kind == AI_ENEMY_PIRANHA || kind == AI_ENEMY_PODOBOO) ? 0.0f
                      : (kind == AI_ENEMY_BULLET_BILL) ? -2.2f : -0.75f;
            float evy = 0.0f;

            // Measure exact real-time velocity (vx, vy) from entity heap pointer across consecutive frames
            for (int h = 0; h < 12; h++) {
                if (g_ent_hist[id][h].ptr == ent && fr > g_ent_hist[id][h].fr && fr - g_ent_hist[id][h].fr <= 24) {
                    float inv_ef = 1.0f / (float)(fr - g_ent_hist[id][h].fr);
                    float dx_f = (ex - g_ent_hist[id][h].x) * inv_ef;
                    float dy_f = (ey - g_ent_hist[id][h].y) * inv_ef;
                    if (fabsf(dx_f) <= 5.0f) evx = dx_f;
                    if (fabsf(dy_f) <= 6.0f) evy = dy_f;
                    break;
                }
            }
            if (nhist < 12) {
                next_hist[nhist++] = (GuestEntTrack){.ptr = ent, .x = ex, .y = ey, .fr = fr};
            }

            // Treat fast-sliding Koopa/Buzzy shells (|vx| > 1.9 px/f) as lethal hazards to jump cleanly over
            if ((kind == AI_ENEMY_KOOPA_G || kind == AI_ENEMY_KOOPA_R || kind == AI_ENEMY_BUZZY) && fabsf(evx) > 1.9f) {
                kind = AI_ENEMY_SPINY;
            }

            ents[nents].kind = kind;
            ents[nents].x = ex + evx * 2.5f;
            ents[nents].y = ey + evy * 2.0f;
            ents[nents].vx = evx;
            ents[nents].vy = evy;
            nents++;
        }
    }
    memcpy(g_ent_hist[id], next_hist, sizeof next_hist);

    uint32_t s0 = atomic_load_explicit(&slot->seq, memory_order_relaxed);
    atomic_store_explicit(&slot->seq, s0 + 1u, memory_order_release);
    slot->updated_ms = now;
    slot->queued_packets = (int32_t)LD32(self + 0x228);
    slot->state.valid = g_prev_grid[id] != 0;
    slot->state.dead = dead;
    slot->state.grid_id = g_prev_grid[id];
    slot->state.map_cols = AI_SIM_MAP_COLS;
    slot->state.goal_x = g_cached_goal_x[id];
    memcpy(slot->state.ground_y, g_cached_ground[id], sizeof slot->state.ground_y);
    memcpy(slot->state.obstacle_h, g_cached_obst[id], sizeof slot->state.obstacle_h);
    memcpy(slot->state.ceil_y, g_cached_ceil[id], sizeof slot->state.ceil_y);
    slot->state.x = mx;
    slot->state.y = my;
    slot->state.vx = vx;
    slot->state.vy = vy;
    slot->state.on_ground = on_ground;
    slot->state.powerup = powerup;
    slot->state.num_enemies = nents;
    if (nents > 0) memcpy(slot->state.enemies, ents, (size_t)nents * sizeof(AiGuestEnemy));
    atomic_store_explicit(&slot->seq, s0 + 2u, memory_order_release);
}

bool bots_guest_read(int id, AiGuestSyncState *out, int32_t *out_queued_packets, uint64_t now_ms) {
    if (id < 0 || id >= 35 || !out) return false;
    GuestBotSlotSnap *slot = &g_guest_snaps[id];
    for (int tries = 0; tries < 4; tries++) {
        uint32_t s1 = atomic_load_explicit(&slot->seq, memory_order_acquire);
        if (s1 & 1u) continue;
        uint64_t upd = slot->updated_ms;
        int32_t qp = slot->queued_packets;
        *out = slot->state;
        uint32_t s2 = atomic_load_explicit(&slot->seq, memory_order_acquire);
        if (s1 == s2) {
            if (!out->valid || !upd || (now_ms > upd && now_ms - upd > 1500)) return false;
            if (out_queued_packets) *out_queued_packets = qp;
            return true;
        }
    }
    return false;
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
    // Eliminate the 30-frame online jitter countdown and prevent 2x catch-up frame skipping on local AI opponents
    if (is_remote(self) && (int32_t)LD32(self + 0x228) > 0) {
        if ((int32_t)LD32(self + 0x234) > 0) ST32(self + 0x234, 0);
        if ((int32_t)LD32(self + 0x22c) > 0) ST32(self + 0x22c, 0);
    }
    g_remote_waiting(c);
    uint64_t now = tile_now_ms();
    {
        static uint64_t at;
        uint64_t mgr = LD64(self + 0x190);
        if (now - at >= 100 && mgr >= GUEST_LO && mgr < GUEST_HI) at = now, battle_presence(mgr);
    }
    int id = LD8(self + 0x1f0);
    uint64_t mario = LD64(self + 0x28);
    if (id < 35 && mario >= GUEST_LO && mario < GUEST_HI) {
        capture_guest_bot(self, id, now);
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
    uint8_t frame = LD8(self + 0x188);
    if (frame != 0 && id < 35 && g_input_ms[id] && now - g_input_ms[id] < 1500) return;
    uint64_t q = LD64(self + 0x210), end = LD64(self + 0x218);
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

// CLobbyScene::Update (vtable virtual call -> rt_dispatch): once all 35 local participants have joined the NEX lobby,
// CNetNexSession::CheckReadyToCloseLobby starts stopwatch [session + 0x318] and waits [session + 0xb0c] = 10,000 ms
// before calling CloseParticipation -> StartRound. Fast-forwarding the stopwatch's accumulated offset (+0x20) to
// 9,600 ms leaves a clean 400 ms settle for UI/DeliverMessage while eliminating the 9.6s online lobby wait.
static void rt_lobby_update(Cpu *c) {
    g_lobby_update(c);
    if (!g_net_mgr_got) return;
    uint64_t p = LD64(g_net_mgr_got);
    uint64_t mgr = (p >= GUEST_LO && p < GUEST_HI) ? LD64(p) : 0;
    uint64_t sess = (mgr >= GUEST_LO && mgr < GUEST_HI) ? LD64(mgr + 0x400080ull) : 0;
    if (sess < GUEST_LO || sess >= GUEST_HI) return;
    if (LD64(sess + 0xb00ull) >= 35ull && LD32(sess + 0xb0cull) == 10000u &&
        LD32(sess + 0x318ull + 0x28ull) == 0u && LD64(sess + 0x318ull + 0x20ull) == 0ull) {
        ST64(sess + 0x318ull + 0x20ull, 9600ull);
    }
}

void bots_hooks_init(void) {
    static bool waiting_hooked, lobby_hooked;
    static const TileAddrs *const cands[2] = {&k_addrs_102, &k_addrs_100};
    for (int i = 0; i < 2; i++) {
        uint64_t a = MAIN_BASE + cands[i]->waiting;
        GuestFn fn = (LD32(a) == REMOTE_WAITING_WORD) ? dispatch_lookup(a) : NULL;
        if (fn) {
            g_ta = cands[i];
            g_remote_waiting = fn;
            if (!waiting_hooked) hle_override(a, rt_remote_waiting, "remote player: waiting"), waiting_hooked = true;
            break;
        }
    }
    for (uint64_t a = MAIN_BASE + 0x4800ull; a < MAIN_BASE + 0x4c00ull; a += 4) {
        if (LD32(a) == 0xf81c0ff7u && (LD32(a + 0x14) & 0x9f00001fu) == 0x90000015u &&
            (LD32(a + 0x18) & 0xffc003ffu) == 0xf94002b5u && LD32(a + 0x1c) == 0xf94002b4u) {
            GuestFn fn = dispatch_lookup(a);
            if (fn) {
                uint32_t adrp = LD32(a + 0x14), ldr = LD32(a + 0x18);
                int64_t immhi = (int64_t)((int32_t)(adrp << 8) >> 13);
                int64_t immlo = (adrp >> 29) & 3;
                uint64_t page = ((a + 0x14) & ~0xFFFull) + (uint64_t)((immhi << 14) | (immlo << 12));
                g_net_mgr_got = page + ((uint64_t)((ldr >> 10) & 0xFFFu) * 8ull);
                g_lobby_update = fn;
                if (!lobby_hooked) hle_override(a, rt_lobby_update, "lobby scene: fast settle"), lobby_hooked = true;
                break;
            }
        }
    }
}

RT_ON_RESET(bots_tiles_reset) {
    atomic_store(&g_match_mgr, 0);
    atomic_store(&g_battle_ms, 0);
    atomic_store(&g_battle_left, -1);
    atomic_store(&g_battle_kos, -1);
    atomic_store(&g_battle_state, 0);
    bots_relay_connecting();
    local_match_cancel_all();
}

void bots_relay_connecting(void) {
    g_reported = 0, g_report = 0;
    memset(g_ent_hist, 0, sizeof g_ent_hist);
    for (int i = 0; i < 35; i++) {
        g_input_ms[i] = 0, g_moved_ms[i] = 0, g_frame_seen[i] = 0;
        g_prev_grid[i] = 0, g_prev_x[i] = 0.0f, g_prev_y[i] = 0.0f, g_prev_fr[i] = 0;
        uint32_t s0 = atomic_load_explicit(&g_guest_snaps[i].seq, memory_order_relaxed);
        atomic_store_explicit(&g_guest_snaps[i].seq, s0 + 1u, memory_order_release);
        g_guest_snaps[i].updated_ms = 0;
        g_guest_snaps[i].queued_packets = 0;
        g_guest_snaps[i].state.valid = false;
        atomic_store_explicit(&g_guest_snaps[i].seq, s0 + 2u, memory_order_release);
    }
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
