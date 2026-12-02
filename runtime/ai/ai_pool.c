// Persistent 4-thread parallel worker pool stepping up to 34 local AI opponents concurrently.
#include "ai_pool.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define AI_POOL_WORKERS 3  // 3 background threads + calling thread = 4 concurrent workers

struct AiMatchPool {
    pthread_mutex_t lk;
    pthread_cond_t cv_start;
    pthread_cond_t cv_done;
    pthread_t threads[AI_POOL_WORKERS];

    uint64_t job_gen;
    int pending_workers;

    AiBotSlot *slots;
    int nslots;
    int frames_to_step;
    int players_left;
    uint8_t attackers[35];
    _Atomic int next_idx;
};

static void merge_step_events(AiSimStepEvents *dst, const AiSimStepEvents *src) {
    for (int i = 0; i < src->defeated_count && dst->defeated_count < 16; i++) {
        dst->defeated_kinds[dst->defeated_count++] = src->defeated_kinds[i];
    }
    for (int i = 0; i < src->popped_count && dst->popped_count < 8; i++) {
        dst->popped[dst->popped_count++] = src->popped[i];
    }
    if (src->used_roulette) dst->used_roulette = true;
    if (src->item_gained) dst->item_gained = src->item_gained;
    if (src->course_cleared) dst->course_cleared = true;
    if (src->died) {
        dst->died = true;
        dst->killer_id = src->killer_id;
    }
}

static inline bool is_high_jump_action(uint8_t act) {
    return act == ACT_RIGHT_JUMP_HIGH || act == ACT_RIGHT_RUN_JUMP_HIGH || act == ACT_LEFT_JUMP;
}

static bool has_spring_chasm(const AiSim *sim) {
    if (!sim->guest_synced) return false;
    int mc = (int)(sim->x / AI_SIM_TILE);
    // Keep holding JUMP while super-bouncing upward across the chasm right after leaving the springboard
    if (!sim->on_ground && sim->vy < -0.2f && mc >= 1 && mc < AI_SIM_MAP_COLS && sim->ground_y[mc] > 240.0f) {
        for (int back = 1; back <= 4 && mc - back >= 0; back++) {
            if (sim->obstacle_h[mc - back] >= 24.0f) return true;
        }
    }
    if (sim->y < 144.0f) return false;
    bool on_spring = (mc - 1 >= 0 && mc - 1 < AI_SIM_MAP_COLS && sim->obstacle_h[mc - 1] >= 24.0f && !sim->on_ground) ||
                     (mc >= 0 && mc < AI_SIM_MAP_COLS && sim->obstacle_h[mc] >= 24.0f) ||
                     (mc + 1 >= 0 && mc + 1 < AI_SIM_MAP_COLS && sim->obstacle_h[mc + 1] >= 24.0f);
    if (!on_spring) return false;
    for (int dc = 0; dc <= 5 && mc + dc < AI_SIM_MAP_COLS; dc++) {
        float gy = sim->ground_y[mc + dc];
        if (gy > 240.0f && dc + 2 <= 7 && mc + dc + 2 < AI_SIM_MAP_COLS && sim->ground_y[mc + dc + 2] > 240.0f) {
            return true;  // >= 3-tile chasm past step/springboard (e.g. 3-1 x=2024)
        }
        if (gy < 240.0f && sim->bot_y[mc + dc] > 200.0f && (sim->y - (gy - sim->obstacle_h[mc + dc])) > 68.0f) {
            return true;
        }
    }
    return false;
}

static bool has_imminent_stomp(const AiSim *sim) {
    if (sim->on_ground || sim->vy < 0.0f) return false;
    float pred_mx = sim->x + sim->vx * 3.5f;
    int mc = (int)(pred_mx / AI_SIM_TILE);
    float gsurf = (mc >= 0 && mc < AI_SIM_MAP_COLS && sim->ground_y[mc] < 240.0f && sim->y <= sim->bot_y[mc] + 4.0f)
                ? (sim->ground_y[mc] - sim->obstacle_h[mc])
                : 320.0f;
    for (int i = 0; i < AI_SIM_MAX_ENEMIES; i++) {
        const AiSimEnemy *e = &sim->enemies[i];
        if (!e->active || !ai_enemy_stompable(e->kind, e->shell_sliding) || ai_enemy_lethal_top(e->kind)) continue;
        float pred_ex = e->x + e->vx * 3.5f;
        float dy = e->y - sim->y;
        bool airborne_enemy = (gsurf > 240.0f) || (e->y < gsurf - 12.0f);
        float max_dx = airborne_enemy ? 18.0f : 11.5f;
        float min_dy = airborne_enemy ? -4.0f : 0.0f;
        float max_dy = airborne_enemy ? 28.0f : 24.0f;
        if (fabsf(pred_ex - pred_mx) <= max_dx && dy >= min_dy && dy <= max_dy) {
            return true;
        }
    }
    return false;
}

static bool has_imminent_ground_threat(const AiSim *sim) {
    if (!sim->on_ground) return false;
    for (int i = 0; i < AI_SIM_MAX_ENEMIES; i++) {
        const AiSimEnemy *e = &sim->enemies[i];
        if (!e->active) continue;
        float dx = e->x - sim->x;
        if (dx >= -10.0f && dx <= 48.0f && fabsf(e->y - (sim->y - 8.0f)) <= 28.0f) return true;
    }
    return false;
}

static bool has_imminent_gap_or_pipe(const AiSim *sim) {
    if (!sim->on_ground) return false;
    int mcol = (int)(sim->x / AI_SIM_TILE);
    for (int dc = 0; dc <= 4; dc++) {
        int c = mcol + dc;
        if (c < 0 || c >= AI_SIM_MAP_COLS) continue;
        float gy = sim->ground_y[c];
        float bot = sim->bot_y[c] > 16.0f ? sim->bot_y[c] : 240.0f;
        if (gy > 240.0f || bot < sim->y - 4.0f) return true;
        float surf = gy - sim->obstacle_h[c];
        if ((sim->y - surf) >= 16.0f) return true;
    }
    return false;
}

static void step_single_bot(AiBotSlot *slot, int frames, int players_left, const uint8_t attackers[35]) {
    memset(&slot->tick_ev, 0, sizeof slot->tick_ev);
    slot->tick_ev.killer_id = 127;
    slot->frame_buttons_count = 0;
    if (!slot->active || slot->sim.dead || frames <= 0) return;
    if (frames > AI_MAX_STEP_FRAMES) frames = AI_MAX_STEP_FRAMES;

    int pid = slot->player_id;
    int atk_cnt = (pid >= 0 && pid < 35 && attackers) ? attackers[pid] : 0;

    if (slot->sim.frame == 0) slot->was_on_ground = slot->sim.on_ground;
    for (int f = 0; f < frames && !slot->sim.dead; f++) {
        bool just_landed = slot->sim.guest_synced && !slot->was_on_ground && slot->sim.on_ground;
        slot->was_on_ground = slot->sim.on_ground;
        // Track genuine forward progress past obstacles (never reset during leftward unstick backsteps)
        bool trying_right = slot->current_action >= ACT_RIGHT_WALK && slot->current_action <= ACT_RIGHT_RUN_JUMP_HIGH;
        if (slot->sim.x < 56.0f && slot->stuck_frames > 0 && slot->sim.vx > 0.2f) {
            slot->stuck_frames = 0;
            slot->last_progress_x = slot->sim.x;
        } else if (slot->sim.x > slot->last_progress_x + 4.0f || slot->sim.x < slot->last_progress_x - 96.0f ||
                   (!slot->sim.guest_synced && !trying_right)) {
            if (slot->sim.x > slot->last_progress_x + 4.0f || slot->sim.x < slot->last_progress_x - 96.0f) {
                slot->last_progress_x = slot->sim.x;
            }
            slot->stuck_frames = 0;
        } else if ((slot->sim.on_ground || slot->sim.guest_synced) && slot->stuck_frames < 2000) {
            slot->stuck_frames++;
        }

        // Sustain Jump across the ~3-frame CRemotePlayer queue lead + full NES upward ascent (~24-28 frames)
        // so 2-, 3-, and 4-tile (64 px) green pipes and wide cliffs clear cleanly on the first jump.
        bool forward_high_jump = (slot->current_action == ACT_RIGHT_JUMP_HIGH ||
                                  slot->current_action == ACT_RIGHT_RUN_JUMP_HIGH);
        bool any_jump_act = is_high_jump_action(slot->current_action) ||
                            slot->current_action == ACT_RIGHT_JUMP_SHORT ||
                            slot->current_action == ACT_RIGHT_RUN_JUMP_SHORT;
        bool rising_high_jump = false;
        if (!slot->sim.underwater && any_jump_act) {
            if (slot->sim.guest_synced) {
                int min_lock = forward_high_jump ? 11 : 5;
                int max_lock = forward_high_jump ? 26 : (is_high_jump_action(slot->current_action) ? 10 : 5);
                rising_high_jump = (slot->jump_hold_sent > 0 && slot->jump_hold_sent < max_lock) &&
                                   (slot->jump_hold_sent < min_lock ||
                                    (forward_high_jump && !slot->sim.on_ground && slot->sim.vy <= 0.10f));
            } else if (is_high_jump_action(slot->current_action)) {
                rising_high_jump = !slot->sim.on_ground && slot->sim.vy < -0.05f && slot->action_age < 20;
            }
        }

        // Re-evaluate immediately when descending onto a stompable enemy or approaching a live gap/pipe takeoff zone
        // so bots never march blindly off a ledge between decision_period ticks.
        bool imminent_stomp = !rising_high_jump && has_imminent_stomp(&slot->sim);
        bool stomp_window = slot->persona.tier >= AI_TIER_CASUAL && slot->action_age >= 2 && imminent_stomp;
        uint8_t gap_react = slot->persona.tier >= AI_TIER_REGULAR ? 1 : 2;
        bool gap_window = slot->sim.guest_synced && !rising_high_jump &&
                          slot->action_age >= gap_react &&
                          (has_imminent_gap_or_pipe(&slot->sim) || has_imminent_ground_threat(&slot->sim));

        if (!rising_high_jump &&
            (slot->action_age == 0 || slot->action_age >= slot->persona.decision_period || stomp_window || gap_window || just_landed)) {
            AiObs obs;
            float obs_vec[AI_OBS_DIM];
            ai_sim_observe(&slot->sim, slot->persona.max_tracked_enemies, players_left, atk_cnt,
                           slot->target_mode, &obs, obs_vec);
            AiDecision dec = ai_decide(&obs, obs_vec, &slot->persona, &slot->rng);
            slot->current_action = dec.action;
            slot->action_age = 0;

            if (dec.use_roulette && ai_sim_trigger_roulette(&slot->sim)) {
                slot->tick_ev.used_roulette = true;
            }
            if (dec.new_target_mode >= 0 && slot->since_retarget >= slot->persona.retarget_frames) {
                slot->target_mode = (uint8_t)dec.new_target_mode;
                slot->since_retarget = 0;
            }
        }

        uint8_t btns = ai_action_to_buttons(slot->current_action, slot->action_age, slot->sim.frame);
        if (slot->sim.underwater) {
            bool swim_act = (slot->current_action == ACT_LEFT_JUMP ||
                             slot->current_action == ACT_RIGHT_JUMP_SHORT ||
                             slot->current_action == ACT_RIGHT_JUMP_HIGH ||
                             slot->current_action == ACT_RIGHT_RUN_JUMP_SHORT ||
                             slot->current_action == ACT_RIGHT_RUN_JUMP_HIGH);
            if (swim_act) {
                uint32_t period = is_high_jump_action(slot->current_action) ? 5u : 9u;
                if ((slot->sim.frame % period) < 2u) btns |= AI_BTN_JUMP;
                else btns &= (uint8_t)~AI_BTN_JUMP;
            }
        } else if (slot->sim.guest_synced && rising_high_jump) {
            btns |= AI_BTN_JUMP;
        }

        // Automatic pipe/step unstick maneuver (safe on narrow islands: never backstep blindly into an open pit!)
        int mcol_now = (int)(slot->sim.x / AI_SIM_TILE);
        bool pit_ahead_1 = (mcol_now + 1 < AI_SIM_MAP_COLS) &&
                           (slot->sim.ground_y[mcol_now + 1] > 240.0f || slot->sim.bot_y[mcol_now + 1] < slot->sim.y - 4.0f);
        bool pit_behind_1 = (mcol_now - 1 >= 0) &&
                            (slot->sim.ground_y[mcol_now - 1] > 240.0f || slot->sim.bot_y[mcol_now - 1] < slot->sim.y - 4.0f);
        uint16_t unstick_thr = slot->sim.guest_synced ? (pit_ahead_1 ? 110 : 72) : 26;
        if (slot->stuck_frames >= unstick_thr + 280u) {
            slot->stuck_frames = unstick_thr;  // wrap cleanly so phase never freezes at a fixed counter cap
        }
        if (slot->stuck_frames >= unstick_thr) {
            uint8_t phase = (uint8_t)((slot->stuck_frames - unstick_thr) % 70u);
            uint8_t cycle = (uint8_t)(((slot->stuck_frames - unstick_thr) / 70u) & 1u);
            bool near_goal_pipe = slot->sim.guest_synced && slot->sim.goal_x > 160.0f &&
                                  (slot->sim.goal_x - slot->sim.x) < 360.0f;
            if (slot->sim.underwater) {
                if (phase < 38) btns = AI_BTN_RIGHT | AI_BTN_DOWN;
                else btns = AI_BTN_RIGHT | ((phase & 3u) < 2u ? AI_BTN_JUMP : 0);
            } else if (phase < 24) {
                btns = pit_behind_1 ? 0 : (AI_BTN_LEFT | AI_BTN_RUN);
            } else if (near_goal_pipe && cycle == 1u && phase < 56) {
                // Near course exit (e.g. 1-2 x=2656, 4-2), alternate holding RIGHT without JUMP to enter horizontal exit pipes
                btns = AI_BTN_RIGHT | AI_BTN_RUN;
            } else if (phase < 28) {
                btns = AI_BTN_RIGHT | AI_BTN_RUN;
                slot->jump_cooldown = 0;
            } else if (phase < 55) {
                btns = AI_BTN_RIGHT | AI_BTN_RUN | AI_BTN_JUMP;
            } else {
                btns = AI_BTN_RIGHT | AI_BTN_RUN;
            }
        }

        if (slot->sim.guest_synced && !slot->sim.underwater && has_spring_chasm(&slot->sim)) {
            // Switch CJumpTable requires a 0->1 rising edge on JUMP during compression and solid JUMP held
            // throughout release & upward flight to grant the 128 px super bounce over wide chasms (e.g. 3-1 x=2024).
            bool arm_release = (slot->sim.vy >= 0.0f) && ((slot->sim.frame % 3u) == 0u);
            btns = AI_BTN_RIGHT | AI_BTN_RUN | (arm_release ? 0 : AI_BTN_JUMP);
            slot->jump_cooldown = 0;
            slot->jump_hold_sent = ((btns & AI_BTN_JUMP) != 0) ? 1 : 0;
        } else if (slot->sim.guest_synced && !slot->sim.underwater) {
            if (imminent_stomp && !slot->sim.on_ground) {
                // Switch CMario::StompEnemy checks (held | pressed) & 0x11, so never suppress airborne stomp-jumps
                slot->jump_cooldown = 0;
            }
            uint8_t cd_len = has_imminent_gap_or_pipe(&slot->sim) ? 1 : 2;
            // Release JUMP cleanly once descending in mid-air and never carry a stale JUMP=1 across touchdown,
            // guaranteeing JUMP=0 settles BEFORE or ON landing for instant 0->1 re-jumps!
            bool short_hop_act = (slot->current_action == ACT_RIGHT_JUMP_SHORT ||
                                  slot->current_action == ACT_RIGHT_RUN_JUMP_SHORT);
            if (slot->jump_cooldown > 0) {
                btns &= (uint8_t)~AI_BTN_JUMP;
                slot->jump_cooldown--;
                slot->jump_hold_sent = 0;
            } else if (!slot->sim.on_ground && slot->sim.vy > 0.75f && !imminent_stomp && slot->jump_hold_sent == 0) {
                btns &= (uint8_t)~AI_BTN_JUMP;
            } else if (slot->jump_hold_sent > 0 && !(btns & AI_BTN_JUMP)) {
                slot->jump_cooldown = cd_len;
                slot->jump_hold_sent = 0;
            } else if ((btns & AI_BTN_JUMP) && short_hop_act && slot->jump_hold_sent >= 5 && !imminent_stomp) {
                btns &= (uint8_t)~AI_BTN_JUMP;
                slot->jump_cooldown = cd_len;
                slot->jump_hold_sent = 0;
            } else if ((btns & AI_BTN_JUMP) && slot->jump_hold_sent >= 9 &&
                       ((!slot->sim.on_ground && slot->sim.vy > 1.0f && !imminent_stomp) ||
                        (slot->jump_hold_sent >= 12 && slot->sim.on_ground && slot->sim.vy >= -0.1f) ||
                        slot->jump_hold_sent >= 28)) {
                btns &= (uint8_t)~AI_BTN_JUMP;
                slot->jump_cooldown = cd_len;
                slot->jump_hold_sent = 0;
            } else if (btns & AI_BTN_JUMP) {
                if (slot->jump_hold_sent < 250) slot->jump_hold_sent++;
            }
        } else if (slot->sim.on_ground && slot->sim.prev_jump_btn && (btns & AI_BTN_JUMP)) {
            btns &= (uint8_t)~AI_BTN_JUMP;
        }

        slot->frame_buttons[slot->frame_buttons_count++] = btns;

        AiSimStepEvents ev;
        ai_sim_step(&slot->sim, btns, &ev);
        merge_step_events(&slot->tick_ev, &ev);

        if (slot->action_age < 250) slot->action_age++;
        if (slot->since_retarget < 60000) slot->since_retarget++;
    }

    if (slot->sim.dead) slot->active = false;
}

static void drain_pool_work(AiMatchPool *pool) {
    for (;;) {
        int i = atomic_fetch_add_explicit(&pool->next_idx, 1, memory_order_relaxed);
        if (i >= pool->nslots) break;
        step_single_bot(&pool->slots[i], pool->frames_to_step, pool->players_left, pool->attackers);
    }
}

static void *pool_worker_main(void *arg) {
    AiMatchPool *pool = arg;
    uint64_t seen_gen = 0;
    pthread_mutex_lock(&pool->lk);
    for (;;) {
        while (pool->job_gen == seen_gen) {
            pthread_cond_wait(&pool->cv_start, &pool->lk);
        }
        seen_gen = pool->job_gen;
        pthread_mutex_unlock(&pool->lk);

        drain_pool_work(pool);

        pthread_mutex_lock(&pool->lk);
        if (--pool->pending_workers == 0) {
            pthread_cond_signal(&pool->cv_done);
        }
    }
    return NULL;
}

static AiMatchPool *g_pool;
static pthread_once_t g_pool_once = PTHREAD_ONCE_INIT;

static void init_global_pool(void) {
    AiMatchPool *p = calloc(1, sizeof *p);
    pthread_mutex_init(&p->lk, NULL);
    pthread_cond_init(&p->cv_start, NULL);
    pthread_cond_init(&p->cv_done, NULL);
    for (int i = 0; i < AI_POOL_WORKERS; i++) {
        pthread_create(&p->threads[i], NULL, pool_worker_main, p);
        pthread_detach(p->threads[i]);
    }
    g_pool = p;
}

AiMatchPool *ai_pool_acquire(void) {
    pthread_once(&g_pool_once, init_global_pool);
    return g_pool;
}

void ai_pool_step_bots(AiMatchPool *pool, AiBotSlot *slots, int nslots, int frames_to_step,
                       int players_left, const uint8_t attackers_per_id[35]) {
    if (!slots || nslots <= 0 || frames_to_step <= 0) return;
    if (!pool || nslots == 1) {
        for (int i = 0; i < nslots; i++) {
            step_single_bot(&slots[i], frames_to_step, players_left, attackers_per_id);
        }
        return;
    }

    pthread_mutex_lock(&pool->lk);
    pool->slots = slots;
    pool->nslots = nslots;
    pool->frames_to_step = frames_to_step;
    pool->players_left = players_left;
    if (attackers_per_id) memcpy(pool->attackers, attackers_per_id, 35);
    else memset(pool->attackers, 0, 35);
    atomic_store_explicit(&pool->next_idx, 0, memory_order_relaxed);
    pool->pending_workers = AI_POOL_WORKERS;
    pool->job_gen++;
    pthread_cond_broadcast(&pool->cv_start);
    pthread_mutex_unlock(&pool->lk);

    drain_pool_work(pool);

    pthread_mutex_lock(&pool->lk);
    while (pool->pending_workers > 0) {
        pthread_cond_wait(&pool->cv_done, &pool->lk);
    }
    pthread_mutex_unlock(&pool->lk);
}
