// Fast 60 Hz C Super Mario Bros. 35 course & dynamic enemy-swarm simulator.
#include "ai_sim.h"

#include <math.h>
#include <string.h>

#define GOAL_COL       (AI_SIM_SYNTH_COLS - 10)
#define GOAL_X         ((float)(GOAL_COL * AI_SIM_TILE))
#define BASE_GROUND_Y  192.0f
#define PIT_GROUND_Y   320.0f

static inline uint32_t sim_rand(uint64_t *s) {
    uint64_t x = *s ? *s : 0x9E3779B97F4A7C15ull;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *s = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}

static inline int sim_rand_in(uint64_t *s, int lo, int hi) {
    if (hi <= lo) return lo;
    return lo + (int)(sim_rand(s) % (uint32_t)(hi - lo + 1));
}

bool ai_enemy_lethal_top(uint8_t kind) {
    switch (kind) {
    case AI_ENEMY_SPINY:
    case AI_ENEMY_PIRANHA:
    case AI_ENEMY_PODOBOO:
    case AI_ENEMY_BOWSER:
    case AI_ENEMY_HAMMER_PROJ:
        return true;
    default:
        return false;
    }
}

bool ai_enemy_stompable(uint8_t kind, bool shell_sliding) {
    (void)shell_sliding;
    if (ai_enemy_lethal_top(kind)) return false;
    return true;
}

void ai_enemy_half_extents(uint8_t kind, float *hw, float *hh) {
    switch (kind) {
    case AI_ENEMY_BOWSER:
        *hw = 14.0f, *hh = 16.0f;
        break;
    case AI_ENEMY_HAMMER_BRO:
    case AI_ENEMY_PIRANHA:
        *hw = 7.0f, *hh = 11.0f;
        break;
    case AI_ENEMY_HAMMER_PROJ:
        *hw = 4.0f, *hh = 4.0f;
        break;
    default:
        *hw = 7.0f, *hh = 7.5f;
        break;
    }
}

static inline float col_surface_y(const AiSim *sim, int col) {
    if (col < 0) col = 0;
    if (col >= AI_SIM_MAP_COLS) col = AI_SIM_MAP_COLS - 1;
    float gy = sim->ground_y[col];
    if (gy > 240.0f) return PIT_GROUND_Y;
    return gy - sim->obstacle_h[col];
}

static inline float col_bot_y(const AiSim *sim, int col) {
    if (col < 0) col = 0;
    if (col >= AI_SIM_MAP_COLS) col = AI_SIM_MAP_COLS - 1;
    if (sim->ground_y[col] > 240.0f) return PIT_GROUND_Y;
    return sim->bot_y[col] > 16.0f ? sim->bot_y[col] : 240.0f;
}

static inline float col_support_y(const AiSim *sim, int col, float ref_y) {
    if (col < 0) col = 0;
    if (col >= AI_SIM_MAP_COLS) col = AI_SIM_MAP_COLS - 1;
    if (sim->guest_synced && !sim->underwater && sim->ceil_y[col] > 48.0f) {
        float cthk = sim->ceil_thick[col] > 0.0f ? sim->ceil_thick[col] : 16.0f;
        float ctop = sim->ceil_y[col] - cthk;
        if (ctop >= 48.0f && ref_y <= ctop + 5.0f) return ctop;
    }
    float surf = col_surface_y(sim, col);
    if (surf > 240.0f || ref_y > col_bot_y(sim, col) + 4.0f) return PIT_GROUND_Y;
    return surf;
}

static void build_course_terrain(AiSim *sim, uint8_t course_id) {
    uint64_t r = 0x517CC1B727220A95ull ^ ((uint64_t)(course_id & 31) * 0x9E3779B97F4A7C15ull);
    int world = (course_id & 31) / 4;  // 0..7
    int stage = (course_id & 31) % 4;  // 0=overworld, 1=underground/water, 2=athletic, 3=castle
    bool underwater = (course_id == 5 || course_id == 29);  // 2-2, 7-2

    for (int c = 0; c < AI_SIM_MAP_COLS; c++) {
        sim->ground_y[c] = BASE_GROUND_Y;
        sim->obstacle_h[c] = 0.0f;
        sim->bot_y[c] = 240.0f;
        sim->ceil_y[c] = 0.0f;
        sim->ceil_thick[c] = 0.0f;
        sim->has_piranha[c] = false;
    }

    int c = 16;
    while (c < GOAL_COL - 18) {
        if (underwater) {
            // Coral reefs and seabed ridges, no bottomless pits
            if (sim_rand_in(&r, 0, 99) < 28) {
                float h = (float)(sim_rand_in(&r, 1, 2) * 16);
                sim->obstacle_h[c] = h;
                c += sim_rand_in(&r, 5, 9);
            } else {
                c += sim_rand_in(&r, 3, 6);
            }
            continue;
        }

        if (stage == 2) {
            // Athletic treetop / bridge islands separated by 2..3-tile gaps
            int span = sim_rand_in(&r, 6, 12);
            float elev = (float)(sim_rand_in(&r, 0, 2) * 12);
            for (int k = 0; k < span && c < GOAL_COL - 18; k++, c++) {
                sim->ground_y[c] = BASE_GROUND_Y - elev;
            }
            int gap = sim_rand_in(&r, 2, world >= 4 ? 3 : 2);
            for (int k = 0; k < gap && c < GOAL_COL - 18; k++, c++) {
                sim->ground_y[c] = PIT_GROUND_Y;
            }
            continue;
        }

        if (stage == 3) {
            // Castle corridors: lava pits (2..3 cols) and stone ledges
            int roll = sim_rand_in(&r, 0, 99);
            if (roll < 26 + world * 2) {
                int gap = sim_rand_in(&r, 2, world >= 5 ? 3 : 2);
                for (int k = 0; k < gap && c < GOAL_COL - 22; k++, c++) {
                    sim->ground_y[c] = PIT_GROUND_Y;
                }
                c += sim_rand_in(&r, 5, 8);
            } else if (roll < 52) {
                float h = (float)(sim_rand_in(&r, 1, 2) * 16);
                sim->obstacle_h[c] = h;
                if (c + 1 < GOAL_COL - 22) sim->obstacle_h[c + 1] = h;
                c += sim_rand_in(&r, 5, 8);
            } else {
                c += sim_rand_in(&r, 4, 7);
            }
            continue;
        }

        // Stage 0 (Overworld) & Stage 1 (Underground): pipes, steps, and occasional pits
        int roll = sim_rand_in(&r, 0, 99);
        if (roll < 16 + world * 2) {
            int gap = sim_rand_in(&r, 2, (stage == 1 || world >= 5) ? 3 : 2);
            for (int k = 0; k < gap && c < GOAL_COL - 18; k++, c++) {
                sim->ground_y[c] = PIT_GROUND_Y;
            }
            c += sim_rand_in(&r, 5, 9);
        } else if (roll < 46 && c + 1 < GOAL_COL - 18) {
            float pipe_h = (float)(sim_rand_in(&r, 2, 3) * 12);
            sim->obstacle_h[c] = pipe_h;
            sim->obstacle_h[c + 1] = pipe_h;
            if (world >= 1 || sim_rand_in(&r, 0, 99) < 60) sim->has_piranha[c] = true;
            c += sim_rand_in(&r, 6, 10);
        } else if (roll < 60) {
            sim->obstacle_h[c] = 16.0f;
            if (c + 1 < GOAL_COL - 18) sim->obstacle_h[c + 1] = 32.0f;
            c += sim_rand_in(&r, 5, 8);
        } else {
            c += sim_rand_in(&r, 4, 7);
        }
    }

    // Ending staircase before flagpole (non-castle stages)
    if (stage != 3 && !underwater) {
        for (int s = 0; s < 5; s++) {
            int sc = GOAL_COL - 10 + s;
            if (sc > 0 && sc < AI_SIM_MAP_COLS) {
                sim->ground_y[sc] = BASE_GROUND_Y;
                sim->obstacle_h[sc] = (float)((s + 1) * 8);
            }
        }
    }
}

static AiSimEnemy *alloc_enemy_slot(AiSim *sim) {
    for (int i = 0; i < AI_SIM_MAX_ENEMIES; i++) {
        if (!sim->enemies[i].active) return &sim->enemies[i];
    }
    // Reclaim furthest enemy behind Mario if full
    int best = -1;
    float best_dx = 0.0f;
    for (int i = 0; i < AI_SIM_MAX_ENEMIES; i++) {
        if (sim->enemies[i].kind == AI_ENEMY_BOWSER) continue;
        float dx = sim->enemies[i].x - sim->x;
        if (dx < best_dx) best_dx = dx, best = i;
    }
    return best >= 0 ? &sim->enemies[best] : NULL;
}

static void init_enemy_entity(AiSimEnemy *e, uint8_t kind, float x, float surf_y, uint8_t from_player) {
    memset(e, 0, sizeof *e);
    e->active = true;
    e->kind = kind;
    e->from_player = from_player;
    e->hp = (kind == AI_ENEMY_BOWSER) ? 5 : 1;
    e->x = x;
    e->anchor_x = x;
    e->anchor_y = surf_y;

    float hw, hh;
    ai_enemy_half_extents(kind, &hw, &hh);

    switch (kind) {
    case AI_ENEMY_LAKITU:
        e->y = 68.0f;
        e->vx = -0.8f;
        e->timer = 110;
        break;
    case AI_ENEMY_BLOOPER:
        e->y = 116.0f;
        e->vx = -0.75f;
        e->vy = -0.8f;
        break;
    case AI_ENEMY_PARATROOPA_FLY:
    case AI_ENEMY_PARATROOPA_R:
        e->y = 128.0f;
        e->anchor_y = 128.0f;
        e->vx = -0.65f;
        break;
    case AI_ENEMY_BULLET_BILL:
        e->y = (surf_y < 240.0f ? surf_y : BASE_GROUND_Y) - 26.0f;
        e->vx = -2.35f;
        break;
    case AI_ENEMY_CHEEP:
        e->y = 142.0f;
        e->anchor_y = 142.0f;
        e->vx = -1.15f;
        break;
    case AI_ENEMY_PIRANHA:
        e->y = surf_y - hh;
        e->anchor_y = surf_y;
        break;
    case AI_ENEMY_PODOBOO:
        e->y = 216.0f;
        e->vy = -4.6f;
        break;
    case AI_ENEMY_BOWSER:
        e->y = surf_y - hh;
        e->vx = -0.35f;
        e->timer = 95;
        break;
    case AI_ENEMY_HAMMER_BRO:
        e->y = surf_y - hh;
        e->vx = -0.45f;
        e->timer = 75;
        break;
    case AI_ENEMY_PARATROOPA_G:
        e->y = surf_y - hh;
        e->vx = -0.85f;
        e->vy = -2.8f;
        break;
    default:
        e->y = surf_y - hh;
        e->vx = (kind == AI_ENEMY_SPINY || kind == AI_ENEMY_BUZZY) ? -0.90f : -0.75f;
        break;
    }
}

static void spawn_native_up_to(AiSim *sim, int max_col) {
    if (max_col >= AI_SIM_MAP_COLS - 4) max_col = AI_SIM_MAP_COLS - 4;
    int world = (sim->current_course & 31) / 4;
    int stage = (sim->current_course & 31) % 4;
    bool underwater = (sim->current_course == 5 || sim->current_course == 29);

    while ((int)sim->spawned_col < max_col) {
        int c = ++sim->spawned_col;
        if (c < 14) continue;

        // Castle Bowser near the axe
        if (stage == 3 && c == GOAL_COL - 8) {
            AiSimEnemy *b = alloc_enemy_slot(sim);
            if (b) init_enemy_entity(b, AI_ENEMY_BOWSER, (float)(c * AI_SIM_TILE), col_surface_y(sim, c), 127);
            continue;
        }

        if (sim->has_piranha[c]) {
            AiSimEnemy *p = alloc_enemy_slot(sim);
            if (p) init_enemy_entity(p, AI_ENEMY_PIRANHA, (float)(c * AI_SIM_TILE + 16), col_surface_y(sim, c), 127);
            continue;
        }

        // Lava Podoboo in castles
        if (stage == 3 && sim->ground_y[c] > 240.0f && sim->ground_y[c - 1] <= 240.0f) {
            if (sim_rand_in(&sim->rng, 0, 99) < 55) {
                AiSimEnemy *pod = alloc_enemy_slot(sim);
                if (pod) init_enemy_entity(pod, AI_ENEMY_PODOBOO, (float)(c * AI_SIM_TILE + 16), BASE_GROUND_Y, 127);
            }
            continue;
        }

        float surf = col_surface_y(sim, c);
        if (surf > 240.0f || c > GOAL_COL - 12) continue;

        uint64_t h = (uint64_t)c * 0x9E3779B9u ^ ((uint64_t)sim->current_course * 0x85EBCA6Bu);
        h ^= h >> 16;
        if ((h % 100u) >= (uint64_t)(16 + world * 2)) continue;

        uint8_t kind = AI_ENEMY_GOOMBA;
        uint32_t pick = (uint32_t)((h >> 8) % 100u);
        if (underwater) {
            kind = (pick < 45) ? AI_ENEMY_BLOOPER : AI_ENEMY_CHEEP;
        } else if (stage == 3) {
            kind = (world >= 5 && pick < 35) ? AI_ENEMY_HAMMER_BRO
                 : (pick < 60) ? AI_ENEMY_BUZZY : AI_ENEMY_GOOMBA;
        } else if (stage == 2) {
            kind = (pick < 35) ? AI_ENEMY_KOOPA_R
                 : (pick < 65) ? AI_ENEMY_PARATROOPA_FLY
                 : (world >= 4 && pick < 85) ? AI_ENEMY_BULLET_BILL : AI_ENEMY_CHEEP;
        } else if (stage == 1) {
            kind = (pick < 40) ? AI_ENEMY_BUZZY
                 : (pick < 75) ? AI_ENEMY_KOOPA_G : AI_ENEMY_GOOMBA;
        } else {
            if (world >= 6 && pick < 20) kind = AI_ENEMY_HAMMER_BRO;
            else if (world >= 3 && pick < 28) kind = AI_ENEMY_LAKITU;
            else if (world >= 4 && pick < 42) kind = AI_ENEMY_BULLET_BILL;
            else if (pick < 62) kind = AI_ENEMY_KOOPA_G;
            else if (pick < 78) kind = AI_ENEMY_PARATROOPA_G;
            else kind = AI_ENEMY_GOOMBA;
        }

        AiSimEnemy *e = alloc_enemy_slot(sim);
        if (e) init_enemy_entity(e, kind, (float)(c * AI_SIM_TILE + 8), surf, 127);
        sim->spawned_col = (uint8_t)(c + 3 < 255 ? c + 3 : 254);  // space out native spawns
    }
}

static void load_course(AiSim *sim, uint8_t course_id) {
    sim->current_course = course_id & 31;
    build_course_terrain(sim, sim->current_course);
    sim->goal_x = GOAL_X;
    memset(sim->enemies, 0, sizeof sim->enemies);
    memset(sim->fireballs, 0, sizeof sim->fireballs);
    sim->spawned_col = 12;
    sim->x = 40.0f;
    sim->y = BASE_GROUND_Y;
    sim->vx = 0.0f;
    sim->vy = 0.0f;
    sim->on_ground = true;
    sim->jump_hold = 0;
    sim->stomp_combo = 0;
    spawn_native_up_to(sim, 22);
}

void ai_sim_sync_guest(AiSim *sim, const AiGuestSyncState *gs) {
    if (!sim || !gs || !gs->valid) return;
    if (gs->dead) {
        sim->dead = true;
        return;
    }

    if (gs->grid_id != 0 && sim->guest_grid_id != gs->grid_id) {
        if (sim->guest_grid_id != 0) {
            sim->courses_cleared++;
            sim->course_idx++;
            sim->timer_s = fminf(sim->timer_s + 15.0f, 400.0f);
            sim->coins += 10;
        }
        sim->guest_grid_id = gs->grid_id;
        memcpy(sim->ground_y, gs->ground_y, sizeof sim->ground_y);
        memcpy(sim->obstacle_h, gs->obstacle_h, sizeof sim->obstacle_h);
        memcpy(sim->bot_y, gs->bot_y, sizeof sim->bot_y);
        memcpy(sim->ceil_y, gs->ceil_y, sizeof sim->ceil_y);
        memcpy(sim->ceil_thick, gs->ceil_thick, sizeof sim->ceil_thick);
        memset(sim->has_piranha, 0, sizeof sim->has_piranha);
        sim->goal_x = gs->goal_x > 160.0f ? gs->goal_x : GOAL_X;
    }

    // Refresh local 36-column dynamic terrain window every frame (multi-tier platforms & live moving lifts!)
    {
        int mc = (int)(gs->x / AI_SIM_TILE);
        int c0 = mc - 6, c1 = mc + 29;
        if (c0 < 0) c0 = 0;
        if (c1 >= AI_SIM_MAP_COLS) c1 = AI_SIM_MAP_COLS - 1;
        if (c1 >= c0) {
            size_t nb = (size_t)(c1 - c0 + 1) * sizeof(float);
            memcpy(&sim->ground_y[c0], &gs->ground_y[c0], nb);
            memcpy(&sim->obstacle_h[c0], &gs->obstacle_h[c0], nb);
            memcpy(&sim->bot_y[c0], &gs->bot_y[c0], nb);
            memcpy(&sim->ceil_y[c0], &gs->ceil_y[c0], nb);
            memcpy(&sim->ceil_thick[c0], &gs->ceil_thick[c0], nb);
        }
    }
    if (gs->goal_x > 160.0f) sim->goal_x = gs->goal_x;
    sim->underwater = gs->underwater;
    sim->guest_synced = true;
    if (sim->timer_s > 0.0f) sim->dead = false;
    sim->x = gs->x;
    sim->y = gs->y;
    sim->vx = gs->vx;
    sim->vy = gs->vy;
    sim->on_ground = gs->on_ground;
    if (gs->on_ground) {
        sim->jump_hold = 0;
    } else if (gs->vy < -0.20f) {
        // Switch CMario sustains light upward gravity for the entire ascent while JUMP is held
        int rem_hold = (int)((-gs->vy) / 0.19f) + 2;
        if (rem_hold > 18) rem_hold = 18;
        if (sim->jump_hold < rem_hold) sim->jump_hold = rem_hold;
    }
    if (gs->powerup >= AI_POWER_SMALL && gs->powerup <= AI_POWER_STAR) {
        sim->powerup = gs->powerup;
    }

    // Preserve PopEnemy attacker attribution across nearby synced entities
    AiSimEnemy prev[AI_SIM_MAX_ENEMIES];
    memcpy(prev, sim->enemies, sizeof prev);
    memset(sim->enemies, 0, sizeof sim->enemies);

    int n = gs->num_enemies;
    if (n > AI_SIM_MAX_ENEMIES) n = AI_SIM_MAX_ENEMIES;
    for (int i = 0; i < n; i++) {
        AiSimEnemy *e = &sim->enemies[i];
        uint8_t kind = gs->enemies[i].kind ? gs->enemies[i].kind : AI_ENEMY_GOOMBA;
        uint8_t from = 127;
        for (int j = 0; j < AI_SIM_MAX_ENEMIES; j++) {
            if (!prev[j].active || prev[j].from_player >= 35) continue;
            if (fabsf(prev[j].x - gs->enemies[i].x) < 28.0f && fabsf(prev[j].y - gs->enemies[i].y) < 36.0f) {
                from = prev[j].from_player;
                prev[j].active = false;
                break;
            }
        }
        init_enemy_entity(e, kind, gs->enemies[i].x, BASE_GROUND_Y, from);
        e->x = gs->enemies[i].x;
        e->y = gs->enemies[i].y;
        if (fabsf(gs->enemies[i].vx) > 0.02f || fabsf(gs->enemies[i].vy) > 0.02f) {
            e->vx = gs->enemies[i].vx;
            e->vy = gs->enemies[i].vy;
        }
    }
}

void ai_sim_init(AiSim *sim, const uint8_t courses[35], int start_powerup, uint64_t seed) {
    memset(sim, 0, sizeof *sim);
    sim->rng = seed ? seed : 0xCAFEBABE12345678ull;
    if (courses) {
        memcpy(sim->courses, courses, 35);
    } else {
        for (int i = 0; i < 35; i++) sim->courses[i] = (uint8_t)(i & 31);
    }
    sim->powerup = (start_powerup >= AI_POWER_SMALL && start_powerup <= AI_POWER_FIRE) ? start_powerup : AI_POWER_SMALL;
    sim->timer_s = 50.0f + (sim->powerup > AI_POWER_SMALL ? 15.0f : 0.0f);
    sim->killer_id = 127;
    sim->last_hit_from = 127;
    load_course(sim, sim->courses[0]);
}

void ai_sim_enqueue_enemy(AiSim *sim, uint8_t kind, uint8_t from_player) {
    if (sim->dead) return;
    if (kind == 0) kind = AI_ENEMY_GOOMBA;
    if (sim->q_count >= AI_SIM_MAX_QUEUE) {
        // Drop oldest entry to make room for fresh swarm pressure
        sim->q_head = (sim->q_head + 1) % AI_SIM_MAX_QUEUE;
        sim->q_count--;
    }
    int tail = (sim->q_head + sim->q_count) % AI_SIM_MAX_QUEUE;
    sim->queue[tail].kind = kind;
    sim->queue[tail].from_player = from_player;
    sim->q_count++;
}

bool ai_sim_trigger_roulette(AiSim *sim) {
    if (sim->dead || sim->coins < 20 || sim->roulette_frames > 0) return false;
    sim->coins -= 20;
    sim->roulette_frames = 75;
    return true;
}

void ai_sim_grant_ko_bonus(AiSim *sim, float victim_timer_s, int victim_coins) {
    if (sim->dead) return;
    float add_t = victim_timer_s > 15.0f ? victim_timer_s : 20.0f;
    sim->timer_s += add_t;
    if (sim->timer_s > 400.0f) sim->timer_s = 400.0f;
    sim->coins += (victim_coins > 0 ? victim_coins / 2 : 10);
    if (sim->coins > 9999) sim->coins = 9999;
}

static float enemy_time_reward(uint8_t kind, int combo) {
    float base = 1.0f;
    switch (kind) {
    case AI_ENEMY_BOWSER:      base = 5.0f; break;
    case AI_ENEMY_HAMMER_BRO:
    case AI_ENEMY_LAKITU:      base = 3.0f; break;
    case AI_ENEMY_SPINY:
    case AI_ENEMY_BUZZY:
    case AI_ENEMY_BULLET_BILL:
    case AI_ENEMY_BLOOPER:
    case AI_ENEMY_CHEEP:       base = 2.0f; break;
    default:                   base = 1.0f; break;
    }
    float chain = combo > 4 ? 3.0f : (float)(combo > 0 ? combo : 0) * 0.75f;
    return base + chain;
}

static void record_enemy_kill(AiSim *sim, AiSimEnemy *e, int combo, AiSimStepEvents *ev) {
    if (e->kind != AI_ENEMY_HAMMER_PROJ) {
        sim->timer_s += enemy_time_reward(e->kind, combo);
        if (sim->timer_s > 400.0f) sim->timer_s = 400.0f;
        sim->coins += 1;
        sim->total_kills++;
        if (e->from_player < 35) sim->injected_kills++;
        if (ev && ev->defeated_count < 16) {
            ev->defeated_kinds[ev->defeated_count++] = e->kind;
        }
    }
    e->active = false;
}

static void pop_queued_enemies(AiSim *sim, AiSimStepEvents *ev) {
    if (sim->q_count <= 0) return;
    int period = sim->q_count >= 12 ? 6 : 12;
    if ((sim->frame % (uint32_t)period) != 0) return;

    int active_n = 0;
    for (int i = 0; i < AI_SIM_MAX_ENEMIES; i++) active_n += sim->enemies[i].active ? 1 : 0;
    if (active_n >= AI_SIM_MAX_ENEMIES - 1) return;

    AiQueuedEnemy qe = sim->queue[sim->q_head];
    sim->q_head = (sim->q_head + 1) % AI_SIM_MAX_QUEUE;
    sim->q_count--;

    float spawn_x = sim->x + (float)sim_rand_in(&sim->rng, 168, 224);
    float lim_x = (sim->goal_x > 160.0f ? sim->goal_x : GOAL_X) - 32.0f;
    if (spawn_x > lim_x) spawn_x = sim->x + 128.0f;
    int col = (int)(spawn_x / AI_SIM_TILE);
    if (col < 0) col = 0;
    if (col >= AI_SIM_MAP_COLS) col = AI_SIM_MAP_COLS - 1;

    // Snap ground enemies away from open pits so PopEnemy lands on playable ground as in SMB35
    for (int k = 0; k < 6 && col + k < AI_SIM_MAP_COLS && col_surface_y(sim, col) > 240.0f; k++) col++;
    spawn_x = (float)(col * AI_SIM_TILE + 8);
    float surf = col_surface_y(sim, col);
    if (surf > 240.0f) surf = BASE_GROUND_Y;

    uint8_t kind = qe.kind;
    if (kind == AI_ENEMY_PIRANHA) kind = AI_ENEMY_SPINY;  // Injected Piranha outside a pipe behaves as a stationary/ground hazard
    if (kind == AI_ENEMY_PODOBOO) kind = AI_ENEMY_SPINY;

    AiSimEnemy *e = alloc_enemy_slot(sim);
    if (!e) return;
    init_enemy_entity(e, kind, spawn_x, surf, qe.from_player);
    if (ev && ev->popped_count < 8) {
        ev->popped[ev->popped_count++] = qe;
    }
}

static void kill_mario(AiSim *sim, uint8_t direct_from, AiSimStepEvents *ev) {
    if (direct_from < 35) {
        sim->last_hit_from = direct_from;
        sim->last_hit_frame = sim->frame;
    }
    if (sim->guest_synced && sim->timer_s > 0.0f) {
        // When synchronized to a live CRemotePlayer in guest RAM, authoritative knockout comes from
        // CRemotePlayer's own CMario (MARIO_DEAD -> RPC_TILE_DEATH), except on countdown clock expiry.
        return;
    }
    sim->dead = true;
    uint8_t killer = direct_from;
    if (killer >= 35 && sim->last_hit_from < 35 && sim->frame - sim->last_hit_frame <= 240) {
        killer = sim->last_hit_from;
    }
    sim->killer_id = killer < 35 ? killer : 127;
    if (ev) {
        ev->died = true;
        ev->killer_id = sim->killer_id;
    }
}

void ai_sim_step(AiSim *sim, uint8_t buttons, AiSimStepEvents *ev) {
    if (ev) {
        memset(ev, 0, sizeof *ev);
        ev->killer_id = 127;
    }
    if (sim->dead) return;

    sim->frame++;

    // Escalating SMB35 countdown clock drain ("Hurry Up!")
    sim->hurry_up = sim->frame >= 7200;
    float drain = sim->frame >= 12600 ? (2.2f / 60.0f) : sim->hurry_up ? (1.6f / 60.0f) : (1.0f / 60.0f);
    if (sim->freeze_frames > 0) {
        sim->freeze_frames--;
    } else {
        sim->timer_s -= drain;
        if (sim->timer_s <= 0.0f) {
            sim->timer_s = 0.0f;
            kill_mario(sim, 127, ev);
            return;
        }
    }

    if (sim->invuln_frames > 0) sim->invuln_frames--;
    if (sim->star_frames > 0) sim->star_frames--;
    if (sim->fire_cooldown > 0) sim->fire_cooldown--;

    // Item Roulette completion
    if (sim->roulette_frames > 0 && --sim->roulette_frames == 0) {
        int r = sim_rand_in(&sim->rng, 0, 99);
        uint8_t item = 1;
        if (sim->powerup == AI_POWER_SMALL) {
            item = (r < 55) ? 1 : (r < 80) ? 2 : (r < 92) ? 3 : 4;
        } else {
            item = (r < 35) ? 2 : (r < 68) ? 3 : (r < 92) ? 4 : 1;
        }
        if (ev) ev->item_gained = item;
        if (item == 1) {
            if (sim->powerup == AI_POWER_SMALL) sim->powerup = AI_POWER_SUPER, sim->freeze_frames = 12;
            else sim->timer_s = fminf(sim->timer_s + 5.0f, 400.0f);
        } else if (item == 2) {
            if (sim->powerup < AI_POWER_FIRE) sim->powerup = AI_POWER_FIRE, sim->freeze_frames = 12;
            else sim->timer_s = fminf(sim->timer_s + 5.0f, 400.0f);
        } else if (item == 3) {
            sim->star_frames = 600;
        } else if (item == 4) {
            // POW Block clears active ground/screen threats and sends them to opponents!
            int pow_combo = 0;
            for (int i = 0; i < AI_SIM_MAX_ENEMIES; i++) {
                if (sim->enemies[i].active) {
                    record_enemy_kill(sim, &sim->enemies[i], pow_combo++, ev);
                }
            }
        }
    }

    // Coin pickup cadence while moving forward (simulates question blocks & coin rows)
    if (sim->vx > 1.0f && (sim->frame % 45u) == 0) {
        sim->coins++;
        if ((sim->coins % 10) == 0) sim->timer_s = fminf(sim->timer_s + 1.0f, 400.0f);
    }

    // Horizontal Mario movement
    bool run = (buttons & AI_BTN_RUN) != 0;
    bool left = (buttons & AI_BTN_LEFT) != 0 && !(buttons & AI_BTN_RIGHT);
    bool right = (buttons & AI_BTN_RIGHT) != 0 && !(buttons & AI_BTN_LEFT);
    float max_v = run ? 2.55f : 1.55f;
    float accel = sim->on_ground ? (run ? 0.135f : 0.095f) : (run ? 0.115f : 0.085f);

    if (right) {
        if (sim->vx < 0.0f && sim->on_ground) sim->vx += 0.20f;
        else sim->vx += accel;
        if (sim->vx > max_v) sim->vx = max_v;
    } else if (left) {
        if (sim->vx > 0.0f && sim->on_ground) sim->vx -= 0.20f;
        else sim->vx -= accel;
        if (sim->vx < -max_v) sim->vx = -max_v;
    } else if (sim->on_ground) {
        if (sim->vx > 0.10f) sim->vx -= 0.10f;
        else if (sim->vx < -0.10f) sim->vx += 0.10f;
        else sim->vx = 0.0f;
    }

    // Jump initiation & variable hold
    bool jump_btn = (buttons & AI_BTN_JUMP) != 0;
    if (jump_btn && !sim->prev_jump_btn && sim->on_ground) {
        sim->vy = -(fabsf(sim->vx) > 2.0f ? 5.15f : 4.75f);
        sim->on_ground = false;
        sim->jump_hold = 13;
        sim->stomp_combo = 0;
    }
    sim->prev_jump_btn = jump_btn;

    // Fireball throw on B/Run press
    if (run && !sim->prev_run_btn && sim->powerup == AI_POWER_FIRE && sim->fire_cooldown == 0) {
        for (int i = 0; i < AI_SIM_MAX_FIREBALL; i++) {
            if (!sim->fireballs[i].active) {
                sim->fireballs[i].active = true;
                sim->fireballs[i].x = sim->x + 10.0f;
                sim->fireballs[i].y = sim->y - 12.0f;
                sim->fireballs[i].vx = 4.0f;
                sim->fireballs[i].vy = 1.6f;
                sim->fire_cooldown = 18;
                break;
            }
        }
    }
    sim->prev_run_btn = run;

    // Apply horizontal velocity + step/pipe wall blocking (open air underneath floating spans does not block)
    float head_h = sim->powerup > AI_POWER_SMALL ? 28.0f : 16.0f;
    float prev_y = sim->y;
    float next_x = sim->x + sim->vx;
    if (next_x < 16.0f) next_x = 16.0f, sim->vx = 0.0f;
    int check_col = (int)((next_x + (sim->vx >= 0.0f ? 6.0f : -6.0f)) / AI_SIM_TILE);
    float wall_surf = col_surface_y(sim, check_col);
    float wall_bot = col_bot_y(sim, check_col);
    float wall_cbot = (check_col >= 0 && check_col < AI_SIM_MAP_COLS) ? sim->ceil_y[check_col] : 0.0f;
    float wall_cthk = (check_col >= 0 && check_col < AI_SIM_MAP_COLS && sim->ceil_thick[check_col] > 0.0f)
                    ? sim->ceil_thick[check_col]
                    : 16.0f;
    bool hit_low = (wall_surf < 240.0f && wall_bot > wall_surf + 3.0f && sim->y > wall_surf + 4.0f &&
                    (sim->y - head_h) < wall_bot - 2.0f);
    bool hit_high = (wall_cbot > 16.0f && sim->y > (wall_cbot - wall_cthk) + 4.0f &&
                     (sim->y - head_h) < wall_cbot - 2.0f);
    if (hit_low || hit_high) {
        if (sim->vx > 0.0f) next_x = (float)(check_col * AI_SIM_TILE) - 6.01f;
        else if (sim->vx < 0.0f) next_x = (float)((check_col + 1) * AI_SIM_TILE) + 6.01f;
        sim->vx = 0.0f;
    }
    sim->x = next_x;

    // Vertical gravity & ground landing
    if (!sim->on_ground) {
        if (sim->jump_hold > 0 && jump_btn && sim->vy < 0.0f) {
            sim->vy += 0.19f;
            sim->jump_hold--;
        } else {
            sim->jump_hold = 0;
            sim->vy += 0.43f;
        }
        if (sim->vy > 4.6f) sim->vy = 4.6f;
        sim->y += sim->vy;
        if (sim->vy < 0.0f) {
            int c0 = (int)((sim->x - 4.0f) / AI_SIM_TILE), c1 = (int)((sim->x + 4.0f) / AI_SIM_TILE);
            if (c0 < 0) c0 = 0;
            if (c1 >= AI_SIM_MAP_COLS) c1 = AI_SIM_MAP_COLS - 1;
            float cy = fmaxf(sim->ceil_y[c0], sim->ceil_y[c1]);
            float s0 = col_surface_y(sim, c0), s1 = col_surface_y(sim, c1);
            float b0 = col_bot_y(sim, c0), b1 = col_bot_y(sim, c1);
            if (b0 > s0 + 3.0f && b0 < 216.0f && b0 > cy) cy = b0;
            if (b1 > s1 + 3.0f && b1 < 216.0f && b1 > cy) cy = b1;
            if (cy > 16.0f && (sim->y - head_h) < cy && (prev_y - head_h) >= cy - 8.0f) {
                sim->y = cy + head_h;
                sim->vy = 1.2f;
                sim->jump_hold = 0;
            }
        }
    } else {
        float under = fminf(col_support_y(sim, (int)((sim->x - 4.0f) / AI_SIM_TILE), sim->y),
                            col_support_y(sim, (int)((sim->x + 4.0f) / AI_SIM_TILE), sim->y));
        if (under > sim->y + 1.5f) {
            sim->on_ground = false;
            sim->vy = 0.2f;
        }
    }

    if (!sim->on_ground && sim->vy >= 0.0f) {
        float under = fminf(col_support_y(sim, (int)((sim->x - 4.0f) / AI_SIM_TILE), prev_y),
                            col_support_y(sim, (int)((sim->x + 4.0f) / AI_SIM_TILE), prev_y));
        if (under < 240.0f && prev_y <= under + 5.0f && sim->y >= under) {
            sim->y = under;
            sim->vy = 0.0f;
            sim->on_ground = true;
            sim->jump_hold = 0;
            sim->stomp_combo = 0;
        }
    }

    if (sim->y > 232.0f) {
        kill_mario(sim, 127, ev);
        return;
    }

    // Course clear check (flagpole / castle axe; in guest-synced mode, grid_id transition handles this)
    float gx = sim->goal_x > 160.0f ? sim->goal_x : GOAL_X;
    if (!sim->guest_synced && sim->x >= gx) {
        sim->courses_cleared++;
        sim->course_idx++;
        sim->timer_s = fminf(sim->timer_s + 15.0f, 400.0f);
        sim->coins += 10;
        if (ev) ev->course_cleared = true;
        load_course(sim, sim->courses[sim->course_idx % 35]);
        return;
    }

    // Spawn native course enemies & queued PopEnemy swarm
    if (!sim->guest_synced) {
        spawn_native_up_to(sim, (int)(sim->x / AI_SIM_TILE) + 16);
    }
    pop_queued_enemies(sim, ev);

    // Update fireballs
    for (int f = 0; f < AI_SIM_MAX_FIREBALL; f++) {
        AiFireball *fb = &sim->fireballs[f];
        if (!fb->active) continue;
        fb->x += fb->vx;
        fb->y += fb->vy;
        fb->vy += 0.30f;
        int fc = (int)(fb->x / AI_SIM_TILE);
        float fs = col_surface_y(sim, fc);
        if (fs < 240.0f && fb->y >= fs - 3.0f) {
            if (fb->y > fs + 6.0f) { fb->active = false; continue; }
            fb->y = fs - 3.0f;
            fb->vy = -2.4f;
        }
        if (fb->x > sim->x + 240.0f || fb->y > 240.0f) { fb->active = false; continue; }

        for (int i = 0; i < AI_SIM_MAX_ENEMIES; i++) {
            AiSimEnemy *e = &sim->enemies[i];
            if (!e->active || e->kind == AI_ENEMY_BUZZY || e->kind == AI_ENEMY_PODOBOO ||
                e->kind == AI_ENEMY_BULLET_BILL || e->kind == AI_ENEMY_HAMMER_PROJ)
                continue;
            float hw, hh;
            ai_enemy_half_extents(e->kind, &hw, &hh);
            if (fabsf(fb->x - e->x) <= hw + 4.0f && fabsf(fb->y - e->y) <= hh + 4.0f) {
                fb->active = false;
                if (--e->hp <= 0) record_enemy_kill(sim, e, 1, ev);
                break;
            }
        }
    }

    // Update active enemies & resolve Mario collisions
    float mario_hh = sim->powerup > AI_POWER_SMALL ? 14.0f : 8.0f;
    float mario_cy = sim->y - mario_hh;

    for (int i = 0; i < AI_SIM_MAX_ENEMIES; i++) {
        AiSimEnemy *e = &sim->enemies[i];
        if (!e->active) continue;

        if (e->x < sim->x - 128.0f || e->y > 256.0f) {
            e->active = false;
            continue;
        }

        float hw, hh;
        ai_enemy_half_extents(e->kind, &hw, &hh);

        switch (e->kind) {
        case AI_ENEMY_LAKITU:
            // Hover near Mario's upper viewport and drop Spinies periodically
            if (e->x < sim->x + 32.0f) e->vx = 1.6f;
            else if (e->x > sim->x + 120.0f) e->vx = -1.2f;
            e->x += e->vx;
            if (e->timer > 0 && --e->timer == 0) {
                e->timer = 135;
                AiSimEnemy *sp = alloc_enemy_slot(sim);
                if (sp && sp != e) {
                    init_enemy_entity(sp, AI_ENEMY_SPINY, e->x, BASE_GROUND_Y, e->from_player);
                    sp->y = e->y + 10.0f;
                    sp->vy = 1.0f;
                }
            }
            break;
        case AI_ENEMY_PARATROOPA_FLY:
        case AI_ENEMY_PARATROOPA_R:
            e->x += e->vx;
            e->y = e->anchor_y + sinf((float)(sim->frame + (uint32_t)i * 17u) * 0.07f) * 22.0f;
            break;
        case AI_ENEMY_BLOOPER:
            e->x += (sim->x < e->x ? -0.65f : 0.45f);
            e->y += sinf((float)(sim->frame + (uint32_t)i * 13u) * 0.09f) * 1.4f;
            if (e->y < 64.0f) e->y = 64.0f;
            if (e->y > 168.0f) e->y = 168.0f;
            break;
        case AI_ENEMY_CHEEP:
            e->x += e->vx;
            e->y = e->anchor_y + sinf((float)(sim->frame + (uint32_t)i * 11u) * 0.06f) * 18.0f;
            break;
        case AI_ENEMY_PIRANHA: {
            float phase = sinf((float)(sim->frame + (uint32_t)i * 29u) * 0.045f);
            // Piranhas stay down if Mario stands directly beside the pipe
            if (fabsf(sim->x - e->x) < 22.0f && phase < 0.0f) phase = -1.0f;
            e->y = e->anchor_y - (phase > -0.2f ? (phase + 0.2f) * 16.0f : -12.0f);
            if (e->y > e->anchor_y + 8.0f) continue;  // retracted inside pipe
            break;
        }
        case AI_ENEMY_PODOBOO:
            e->y += e->vy;
            e->vy += 0.22f;
            if (e->y > 224.0f) { e->y = 220.0f; e->vy = -4.8f; }
            break;
        case AI_ENEMY_BULLET_BILL:
        case AI_ENEMY_HAMMER_PROJ:
            e->x += e->vx;
            if (e->kind == AI_ENEMY_HAMMER_PROJ) {
                e->y += e->vy;
                e->vy += 0.22f;
            }
            break;
        default: {
            // Ground walkers, hopping Paratroopas, Hammer Bros, Bowser, and sliding shells
            float nx = e->x + e->vx;
            int ec = (int)((nx + (e->vx >= 0.0f ? hw : -hw)) / AI_SIM_TILE);
            float es = col_surface_y(sim, ec);
            if (es < 240.0f && (e->y + hh) > es + 4.0f) {
                e->vx = -e->vx;
            } else if (e->kind == AI_ENEMY_KOOPA_R && !e->shell_sliding && !e->shell_idle && es > 240.0f) {
                e->vx = -e->vx;  // Red Koopas turn at ledges
            } else {
                e->x = nx;
            }

            float under = col_surface_y(sim, (int)(e->x / AI_SIM_TILE));
            if ((e->y + hh) < under || under > 240.0f) {
                e->vy += 0.35f;
                if (e->vy > 4.2f) e->vy = 4.2f;
                e->y += e->vy;
                if (under < 240.0f && (e->y + hh) >= under) {
                    e->y = under - hh;
                    e->vy = (e->kind == AI_ENEMY_PARATROOPA_G) ? -3.1f : 0.0f;
                }
            } else {
                e->y = under - hh;
                e->vy = (e->kind == AI_ENEMY_PARATROOPA_G) ? -3.1f : 0.0f;
            }

            if ((e->kind == AI_ENEMY_HAMMER_BRO || e->kind == AI_ENEMY_BOWSER) && e->timer > 0 && --e->timer == 0) {
                e->timer = (e->kind == AI_ENEMY_BOWSER) ? 90 : 75;
                if (fabsf(e->x - sim->x) < 190.0f) {
                    AiSimEnemy *pr = alloc_enemy_slot(sim);
                    if (pr && pr != e) {
                        memset(pr, 0, sizeof *pr);
                        pr->active = true;
                        pr->kind = AI_ENEMY_HAMMER_PROJ;
                        pr->from_player = e->from_player;
                        pr->hp = 1;
                        pr->x = e->x - 8.0f;
                        pr->y = e->y - 6.0f;
                        pr->vx = (e->kind == AI_ENEMY_BOWSER) ? -2.2f : -1.7f;
                        pr->vy = (e->kind == AI_ENEMY_BOWSER) ? 0.0f : -3.2f;
                    }
                }
            }

            // Sliding shell chains knock out other enemies!
            if (e->shell_sliding) {
                for (int j = 0; j < AI_SIM_MAX_ENEMIES; j++) {
                    if (j == i || !sim->enemies[j].active || sim->enemies[j].kind == AI_ENEMY_HAMMER_PROJ) continue;
                    if (fabsf(e->x - sim->enemies[j].x) < 12.0f && fabsf(e->y - sim->enemies[j].y) < 14.0f) {
                        if (--sim->enemies[j].hp <= 0) record_enemy_kill(sim, &sim->enemies[j], 2, ev);
                    }
                }
            }
            break;
        }
        }

        if (!e->active) continue;

        // Record close-quarters pressure from opponent-injected enemies for pit-KO attribution
        if (e->from_player < 35 && fabsf(e->x - sim->x) < 28.0f && fabsf(e->y - mario_cy) < 36.0f) {
            sim->last_hit_from = e->from_player;
            sim->last_hit_frame = sim->frame;
        }

        // Mario <-> Enemy AABB check
        if (fabsf(sim->x - e->x) > hw + 6.0f || fabsf(mario_cy - e->y) > hh + mario_hh) continue;

        if (sim->star_frames > 0) {
            record_enemy_kill(sim, e, ++sim->stomp_combo, ev);
            continue;
        }

        if (e->shell_idle) {
            e->shell_idle = false;
            e->shell_sliding = true;
            e->vx = (sim->x <= e->x) ? 3.4f : -3.4f;
            sim->invuln_frames = 8;
            continue;
        }

        bool stomp = ai_enemy_stompable(e->kind, e->shell_sliding) &&
                     (sim->vy > 0.0f || (sim->y - prev_y) > 0.0f || sim->y <= e->y + 2.0f);
        if (stomp) {
            // Matching Switch SMB35 CMario::StompEnemy (0x7000042410): holding/pressing Jump on stomp triggers a full
            // high bounce (vy0 = -5.0 px/f + sustained hold gravity), whereas no Jump gives a low hop (~-3.2 px/f).
            if (jump_btn) {
                sim->vy = -5.10f;
                sim->jump_hold = 12;
            } else {
                sim->vy = -3.70f;
                sim->jump_hold = 0;
            }
            sim->on_ground = false;
            sim->stomp_combo++;
            if (e->kind == AI_ENEMY_PARATROOPA_G || e->kind == AI_ENEMY_PARATROOPA_FLY ||
                e->kind == AI_ENEMY_PARATROOPA_R) {
                e->kind = (e->kind == AI_ENEMY_PARATROOPA_R) ? AI_ENEMY_KOOPA_R : AI_ENEMY_KOOPA_G;
                e->vx = -0.75f;
                e->vy = 0.0f;
                sim->timer_s = fminf(sim->timer_s + 1.0f, 400.0f);
            } else if ((e->kind == AI_ENEMY_KOOPA_G || e->kind == AI_ENEMY_KOOPA_R || e->kind == AI_ENEMY_BUZZY) &&
                       !e->shell_sliding) {
                e->shell_idle = true;
                e->vx = 0.0f;
                sim->timer_s = fminf(sim->timer_s + 1.0f, 400.0f);
            } else {
                record_enemy_kill(sim, e, sim->stomp_combo, ev);
            }
            continue;
        }

        if (sim->invuln_frames > 0) continue;

        if (e->from_player < 35) {
            sim->last_hit_from = e->from_player;
            sim->last_hit_frame = sim->frame;
        }
        if (sim->powerup == AI_POWER_FIRE) {
            sim->powerup = AI_POWER_SUPER;
            sim->invuln_frames = 90;
        } else if (sim->powerup == AI_POWER_SUPER) {
            sim->powerup = AI_POWER_SMALL;
            sim->invuln_frames = 90;
        } else {
            kill_mario(sim, e->from_player, ev);
            return;
        }
    }
}

void ai_sim_observe(const AiSim *sim, int max_enemies, int players_left, int attackers_count, int target_mode,
                    AiObs *out_obs, float out_vec[AI_OBS_DIM]) {
    AiObs local_obs;
    AiObs *obs = out_obs ? out_obs : &local_obs;
    memset(obs, 0, sizeof *obs);

    obs->guest_synced = sim->guest_synced;
    obs->underwater = sim->underwater;
    obs->x = sim->x;
    obs->y = sim->y;
    obs->vx = sim->vx;
    obs->vy = sim->vy;
    int mcol = (int)(sim->x / AI_SIM_TILE);
    obs->ground_y = col_support_y(sim, mcol, sim->y);
    obs->on_ground = sim->on_ground;
    obs->jump_hold_left = sim->jump_hold;
    obs->powerup = sim->star_frames > 0 ? AI_POWER_STAR : sim->powerup;
    obs->invuln_frames = sim->invuln_frames;
    obs->star_frames = sim->star_frames;
    obs->fire_cooldown = sim->fire_cooldown;
    obs->coins = sim->coins;
    obs->timer_s = sim->timer_s;
    obs->hurry_up = sim->hurry_up;
    obs->players_left = players_left;
    obs->attackers_count = attackers_count;
    obs->incoming_queue = sim->q_count;
    obs->target_mode = target_mode;

    obs->next_pit_dx = 999.0f;
    obs->pit_far_wall_h = 0.0f;
    obs->next_wall_dx = 999.0f;
    obs->goal_dx = (sim->goal_x > 160.0f ? sim->goal_x : GOAL_X) - sim->x;

    float head_h = sim->powerup > AI_POWER_SMALL ? 28.0f : 16.0f;
    for (int s = 0; s < AI_PLAN_SLICES; s++) {
        int c = mcol + s - 1;
        if (c < 0) c = 0;
        if (c >= AI_SIM_MAP_COLS) c = AI_SIM_MAP_COLS - 1;
        float gy = sim->ground_y[c];
        float oh = sim->obstacle_h[c];
        float surf = (gy > 240.0f) ? PIT_GROUND_Y : (gy - oh);
        float bot = col_bot_y(sim, c);
        bool pit_at_feet = (gy > 240.0f) || (bot < sim->y - 4.0f);

        obs->plan_surf_y[s] = surf;
        obs->plan_bot_y[s] = bot;
        obs->plan_ceil_y[s] = sim->ceil_y[c];
        obs->plan_ceil_thick[s] = sim->ceil_thick[c];

        if (s < AI_TERRAIN_SLICES) {
            obs->slice_ground_y[s] = pit_at_feet ? PIT_GROUND_Y : gy;
            obs->slice_step_h[s] = pit_at_feet ? 0.0f : oh;
            obs->slice_ceil_y[s] = sim->ceil_y[c];
            obs->slice_pit[s] = pit_at_feet;
        }

        float col_left_dx = (float)(c * AI_SIM_TILE) - sim->x;
        if (s >= 1 && pit_at_feet && obs->next_pit_dx > 900.0f) {
            obs->next_pit_dx = col_left_dx > 0.0f ? col_left_dx : 0.0f;
            int pw = 0;
            while (c + pw < AI_SIM_MAP_COLS &&
                   (sim->ground_y[c + pw] > 240.0f || col_bot_y(sim, c + pw) < sim->y - 4.0f)) {
                pw++;
            }
            obs->next_pit_width = (float)(pw * AI_SIM_TILE);

            // Inspect the landing columns immediately across the gap for blocking pipes or elevated ledges!
            for (int k = 0; k < 2 && c + pw + k < AI_SIM_MAP_COLS; k++) {
                int fc = c + pw + k;
                float fsurf = col_surface_y(sim, fc);
                if (fsurf < 240.0f && (obs->y - fsurf) > obs->pit_far_wall_h) {
                    obs->pit_far_wall_h = obs->y - fsurf;
                }
            }
        }
        float c_bot = sim->ceil_y[c];
        float c_thk = sim->ceil_thick[c] > 0.0f ? sim->ceil_thick[c] : 16.0f;
        bool low_wall = (!pit_at_feet && bot > surf + 3.0f && (obs->y - surf) > 6.0f && (obs->y - head_h) < bot - 2.0f);
        bool high_wall = (c_bot > 16.0f && obs->y > (c_bot - c_thk) + 4.0f && (obs->y - head_h) < c_bot - 2.0f);
        if (s >= 1 && (low_wall || high_wall) && obs->next_wall_dx > 900.0f) {
            obs->next_wall_dx = col_left_dx > 0.0f ? col_left_dx : 0.0f;
            obs->next_wall_h = low_wall ? (obs->y - surf) : (c_bot - (obs->y - head_h));
        }
    }

    // Gather & sort threats by encounter urgency
    AiThreat cand[AI_SIM_MAX_ENEMIES];
    float urg[AI_SIM_MAX_ENEMIES];
    int nc = 0;
    float mario_hh = sim->powerup > AI_POWER_SMALL ? 14.0f : 8.0f;
    float mario_cy = sim->y - mario_hh;

    for (int i = 0; i < AI_SIM_MAX_ENEMIES; i++) {
        const AiSimEnemy *e = &sim->enemies[i];
        if (!e->active) continue;
        float dx = e->x - sim->x;
        if (dx < -48.0f || dx > 208.0f) continue;
        AiThreat t = {0};
        t.kind = e->kind;
        t.dx = dx;
        t.dy = e->y - mario_cy;
        t.vx = e->vx;
        t.vy = e->vy;
        ai_enemy_half_extents(e->kind, &t.half_w, &t.half_h);
        t.lethal_top = sim->underwater || ai_enemy_lethal_top(e->kind);
        t.stompable = !sim->underwater && ai_enemy_stompable(e->kind, e->shell_sliding);
        t.is_shell = e->shell_idle || e->shell_sliding;
        t.is_injected = e->from_player < 35;

        float behind_pen = (dx < -8.0f) ? ((sim->guest_synced && e->vx <= sim->vx) ? 150.0f : 60.0f) : 0.0f;
        float closing = fabsf(dx + (e->vx - sim->vx) * 8.0f) + behind_pen;
        int pos = nc++;
        while (pos > 0 && closing < urg[pos - 1]) {
            cand[pos] = cand[pos - 1];
            urg[pos] = urg[pos - 1];
            pos--;
        }
        cand[pos] = t;
        urg[pos] = closing;
    }

    bool has_proj = false;
    for (int i = 0; i < nc; i++) {
        if (cand[i].kind == AI_ENEMY_HAMMER_PROJ) { has_proj = true; break; }
    }
    int eff_max = (sim->guest_synced && has_proj) ? AI_MAX_OBS_THREATS : max_enemies;
    int cap = eff_max < 0 ? 0 : (eff_max > AI_MAX_OBS_THREATS ? AI_MAX_OBS_THREATS : eff_max);
    obs->num_threats = nc < cap ? nc : cap;
    for (int i = 0; i < obs->num_threats; i++) obs->threats[i] = cand[i];

    if (!out_vec) return;
    memset(out_vec, 0, sizeof(float) * AI_OBS_DIM);

    // [0..15]: Mario kinematics & match resources
    out_vec[0]  = obs->vx / 3.0f;
    out_vec[1]  = obs->vy / 5.0f;
    out_vec[2]  = obs->on_ground ? 1.0f : 0.0f;
    out_vec[3]  = (float)obs->jump_hold_left / 13.0f;
    out_vec[4]  = (sim->powerup == AI_POWER_SMALL) ? 1.0f : 0.0f;
    out_vec[5]  = (sim->powerup == AI_POWER_SUPER) ? 1.0f : 0.0f;
    out_vec[6]  = (sim->powerup == AI_POWER_FIRE) ? 1.0f : 0.0f;
    out_vec[7]  = obs->star_frames > 0 ? 1.0f : 0.0f;
    out_vec[8]  = obs->invuln_frames > 0 ? 1.0f : 0.0f;
    out_vec[9]  = (sim->powerup == AI_POWER_FIRE && obs->fire_cooldown == 0) ? 1.0f : 0.0f;
    out_vec[10] = fminf((float)obs->coins, 40.0f) / 20.0f;
    out_vec[11] = fminf(obs->timer_s, 120.0f) / 60.0f;
    out_vec[12] = obs->hurry_up ? 1.0f : 0.0f;
    out_vec[13] = (float)players_left / 35.0f;
    out_vec[14] = fminf((float)attackers_count, 8.0f) / 4.0f;
    out_vec[15] = fminf((float)obs->incoming_queue, 16.0f) / 8.0f;

    // [16..47]: 12 pit flags + 12 relative step heights + 8 lookahead summary scalars
    for (int s = 0; s < AI_TERRAIN_SLICES; s++) {
        out_vec[16 + s] = obs->slice_pit[s] ? 1.0f : 0.0f;
        float surf = obs->slice_pit[s] ? PIT_GROUND_Y : (obs->slice_ground_y[s] - obs->slice_step_h[s]);
        out_vec[28 + s] = obs->slice_pit[s] ? -1.0f : fmaxf(-1.5f, fminf(1.5f, (obs->y - surf) / 64.0f));
    }
    // [40..47]: proximity-encoded pit/wall sensors (0 = safe/none, 1 = right at ledge/wall) + elevation + sub-tile X
    out_vec[40] = obs->next_pit_dx < 176.0f ? (1.0f - obs->next_pit_dx / 176.0f) : 0.0f;
    out_vec[41] = obs->next_pit_dx <= 18.0f ? 1.0f : (obs->next_pit_dx <= 44.0f ? 0.4f : 0.0f);
    out_vec[42] = obs->next_pit_dx < 176.0f ? fminf(obs->next_pit_width, 96.0f) / 64.0f : 0.0f;
    out_vec[43] = obs->next_wall_dx < 176.0f ? (1.0f - obs->next_wall_dx / 176.0f) : 0.0f;
    out_vec[44] = obs->next_wall_dx <= 16.0f ? 1.0f : (obs->next_wall_dx <= 40.0f ? 0.4f : 0.0f);
    out_vec[45] = obs->next_wall_dx < 176.0f ? fminf(obs->next_wall_h, 64.0f) / 48.0f : 0.0f;
    out_vec[46] = (BASE_GROUND_Y - obs->y) / 64.0f;
    out_vec[47] = fmodf(obs->x, (float)AI_SIM_TILE) / (float)AI_SIM_TILE;

    // [48..95]: up to 8 dynamic threats x 6 features (explicit presence flag + non-zero empty distance)
    for (int i = 0; i < AI_MAX_OBS_THREATS; i++) {
        int base = 48 + i * 6;
        if (i < obs->num_threats) {
            const AiThreat *t = &obs->threats[i];
            out_vec[base + 0] = 1.0f;
            out_vec[base + 1] = t->dx / 160.0f;
            out_vec[base + 2] = t->dy / 96.0f;
            out_vec[base + 3] = (t->vx - obs->vx) / 4.0f;
            out_vec[base + 4] = t->stompable ? 1.0f : 0.0f;
            out_vec[base + 5] = t->lethal_top ? 1.0f : (t->is_shell ? 0.5f : 0.0f);
        } else {
            out_vec[base + 0] = 0.0f;
            out_vec[base + 1] = 1.5f;  // far ahead when slot is empty, never 0.0 (on Mario)
        }
    }
}
