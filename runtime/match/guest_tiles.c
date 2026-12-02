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

typedef struct {
    float surf_y;
    float bot_y;
    bool is_deck;
} GuestSpan;

typedef struct {
    uint8_t nspans;
    GuestSpan spans[4];
} GuestColSpans;

static GuestBotSlotSnap g_guest_snaps[35];
static uint64_t g_prev_grid[35];
static float g_prev_x[35], g_prev_y[35];
static float g_smooth_vx[35];
static uint8_t g_zero_dx_cnt[35];
static bool g_prev_big[35];
static float g_ground_ref_y[35];
static uint32_t g_prev_fr[35];
static GuestColSpans g_col_spans[35][AI_SIM_MAP_COLS];
static int g_cached_cols[35];
static bool g_cached_underwater[35];
static float g_cached_ground[35][AI_SIM_MAP_COLS];
static float g_cached_obst[35][AI_SIM_MAP_COLS];
static float g_cached_bot[35][AI_SIM_MAP_COLS];
static float g_cached_ceil[35][AI_SIM_MAP_COLS];
static float g_cached_cthk[35][AI_SIM_MAP_COLS];
static float g_cached_goal_x[35];

typedef struct {
    uint64_t ptr;
    float x, y;
    float vx, vy;
    uint32_t fr;
} GuestEntTrack;

#define MAX_ENT_HIST 48
static GuestEntTrack g_ent_hist[35][MAX_ENT_HIST];

// Decode CCharacter::GetCharacterId() at [vt + 0x40]: handles both Clang MOVZ w0,#imm and ORR w0,wzr,#bitmask,
// plus CCharacterUnderWaterPukupuku (reads [ent + 0xb8]). Returns raw Switch SMB35 character ID (1..64) or 0.
static uint32_t guest_raw_entity_id(uint64_t ent) {
    uint64_t vt = LD64(ent);
    if (vt < MAIN_BASE || vt >= MAIN_BASE + 0x1500000ull || (vt & 7)) return 0;
    uint64_t fn = LD64(vt + 0x40);
    if (fn < MAIN_BASE || fn >= MAIN_BASE + 0xa80000ull || (fn & 3)) return 0;
    uint32_t w0 = LD32(fn), w1 = LD32(fn + 4);
    if (w0 == 0xb940b808u) return AI_ENEMY_CHEEP;  // CCharacterUnderWaterPukupuku / VerticalMove
    if (w1 != 0xd65f03c0u) return 0;
    if ((w0 & 0xffe0001fu) == 0x52800000u) {
        return (w0 >> 5) & 0xffffu;
    }
    if ((w0 & 0xffc003ffu) == 0x320003e0u) {
        uint32_t imms = (w0 >> 10) & 0x3fu;
        uint32_t immr = (w0 >> 16) & 0x3fu;
        uint32_t mask = (imms >= 31u) ? 0xffffffffu : ((1u << (imms + 1u)) - 1u);
        return (immr == 0u) ? mask : ((mask >> immr) | (mask << (32u - immr)));
    }
    return 0;
}

static uint8_t map_raw_eid_to_threat(uint32_t eid) {
    switch (eid) {
    case 3:              return AI_ENEMY_GOOMBA;
    case 4: case 5:      return AI_ENEMY_KOOPA_G;
    case 6:              return AI_ENEMY_KOOPA_R;
    case 7: case 8:      return AI_ENEMY_PARATROOPA_G;
    case 9:              return AI_ENEMY_PARATROOPA_FLY;
    case 10:             return AI_ENEMY_PARATROOPA_R;
    case 11:             return AI_ENEMY_SPINY;         // Togezo & Lakitu thrown Paipo
    case 12:             return AI_ENEMY_PIRANHA;       // Pakkun (lethal top!)
    case 13:             return AI_ENEMY_BUZZY;
    case 14:             return AI_ENEMY_BULLET_BILL;
    case 15:             return AI_ENEMY_BLOOPER;
    case 16:             return AI_ENEMY_LAKITU;
    case 17:             return AI_ENEMY_HAMMER_BRO;
    case 18:             return AI_ENEMY_PODOBOO;
    case 19: case 20:    return AI_ENEMY_CHEEP;
    case 24: case 25: case 26: return AI_ENEMY_BOWSER;  // All 3 Bowser variants
    case 49:             return AI_ENEMY_HAMMER_PROJ;   // CCharacterFireBarChild rotating fireball
    case 62: case 63:    return AI_ENEMY_HAMMER_PROJ;   // Bowser flame & Hammer Bro hammer
    default:             return 0;                      // Powerups (31..34), lifts (36,39), blocks (27..29), etc.
    }
}

// Disassembly-verified Switch CMario tile solidity rule (main+0x1788c & main+0x1cadc):
// (b1 & 0x1c) == 0x08 (ground/pipe/stone/?-block/platform/bridge) or 0x04 (brick). Coins (0x0c), hidden blocks (0x10),
// and the Castle Axe trigger (0x48) are passable.
static inline bool tile_is_solid(uint8_t b0, uint8_t b1) {
    if (b0 == 0x48u) return false;
    uint8_t k = b1 & 0x1cu;
    return k == 0x08u || k == 0x04u;
}

static inline bool tile_is_platform_deck(uint8_t b0) {
    return (b0 >= 0x21u && b0 <= 0x23u) ||  // Athletic treetop caps (1-3, 3-3, 5-3)
           (b0 >= 0x3eu && b0 <= 0x43u) ||  // Giant mushroom caps & cloud decks (4-3, 4-2, etc.)
           b0 == 0x47u;                     // Bridges (1-4..8-4, 2-3, 7-3)
}

static void resolve_column_for_y(const GuestColSpans *cs, float cur_y, float climb_ref_y, float max_climb,
                                 bool underwater, float *out_ground, float *out_obst, float *out_bot,
                                 float *out_ceil, float *out_cthk, float *io_next_y) {
    float best_surf = 320.0f, best_bot = 320.0f, best_dist = 1e9f;
    float roof_lim = underwater ? 36.0f : 28.0f;
    for (int i = 0; i < cs->nspans; i++) {
        float s_surf = cs->spans[i].surf_y;
        float s_bot  = cs->spans[i].bot_y;
        if (s_surf < roof_lim && s_bot < 216.0f) continue;  // Impassable ceiling / above water surface

        // Only skip unreachable elevated spans when Mario can pass underneath them (s_bot <= cur_y - 12);
        // climb_ref_y = fminf(cur_y, my) so platforms below an airborne Mario are ALWAYS reachable!
        if (!underwater && (climb_ref_y - s_surf) > max_climb && s_bot <= cur_y - 12.0f) continue;

        // Ensure at least 24 px of headroom above s_surf before any solid non-deck ceiling span in the same column
        bool crushed = false;
        for (int j = i + 1; j < cs->nspans; j++) {
            if (!cs->spans[j].is_deck && s_surf - cs->spans[j].bot_y < 24.0f) {
                crushed = true;
                break;
            }
        }
        if (crushed) continue;

        float d = fabsf(s_surf - cur_y);
        if (!underwater && s_surf < cur_y - 4.0f) d += 6.0f;  // Stay on main forward level unless climbing is required
        if (d < best_dist) {
            best_dist = d;
            best_surf = s_surf;
            best_bot  = cs->spans[i].is_deck ? (s_surf + 1.0f) : s_bot;
        }
        if (underwater && best_surf < 240.0f) {
            break;  // Underwater: keep the lowest valid seabed span as floor and expose upper coral spans via ceil_y
        }
    }

    float ref_floor = best_surf < 240.0f ? best_surf : 224.0f;
    float ceil_y = 0.0f, ceil_thk = 0.0f;
    for (int i = 0; i < cs->nspans; i++) {
        if (cs->spans[i].is_deck) continue;
        float s_surf = cs->spans[i].surf_y;
        float b = cs->spans[i].bot_y;
        if (b <= ref_floor - 20.0f && b > ceil_y && b < 216.0f) {
            ceil_y = b;
            ceil_thk = (s_surf < 36.0f) ? b : (b - s_surf);
        }
    }

    if (best_surf < 240.0f) {
        if (best_bot >= 236.0f && best_surf <= 208.0f) {
            float base_g = best_surf > 192.0f ? 208.0f : 192.0f;
            *out_ground = base_g;
            *out_obst   = base_g - best_surf;
            *out_bot    = 240.0f;
        } else {
            *out_ground = best_surf;
            *out_obst   = 0.0f;
            *out_bot    = best_bot;
        }
        if (io_next_y) *io_next_y = best_surf;
    } else {
        *out_ground = 320.0f;
        *out_obst   = 0.0f;
        *out_bot    = 320.0f;
    }
    *out_ceil = ceil_y;
    *out_cthk = ceil_thk;
}

static void extract_world_columns(int id, uint64_t grid) {
    uint32_t gh = LD32(grid + 0x00);
    uint32_t gw = LD32(grid + 0x04);
    uint64_t tiles = LD64(grid + 0x08);
    if (gh < 8 || gh > 32 || gw < 16 || gw > 1024 || !guest_ok(tiles, 1)) return;

    int cols = (int)gw < AI_SIM_MAP_COLS ? (int)gw : AI_SIM_MAP_COLS;
    g_cached_cols[id] = cols;
    g_cached_underwater[id] = (gh >= 14 && LD8(tiles + (uint64_t)(12u * gw + 2u) * 2u) == 0x39u &&
                               LD8(tiles + (uint64_t)(13u * gw + 2u) * 2u) == 0x38u);

    for (int c = 0; c < AI_SIM_MAP_COLS; c++) {
        g_col_spans[id][c].nspans = 0;
        g_cached_ground[id][c] = 192.0f;
        g_cached_obst[id][c] = 0.0f;
        g_cached_bot[id][c] = 240.0f;
        g_cached_ceil[id][c] = 0.0f;
        g_cached_cthk[id][c] = 0.0f;
    }

    uint32_t max_ty = gh < 14u ? gh : 14u;
    float goal_x = (float)((cols > 10 ? cols - 8 : cols) * 16);
    float cur_y = 192.0f;

    for (int c = 0; c < cols; c++) {
        uint32_t uc = (uint32_t)c;
        GuestColSpans *cs = &g_col_spans[id][c];
        for (uint32_t ty = 0; ty < max_ty && cs->nspans < 4; ty++) {
            uint64_t off = (uint64_t)(ty * gw + uc) * 2u;
            uint8_t b0 = LD8(tiles + off), b1 = LD8(tiles + off + 1u);
            if (b0 == 0x1fu || b0 == 0x48u) {  // Flagpole shaft (0x1f) or Castle Axe (0x48)
                goal_x = (float)(c * 16 + 8);
            }
            if (!tile_is_solid(b0, b1)) continue;
            uint32_t top = ty;
            uint8_t top_b0 = b0;
            while (top + 1u < max_ty) {
                uint64_t noff = (uint64_t)((top + 1u) * gw + uc) * 2u;
                uint8_t nb0 = LD8(tiles + noff), nb1 = LD8(tiles + noff + 1u);
                if (!tile_is_solid(nb0, nb1)) break;
                top++;
                top_b0 = nb0;
            }
            GuestSpan sp;
            sp.surf_y  = 224.0f - (float)((top + 1u) * 16u);
            sp.bot_y   = (ty == 0u || (ty == 1u && !tile_is_platform_deck(top_b0)))
                       ? 240.0f
                       : (224.0f - (float)(ty * 16u));
            sp.is_deck = (top == ty) && tile_is_platform_deck(top_b0);
            cs->spans[cs->nspans++] = sp;
            ty = top;
        }
        resolve_column_for_y(cs, cur_y, cur_y, 68.0f, g_cached_underwater[id], &g_cached_ground[id][c],
                             &g_cached_obst[id][c], &g_cached_bot[id][c], &g_cached_ceil[id][c],
                             &g_cached_cthk[id][c], &cur_y);
    }
    g_ground_ref_y[id] = (g_cached_ground[id][4] < 240.0f)
                       ? (g_cached_ground[id][4] - g_cached_obst[id][4])
                       : 192.0f;
    g_cached_goal_x[id] = goal_x;
    g_prev_grid[id] = grid;
}

static int queued_input(uint64_t p) {
    int n = 0;
    for (uint64_t q = LD64(p + 0x210), end = LD64(p + 0x218); q && q < end && n < 64; q += 8) {
        uint64_t ev = LD64(q);
        n += ev >= GUEST_LO && ev < GUEST_HI && LD8(ev) == 2;
    }
    return n;
}

static void capture_guest_bot(uint64_t self, int id, uint64_t now) {
    if (id < 0 || id >= 35) return;
    uint64_t mario = LD64(self + 0x28);
    uint64_t world = LD64(self + 0x20);
    if (!guest_ok(mario, 7) || !guest_ok(world, 7)) return;

    int32_t active_q = (int32_t)LD32(self + 0x228);
    if (active_q < 0) active_q = 0;
    int32_t total_q_frames = active_q + queued_input(self) * 3;

    uint32_t fr = LD32(self + 0x154);
    GuestBotSlotSnap *slot = &g_guest_snaps[id];
    int32_t eff_q = (fr == 0u) ? 99 : total_q_frames;
    if (fr == g_prev_fr[id] && g_prev_grid[id] != 0) {
        slot->queued_packets = eff_q;
        slot->updated_ms = now;
        return;
    }

    uint64_t grid = LD64(world + 0x08);
    if (guest_ok(grid, 7) && grid != g_prev_grid[id]) {
        if (id == 0 && g_prev_grid[0] != 0 && getenv("LARECOMP_AI_SOLO")) {
            LOG("[ai-solo] *** COURSE CLEARED! *** reached x=%.1f / goal=%.0f at frame=%u\n",
                g_prev_x[0], g_cached_goal_x[0], fr);
        }
        extract_world_columns(id, grid);
        if (id == 0 && getenv("LARECOMP_AI_SOLO")) {
            uint32_t gh = LD32(grid + 0x00), gw = LD32(grid + 0x04);
            LOG("[ai-solo] loaded course grid=%llx gw=%u gh=%u goal_x=%.0f\n",
                (unsigned long long)grid, gw, gh, g_cached_goal_x[0]);
            if (getenv("LARECOMP_AI_DUMP_GRID")) {
                uint64_t tiles = LD64(grid + 0x08);
                int maxc = (int)gw < 180 ? (int)gw : 180;
                for (int cc = 0; cc < maxc; cc++) {
                    char buf[256];
                    int bp = snprintf(buf, sizeof buf, "col %3d (x=%4d surf=%.0f bot=%.0f):",
                                      cc, cc * 16, g_cached_ground[0][cc] - g_cached_obst[0][cc], g_cached_bot[0][cc]);
                    bool any_nz = false;
                    for (uint32_t ty = 0; ty < gh && ty < 15 && bp < 230; ty++) {
                        uint64_t off = (uint64_t)(ty * gw + (uint32_t)cc) * 2u;
                        uint8_t b0 = LD8(tiles + off), b1 = LD8(tiles + off + 1u);
                        if (b0 || b1) {
                            any_nz = true;
                            bp += snprintf(buf + bp, sizeof buf - (size_t)bp, " y%u=%02x/%02x", ty, b0, b1);
                        }
                    }
                    if (any_nz || g_cached_ground[0][cc] > 240.0f) LOG("[ai-grid] %s\n", buf);
                }
            }
        }
    }

    uint8_t mflags_hi = LD8(mario + 0x189);
    int32_t msize = (int32_t)LD32(mario + 0x18c);
    int powerup = (mflags_hi & 0x04) ? AI_POWER_STAR
                : (mflags_hi & 0x01) ? AI_POWER_FIRE
                : (msize == 1)       ? AI_POWER_SUPER
                                     : AI_POWER_SMALL;
    bool is_big = (msize >= 1) || ((mflags_hi & 0x01) != 0);
    bool dead = LD8(self + 0x158) || ((mflags_hi & MARIO_DEAD) != 0);

    // [mario + 0x30] / [mario + 0x34] are Mario's center world coordinates (1 NES px = 4.0 units; Small Mario center is
    // 7 px above feet -> 231.0 - raw_y * 0.25, while Super/Fire Mario center is 15 px above feet -> 239.0 - raw_y * 0.25).
    float raw_x = ld_f32(mario + 0x30);
    float raw_y = ld_f32(mario + 0x34);
    float mx = raw_x * 0.25f;
    float my = (is_big ? 239.0f : 231.0f) - raw_y * 0.25f;

    float vx = g_smooth_vx[id], vy = 0.0f;
    if (g_prev_fr[id] > 0 && fr > g_prev_fr[id] && fr - g_prev_fr[id] <= 30) {
        float inv_dt = 1.0f / (float)(fr - g_prev_fr[id]);
        float inst_vx = (mx - g_prev_x[id]) * inv_dt;
        vy = (is_big != g_prev_big[id]) ? 0.0f : (my - g_prev_y[id]) * inv_dt;
        if (fabsf(mx - g_prev_x[id]) < 0.01f) {
            if (g_zero_dx_cnt[id] < 10) g_zero_dx_cnt[id]++;
            vx = (g_zero_dx_cnt[id] >= 2) ? 0.0f : (0.55f * g_smooth_vx[id]);
        } else {
            g_zero_dx_cnt[id] = 0;
            vx = (fabsf(g_smooth_vx[id]) < 0.05f) ? inst_vx : (0.60f * g_smooth_vx[id] + 0.40f * inst_vx);
        }
        if (vx < -4.5f) vx = -4.5f;
        if (vx > 4.5f) vx = 4.5f;
        if (vy < -8.0f) vy = -8.0f;
        if (vy > 8.0f) vy = 8.0f;
    } else {
        vx = 0.0f;
    }
    g_smooth_vx[id] = vx;
    g_prev_big[id] = is_big;
    g_prev_x[id] = mx;
    g_prev_y[id] = my;
    g_prev_fr[id] = fr;

    int mcol = (int)(mx / 16.0f);
    if (mcol < 0) mcol = 0;
    if (mcol >= AI_SIM_MAP_COLS) mcol = AI_SIM_MAP_COLS - 1;

    typedef struct {
        float cx, top_y, hw, vx, vy;
        bool solid_wall;
    } GuestLift;

    GuestLift lifts[8];
    int nlifts = 0;
    AiGuestEnemy ents[AI_SIM_MAX_ENEMIES];
    GuestEntTrack next_hist[MAX_ENT_HIST] = {0};
    int nhist = 0;
    int nents = 0;

    // Scan all CPlayer character lists (projectiles, enemies, powerups, flagpole, lifts/seesaws/firebars)
    static const uint32_t k_lists[7] = {0x38, 0x48, 0x58, 0x68, 0x88, 0x98, 0xa8};
    for (int li = 0; li < 7; li++) {
        uint64_t first = LD64(self + k_lists[li]);
        uint64_t node = first;
        for (int guard = 0; guard < 256 && guest_ok(node, 7); guard++) {
            uint64_t ent = LD64(node + 0x18);
            node = LD64(node + 0x08);
            if (guard > 0 && node == first) break;
            if (!guest_ok(ent, 7) || ent == mario || LD8(ent + 9) != 0) continue;

            uint32_t eid = guest_raw_entity_id(ent);
            if (eid == 0) continue;

            // CPole (eid == 35): capture exact Flagpole X coordinate
            if (eid == 35) {
                float px = ld_f32(ent + 0x30) * 0.25f;
                if (px > 160.0f && px < 8000.0f) g_cached_goal_x[id] = px;
                continue;
            }

            uint64_t col = LD64(ent + 0x38);
            if (guest_ok(col, 7) && LD8(col + 8) == 0) continue;  // collider disabled (squished Goomba / retracted Piranha)

            // Walkable moving platforms & springboards: CCharacterLift (36), CCharacterSeesawLift (39), JumpTable (50)
            if ((eid == 36 || eid == 39 || eid == 50) && nlifts < 8) {
                float raw_ex = ld_f32(ent + 0x30);
                float raw_ey = ld_f32(ent + 0x34);
                float col_ox = guest_ok(col, 7) ? ld_f32(col + 0x28) : 0.0f;
                float col_oy = guest_ok(col, 7) ? ld_f32(col + 0x2c) : 0.0f;
                float col_w  = guest_ok(col, 7) ? (ld_f32(col + 0x20) * 0.25f) : 48.0f;
                float col_h  = guest_ok(col, 7) ? (ld_f32(col + 0x24) * 0.25f) : 8.0f;
                if (col_w < 12.0f || col_w > 96.0f) col_w = (eid == 50) ? 16.0f : 48.0f;
                if (col_h < 2.0f  || col_h > 32.0f) col_h = 8.0f;

                float lcx  = (raw_ex + col_ox) * 0.25f;
                float ltop = 224.0f - (raw_ey + col_oy) * 0.25f - col_h * 0.5f;
                if (lcx >= mx - 64.0f && lcx <= mx + 272.0f) {
                    float lvx = 0.0f, lvy = 0.0f;
                    for (int h = 0; h < MAX_ENT_HIST; h++) {
                        if (g_ent_hist[id][h].ptr == ent && fr > g_ent_hist[id][h].fr && fr - g_ent_hist[id][h].fr <= 24) {
                            float inv_ef = 1.0f / (float)(fr - g_ent_hist[id][h].fr);
                            float dxf = (lcx - g_ent_hist[id][h].x) * inv_ef;
                            float dyf = (ltop - g_ent_hist[id][h].y) * inv_ef;
                            if (fabsf(dxf) <= 4.0f) lvx = 0.60f * g_ent_hist[id][h].vx + 0.40f * dxf;
                            if (fabsf(dyf) <= 4.0f) lvy = 0.60f * g_ent_hist[id][h].vy + 0.40f * dyf;
                            break;
                        }
                    }
                    if (nhist < MAX_ENT_HIST) {
                        next_hist[nhist++] = (GuestEntTrack){.ptr = ent, .x = lcx, .y = ltop, .vx = lvx, .vy = lvy, .fr = fr};
                    }
                    lifts[nlifts++] = (GuestLift){
                        .cx = lcx, .top_y = ltop, .hw = col_w * 0.5f, .vx = lvx, .vy = lvy, .solid_wall = (eid == 50)
                    };
                }
                continue;
            }

            uint8_t kind = map_raw_eid_to_threat(eid);
            if (kind == 0 || nents >= AI_SIM_MAX_ENEMIES) continue;

            float col_ox = guest_ok(col, 7) ? ld_f32(col + 0x28) : 0.0f;
            float col_oy = guest_ok(col, 7) ? ld_f32(col + 0x2c) : 0.0f;
            if (fabsf(col_ox) > 128.0f) col_ox = 0.0f;
            if (fabsf(col_oy) > 128.0f) col_oy = 0.0f;
            float ex = (ld_f32(ent + 0x30) + col_ox) * 0.25f;
            float ey = 224.0f - (ld_f32(ent + 0x34) + col_oy) * 0.25f;
            float max_behind = (eid == 49) ? 16.0f : 48.0f;
            float max_ahead  = (eid == 49) ? 152.0f : 224.0f;
            if (ex < mx - max_behind || ex > mx + max_ahead) continue;

            float evx = (kind == AI_ENEMY_PIRANHA || kind == AI_ENEMY_PODOBOO || eid == 49) ? 0.0f
                      : (kind == AI_ENEMY_BULLET_BILL) ? -2.2f : -0.75f;
            float evy = (kind == AI_ENEMY_PIRANHA) ? -0.55f : 0.0f;

            // Measure smoothed real-time velocity (vx, vy) from entity heap pointer across frames (de-quantizes 1 px steps)
            bool ground_walker = (kind == AI_ENEMY_GOOMBA || kind == AI_ENEMY_KOOPA_G || kind == AI_ENEMY_KOOPA_R ||
                                  kind == AI_ENEMY_BUZZY || kind == AI_ENEMY_SPINY);
            for (int h = 0; h < MAX_ENT_HIST; h++) {
                if (g_ent_hist[id][h].ptr == ent && fr > g_ent_hist[id][h].fr && fr - g_ent_hist[id][h].fr <= 24) {
                    float inv_ef = 1.0f / (float)(fr - g_ent_hist[id][h].fr);
                    float dx_f = (ex - g_ent_hist[id][h].x) * inv_ef;
                    float dy_f = (ey - g_ent_hist[id][h].y) * inv_ef;
                    if (ground_walker && fabsf(dy_f) <= 1.2f) dy_f = 0.0f;
                    float pvx = g_ent_hist[id][h].vx, pvy = g_ent_hist[id][h].vy;
                    if (fabsf(dx_f) <= 5.5f) evx = (fabsf(pvx) < 0.02f) ? dx_f : (0.65f * pvx + 0.35f * dx_f);
                    if (fabsf(dy_f) <= 6.5f) evy = (fabsf(pvy) < 0.02f) ? dy_f : (0.65f * pvy + 0.35f * dy_f);
                    break;
                }
            }
            if (nhist < MAX_ENT_HIST) {
                next_hist[nhist++] = (GuestEntTrack){.ptr = ent, .x = ex, .y = ey, .vx = evx, .vy = evy, .fr = fr};
            }

            // Skip Piranha Plants while retracted inside their pipe cylinder and not emerging
            if (kind == AI_ENEMY_PIRANHA) {
                int pc = (int)(ex / 16.0f);
                if (pc >= 0 && pc < AI_SIM_MAP_COLS) {
                    const GuestColSpans *psp = &g_col_spans[id][pc];
                    float psurf = (psp->nspans > 0) ? psp->spans[0].surf_y : 320.0f;
                    if (psurf < 240.0f && ey >= psurf + 1.0f && evy >= -0.08f) {
                        continue;
                    }
                }
            }

            // Treat fast-sliding Koopa/Buzzy shells (|vx| > 1.9 px/f) as lethal hazards to jump cleanly over
            if ((kind == AI_ENEMY_KOOPA_G || kind == AI_ENEMY_KOOPA_R || kind == AI_ENEMY_BUZZY) && fabsf(evx) > 1.9f) {
                kind = AI_ENEMY_SPINY;
            }

            ents[nents].kind = kind;
            if (eid == 49) {
                ents[nents].x = ex;
                ents[nents].y = ey;
                ents[nents].vx = evx;
                ents[nents].vy = evy;
            } else {
                ents[nents].x = ex + evx * 1.8f;
                ents[nents].y = ey + evy * 1.8f;
                ents[nents].vx = evx;
                ents[nents].vy = evy;
            }
            nents++;
        }
    }
    memcpy(g_ent_hist[id], next_hist, sizeof next_hist);

    // Check if Mario is standing directly on a moving lift
    bool on_lift = false;
    for (int l = 0; l < nlifts; l++) {
        if (mx >= lifts[l].cx - lifts[l].hw - 4.5f && mx <= lifts[l].cx + lifts[l].hw + 4.5f &&
            fabsf(my - lifts[l].top_y) <= 6.5f && vy >= -0.8f) {
            my = lifts[l].top_y;
            on_lift = true;
            break;
        }
    }

    // Dynamically resolve the 36-column window [mcol - 6 .. mcol + 29] anchored to Mario's grounded reference tier
    // so mid-air jumps never flip stacked platforms or erase ground beneath overhead bricks!
    int max_cols = g_cached_cols[id] > 0 ? g_cached_cols[id] : AI_SIM_MAP_COLS;
    int win_lo = mcol - 6 < 0 ? 0 : mcol - 6;
    int win_hi = mcol + 29 >= max_cols ? max_cols - 1 : mcol + 29;
    bool uw = g_cached_underwater[id];
    if (!uw && (on_lift || LD8(mario + 0x210) != 0)) {
        g_ground_ref_y[id] = my;
    } else if (!uw && fabsf(vy) <= 0.30f) {
        // Detect standing directly on top of an upper block/pillar/platform span across Mario's foot width
        int f_lo = (int)((mx - 4.5f) / 16.0f), f_hi = (int)((mx + 4.5f) / 16.0f);
        if (f_lo < 0) f_lo = 0;
        if (f_hi >= max_cols) f_hi = max_cols - 1;
        for (int fc = f_lo; fc <= f_hi; fc++) {
            const GuestColSpans *sp = &g_col_spans[id][fc];
            for (int s = 0; s < sp->nspans; s++) {
                float sy = sp->spans[s].surf_y;
                if (sy >= 28.0f && fabsf(my - sy) <= 1.75f) {
                    g_ground_ref_y[id] = sy;
                    break;
                }
            }
        }
    }
    if (g_ground_ref_y[id] <= 0.0f) {
        g_ground_ref_y[id] = 192.0f;
    }
    float seed_y = uw ? my : fmaxf(g_ground_ref_y[id], my);
    float back_y = seed_y;
    for (int c = mcol - 1; c >= win_lo; c--) {
        resolve_column_for_y(&g_col_spans[id][c], back_y, fminf(back_y, my), 68.0f, uw, &g_cached_ground[id][c],
                             &g_cached_obst[id][c], &g_cached_bot[id][c], &g_cached_ceil[id][c],
                             &g_cached_cthk[id][c], &back_y);
        float b_surf = (g_cached_ground[id][c] > 240.0f) ? 320.0f : (g_cached_ground[id][c] - g_cached_obst[id][c]);
        float col_cx = (float)(c * 16 + 8);
        for (int l = 0; l < nlifts; l++) {
            if (!lifts[l].solid_wall || b_surf > 240.0f || lifts[l].top_y >= b_surf - 4.0f) continue;
            if (col_cx >= lifts[l].cx - lifts[l].hw - 4.0f && col_cx <= lifts[l].cx + lifts[l].hw + 4.0f) {
                g_cached_ground[id][c] = b_surf;
                g_cached_obst[id][c]   = fmaxf(b_surf - lifts[l].top_y, 24.0f);
                g_cached_bot[id][c]    = 240.0f;
            }
        }
    }
    float fwd_y = seed_y;
    for (int c = mcol; c <= win_hi; c++) {
        resolve_column_for_y(&g_col_spans[id][c], fwd_y, fminf(fwd_y, my), 68.0f, uw, &g_cached_ground[id][c],
                             &g_cached_obst[id][c], &g_cached_bot[id][c], &g_cached_ceil[id][c],
                             &g_cached_cthk[id][c], &fwd_y);
        float cur_surf = (g_cached_ground[id][c] > 240.0f) ? 320.0f : (g_cached_ground[id][c] - g_cached_obst[id][c]);
        if (nlifts > 0) {
            float col_cx = (float)(c * 16 + 8);
            float t_arr = (c <= mcol) ? 0.0f : fminf(fmaxf((col_cx - mx) / 2.40f, 0.0f), 18.0f);
            float lift_ref_y = fminf(fwd_y, my);
            for (int l = 0; l < nlifts; l++) {
                float p_cx  = lifts[l].cx + lifts[l].vx * t_arr;
                float p_top = lifts[l].top_y + lifts[l].vy * t_arr;
                if (p_top < 28.0f || p_top > 218.0f) continue;
                if (!uw && (lift_ref_y - p_top) > 68.0f) continue;
                if (c == mcol && !on_lift && p_top < my - 8.0f && vy > 0.2f) continue;
                if (col_cx >= p_cx - lifts[l].hw - 4.0f && col_cx <= p_cx + lifts[l].hw + 4.0f) {
                    if (lifts[l].solid_wall && cur_surf < 240.0f && p_top < cur_surf - 4.0f) {
                        g_cached_ground[id][c] = cur_surf;
                        g_cached_obst[id][c]   = fmaxf(cur_surf - p_top, 24.0f);
                        g_cached_bot[id][c]    = 240.0f;
                        cur_surf = p_top;
                    } else if (cur_surf > 240.0f || fabsf(p_top - lift_ref_y) + 8.0f < fabsf(cur_surf - fwd_y)) {
                        g_cached_ground[id][c] = p_top;
                        g_cached_obst[id][c]   = 0.0f;
                        g_cached_bot[id][c]    = p_top + 1.0f;  // one-way moving platform deck!
                        cur_surf = p_top;
                        fwd_y = p_top;
                    }
                }
            }
        }
    }

    float surf_y = (g_cached_ground[id][mcol] > 240.0f || my > g_cached_bot[id][mcol] + 4.0f)
                 ? 320.0f
                 : (g_cached_ground[id][mcol] - g_cached_obst[id][mcol]);
    if (surf_y > 240.0f || fabsf(my - surf_y) > 3.5f) {
        int f_lo = (int)((mx - 4.5f) / 16.0f), f_hi = (int)((mx + 4.5f) / 16.0f);
        if (f_lo < 0) f_lo = 0;
        if (f_hi >= max_cols) f_hi = max_cols - 1;
        for (int fc = f_lo; fc <= f_hi; fc++) {
            if (fc == mcol || g_cached_ground[id][fc] > 240.0f || my > g_cached_bot[id][fc] + 4.0f) continue;
            float fs = g_cached_ground[id][fc] - g_cached_obst[id][fc];
            if (fs < 240.0f && fabsf(my - fs) <= 2.0f && vy >= -0.25f && vy <= 0.65f) {
                surf_y = fs;
                break;
            }
        }
    }
    bool on_ground = !g_cached_underwater[id] &&
                     (on_lift || LD8(mario + 0x210) != 0 ||
                      (surf_y < 240.0f && fabsf(my - surf_y) <= 1.5f && vy >= -0.25f) ||
                      (surf_y < 240.0f && fabsf(my - surf_y) <= 3.5f && vy >= -0.45f && vy <= 0.65f));
    if (on_ground && surf_y < 240.0f && fabsf(my - surf_y) <= 3.5f) {
        my = surf_y;
        if (vy > 0.0f) vy = 0.0f;
    }
    if (on_ground) {
        g_ground_ref_y[id] = my;
    }

    // Compensate horizontal Mario X for the exact frames currently queued in CRemotePlayer (active + parked packets)
    // so cliff/pipe/enemy takeoffs align with where Switch CMario will actually execute this packet!
    int32_t qp = total_q_frames;
    float plan_mx = mx;
    if (on_ground && vx > 0.25f) {
        float lead_f = fminf(fmaxf((float)qp, 1.5f), 4.5f);
        float cand_mx = mx + vx * lead_f;
        int start_col = (int)((mx - 4.5f) / 16.0f) + 1;
        if (start_col < 1) start_col = 1;
        int end_col = (int)((cand_mx + 6.0f) / 16.0f);
        if (end_col >= AI_SIM_MAP_COLS) end_col = AI_SIM_MAP_COLS - 1;
        for (int c = start_col; c <= end_col; c++) {
            float cg = g_cached_ground[id][c];
            float cb = g_cached_bot[id][c];
            float cs = (cg > 240.0f) ? 320.0f : (cg - g_cached_obst[id][c]);
            float col_x = (float)(c * 16);
            if (cg > 240.0f || cb < my - 4.0f || (my < 170.0f && cs > my + 24.0f)) {
                float lip_x = fmaxf(mx, col_x - 1.5f);
                if (cand_mx > lip_x) cand_mx = lip_x;
                break;
            }
            if (cb > cs + 3.0f && cs < my - 4.0f && (my - 16.0f) < cb - 2.0f) {
                if (cand_mx > col_x - 6.1f) cand_mx = col_x - 6.1f;
                break;
            }
        }
        plan_mx = cand_mx;
    }

    if (id == 0 && getenv("LARECOMP_AI_SOLO")) {
        static uint32_t last_solo_log_fr;
        uint32_t log_step = getenv("LARECOMP_AI_TRACE") ? 3u : 60u;
        if (fr < last_solo_log_fr || fr - last_solo_log_fr >= log_step) {
            last_solo_log_fr = fr;
            if (nents > 0) {
                LOG("[ai-solo] fr=%4u q=%2d x=%6.1f/%.0f y=%5.1f vx=%5.2f vy=%5.2f gnd=%d surf=%3.0f bot=%3.0f lifts=%d ents=%d e0=(k%u %.1f,%.1f v=%.2f,%.2f)\n",
                    fr, qp, mx, g_cached_goal_x[0], my, vx, vy, on_ground ? 1 : 0, surf_y, g_cached_bot[0][mcol], nlifts, nents,
                    ents[0].kind, ents[0].x, ents[0].y, ents[0].vx, ents[0].vy);
            } else {
                LOG("[ai-solo] fr=%4u q=%2d x=%6.1f/%.0f y=%5.1f vx=%5.2f vy=%5.2f gnd=%d surf=%3.0f bot=%3.0f lifts=%d ents=0\n",
                    fr, qp, mx, g_cached_goal_x[0], my, vx, vy, on_ground ? 1 : 0, surf_y, g_cached_bot[0][mcol], nlifts);
            }
        }
    }

    uint32_t s0 = atomic_load_explicit(&slot->seq, memory_order_relaxed);
    atomic_store_explicit(&slot->seq, s0 + 1u, memory_order_release);
    slot->updated_ms = now;
    slot->queued_packets = eff_q;
    slot->state.valid = (g_prev_grid[id] != 0);
    slot->state.dead = dead;
    slot->state.underwater = g_cached_underwater[id];
    slot->state.grid_id = g_prev_grid[id];
    slot->state.map_cols = AI_SIM_MAP_COLS;
    slot->state.goal_x = g_cached_goal_x[id];
    memcpy(slot->state.ground_y, g_cached_ground[id], sizeof slot->state.ground_y);
    memcpy(slot->state.obstacle_h, g_cached_obst[id], sizeof slot->state.obstacle_h);
    memcpy(slot->state.bot_y, g_cached_bot[id], sizeof slot->state.bot_y);
    memcpy(slot->state.ceil_y, g_cached_ceil[id], sizeof slot->state.ceil_y);
    memcpy(slot->state.ceil_thick, g_cached_cthk[id], sizeof slot->state.ceil_thick);
    slot->state.x = plan_mx;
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
        g_prev_grid[i] = 0, g_prev_x[i] = 0.0f, g_prev_y[i] = 0.0f, g_ground_ref_y[i] = 192.0f, g_prev_fr[i] = 0;
        g_smooth_vx[i] = 0.0f, g_zero_dx_cnt[i] = 0, g_prev_big[i] = false;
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
