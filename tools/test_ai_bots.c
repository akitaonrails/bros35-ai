// Automated tests & parallel latency benchmark for runtime/ai/ (34-bot SMB35 AI engine, swarm reactivity, personas).
#include "ai/ai_mlp.h"
#include "ai/ai_pool.h"
#include "ai/ai_sim.h"
#include "ai/ai_types.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            exit(1);                                                                  \
        }                                                                             \
    } while (0)

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static uint32_t test_rng(uint64_t *s) {
    *s ^= *s >> 12;
    *s ^= *s << 25;
    *s ^= *s >> 27;
    return (uint32_t)((*s * 0x2545F4914F6CDD1Dull) >> 32);
}

// 1. Verify all course archetypes (Overworld, Underground, Athletic, Castle+Bowser, Underwater, World 8) are playable.
static void test_course_archetypes_and_oracle(void) {
    static const uint8_t k_test_courses[] = {0, 1, 2, 3, 5, 15, 28, 31};  // 1-1, 1-2, 1-3, 1-4, 2-2, 4-4, 8-1, 8-4
    int cleared = 0;

    for (size_t ci = 0; ci < sizeof k_test_courses; ci++) {
        uint8_t clist[35];
        for (int i = 0; i < 35; i++) clist[i] = k_test_courses[ci];

        AiSim sim;
        ai_sim_init(&sim, clist, AI_POWER_FIRE, 0x1000ull + ci);
        uint8_t act = ACT_RIGHT_RUN;
        int age = 0;

        for (int f = 0; f < 3200 && !sim.dead && sim.courses_cleared == 0; f++) {
            if ((f % 3) == 0) {
                AiObs obs;
                ai_sim_observe(&sim, AI_MAX_OBS_THREATS, 35, 0, AI_TARGET_RANDOM, &obs, NULL);
                act = ai_oracle_best_action(&obs, NULL);
                age = 0;
            }
            uint8_t btns = ai_action_to_buttons(act, age++, sim.frame);
            if (sim.on_ground && sim.prev_jump_btn && (btns & AI_BTN_JUMP)) btns &= (uint8_t)~AI_BTN_JUMP;
            AiSimStepEvents ev;
            ai_sim_step(&sim, btns, &ev);
        }
        if (sim.courses_cleared >= 1) cleared++;
    }

    CHECK(cleared >= 7);
    printf("PASS  course archetypes & Expert Oracle (%d/%zu courses cleared cleanly)\n",
           cleared, sizeof k_test_courses);
}

// 2. Prove reactive adaptation to 0x, 1x, 3x, and 5x PopEnemy swarms vs. a rigid memorized-cadence runner.
static void test_dynamic_swarm_reactivity(void) {
    static const uint8_t k_swarm_kinds[8] = {
        AI_ENEMY_GOOMBA, AI_ENEMY_KOOPA_G, AI_ENEMY_SPINY, AI_ENEMY_LAKITU,
        AI_ENEMY_HAMMER_BRO, AI_ENEMY_BUZZY, AI_ENEMY_BULLET_BILL, AI_ENEMY_PARATROOPA_G,
    };
    const int mults[4] = {0, 1, 3, 5};
    const int trials = 12;
    const int max_frames = 2400;  // 40 seconds per trial

    for (int mi = 0; mi < 4; mi++) {
        int mult = mults[mi];
        double ai_frames_sum = 0.0, rigid_frames_sum = 0.0;
        int ai_injected_kills = 0;

        for (int t = 0; t < trials; t++) {
            uint8_t clist[35];
            for (int i = 0; i < 35; i++) clist[i] = (uint8_t)((t + i) & 31);

            AiSim ai_sim, rigid_sim;
            ai_sim_init(&ai_sim, clist, AI_POWER_SUPER, 0x5500ull + (uint64_t)t * 37u);
            ai_sim_init(&rigid_sim, clist, AI_POWER_SUPER, 0x5500ull + (uint64_t)t * 37u);

            AiPersona strong;
            ai_persona_init(&strong, 0, AI_DIFF_CHALLENGING, 0x9999ull + (uint64_t)t);
            strong.tier = AI_TIER_STRONG;
            strong.horizon_frames = 36;
            strong.max_tracked_enemies = 8;
            strong.decision_period = 3;
            strong.temperature = 0.12f;
            strong.mlp_blend = 0.18f;
            strong.hesitation_prob = 0.0f;
            strong.stomp_greed = 1.60f;

            uint64_t inject_rng = 0xBEEF0000ull + (uint64_t)(mi * 100 + t);
            uint64_t dec_rng = 0xCAFE0000ull + (uint64_t)t;
            uint8_t cur_act = ACT_RIGHT_RUN;
            int act_age = 0;

            for (int f = 0; f < max_frames; f++) {
                // Inject identical PopEnemy waves into both the reactive AI and the rigid runner
                if (mult > 0 && (f % (150 / mult)) == 20) {
                    uint8_t kind = k_swarm_kinds[test_rng(&inject_rng) & 7u];
                    if (!ai_sim.dead) ai_sim_enqueue_enemy(&ai_sim, kind, 1);
                    if (!rigid_sim.dead) ai_sim_enqueue_enemy(&rigid_sim, kind, 1);
                }

                if (!ai_sim.dead) {
                    if (act_age == 0 || act_age >= strong.decision_period) {
                        AiObs obs;
                        float vec[AI_OBS_DIM];
                        ai_sim_observe(&ai_sim, strong.max_tracked_enemies, 25, mult, AI_TARGET_ATTACKERS, &obs, vec);
                        AiDecision d = ai_decide(&obs, vec, &strong, &dec_rng);
                        cur_act = d.action;
                        act_age = 0;
                        if (d.use_roulette) ai_sim_trigger_roulette(&ai_sim);
                    }
                    uint8_t btns = ai_action_to_buttons(cur_act, act_age++, ai_sim.frame);
                    if (ai_sim.on_ground && ai_sim.prev_jump_btn && (btns & AI_BTN_JUMP)) btns &= (uint8_t)~AI_BTN_JUMP;
                    ai_sim_step(&ai_sim, btns, NULL);
                }

                if (!rigid_sim.dead) {
                    // Rigid blind speedrunner: holds Right+Run and jumps on a fixed timer without reading threats
                    uint8_t rbtns = AI_BTN_RIGHT | AI_BTN_RUN | ((f % 46) < 11 ? AI_BTN_JUMP : 0);
                    ai_sim_step(&rigid_sim, rbtns, NULL);
                }
            }

            ai_frames_sum += (double)ai_sim.frame;
            rigid_frames_sum += (double)rigid_sim.frame;
            ai_injected_kills += ai_sim.injected_kills;
        }

        double ai_avg = ai_frames_sum / trials;
        double rigid_avg = rigid_frames_sum / trials;
        if (mult <= 3) {
            CHECK(ai_avg > rigid_avg * 4.0);
            CHECK(ai_avg >= 1450.0);
        } else {
            CHECK(ai_avg > rigid_avg * 2.1);
            CHECK(ai_avg >= 700.0);
        }
        if (mult > 0) CHECK(ai_injected_kills >= mult * 10);

        printf("PASS  swarm reactivity %dx: reactive AI %.0f frames (%d injected KOs) vs rigid %.0f frames\n",
               mult, ai_avg, ai_injected_kills, rigid_avg);
    }
}

// 3. Verify amateur persona skill ordering (Strong > Regular > Casual > Rookie) and unique 34-bot names.
static void test_persona_skill_hierarchy_and_names(void) {
    char names[34][34];
    for (int s = 0; s < 34; s++) {
        ai_persona_name(s, (uint8_t)(s & 3), 0x20261130ull, names[s]);
        CHECK(strlen(names[s]) >= 3 && strlen(names[s]) <= 10);
        for (int prev = 0; prev < s; prev++) {
            CHECK(strcmp(names[s], names[prev]) != 0);
        }
    }

    double tier_score[4] = {0};
    const int trials = 24;

    for (int tier = 0; tier < 4; tier++) {
        for (int t = 0; t < trials; t++) {
            AiPersona p;
            ai_persona_init(&p, t, AI_DIFF_AMATEUR_MIX, 0x7777ull + (uint64_t)t);
            // Pin exact tier while preserving tier-specific parameter ranges
            p.tier = (uint8_t)tier;
            if (tier == AI_TIER_ROOKIE) {
                p.horizon_frames = 12; p.max_tracked_enemies = 2; p.decision_period = 9;
                p.temperature = 1.25f; p.mlp_blend = 0.35f; p.hesitation_prob = 0.20f; p.stomp_greed = 0.40f;
            } else if (tier == AI_TIER_CASUAL) {
                p.horizon_frames = 17; p.max_tracked_enemies = 3; p.decision_period = 6;
                p.temperature = 0.78f; p.mlp_blend = 0.30f; p.hesitation_prob = 0.09f; p.stomp_greed = 0.75f;
            } else if (tier == AI_TIER_REGULAR) {
                p.horizon_frames = 26; p.max_tracked_enemies = 5; p.decision_period = 5;
                p.temperature = 0.42f; p.mlp_blend = 0.25f; p.hesitation_prob = 0.03f; p.stomp_greed = 1.15f;
            } else {
                p.horizon_frames = 36; p.max_tracked_enemies = 8; p.decision_period = 3;
                p.temperature = 0.12f; p.mlp_blend = 0.18f; p.hesitation_prob = 0.0f;  p.stomp_greed = 1.60f;
            }

            uint8_t clist[35];
            for (int i = 0; i < 35; i++) clist[i] = (uint8_t)((t * 3 + i) & 31);
            AiSim sim;
            ai_sim_init(&sim, clist, AI_POWER_SMALL, 0x3300ull + (uint64_t)t * 19u);

            uint64_t rng = 0x88880000ull + (uint64_t)(tier * 100 + t);
            uint8_t act = ACT_RIGHT_WALK;
            int age = 0;

            for (int f = 0; f < 2400 && !sim.dead; f++) {
                if ((f % 75) == 30) {
                    ai_sim_enqueue_enemy(&sim, (f & 1) ? AI_ENEMY_KOOPA_G : AI_ENEMY_SPINY, 2);
                }
                if (age == 0 || age >= p.decision_period) {
                    AiObs obs;
                    float vec[AI_OBS_DIM];
                    ai_sim_observe(&sim, p.max_tracked_enemies, 20, 1, AI_TARGET_RANDOM, &obs, vec);
                    AiDecision d = ai_decide(&obs, vec, &p, &rng);
                    act = d.action;
                    age = 0;
                    if (d.use_roulette) ai_sim_trigger_roulette(&sim);
                }
                uint8_t btns = ai_action_to_buttons(act, age++, sim.frame);
                if (sim.on_ground && sim.prev_jump_btn && (btns & AI_BTN_JUMP)) btns &= (uint8_t)~AI_BTN_JUMP;
                ai_sim_step(&sim, btns, NULL);
            }

            tier_score[tier] += (double)sim.courses_cleared * 3500.0 + (double)sim.x + (double)sim.frame * 0.5;
        }
        tier_score[tier] /= trials;
    }

    CHECK(tier_score[AI_TIER_STRONG] > tier_score[AI_TIER_REGULAR]);
    CHECK(tier_score[AI_TIER_REGULAR] > tier_score[AI_TIER_CASUAL]);
    CHECK(tier_score[AI_TIER_CASUAL] > tier_score[AI_TIER_ROOKIE]);
    printf("PASS  amateur persona hierarchy: Rookie %.0f < Casual %.0f < Regular %.0f < Strong %.0f\n",
           tier_score[0], tier_score[1], tier_score[2], tier_score[3]);
}

// 4. Full 34-bot parallel battle royale convergence + per-frame latency benchmark (< 0.5 ms/frame).
static void test_parallel_34_bot_battle_and_latency(void) {
    AiMatchPool *pool = ai_pool_acquire();
    CHECK(pool != NULL);

    AiBotSlot slots[AI_MAX_BOTS];
    memset(slots, 0, sizeof slots);
    uint8_t clist[35];
    for (int i = 0; i < 35; i++) clist[i] = (uint8_t)((i * 3) & 31);

    for (int s = 0; s < AI_MAX_BOTS; s++) {
        slots[s].active = true;
        slots[s].player_id = s;
        slots[s].rng = 0xABC000ull + (uint64_t)s * 977ull;
        ai_persona_init(&slots[s].persona, s, AI_DIFF_AMATEUR_MIX, 0x202635ull);
        slots[s].target_mode = slots[s].persona.base_target_mode;
        uint8_t rot[35];
        for (int k = 0; k < 35; k++) rot[k] = clist[(s + k) % 35];
        ai_sim_init(&slots[s].sim, rot, (s % 4 == 0) ? AI_POWER_SUPER : AI_POWER_SMALL, slots[s].rng ^ 0x12345ull);
    }

    // Benchmark 3,600 frames (60s of 34-bot gameplay in 12-frame batches = 300 parallel ticks)
    uint8_t attackers[35] = {0};
    for (int i = 0; i < 35; i++) attackers[i] = (uint8_t)(i % 3);

    int total_attacks = 0, total_roulettes = 0, total_kos = 0;
    uint64_t route_rng = 0x55AA1234ull;

    double t0 = now_ms();
    const int bench_batches = 300;
    const int batch_frames = 12;

    for (int b = 0; b < bench_batches; b++) {
        int alive = 0;
        for (int s = 0; s < AI_MAX_BOTS; s++) alive += slots[s].active ? 1 : 0;
        if (alive <= 1) break;

        ai_pool_step_bots(pool, slots, AI_MAX_BOTS, batch_frames, alive, attackers);

        for (int s = 0; s < AI_MAX_BOTS; s++) {
            const AiSimStepEvents *ev = &slots[s].tick_ev;
            if (ev->used_roulette) total_roulettes++;
            for (int d = 0; d < ev->defeated_count; d++) {
                total_attacks++;
                int dst = (int)(test_rng(&route_rng) % AI_MAX_BOTS);
                if (dst != s && slots[dst].active) {
                    ai_sim_enqueue_enemy(&slots[dst].sim, ev->defeated_kinds[d], (uint8_t)s);
                }
            }
            if (ev->died) {
                total_kos++;
                if (ev->killer_id < AI_MAX_BOTS && slots[ev->killer_id].active) {
                    ai_sim_grant_ko_bonus(&slots[ev->killer_id].sim, 20.0f, 10);
                }
            }
        }
    }
    double elapsed_ms = now_ms() - t0;
    double ms_per_frame = elapsed_ms / (double)(bench_batches * batch_frames);

    // Continue stepping until battle royale reaches <= 1 survivor to prove full match termination
    int safety_batches = 0;
    int alive = 0;
    for (;;) {
        alive = 0;
        for (int s = 0; s < AI_MAX_BOTS; s++) alive += slots[s].active ? 1 : 0;
        if (alive <= 1 || safety_batches++ > 2500) break;

        ai_pool_step_bots(pool, slots, AI_MAX_BOTS, 24, alive, attackers);
        for (int s = 0; s < AI_MAX_BOTS; s++) {
            const AiSimStepEvents *ev = &slots[s].tick_ev;
            for (int d = 0; d < ev->defeated_count; d++) {
                total_attacks++;
                int dst = (int)(test_rng(&route_rng) % AI_MAX_BOTS);
                if (dst != s && slots[dst].active) {
                    ai_sim_enqueue_enemy(&slots[dst].sim, ev->defeated_kinds[d], (uint8_t)s);
                }
            }
            if (ev->died) total_kos++;
        }
    }

    CHECK(alive <= 1);
    CHECK(total_attacks >= 100);
    CHECK(ms_per_frame < 0.50);

    printf("PASS  34-bot parallel battle royale converged (%d attacks, %d roulettes, %d KOs) at %.4f ms/frame (< 0.50 ms budget)\n",
           total_attacks, total_roulettes, total_kos, ms_per_frame);
}

// 5. Verify trained Jev-style micro-MLP weights generalize to held-out Worlds 7-8 (courses 24..31) under 3x swarms.
static void test_trained_mlp_heldout_generalization(void) {
    const AiMlpWeights *w = ai_mlp_default_weights();
    CHECK(w != NULL && w->trained);

    const int episodes = 24;
    double pure_mlp_px = 0.0, hybrid_px = 0.0, random_px = 0.0, rigid_px = 0.0;
    int pure_kills = 0;

    for (int ep = 0; ep < episodes; ep++) {
        uint8_t clist[35];
        for (int i = 0; i < 35; i++) clist[i] = (uint8_t)(24 + ((ep + i) & 7));  // strictly held-out Worlds 7 & 8

        // A) Standalone Pure MLP (zero planner lookahead — neural network forward pass only)
        AiSim s_mlp;
        ai_sim_init(&s_mlp, clist, AI_POWER_SUPER, 0x9001ull + (uint64_t)ep * 97u);
        uint8_t act = ACT_RIGHT_RUN;
        int age = 0;
        for (int f = 0; f < 2000 && !s_mlp.dead; f++) {
            if ((f % 50) == 20) ai_sim_enqueue_enemy(&s_mlp, (ep + f) & 1 ? AI_ENEMY_KOOPA_G : AI_ENEMY_SPINY, 1);
            if ((f % 4) == 0) {
                AiObs obs;
                float vec[AI_OBS_DIM], logits[AI_MLP_OUT];
                ai_sim_observe(&s_mlp, AI_MAX_OBS_THREATS, 20, 3, AI_TARGET_ATTACKERS, &obs, vec);
                ai_mlp_forward(w, vec, logits);
                for (int k = 0; k < AI_MLP_OUT; k++) CHECK(isfinite(logits[k]));
                uint8_t best = 0;
                for (uint8_t a = 1; a < AI_NUM_ACTIONS; a++) {
                    if (logits[a] > logits[best]) best = a;
                }
                act = best;
                age = 0;
                if (logits[AI_NUM_ACTIONS] > 0.5f) ai_sim_trigger_roulette(&s_mlp);
            }
            uint8_t btns = ai_action_to_buttons(act, age++, s_mlp.frame);
            if (s_mlp.on_ground && s_mlp.prev_jump_btn && (btns & AI_BTN_JUMP)) btns &= (uint8_t)~AI_BTN_JUMP;
            ai_sim_step(&s_mlp, btns, NULL);
        }
        pure_mlp_px += (double)s_mlp.courses_cleared * 3424.0 + (double)s_mlp.x;
        pure_kills += s_mlp.total_kills;

        // B) Calibrated Hybrid AI (trained MLP + receding-horizon kinematic safety filter)
        AiSim s_hyb;
        ai_sim_init(&s_hyb, clist, AI_POWER_SUPER, 0x9001ull + (uint64_t)ep * 97u);
        AiPersona p;
        ai_persona_init(&p, 0, AI_DIFF_CHALLENGING, 0x1234ull + (uint64_t)ep);
        uint64_t drng = 0x5555ull + (uint64_t)ep;
        act = ACT_RIGHT_RUN;
        age = 0;
        for (int f = 0; f < 2000 && !s_hyb.dead; f++) {
            if ((f % 50) == 20) ai_sim_enqueue_enemy(&s_hyb, (ep + f) & 1 ? AI_ENEMY_KOOPA_G : AI_ENEMY_SPINY, 1);
            if (age == 0 || age >= p.decision_period) {
                AiObs obs;
                float vec[AI_OBS_DIM];
                ai_sim_observe(&s_hyb, p.max_tracked_enemies, 20, 3, AI_TARGET_ATTACKERS, &obs, vec);
                AiDecision d = ai_decide(&obs, vec, &p, &drng);
                act = d.action;
                age = 0;
                if (d.use_roulette) ai_sim_trigger_roulette(&s_hyb);
            }
            uint8_t btns = ai_action_to_buttons(act, age++, s_hyb.frame);
            if (s_hyb.on_ground && s_hyb.prev_jump_btn && (btns & AI_BTN_JUMP)) btns &= (uint8_t)~AI_BTN_JUMP;
            ai_sim_step(&s_hyb, btns, NULL);
        }
        hybrid_px += (double)s_hyb.courses_cleared * 3424.0 + (double)s_hyb.x;

        // C) Random macro-action baseline
        AiSim s_rnd;
        ai_sim_init(&s_rnd, clist, AI_POWER_SUPER, 0x9001ull + (uint64_t)ep * 97u);
        uint64_t rrng = 0x7777ull + (uint64_t)ep;
        act = 0;
        age = 0;
        for (int f = 0; f < 2000 && !s_rnd.dead; f++) {
            if ((f % 50) == 20) ai_sim_enqueue_enemy(&s_rnd, (ep + f) & 1 ? AI_ENEMY_KOOPA_G : AI_ENEMY_SPINY, 1);
            if ((f % 5) == 0) { act = (uint8_t)(test_rng(&rrng) % AI_NUM_ACTIONS); age = 0; }
            ai_sim_step(&s_rnd, ai_action_to_buttons(act, age++, s_rnd.frame), NULL);
        }
        random_px += (double)s_rnd.courses_cleared * 3424.0 + (double)s_rnd.x;

        // D) Rigid blind speedrunner baseline
        AiSim s_rig;
        ai_sim_init(&s_rig, clist, AI_POWER_SUPER, 0x9001ull + (uint64_t)ep * 97u);
        for (int f = 0; f < 2000 && !s_rig.dead; f++) {
            if ((f % 50) == 20) ai_sim_enqueue_enemy(&s_rig, (ep + f) & 1 ? AI_ENEMY_KOOPA_G : AI_ENEMY_SPINY, 1);
            ai_sim_step(&s_rig, AI_BTN_RIGHT | AI_BTN_RUN | ((f % 50) < 10 ? AI_BTN_JUMP : 0), NULL);
        }
        rigid_px += (double)s_rig.courses_cleared * 3424.0 + (double)s_rig.x;
    }

    pure_mlp_px /= episodes;
    hybrid_px /= episodes;
    random_px /= episodes;
    rigid_px /= episodes;

    CHECK(pure_mlp_px > random_px * 1.40);
    CHECK(pure_mlp_px > rigid_px * 1.35);
    CHECK(hybrid_px > pure_mlp_px * 2.00);
    CHECK(hybrid_px > rigid_px * 3.50);
    CHECK(pure_kills >= 40);

    printf("PASS  held-out W7-W8 (3x swarm): Random %.0f px < Rigid %.0f px < Pure MLP %.0f px (%d KOs) < Hybrid %.0f px\n",
           random_px, rigid_px, pure_mlp_px, pure_kills, hybrid_px);
}

// 6. Verify SMB35 enemy stomp-jump high bounce (holding Jump on stomp bounces >2x higher & clears wide pits).
static void test_stomp_jump_high_bounce(void) {
    uint8_t clist[35] = {0};
    AiSim s_low, s_high;
    ai_sim_init(&s_low, clist, AI_POWER_SMALL, 0x4242ull);
    ai_sim_init(&s_high, clist, AI_POWER_SMALL, 0x4242ull);

    // Flat runway with a Goomba directly under descending Mario followed by a wide 5-tile pit (cols 14..18)
    for (int c = 0; c < AI_SIM_MAP_COLS; c++) {
        float gy = (c >= 14 && c <= 18) ? 320.0f : 192.0f;
        s_low.ground_y[c] = gy, s_low.obstacle_h[c] = 0.0f;
        s_high.ground_y[c] = gy, s_high.obstacle_h[c] = 0.0f;
    }
    s_low.spawned_col = 200, s_high.spawned_col = 200;

    // Place Mario descending at x=206, y=172 (vy=+3.0) right onto a Goomba at x=212, y=184 just before the pit at x=224
    s_low.x = 206.0f, s_low.y = 172.0f, s_low.vx = 2.4f, s_low.vy = 3.0f, s_low.on_ground = false;
    memset(&s_low.enemies[0], 0, sizeof s_low.enemies[0]);
    s_low.enemies[0].active = true;
    s_low.enemies[0].kind = AI_ENEMY_GOOMBA;
    s_low.enemies[0].hp = 1;
    s_low.enemies[0].from_player = 127;
    s_low.enemies[0].x = 212.0f;
    s_low.enemies[0].y = 184.0f;
    s_low.enemies[0].vx = -0.5f;
    s_high = s_low;

    // Verify planner actively selects a Jump action to stomp-bounce across the wide pit
    AiObs obs;
    ai_sim_observe(&s_high, AI_MAX_OBS_THREATS, 20, 0, AI_TARGET_RANDOM, &obs, NULL);
    uint8_t best_act = ai_oracle_best_action(&obs, NULL);
    uint8_t best_btns = ai_action_to_buttons(best_act, 0, 0);
    CHECK((best_btns & AI_BTN_JUMP) != 0);

    float min_y_low = 192.0f, min_y_high = 192.0f;
    for (int f = 0; f < 40; f++) {
        if (!s_low.dead) {
            ai_sim_step(&s_low, AI_BTN_RIGHT | AI_BTN_RUN, NULL);
            if (s_low.y < min_y_low) min_y_low = s_low.y;
        }
        if (!s_high.dead) {
            uint8_t b = AI_BTN_RIGHT | AI_BTN_RUN | (f < 16 ? AI_BTN_JUMP : 0);
            ai_sim_step(&s_high, b, NULL);
            if (s_high.y < min_y_high) min_y_high = s_high.y;
        }
    }

    float bounce_low = 184.0f - min_y_low;
    float bounce_high = 184.0f - min_y_high;
    CHECK(bounce_high > bounce_low * 2.2f);
    CHECK(s_low.dead);       // low stomp bounce falls into the 5-tile pit
    CHECK(!s_high.dead);     // high stomp-jump clears the 5-tile pit cleanly!
    CHECK(s_high.x > 304.0f);
    printf("PASS  stomp-jump bounce: low %.1f px (pit KO) vs Jump-held %.1f px (cleared 5-tile pit, action %u)\n",
           bounce_low, bounce_high, best_act);
}

// 7. Verify AI sprints + high-jumps over a hole blocked by a tall far-side pipe, and detects holes under floating ?-blocks.
static void test_hole_with_blocking_pipe_and_floating_blocks(void) {
    uint8_t clist[35] = {0};

    // Scenario A: 3-tile (48 px) hole (cols 14..16, x=224..272) immediately blocked by a 3-tile (48 px) pipe (cols 17..18)
    AiSim s_walk, s_ai;
    ai_sim_init(&s_walk, clist, AI_POWER_SMALL, 0x7777ull);
    for (int c = 0; c < AI_SIM_MAP_COLS; c++) {
        s_walk.ground_y[c] = (c >= 14 && c <= 16) ? 320.0f : 192.0f;
        s_walk.obstacle_h[c] = (c == 17 || c == 18) ? 48.0f : 0.0f;
        s_walk.bot_y[c] = (c >= 14 && c <= 16) ? 320.0f : 240.0f;
    }
    s_walk.spawned_col = 200;
    memset(s_walk.enemies, 0, sizeof s_walk.enemies);
    s_walk.x = 144.0f, s_walk.y = 192.0f, s_walk.vx = 1.1f, s_walk.vy = 0.0f, s_walk.on_ground = true;
    s_ai = s_walk;

    // Verify observation explicitly reports pit_far_wall_h == 48.0 px when approaching the hole+pipe combo
    {
        AiSim probe = s_ai;
        probe.x = 204.0f;
        AiObs obs;
        ai_sim_observe(&probe, AI_MAX_OBS_THREATS, 20, 0, AI_TARGET_RANDOM, &obs, NULL);
        CHECK(obs.next_pit_dx > 0.0f && obs.next_pit_dx < 32.0f);
        CHECK(obs.pit_far_wall_h >= 47.5f);
    }

    // Walking jump without sprint momentum slams into the 48 px far-side pipe and falls into the hole
    bool jumped_walk = false;
    int walk_hold = 0;
    for (int f = 0; f < 90 && !s_walk.dead; f++) {
        uint8_t b = AI_BTN_RIGHT;
        if (!jumped_walk && s_walk.x >= 210.0f) {
            jumped_walk = true;
            walk_hold = 13;
        }
        if (walk_hold > 0) {
            b |= AI_BTN_JUMP;
            walk_hold--;
        }
        ai_sim_step(&s_walk, b, NULL);
    }
    CHECK(s_walk.dead);

    // Regular AI persona builds sprint speed on the runway and launches a full high-jump clearing hole + blocking pipe
    AiPersona reg;
    ai_persona_init(&reg, 2, AI_DIFF_CHALLENGING, 0xBEEFull);
    uint64_t drng = 0xCAFEull;
    uint8_t act = ACT_RIGHT_WALK;
    int age = 0;
    float max_vx = 0.0f;
    for (int f = 0; f < 120 && !s_ai.dead && s_ai.x < 330.0f; f++) {
        bool rising_hj = (act == ACT_RIGHT_RUN_JUMP_HIGH || act == ACT_RIGHT_JUMP_HIGH) &&
                         !s_ai.on_ground && s_ai.vy < -0.05f && age < 20;
        if (!rising_hj && (age == 0 || age >= reg.decision_period || (s_ai.on_ground && s_ai.x >= 184.0f))) {
            AiObs obs;
            float vec[AI_OBS_DIM];
            ai_sim_observe(&s_ai, reg.max_tracked_enemies, 20, 0, AI_TARGET_RANDOM, &obs, vec);
            act = ai_decide(&obs, vec, &reg, &drng).action;
            age = 0;
        }
        uint8_t b = ai_action_to_buttons(act, age++, s_ai.frame);
        if (s_ai.on_ground && s_ai.prev_jump_btn && (b & AI_BTN_JUMP)) b &= (uint8_t)~AI_BTN_JUMP;
        ai_sim_step(&s_ai, b, NULL);
        if (s_ai.vx > max_vx) max_vx = s_ai.vx;
    }
    CHECK(!s_ai.dead);
    CHECK(max_vx > 2.35f);
    CHECK(s_ai.x >= 320.0f);

    // Scenario B: 3-tile hole (cols 14..16) underneath floating ?-blocks (surf_y=112, bot_y=128, open pit below!)
    AiSim s_blind, s_float_ai;
    ai_sim_init(&s_blind, clist, AI_POWER_SMALL, 0x8888ull);
    for (int c = 0; c < AI_SIM_MAP_COLS; c++) {
        if (c >= 14 && c <= 16) {
            s_blind.ground_y[c] = 112.0f;
            s_blind.obstacle_h[c] = 0.0f;
            s_blind.bot_y[c] = 128.0f;  // floating block span [112..128] with open pit underneath!
        } else {
            s_blind.ground_y[c] = 192.0f;
            s_blind.obstacle_h[c] = 0.0f;
            s_blind.bot_y[c] = 240.0f;
        }
    }
    s_blind.spawned_col = 200;
    memset(s_blind.enemies, 0, sizeof s_blind.enemies);
    s_blind.x = 160.0f, s_blind.y = 192.0f, s_blind.vx = 2.4f, s_blind.vy = 0.0f, s_blind.on_ground = true;
    s_float_ai = s_blind;

    // Confirm AiObs detects the hole at Mario's feet even though floating ?-blocks sit overhead at y=128..144
    {
        AiObs fobs;
        ai_sim_observe(&s_float_ai, AI_MAX_OBS_THREATS, 20, 0, AI_TARGET_RANDOM, &fobs, NULL);
        CHECK(fobs.next_pit_dx < 80.0f);
        CHECK(fobs.next_pit_width >= 47.5f);
    }

    // Running blindly without jumping falls straight under the floating ?-blocks into the pit
    for (int f = 0; f < 60 && !s_blind.dead; f++) {
        ai_sim_step(&s_blind, AI_BTN_RIGHT | AI_BTN_RUN, NULL);
    }
    CHECK(s_blind.dead);

    // AI detects the open pit under the floating ?-blocks and jumps cleanly across
    act = ACT_RIGHT_RUN, age = 0;
    for (int f = 0; f < 130 && !s_float_ai.dead && s_float_ai.x < 310.0f; f++) {
        bool rising_hj = (act == ACT_RIGHT_RUN_JUMP_HIGH || act == ACT_RIGHT_JUMP_HIGH) &&
                         !s_float_ai.on_ground && s_float_ai.vy < -0.05f && age < 20;
        if (!rising_hj && (age == 0 || age >= 2)) {
            AiObs fobs;
            float fvec[AI_OBS_DIM];
            ai_sim_observe(&s_float_ai, reg.max_tracked_enemies, 20, 0, AI_TARGET_RANDOM, &fobs, fvec);
            act = ai_decide(&fobs, fvec, &reg, &drng).action;
            age = 0;
        }
        uint8_t b = ai_action_to_buttons(act, age++, s_float_ai.frame);
        if (s_float_ai.on_ground && s_float_ai.prev_jump_btn && (b & AI_BTN_JUMP)) b &= (uint8_t)~AI_BTN_JUMP;
        ai_sim_step(&s_float_ai, b, NULL);
    }
    CHECK(!s_float_ai.dead);
    CHECK(s_float_ai.x >= 300.0f);

    printf("PASS  hole + 48 px blocking pipe (sprint vx %.2f cleared to x=%.0f; walk KO) & hole under floating ?-blocks\n",
           max_vx, s_ai.x);
}

int main(void) {
    test_course_archetypes_and_oracle();
    test_dynamic_swarm_reactivity();
    test_persona_skill_hierarchy_and_names();
    test_parallel_34_bot_battle_and_latency();
    test_trained_mlp_heldout_generalization();
    test_stomp_jump_high_bounce();
    test_hole_with_blocking_pipe_and_floating_blocks();
    printf("all AI bot tests passed\n");
    return 0;
}
