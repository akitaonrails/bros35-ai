// Tactical short-horizon kinematic trajectory evaluator, Expert Oracle, and calibrated MLP+Persona decision step.
#include "ai_mlp.h"
#include "ai_sim.h"

#include <math.h>
#include <string.h>

static inline uint32_t rng_u32(uint64_t *s) {
    uint64_t x = *s ? *s : 0xD1B54A32D192ED03ull;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *s = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}

static inline float rng_unit(uint64_t *s) {
    return (float)(rng_u32(s) & 0xFFFFu) / 65535.0f;
}

static inline float obs_surface_at(const AiObs *obs, int mcol, float wx) {
    int col = (int)(wx / 16.0f);
    int s = col - mcol + 1;
    if (s < 0) s = 0;
    if (s >= AI_TERRAIN_SLICES) s = AI_TERRAIN_SLICES - 1;
    if (obs->slice_pit[s] || obs->slice_ground_y[s] > 240.0f) return 320.0f;
    return obs->slice_ground_y[s] - obs->slice_step_h[s];
}

static inline float obs_ceil_at(const AiObs *obs, int mcol, float wx) {
    int col = (int)(wx / 16.0f);
    int s = col - mcol + 1;
    if (s < 0) s = 0;
    if (s >= AI_TERRAIN_SLICES) s = AI_TERRAIN_SLICES - 1;
    return obs->slice_ceil_y[s];
}

void ai_planner_score_actions(const AiObs *obs, const AiPersona *persona, float out_scores[AI_NUM_ACTIONS],
                              bool *out_cornered) {
    int horizon = persona ? (int)persona->horizon_frames : 32;
    if (horizon < 8) horizon = 8;
    if (horizon > 42) horizon = 42;

    int max_th = persona ? (int)persona->max_tracked_enemies : AI_MAX_OBS_THREATS;
    int nth = obs->num_threats < max_th ? obs->num_threats : max_th;
    float stomp_w = persona ? persona->stomp_greed : 1.2f;

    int mcol = (int)(obs->x / 16.0f);
    float mario_hh = (obs->powerup == AI_POWER_SUPER || obs->powerup == AI_POWER_FIRE) ? 14.0f : 8.0f;
    float mario_cy0 = obs->y - mario_hh;
    float best_overall = -1e9f;

    for (int act = 0; act < AI_NUM_ACTIONS; act++) {
        float mx = obs->x, my = obs->y, mvx = obs->vx, mvy = obs->vy;
        bool on_ground = obs->on_ground;
        int jump_hold = obs->jump_hold_left;
        bool prev_jump = !obs->on_ground && obs->jump_hold_left > 0;
        int star_left = obs->star_frames;
        int invuln_left = obs->invuln_frames;

        float tx[AI_MAX_OBS_THREATS], ty[AI_MAX_OBS_THREATS], tvx[AI_MAX_OBS_THREATS], tvy[AI_MAX_OBS_THREATS];
        bool talive[AI_MAX_OBS_THREATS];
        for (int i = 0; i < nth; i++) {
            tx[i] = obs->x + obs->threats[i].dx;
            ty[i] = mario_cy0 + obs->threats[i].dy;
            tvx[i] = obs->threats[i].vx;
            tvy[i] = obs->threats[i].vy;
            talive[i] = true;
        }

        float score = 0.0f;
        bool died = false;

        // Tactical fireball bonus when Fire Mario can snipe an approaching threat
        if (act == ACT_FIRE_OR_BRAKE && obs->powerup == AI_POWER_FIRE && obs->fire_cooldown == 0) {
            for (int i = 0; i < nth; i++) {
                uint8_t k = obs->threats[i].kind;
                if (k == AI_ENEMY_BUZZY || k == AI_ENEMY_PODOBOO || k == AI_ENEMY_BULLET_BILL || k == AI_ENEMY_HAMMER_PROJ)
                    continue;
                if (obs->threats[i].dx > 14.0f && obs->threats[i].dx < 136.0f && fabsf(obs->threats[i].dy) < 28.0f) {
                    score += 9.5f;
                    talive[i] = false;  // expected fireball hit
                    break;
                }
            }
        }

        bool auto_jumping = false;
        int auto_jump_frames = 0;
        bool allow_runway_jump = (act == ACT_RIGHT_RUN || act == ACT_RIGHT_WALK) &&
                                 obs->on_ground && obs->next_pit_dx > 16.0f && obs->next_wall_dx > 14.0f;

        for (int f = 0; f < horizon; f++) {
            uint8_t btns = ai_action_to_buttons((uint8_t)act, f, (uint32_t)f);
            if (obs->next_wall_h > 52.0f && act == ACT_RIGHT_RUN_JUMP_HIGH && f < 17) {
                btns |= AI_BTN_JUMP;  // match ai_pool's sustained rising jump hold on 4-tile (64 px) guest pipes
            }
            // Runway continuation: when a pit is still >16 px ahead, approaching on the ground is evaluated assuming
            // Mario will jump upon reaching the takeoff zone; once <=16 px from the ledge, only an explicit jump action jumps.
            if (allow_runway_jump && f >= 4) {
                if (on_ground && !auto_jumping) {
                    float ahead = obs_surface_at(obs, mcol, mx + 10.0f);
                    if (ahead > 240.0f) {
                        auto_jumping = true;
                        auto_jump_frames = 13;
                    }
                }
                if (auto_jumping && auto_jump_frames > 0) {
                    btns |= AI_BTN_JUMP;
                    auto_jump_frames--;
                } else {
                    auto_jumping = false;
                }
            }
            if (on_ground && prev_jump && (btns & AI_BTN_JUMP)) {
                btns &= (uint8_t)~AI_BTN_JUMP;  // release 1 frame on landing to re-trigger jump cleanly
            }

            bool run = (btns & AI_BTN_RUN) != 0;
            bool left = (btns & AI_BTN_LEFT) != 0 && !(btns & AI_BTN_RIGHT);
            bool right = (btns & AI_BTN_RIGHT) != 0 && !(btns & AI_BTN_LEFT);
            float max_v = run ? 2.55f : 1.55f;
            float accel = on_ground ? (run ? 0.135f : 0.095f) : (run ? 0.115f : 0.085f);

            if (right) {
                mvx += (mvx < 0.0f && on_ground) ? 0.20f : accel;
                if (mvx > max_v) mvx = max_v;
            } else if (left) {
                mvx -= (mvx > 0.0f && on_ground) ? 0.20f : accel;
                if (mvx < -max_v) mvx = -max_v;
            } else if (on_ground) {
                if (mvx > 0.10f) mvx -= 0.10f;
                else if (mvx < -0.10f) mvx += 0.10f;
                else mvx = 0.0f;
            }

            bool jbtn = (btns & AI_BTN_JUMP) != 0;
            if (jbtn && !prev_jump && on_ground) {
                if (obs->next_wall_h > 52.0f && act == ACT_RIGHT_RUN_JUMP_HIGH && fabsf(mvx) > 1.8f) {
                    // Match Switch CMario's full running high-jump envelope (~68-80 px apex at ~50 px takeoff lead)
                    // when approaching 4-tile (64 px) green pipes so bots take off 3 tiles before the pipe.
                    mvy = -5.55f;
                    jump_hold = 16;
                } else {
                    mvy = -(fabsf(mvx) > 2.0f ? 5.15f : 4.75f);
                    jump_hold = 13;
                }
                on_ground = false;
            }
            prev_jump = jbtn;

            float prev_my = my;
            float next_x = mx + mvx;
            int wcol = (int)((next_x + (mvx >= 0.0f ? 6.0f : -6.0f)) / 16.0f);
            float wsurf = obs_surface_at(obs, mcol, (float)(wcol * 16 + 8));
            if (wsurf < 240.0f && my > wsurf + 4.0f) {
                if (mvx > 0.0f) next_x = (float)(wcol * 16) - 6.01f;
                else if (mvx < 0.0f) next_x = (float)((wcol + 1) * 16) + 6.01f;
                mvx = 0.0f;
            }
            mx = next_x;

            if (!on_ground) {
                if (jump_hold > 0 && jbtn && mvy < 0.0f) {
                    mvy += 0.19f;
                    jump_hold--;
                } else {
                    jump_hold = 0;
                    mvy += 0.43f;
                }
                if (mvy > 4.6f) mvy = 4.6f;
                my += mvy;
                if (mvy < 0.0f) {
                    float c_y = fmaxf(obs_ceil_at(obs, mcol, mx - 4.0f), obs_ceil_at(obs, mcol, mx + 4.0f));
                    float head_h = mario_hh * 2.0f;
                    if (c_y > 16.0f && (my - head_h) < c_y && (prev_my - head_h) >= c_y - 8.0f) {
                        my = c_y + head_h;
                        mvy = 1.2f;
                        jump_hold = 0;
                    }
                }
            } else {
                float under = fminf(obs_surface_at(obs, mcol, mx - 4.0f), obs_surface_at(obs, mcol, mx + 4.0f));
                if (under > my + 1.5f) {
                    on_ground = false;
                    mvy = 0.2f;
                }
            }

            if (!on_ground && mvy >= 0.0f) {
                float under = fminf(obs_surface_at(obs, mcol, mx - 4.0f), obs_surface_at(obs, mcol, mx + 4.0f));
                if (under < 240.0f && prev_my <= under + 5.0f && my >= under) {
                    my = under;
                    mvy = 0.0f;
                    on_ground = true;
                    jump_hold = 0;
                }
            }

            if (star_left > 0) star_left--;
            if (invuln_left > 0) invuln_left--;

            if (my > 218.0f) {
                score -= 90.0f + (float)(horizon - f) * 1.1f;
                died = true;
                break;
            }

            float mcy = my - mario_hh;
            for (int i = 0; i < nth; i++) {
                if (!talive[i]) continue;
                const AiThreat *th = &obs->threats[i];
                tx[i] += tvx[i];
                if (th->kind == AI_ENEMY_PODOBOO || th->kind == AI_ENEMY_HAMMER_PROJ) {
                    ty[i] += tvy[i];
                    tvy[i] += 0.22f;
                } else if (th->kind != AI_ENEMY_LAKITU && th->kind != AI_ENEMY_BLOOPER &&
                           th->kind != AI_ENEMY_PARATROOPA_FLY && th->kind != AI_ENEMY_PARATROOPA_R &&
                           th->kind != AI_ENEMY_BULLET_BILL && th->kind != AI_ENEMY_CHEEP &&
                           th->kind != AI_ENEMY_PIRANHA) {
                    float esurf = obs_surface_at(obs, mcol, tx[i]);
                    if (esurf < 240.0f && ty[i] + th->half_h < esurf) {
                        tvy[i] += 0.35f;
                        ty[i] += tvy[i];
                        if (ty[i] + th->half_h >= esurf) ty[i] = esurf - th->half_h, tvy[i] = 0.0f;
                    }
                }

                if (fabsf(mx - tx[i]) > th->half_w + 6.5f || fabsf(mcy - ty[i]) > th->half_h + mario_hh + 1.0f)
                    continue;

                if (star_left > 0) {
                    score += 6.5f * stomp_w;
                    talive[i] = false;
                    continue;
                }

                bool can_stomp = th->stompable && !th->lethal_top &&
                                 (mvy > 0.0f || (my - prev_my) > 0.0f || my <= ty[i] + 2.0f);
                if (can_stomp) {
                    mvy = -3.8f;
                    on_ground = false;
                    talive[i] = false;
                    score += 5.5f * stomp_w;
                    continue;
                }

                if (invuln_left == 0) {
                    float urg = 1.0f + (float)(horizon - f) / (float)horizon;
                    if (obs->powerup == AI_POWER_SMALL) {
                        score -= 72.0f * urg;
                        died = true;
                        break;
                    } else {
                        score -= 34.0f * urg;
                        invuln_left = 60;
                    }
                }
            }
            if (died) break;
        }

        if (!died) {
            // Forward progress & momentum
            float dx = mx - obs->x;
            score += dx * 0.42f + mvx * 1.4f;

            // Penalize ending airborne and descending directly over an open pit
            float end_surf = obs_surface_at(obs, mcol, mx);
            if (end_surf > 240.0f) {
                if (mvy >= 0.0f && my > 176.0f) score -= 58.0f;
                else if (mvx < 1.2f) score -= 28.0f;
            }

            // Encourage clearing tall pipes/steps cleanly instead of pressing face-first into a wall
            if (obs->next_wall_dx < 26.0f && dx < 2.0f && on_ground &&
                (act == ACT_RIGHT_WALK || act == ACT_RIGHT_RUN)) {
                score -= 8.0f;
            }

            // Slight preference for running over walking when terrain ahead is safe, and mild clock cost on idling
            if (act == ACT_RIGHT_RUN && obs->next_pit_dx > 64.0f && nth == 0) {
                score += 2.2f;
            }
            if (act == ACT_IDLE) {
                score -= 1.2f;
            }
        }

        out_scores[act] = score;
        if (score > best_overall) best_overall = score;
    }

    if (out_cornered) *out_cornered = best_overall < -24.0f;
}

uint8_t ai_oracle_best_action(const AiObs *obs, float out_scores[AI_NUM_ACTIONS]) {
    static const AiPersona k_oracle = {
        .tier = AI_TIER_STRONG,
        .horizon_frames = 38,
        .max_tracked_enemies = AI_MAX_OBS_THREATS,
        .decision_period = 1,
        .temperature = 0.0f,
        .mlp_blend = 0.0f,
        .hesitation_prob = 0.0f,
        .stomp_greed = 1.55f,
        .roulette_coin_threshold = 20,
        .panic_roulette = true,
    };
    float local_scores[AI_NUM_ACTIONS];
    float *sc = out_scores ? out_scores : local_scores;
    ai_planner_score_actions(obs, &k_oracle, sc, NULL);

    uint8_t best = ACT_RIGHT_RUN;
    float best_v = sc[best];
    for (uint8_t a = 0; a < AI_NUM_ACTIONS; a++) {
        if (sc[a] > best_v) best_v = sc[a], best = a;
    }
    return best;
}

AiDecision ai_decide(const AiObs *obs, const float obs_vec[AI_OBS_DIM], const AiPersona *persona, uint64_t *rng_state) {
    AiDecision d = {.action = ACT_RIGHT_RUN, .buttons = AI_BTN_RIGHT | AI_BTN_RUN, .use_roulette = false, .new_target_mode = -1};

    float plan_scores[AI_NUM_ACTIONS];
    bool cornered = false;
    ai_planner_score_actions(obs, persona, plan_scores, &cornered);

    float combined[AI_NUM_ACTIONS];
    memcpy(combined, plan_scores, sizeof combined);

    float mlp_roulette_logit = -5.0f;
    const AiMlpWeights *w = ai_mlp_default_weights();
    if (w && w->trained && obs_vec && persona->mlp_blend > 0.0f) {
        float logits[AI_MLP_OUT];
        ai_mlp_forward(w, obs_vec, logits);
        mlp_roulette_logit = logits[AI_NUM_ACTIONS];

        // Zero-mean center MLP action logits and blend with kinematic lookahead while keeping lethal vetoes intact
        float mean = 0.0f;
        for (int a = 0; a < AI_NUM_ACTIONS; a++) mean += logits[a];
        mean /= (float)AI_NUM_ACTIONS;

        // System-1 / System-2 arbitration: the calibrated MLP guides normal platforming, while tactical kinematic
        // rollouts take precedence as dynamic multi-enemy swarm density rises.
        float b = persona->mlp_blend / (1.0f + 0.85f * (float)obs->num_threats);
        for (int a = 0; a < AI_NUM_ACTIONS; a++) {
            float mlp_term = (logits[a] - mean) * 2.2f;
            if (plan_scores[a] < -10.0f && !cornered) {
                combined[a] = plan_scores[a];  // never dilute kinematic pit/enemy hazard vetoes
            } else {
                combined[a] = plan_scores[a] + b * mlp_term;
            }
        }
    }

    // Amateur hesitation only when safe from immediate pits (never kill running speed right before a gap jump)
    if (persona->hesitation_prob > 0.0f && obs->on_ground && obs->next_pit_dx > 64.0f && obs->num_threats >= 3) {
        if (rng_unit(rng_state) < persona->hesitation_prob) {
            combined[ACT_IDLE] += 4.5f;
            combined[ACT_FIRE_OR_BRAKE] += 4.0f;
        }
    }

    // Calibrated softmax sampling (Jev-style uncertainty-respecting action selection)
    float max_s = combined[0];
    uint8_t argmax_a = 0;
    for (uint8_t a = 1; a < AI_NUM_ACTIONS; a++) {
        if (combined[a] > max_s) max_s = combined[a], argmax_a = a;
    }

    float temp = persona->temperature;
    if (temp <= 0.05f) {
        d.action = argmax_a;
    } else {
        // Scale temperature relative to planner score spread (~6 pts between close alternatives)
        float inv_t = 1.0f / (temp * 6.0f);
        float probs[AI_NUM_ACTIONS];
        float sum = 0.0f;
        for (int a = 0; a < AI_NUM_ACTIONS; a++) {
            // Never sample an action whose kinematic rollout died when a surviving action exists
            if (max_s > -20.0f && plan_scores[a] < -25.0f) {
                probs[a] = 0.0f;
                continue;
            }
            float z = (combined[a] - max_s) * inv_t;
            probs[a] = z < -14.0f ? 0.0f : expf(z);
            sum += probs[a];
        }
        if (sum <= 1e-6f) {
            d.action = argmax_a;
        } else {
            float pick = rng_unit(rng_state) * sum;
            float acc = 0.0f;
            d.action = argmax_a;
            for (uint8_t a = 0; a < AI_NUM_ACTIONS; a++) {
                acc += probs[a];
                if (pick <= acc) { d.action = a; break; }
            }
        }
    }

    d.buttons = ai_action_to_buttons(d.action, 0, 0);

    // Item Roulette policy (costs 20 coins)
    if (obs->coins >= 20) {
        bool want = obs->coins >= persona->roulette_coin_threshold;
        if (persona->panic_roulette && (cornered || (obs->powerup == AI_POWER_SMALL && obs->num_threats >= 3) ||
                                        obs->timer_s < 22.0f)) {
            want = true;
        }
        if (w && w->trained && mlp_roulette_logit > 0.85f) want = true;
        d.use_roulette = want;
    }

    // Dynamic SMB35 targeting strategy
    int desired_mode = persona->base_target_mode;
    if (obs->attackers_count >= 2 && persona->tier >= AI_TIER_CASUAL) {
        desired_mode = AI_TARGET_ATTACKERS;
    } else if (obs->players_left <= 10 && persona->tier >= AI_TIER_REGULAR) {
        desired_mode = AI_TARGET_LOW_TIME;
    } else if (obs->coins < 20 && persona->tier == AI_TIER_STRONG && obs->players_left > 18) {
        desired_mode = AI_TARGET_MOST_COIN;
    }
    if (desired_mode != obs->target_mode) {
        d.new_target_mode = (int8_t)desired_mode;
    }

    return d;
}
