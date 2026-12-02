// Tactical short-horizon kinematic trajectory evaluator, Expert Oracle, and calibrated MLP+Persona decision step.
#include "ai_mlp.h"
#include "ai_sim.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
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

static inline int obs_plan_idx(int mcol, float wx) {
    int col = (int)(wx / 16.0f);
    int s = col - mcol + 1;
    if (s < 0) s = 0;
    if (s >= AI_PLAN_SLICES) s = AI_PLAN_SLICES - 1;
    return s;
}

static inline float obs_surface_at(const AiObs *obs, int mcol, float wx) {
    return obs->plan_surf_y[obs_plan_idx(mcol, wx)];
}

static inline float obs_bot_at(const AiObs *obs, int mcol, float wx) {
    float b = obs->plan_bot_y[obs_plan_idx(mcol, wx)];
    return b > 16.0f ? b : 240.0f;
}

static inline float obs_support_at(const AiObs *obs, int mcol, float wx, float ref_y) {
    int s = obs_plan_idx(mcol, wx);
    if (obs->guest_synced && !obs->underwater && obs->plan_ceil_y[s] > 48.0f) {
        float cthk = obs->plan_ceil_thick[s] > 0.0f ? obs->plan_ceil_thick[s] : 16.0f;
        float ctop = obs->plan_ceil_y[s] - cthk;
        if (ctop >= 48.0f && ref_y <= ctop + 5.0f) return ctop;
    }
    float surf = obs->plan_surf_y[s];
    float bot = obs->plan_bot_y[s] > 16.0f ? obs->plan_bot_y[s] : 240.0f;
    if (surf > 240.0f || ref_y > bot + 4.0f) return 320.0f;
    return surf;
}

static inline void obs_ceil_span_at(const AiObs *obs, int mcol, float wx, float *out_top, float *out_bot) {
    int s = obs_plan_idx(mcol, wx);
    float cbot = obs->plan_ceil_y[s];
    float cthk = obs->plan_ceil_thick[s] > 0.0f ? obs->plan_ceil_thick[s] : 16.0f;
    float ctop = cbot > 16.0f ? (cbot - cthk) : 0.0f;
    float surf = obs->plan_surf_y[s];
    float bot = obs->plan_bot_y[s];
    if (bot > surf + 3.0f && bot > 16.0f && bot < 216.0f && bot > cbot) {
        cbot = bot;
        ctop = surf;
    }
    *out_top = ctop;
    *out_bot = cbot;
}

static inline float obs_ceil_at(const AiObs *obs, int mcol, float wx) {
    float ctop, cbot;
    obs_ceil_span_at(obs, mcol, wx, &ctop, &cbot);
    return cbot;
}

void ai_planner_score_actions(const AiObs *obs, const AiPersona *persona, float out_scores[AI_NUM_ACTIONS],
                              bool *out_cornered) {
    int horizon = persona ? (int)persona->horizon_frames : 32;
    if (horizon < 8) horizon = 8;
    if (horizon > 42) horizon = 42;

    int max_th = persona ? (int)persona->max_tracked_enemies : AI_MAX_OBS_THREATS;
    if (obs->guest_synced && max_th < obs->num_threats) max_th = obs->num_threats;
    int nth = obs->num_threats < max_th ? obs->num_threats : max_th;
    float stomp_w = persona ? persona->stomp_greed : 1.2f;

    int mcol = (int)(obs->x / 16.0f);
    float mario_hh = (obs->powerup == AI_POWER_SUPER || obs->powerup == AI_POWER_FIRE) ? 14.0f : 8.0f;
    float mario_cy0 = obs->y - mario_hh;
    float best_overall = -1e9f;

    // Precompute exact polar rotation (16x16 block-centered pivot + signed angular velocity) for castle Firebars
    int8_t fb_piv[AI_MAX_OBS_THREATS];
    float fb_px[AI_MAX_OBS_THREATS], fb_py[AI_MAX_OBS_THREATS];
    float fb_cos[AI_MAX_OBS_THREATS], fb_sin[AI_MAX_OBS_THREATS];
    for (int i = 0; i < nth; i++) {
        fb_piv[i] = -1;
        fb_px[i] = fb_py[i] = 0.0f;
        fb_cos[i] = 1.0f;
        fb_sin[i] = 0.0f;
        if (!obs->guest_synced || obs->threats[i].kind != AI_ENEMY_HAMMER_PROJ) continue;
        float iv = hypotf(obs->threats[i].vx, obs->threats[i].vy);
        if (iv < 0.05f || iv > 2.8f) continue;
        float ix = obs->x + obs->threats[i].dx, iy = mario_cy0 + obs->threats[i].dy;
        for (int p = 0; p < nth; p++) {
            if (obs->threats[p].kind != AI_ENEMY_HAMMER_PROJ) continue;
            if (hypotf(obs->threats[p].vx, obs->threats[p].vy) >= 0.45f) continue;
            float raw_px = obs->x + obs->threats[p].dx, raw_py = mario_cy0 + obs->threats[p].dy;
            float px = floorf(raw_px / 16.0f) * 16.0f + 8.0f;
            float py = floorf(raw_py / 16.0f) * 16.0f + 8.0f;
            float rx = ix - px, ry = iy - py;
            float r2 = rx * rx + ry * ry;
            if (r2 >= 25.0f && r2 <= 3600.0f) {
                float w = (rx * obs->threats[i].vy - ry * obs->threats[i].vx) / r2;
                if (w > 0.10f) w = 0.10f;
                if (w < -0.10f) w = -0.10f;
                fb_piv[i] = (int8_t)p;
                fb_px[i] = px;
                fb_py[i] = py;
                fb_cos[i] = cosf(w);
                fb_sin[i] = sinf(w);
                break;
            }
        }
    }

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
        int stomp_hold = 0;
        bool landed_after_jump = false;
        int ground_frames = obs->on_ground ? 10 : 0;
        bool is_jump_act = (act == ACT_LEFT_JUMP || act == ACT_RIGHT_JUMP_SHORT || act == ACT_RIGHT_JUMP_HIGH ||
                            act == ACT_RIGHT_RUN_JUMP_SHORT || act == ACT_RIGHT_RUN_JUMP_HIGH);
        bool started_grounded_jump = obs->on_ground && is_jump_act;
        int min_gnd_rejump = started_grounded_jump ? 5 : 1;
        float min_cont_tdx = started_grounded_jump ? 18.0f : 8.0f;
        bool need_full_sprint_jump = !obs->underwater &&
                                     (obs->guest_synced || obs->next_wall_h > 52.0f || obs->pit_far_wall_h >= 16.0f);
        // Only delay pit takeoff past 26 px when a low block sits directly above Mario's current column (e.g. 1-4 col 30)
        // AND the next ground column before the pit (mcol + 1) is unobstructed overhead.
        bool low_ceil_here = obs->guest_synced && obs->on_ground && obs->plan_ceil_y[1] >= obs->y - 52.0f;
        bool low_bonk_overhead = low_ceil_here &&
                                 obs->plan_surf_y[2] < 240.0f &&
                                 obs->plan_ceil_y[2] < obs->y - 60.0f;
        float next_drop_dx = 999.0f;
        if (obs->guest_synced && obs->on_ground && obs->y < 170.0f) {
            for (int s = 2; s < AI_PLAN_SLICES; s++) {
                float ps = obs->plan_surf_y[s];
                float pb = obs->plan_bot_y[s] > 16.0f ? obs->plan_bot_y[s] : 240.0f;
                if (ps > 240.0f || pb < obs->y - 4.0f || ps > obs->y + 24.0f) {
                    float d = (float)((mcol + s - 1) * 16) - obs->x;
                    next_drop_dx = d > 0.0f ? d : 0.0f;
                    break;
                }
            }
        }
        float runway_min_pit_dx = obs->guest_synced ? (low_bonk_overhead ? 10.0f : 25.0f)
                                                    : (obs->pit_far_wall_h >= 16.0f ? 18.0f : 16.0f);
        bool allow_runway_jump = !obs->underwater &&
                                 (act == ACT_RIGHT_RUN || (!need_full_sprint_jump && act == ACT_RIGHT_WALK)) &&
                                 obs->on_ground && obs->next_pit_dx > runway_min_pit_dx &&
                                 next_drop_dx > 22.0f && obs->next_wall_dx > 14.0f;
        float head_h = mario_hh * 2.0f;
        bool wall_stopped = false;

        for (int f = 0; f < horizon; f++) {
            uint8_t btns = ai_action_to_buttons((uint8_t)act, f, (uint32_t)f);
            if (obs->underwater && is_jump_act) {
                // Underwater swimming requires repeated rising edges on Jump (~every 5 frames) to stroke upward
                bool stroke_high = (act == ACT_RIGHT_JUMP_HIGH || act == ACT_RIGHT_RUN_JUMP_HIGH);
                uint32_t period = stroke_high ? 5u : 9u;
                if (((uint32_t)f % period) < 2u) btns |= AI_BTN_JUMP;
                else btns &= (uint8_t)~AI_BTN_JUMP;
            }
            if (stomp_hold > 0) {
                btns |= AI_BTN_JUMP;
                stomp_hold--;
            }
            if (!obs->underwater && (obs->guest_synced || obs->next_wall_h > 52.0f) &&
                (act == ACT_RIGHT_RUN_JUMP_HIGH || act == ACT_RIGHT_JUMP_HIGH) && f < 19 && !landed_after_jump) {
                btns |= AI_BTN_JUMP;  // sustain rising Jump hold across wide gaps, tall pipes, and 4-tile ledges
            }
            if (obs->guest_synced && !obs->underwater && landed_after_jump && !auto_jumping) {
                btns &= (uint8_t)~AI_BTN_JUMP;
            }
            // Runway & post-landing continuation: when a pit, wall, or distant enemy lies ahead beyond the current
            // decision window, evaluate assuming Mario jumps upon reaching the actual takeoff point.
            bool fwd_act = (act >= ACT_RIGHT_WALK && act <= ACT_RIGHT_RUN_JUMP_HIGH);
            if ((allow_runway_jump && f >= 4) ||
                (obs->guest_synced && !obs->underwater && fwd_act && landed_after_jump && ground_frames >= min_gnd_rejump)) {
                if (on_ground && !auto_jumping) {
                    float probe_dx = obs->guest_synced ? (low_bonk_overhead ? 8.0f : 17.0f) : 10.0f;
                    float ahead = obs_support_at(obs, mcol, mx + probe_dx, my);
                    bool need_cont_jump = (ahead > 240.0f) ||
                                          (obs->guest_synced && my < 170.0f && ahead > my + 24.0f);
                    if (!need_cont_jump && obs->guest_synced && (f >= 6 || landed_after_jump)) {
                        float step_ahead = obs_surface_at(obs, mcol, mx + 14.0f);
                        if (step_ahead < 240.0f && step_ahead < my - 8.0f) {
                            need_cont_jump = true;
                        } else {
                            float c_here = obs_ceil_at(obs, mcol, mx + 4.0f);
                            if (c_here <= 16.0f || (my - head_h - c_here) >= 40.0f) {
                                for (int ti = 0; ti < nth; ti++) {
                                    if (!talive[ti]) continue;
                                    if (!landed_after_jump && !low_ceil_here && obs->threats[ti].dx <= 64.0f) continue;
                                    float tdx = tx[ti] - mx;
                                    if (tdx >= min_cont_tdx && tdx <= 38.0f && fabsf(ty[ti] - (my - mario_hh)) <= 24.0f) {
                                        need_cont_jump = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (need_cont_jump) {
                        auto_jumping = true;
                        auto_jump_frames = obs->guest_synced ? 16 : 13;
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
            float max_v = obs->underwater ? 1.65f
                        : obs->guest_synced ? (run ? 2.55f : 1.56f)
                                            : (run ? 2.55f : 1.55f);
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
            if (obs->underwater) {
                if (jbtn && !prev_jump && my > 40.0f) {
                    mvy = -2.15f;
                    on_ground = false;
                }
            } else if (jbtn && !prev_jump && on_ground) {
                if (obs->guest_synced) {
                    if (act == ACT_RIGHT_JUMP_SHORT || act == ACT_RIGHT_RUN_JUMP_SHORT) {
                        // Measured Switch CMario 5-frame short hop: 36.5 px apex, 22 frames total duration
                        mvy = -4.75f;
                        jump_hold = 5;
                    } else if (run && fabsf(mvx) > 1.75f && (act == ACT_RIGHT_RUN_JUMP_HIGH || auto_jumping)) {
                        // Full Switch CMario P-sprint high-jump (~71 px apex, ~105 px reach)
                        mvy = -5.65f;
                        jump_hold = 16;
                    } else {
                        // Standing/walking full-hold jump in Switch CMario reaches ~65.5 px (4 full tiles, e.g. 4-3 & 1-3)
                        mvy = -(fabsf(mvx) > 1.75f ? 5.45f : 5.38f);
                        jump_hold = 16;
                    }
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
            float wwx = (float)(wcol * 16 + 8);
            float wsurf = obs_surface_at(obs, mcol, wwx);
            float wbot = obs_bot_at(obs, mcol, wwx);
            float wctop, wcbot;
            obs_ceil_span_at(obs, mcol, wwx, &wctop, &wcbot);
            bool hit_low = (wsurf < 240.0f && wbot > wsurf + 3.0f && my > wsurf + 4.0f && (my - head_h) < wbot - 2.0f);
            bool hit_high = (wcbot > 16.0f && my > wctop + 4.0f && (my - head_h) < wcbot - 2.0f);
            if (hit_low || hit_high) {
                if (mvx > 0.0f) next_x = (float)(wcol * 16) - 6.01f;
                else if (mvx < 0.0f) next_x = (float)((wcol + 1) * 16) + 6.01f;
                mvx = 0.0f;
                wall_stopped = true;
            } else if (fabsf(mvx) > 0.25f) {
                wall_stopped = false;
            }
            mx = next_x;

            if (!on_ground) {
                if (obs->underwater) {
                    mvy += 0.085f;
                    if (mvy > 1.85f) mvy = 1.85f;
                    my += mvy;
                    if (my < 36.0f) my = 36.0f, mvy = 0.2f;
                } else {
                    if (jump_hold > 0 && jbtn && mvy < 0.0f) {
                        mvy += 0.19f;
                        jump_hold--;
                    } else {
                        jump_hold = 0;
                        mvy += 0.43f;
                    }
                    if (mvy > 4.6f) mvy = 4.6f;
                    my += mvy;
                }
                if (mvy < 0.0f) {
                    float trail_dx = obs->guest_synced ? 7.5f : 4.0f;
                    float c_y = fmaxf(obs_ceil_at(obs, mcol, mx - trail_dx), obs_ceil_at(obs, mcol, mx + 4.0f));
                    if (obs->guest_synced) c_y = fmaxf(c_y, obs_ceil_at(obs, mcol, mx));
                    if (c_y > 16.0f && (my - head_h) < c_y && (prev_my - head_h) >= c_y - 8.0f) {
                        my = c_y + head_h;
                        mvy = 1.2f;
                        jump_hold = 0;
                        if (obs->guest_synced && obs->on_ground && is_jump_act && f < 5) {
                            score -= 14.0f;
                        }
                    }
                }
            } else {
                float under = fminf(obs_support_at(obs, mcol, mx - 4.0f, my), obs_support_at(obs, mcol, mx + 4.0f, my));
                if (under > my + 1.5f) {
                    on_ground = false;
                    ground_frames = 0;
                    mvy = 0.2f;
                } else {
                    ground_frames++;
                }
            }

            if (!on_ground && mvy >= 0.0f) {
                float under = fminf(obs_support_at(obs, mcol, mx - 4.0f, prev_my),
                                    obs_support_at(obs, mcol, mx + 4.0f, prev_my));
                if (under < 240.0f && prev_my <= under + 5.0f && my >= under) {
                    my = under;
                    mvy = 0.0f;
                    on_ground = true;
                    ground_frames = 0;
                    jump_hold = 0;
                    if (f >= 4 && (is_jump_act || !obs->on_ground)) landed_after_jump = true;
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
                if (fb_piv[i] >= 0) {
                    float px = fb_px[i], py = fb_py[i];
                    float rx = tx[i] - px, ry = ty[i] - py;
                    tx[i] = px + (rx * fb_cos[i] - ry * fb_sin[i]);
                    ty[i] = py + (rx * fb_sin[i] + ry * fb_cos[i]);
                } else {
                    tx[i] += tvx[i];
                    if (th->kind == AI_ENEMY_PODOBOO ||
                        (th->kind == AI_ENEMY_HAMMER_PROJ &&
                         (!obs->guest_synced || (obs->threats[i].vx < -1.15f && obs->threats[i].vy < -0.80f)))) {
                        ty[i] += tvy[i];
                        tvy[i] += 0.22f;
                    } else if (th->kind == AI_ENEMY_LAKITU || th->kind == AI_ENEMY_BLOOPER ||
                               th->kind == AI_ENEMY_PARATROOPA_FLY || th->kind == AI_ENEMY_PARATROOPA_R ||
                               th->kind == AI_ENEMY_BULLET_BILL || th->kind == AI_ENEMY_CHEEP ||
                               th->kind == AI_ENEMY_PIRANHA || th->kind == AI_ENEMY_HAMMER_PROJ) {
                        ty[i] += tvy[i];
                        if (ty[i] < 24.0f) ty[i] = 24.0f, tvy[i] = -tvy[i] * 0.5f;
                        if (ty[i] > 224.0f) ty[i] = 224.0f, tvy[i] = -tvy[i] * 0.5f;
                    } else {
                        // In Switch guest_synced mode, enemy center ey sits ~5.5-6.0 px above platform surface (not 12 px),
                        // so using half_h = 12 px pushed Koopas below 1 px mushroom/treetop decks (bot = surf + 1)!
                        float efeet_off = obs->guest_synced ? fminf(th->half_h, 6.5f) : th->half_h;
                        float esurf = obs_support_at(obs, mcol, tx[i], ty[i] + efeet_off);
                        if (ty[i] + efeet_off < esurf) {
                            tvy[i] += 0.35f;
                            ty[i] += tvy[i];
                            if (esurf < 240.0f && ty[i] + efeet_off >= esurf) {
                                ty[i] = esurf - efeet_off;
                                tvy[i] = 0.0f;
                            } else if (ty[i] > 232.0f) {
                                talive[i] = false;
                                continue;
                            }
                        }
                    }
                }

                float pad_x = !obs->guest_synced ? 6.5f
                            : (th->kind == AI_ENEMY_HAMMER_PROJ) ? 3.5f
                            : ((mx <= tx[i]) ? 9.0f : 6.0f);
                float pad_y = (obs->guest_synced && th->kind != AI_ENEMY_HAMMER_PROJ) ? 2.0f : 1.0f;
                float eff_hh = obs->guest_synced ? fminf(th->half_h, 7.5f) : th->half_h;
                if (fabsf(mx - tx[i]) > th->half_w + pad_x || fabsf(mcy - ty[i]) > eff_hh + mario_hh + pad_y)
                    continue;

                if (star_left > 0) {
                    score += 6.5f * stomp_w;
                    talive[i] = false;
                    continue;
                }

                // Only grant a stomp in guest_synced mode when Mario's feet descend cleanly onto the center
                // of the enemy's head; off-center or low edge grazes in Switch CMario hurt Mario instead!
                bool can_stomp = th->stompable && !th->lethal_top &&
                                 (obs->guest_synced
                                      ? (mvy > 0.0f && prev_my <= ty[i] - 0.5f && fabsf(mx - tx[i]) <= th->half_w + 0.5f)
                                      : (mvy > 0.0f || (my - prev_my) > 0.0f || my <= ty[i] + 2.0f));
                if (can_stomp) {
                    // SMB35 stomp-jump: holding/pressing Jump on impact gives a high bounce (-5.05 px/f + hold budget)
                    // to clear pits, tall pipes, shells, or chain aerial stomps; releasing Jump gives a low hop (-3.20).
                    if (jbtn) {
                        mvy = -5.10f;
                        jump_hold = 12;
                        stomp_hold = 12;
                        if (obs->next_pit_dx < 96.0f || obs->next_wall_dx < 80.0f || nth >= 2) {
                            score += 1.6f;
                        }
                    } else {
                        mvy = -3.70f;
                        jump_hold = 0;
                    }
                    on_ground = false;
                    talive[i] = false;
                    score += 5.5f * stomp_w;
                    continue;
                }

                if (invuln_left == 0) {
                    float urg = 1.0f + (float)(horizon - f) / (float)horizon;
                    if (obs->powerup == AI_POWER_SMALL) {
                        float lift_tie = (obs->guest_synced && obs->on_ground)
                                       ? ((float)f * 1.8f + (is_jump_act ? 4.0f : 0.0f) +
                                          (mcy < ty[i] ? fminf(ty[i] - mcy, 16.0f) * 0.45f : 0.0f))
                                       : 0.0f;
                        score -= 72.0f * urg - lift_tie;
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
            // Forward progress & momentum (plus upper-route preservation on high mushrooms/treetops/seesaw lifts)
            float dx = mx - obs->x;
            score += dx * 0.42f + mvx * 1.4f;
            if (obs->guest_synced && !obs->underwater && obs->y < 104.0f && my > obs->y + 36.0f) {
                score -= (my - (obs->y + 36.0f)) * 0.18f;
            }

            // Penalize ending airborne over an open pit unless Mario's ballistic continuation reaches solid support
            float end_surf = obs_support_at(obs, mcol, mx, my);
            if (obs->underwater && obs->goal_dx < 96.0f) {
                // Underwater stages (2-2, 7-2) exit via a bottom-right horizontal pipe around y = 168..192
                score -= fabsf(my - 178.0f) * 0.25f;
            } else if (end_surf > 240.0f) {
                if (obs->underwater) {
                    if (my > 148.0f) score -= (my - 148.0f) * 0.95f;
                    if (mvy > 0.4f && my > 164.0f) score -= 35.0f;
                } else if (obs->guest_synced) {
                    float bx = mx, by = my, bvy = mvy;
                    float bvx = wall_stopped ? 0.0f : (mvx > 0.4f ? mvx : 0.4f);
                    int bhold = jump_hold;
                    bool landed_safe = false;
                    for (int k = 0; k < 40; k++) {
                        float pby = by;
                        float nbx = bx + bvx;
                        if (bvx > 0.0f) {
                            int bwcol = (int)((nbx + 6.0f) / 16.0f);
                            float bwwx = (float)(bwcol * 16 + 8);
                            float bws = obs_surface_at(obs, mcol, bwwx);
                            float bwb = obs_bot_at(obs, mcol, bwwx);
                            float bwct, bwcb;
                            obs_ceil_span_at(obs, mcol, bwwx, &bwct, &bwcb);
                            float prev_bwcb = obs_ceil_at(obs, mcol, bx);
                            bool bhit_l = (bws < 240.0f && bwb > bws + 3.0f && by > bws + 4.0f && (by - head_h) < bwb - 2.0f);
                            bool bhit_h = (bwcb > 16.0f && (bwct > 16.0f || bwcb > prev_bwcb + 4.0f) &&
                                           by > bwct + 4.0f && (by - head_h) < bwcb - 2.0f);
                            if (bhit_l || bhit_h) {
                                nbx = (float)(bwcol * 16) - 6.01f;
                                bvx = 0.0f;
                            }
                        }
                        bx = nbx;
                        if (bhold > 0 && bvy < 0.0f) {
                            bvy += 0.19f;
                            bhold--;
                        } else {
                            bhold = 0;
                            bvy += 0.43f;
                        }
                        if (bvy > 4.6f) bvy = 4.6f;
                        by += bvy;
                        if (bvy < 0.0f) {
                            float bcy = fmaxf(obs_ceil_at(obs, mcol, bx - 6.0f), obs_ceil_at(obs, mcol, bx + 4.0f));
                            if (bcy > 16.0f && (by - head_h) < bcy && (pby - head_h) >= bcy - 8.0f) {
                                by = bcy + head_h;
                                bvy = 1.2f;
                                bhold = 0;
                            }
                        }
                        if (bvy >= 0.0f) {
                            float u = fminf(obs_support_at(obs, mcol, bx - 4.0f, pby),
                                            obs_support_at(obs, mcol, bx + 4.0f, pby));
                            if (u < 240.0f && pby <= u + 5.0f && by >= u) {
                                landed_safe = true;
                                break;
                            }
                        }
                        if (by > 218.0f) break;
                    }
                    if (!landed_safe) {
                        score -= 78.0f;
                    } else if (mvx < 1.2f) {
                        score -= 22.0f;
                    }
                } else {
                    float far_surf = obs_surface_at(obs, mcol, mx + 18.0f);
                    if (mvy >= 0.0f && my > 176.0f) score -= 58.0f;
                    else if (far_surf < 240.0f && mvy >= -0.4f && my > far_surf + 6.0f) score -= 68.0f;
                    else if (mvx < 1.2f) score -= 28.0f;
                }
            } else if (obs->underwater && my < 54.0f && end_surf > 96.0f) {
                score -= (54.0f - my) * 0.08f;
            }

            // Underwater tunnel guidance: when a hanging ceiling blocks the upper lane ahead, reward sinking below it
            if (obs->underwater) {
                float actop, acbot;
                obs_ceil_span_at(obs, mcol, mx + 12.0f, &actop, &acbot);
                if (acbot > 16.0f && my > actop + 2.0f && (my - head_h) < acbot + 4.0f) {
                    score -= ((acbot + head_h + 6.0f) - my) * 0.35f;
                }
            }

            // Encourage clearing tall pipes/steps cleanly instead of pressing face-first into a wall
            if (obs->next_wall_dx < 26.0f && dx < 2.0f && on_ground &&
                (act == ACT_RIGHT_WALK || act == ACT_RIGHT_RUN)) {
                score -= 8.0f;
            }

            // Keep feet on the runway on clear ground when no threat is within immediate jump range (< 58 px)
            bool threat_close = false;
            for (int i = 0; i < nth; i++) {
                if (obs->threats[i].dx > -14.0f && obs->threats[i].dx < 58.0f) {
                    threat_close = true;
                    break;
                }
            }
            if (obs->guest_synced && !obs->underwater && obs->on_ground && is_jump_act && !threat_close &&
                obs->next_wall_dx > 48.0f && obs->next_pit_dx > runway_min_pit_dx + 6.0f) {
                score -= (obs->next_pit_dx < 168.0f) ? 6.5f : 4.2f;
            }

            // Build sprint speed on the runway before gap+pipe combos or wide open gaps ("higher, faster")
            bool clear_for_sprint = obs->guest_synced ? !threat_close : (nth == 0);
            if (obs->on_ground && obs->next_pit_dx > runway_min_pit_dx && obs->next_pit_dx < 128.0f &&
                (obs->pit_far_wall_h >= 16.0f || (obs->next_pit_width >= 48.0f && clear_for_sprint))) {
                if (act == ACT_RIGHT_RUN) score += 2.8f;
                else if (act == ACT_RIGHT_WALK) score -= 2.5f;
            } else if (act == ACT_RIGHT_RUN && obs->next_pit_dx > (obs->guest_synced ? 52.0f : 64.0f) && clear_for_sprint) {
                score += 2.2f;
            }
            if (act == ACT_IDLE) {
                score -= 1.2f;
            }
        }

        out_scores[act] = score;
        if (score > best_overall) best_overall = score;
    }

    // If standing slow right at a gap/blocked-ledge where every forward jump lacks momentum and dies in the pit,
    // actively back up onto the runway (ACT_LEFT) instead of freezing in place with ACT_IDLE / ACT_FIRE_OR_BRAKE.
    if (obs->on_ground && obs->next_pit_dx < 28.0f && fabsf(obs->vx) < 1.5f && nth == 0) {
        bool any_right_safe = false;
        for (int a = ACT_RIGHT_WALK; a <= ACT_RIGHT_RUN_JUMP_HIGH; a++) {
            if (out_scores[a] > -25.0f) {
                any_right_safe = true;
                break;
            }
        }
        if (!any_right_safe && out_scores[ACT_LEFT] > -35.0f) {
            out_scores[ACT_LEFT] += 18.0f;
            if (out_scores[ACT_LEFT] > best_overall) best_overall = out_scores[ACT_LEFT];
        }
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
        // rollouts take precedence as dynamic multi-enemy swarm density rises or on live Switch multi-tier/water stages.
        float b = persona->mlp_blend / (1.0f + 0.85f * (float)obs->num_threats);
        if (obs->guest_synced && (obs->underwater || obs->next_pit_dx < 112.0f || obs->ground_y < 180.0f)) {
            b *= 0.15f;
        }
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
    if (obs->guest_synced && obs->on_ground && max_s < -25.0f) {
        temp = 0.0f;  // never sample randomly when cornered on the ground: deterministically jump clear
    } else if (obs->guest_synced && (obs->next_pit_dx < 72.0f || !obs->on_ground)) {
        temp *= 0.25f;
    }
    if (temp <= 0.08f) {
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
    if (obs->guest_synced && getenv("LARECOMP_AI_TRACE_DEC")) {
        fprintf(stderr,
                "[ai-dec] x=%.1f y=%.1f vx=%.2f vy=%.2f g=%d pit=%.0f/%.0f wall=%.0f/%.0f nth=%d t0=%.1f,%.1f -> act=%u (arg=%u) sc=[%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f]\n",
                obs->x, obs->y, obs->vx, obs->vy, obs->on_ground ? 1 : 0, obs->next_pit_dx, obs->next_pit_width,
                obs->next_wall_dx, obs->next_wall_h, obs->num_threats,
                obs->num_threats > 0 ? obs->threats[0].dx : 999.0f,
                obs->num_threats > 0 ? obs->threats[0].dy : 0.0f,
                d.action, argmax_a,
                plan_scores[0], plan_scores[1], plan_scores[2], plan_scores[3], plan_scores[4],
                plan_scores[5], plan_scores[6], plan_scores[7], plan_scores[8], plan_scores[9]);
    }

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
