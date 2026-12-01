// Persistent 4-thread parallel worker pool stepping up to 34 local AI opponents concurrently.
#include "ai_pool.h"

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

static void step_single_bot(AiBotSlot *slot, int frames, int players_left, const uint8_t attackers[35]) {
    memset(&slot->tick_ev, 0, sizeof slot->tick_ev);
    slot->tick_ev.killer_id = 127;
    slot->frame_buttons_count = 0;
    if (!slot->active || slot->sim.dead || frames <= 0) return;
    if (frames > AI_MAX_STEP_FRAMES) frames = AI_MAX_STEP_FRAMES;

    int pid = slot->player_id;
    int atk_cnt = (pid >= 0 && pid < 35 && attackers) ? attackers[pid] : 0;

    for (int f = 0; f < frames && !slot->sim.dead; f++) {
        // Track genuine forward progress past obstacles (never reset during leftward unstick backsteps)
        bool trying_right = slot->current_action >= ACT_RIGHT_WALK && slot->current_action <= ACT_RIGHT_RUN_JUMP_HIGH;
        if (slot->sim.x > slot->last_progress_x + 4.0f || slot->sim.x < slot->last_progress_x - 96.0f ||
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
        bool rising_high_jump = false;
        if (is_high_jump_action(slot->current_action)) {
            if (slot->sim.guest_synced) {
                rising_high_jump = (slot->jump_hold_sent > 0 && slot->jump_hold_sent < 26) &&
                                   (slot->jump_hold_sent < 8 || (!slot->sim.on_ground && slot->sim.vy <= 0.10f));
            } else {
                rising_high_jump = !slot->sim.on_ground && slot->sim.vy < -0.05f && slot->action_age < 20;
            }
        }

        if (!rising_high_jump && (slot->action_age == 0 || slot->action_age >= slot->persona.decision_period)) {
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
        if (slot->sim.guest_synced && rising_high_jump) {
            btns |= AI_BTN_JUMP;
        }

        // Automatic pipe/step unstick maneuver: 24-frame run-back (~48 px) + 16-frame sprint run-up + 26-frame high jump
        uint16_t unstick_thr = slot->sim.guest_synced ? 24 : 26;
        if (slot->stuck_frames >= unstick_thr) {
            uint8_t phase = (uint8_t)((slot->stuck_frames - unstick_thr) % 70u);
            if (phase < 24) {
                btns = AI_BTN_LEFT | AI_BTN_RUN;
            } else if (phase < 40) {
                btns = AI_BTN_RIGHT | AI_BTN_RUN;
            } else if (phase < 66) {
                btns = AI_BTN_RIGHT | AI_BTN_RUN | AI_BTN_JUMP;
            } else {
                btns = AI_BTN_RIGHT | AI_BTN_RUN;
            }
        }

        if (slot->sim.guest_synced) {
            // Release JUMP cleanly at apex / after landing (never yank JUMP during the first 8 queued takeoff frames!)
            if (slot->jump_cooldown > 0) {
                btns &= (uint8_t)~AI_BTN_JUMP;
                slot->jump_cooldown--;
                slot->jump_hold_sent = 0;
            } else if (slot->jump_hold_sent > 0 && !(btns & AI_BTN_JUMP)) {
                slot->jump_cooldown = 3;
                slot->jump_hold_sent = 0;
            } else if ((btns & AI_BTN_JUMP) && slot->jump_hold_sent >= 10 &&
                       ((slot->sim.on_ground && slot->sim.vy >= -0.1f) || slot->jump_hold_sent >= 28)) {
                btns &= (uint8_t)~AI_BTN_JUMP;
                slot->jump_cooldown = 3;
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
