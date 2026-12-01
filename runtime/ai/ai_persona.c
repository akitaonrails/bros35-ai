// Amateur human persona profiles, believable player handles, and action-to-pad mapping.
#include "ai_types.h"

#include <stdio.h>
#include <string.h>

static uint32_t mix32(uint64_t x) {
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return (uint32_t)x;
}

static float unit_f(uint64_t seed, uint32_t salt) {
    return (float)(mix32(seed ^ ((uint64_t)salt * 0x9E3779B97F4A7C15ull)) & 0xFFFFu) / 65535.0f;
}

void ai_persona_init(AiPersona *p, int slot_index, int difficulty_preset, uint64_t seed) {
    memset(p, 0, sizeof *p);
    uint64_t h = seed ^ ((uint64_t)(slot_index + 1) * 0xD1B54A32D192ED03ull);
    int pct = (int)(mix32(h) % 100u);

    uint8_t tier = AI_TIER_CASUAL;
    switch (difficulty_preset) {
    case AI_DIFF_CASUAL:
        tier = pct < 45 ? AI_TIER_ROOKIE : pct < 85 ? AI_TIER_CASUAL : AI_TIER_REGULAR;
        break;
    case AI_DIFF_CHALLENGING:
        tier = pct < 18 ? AI_TIER_CASUAL : pct < 65 ? AI_TIER_REGULAR : AI_TIER_STRONG;
        break;
    case AI_DIFF_CHAOTIC:
        tier = pct < 12 ? AI_TIER_ROOKIE : pct < 38 ? AI_TIER_CASUAL : pct < 72 ? AI_TIER_REGULAR : AI_TIER_STRONG;
        break;
    case AI_DIFF_AMATEUR_MIX:
    default:
        tier = pct < 20 ? AI_TIER_ROOKIE : pct < 55 ? AI_TIER_CASUAL : pct < 85 ? AI_TIER_REGULAR : AI_TIER_STRONG;
        break;
    }

    p->tier = tier;
    float j0 = unit_f(h, 1), j1 = unit_f(h, 2), j2 = unit_f(h, 3);

    switch (tier) {
    case AI_TIER_ROOKIE:
        p->horizon_frames = (uint8_t)(20 + (int)(j0 * 3.9f));       // 20..23 frames (~3.5 tiles lookahead)
        p->max_tracked_enemies = 3;                                 // 3 closest threats
        p->decision_period = (uint8_t)(7 + (j2 > 0.5f));            // 7..8 frames reaction cadence
        p->temperature = 0.58f + j0 * 0.16f;
        p->mlp_blend = 0.30f;
        p->hesitation_prob = 0.08f;
        p->stomp_greed = 0.55f;
        p->roulette_coin_threshold = 30 + (int)(j1 * 10.0f);
        p->panic_roulette = false;
        p->retarget_frames = (uint16_t)(600 + (int)(j2 * 300.0f));
        break;
    case AI_TIER_CASUAL:
        p->horizon_frames = (uint8_t)(25 + (int)(j0 * 3.9f));       // 25..28 frames
        p->max_tracked_enemies = (uint8_t)(4 + (j1 > 0.5f));        // 4..5 threats
        p->decision_period = (uint8_t)(5 + (j2 > 0.5f));            // 5..6 frames
        p->temperature = 0.35f + j0 * 0.12f;
        p->mlp_blend = 0.26f;
        p->hesitation_prob = 0.03f;
        p->stomp_greed = 0.85f;
        p->roulette_coin_threshold = 23 + (int)(j1 * 7.0f);
        p->panic_roulette = j2 > 0.35f;
        p->retarget_frames = (uint16_t)(420 + (int)(j2 * 240.0f));
        break;
    case AI_TIER_REGULAR:
        p->horizon_frames = (uint8_t)(31 + (int)(j0 * 4.9f));       // 31..35 frames
        p->max_tracked_enemies = (uint8_t)(6 + (j1 > 0.5f));        // 6..7 threats
        p->decision_period = (uint8_t)(3 + (j2 > 0.5f));            // 3..4 frames
        p->temperature = 0.18f + j0 * 0.08f;
        p->mlp_blend = 0.22f;
        p->hesitation_prob = 0.01f;
        p->stomp_greed = 1.20f;
        p->roulette_coin_threshold = 20 + (int)(j1 * 4.0f);
        p->panic_roulette = true;
        p->retarget_frames = (uint16_t)(280 + (int)(j2 * 180.0f));
        break;
    case AI_TIER_STRONG:
    default:
        p->horizon_frames = (uint8_t)(36 + (int)(j0 * 4.9f));       // 36..40 frames
        p->max_tracked_enemies = AI_MAX_OBS_THREATS;                // all 8 threats
        p->decision_period = (uint8_t)(2 + (j2 > 0.6f));            // 2..3 frames
        p->temperature = 0.08f + j0 * 0.06f;
        p->mlp_blend = 0.16f;
        p->hesitation_prob = 0.0f;
        p->stomp_greed = 1.60f;
        p->roulette_coin_threshold = 20 + (int)(j1 * 2.0f);
        p->panic_roulette = true;
        p->retarget_frames = (uint16_t)(180 + (int)(j2 * 140.0f));
        break;
    }

    if (difficulty_preset == AI_DIFF_CHAOTIC) {
        p->base_target_mode = (slot_index & 1) ? AI_TARGET_ATTACKERS : AI_TARGET_LOW_TIME;
        p->stomp_greed += 0.45f;
        p->roulette_coin_threshold = 20;
    } else {
        uint32_t tm = mix32(h ^ 0x55AA55AAull) % 100u;
        p->base_target_mode = tm < 35 ? AI_TARGET_RANDOM
                            : tm < 65 ? AI_TARGET_ATTACKERS
                            : tm < 85 ? AI_TARGET_LOW_TIME
                                      : AI_TARGET_MOST_COIN;
    }
}

void ai_persona_name(int slot_index, uint8_t tier, uint64_t seed, char out[34]) {
    static const char *const k_names[64] = {
        "Koji",     "Momo",     "ToadFan",  "Sakura",   "Luigi99",  "Peco",     "Yoshi88",  "Riku",
        "Hana",     "Pixel",    "Buzzy",    "Niko",     "Dash",     "Kamek",    "Sora",     "Kenji",
        "Maru",     "Taro",     "Miki",     "Plumber",  "Chibi",    "Sunny",    "KoopaJr",  "Leo",
        "Aoi",      "Ren",      "Mina",     "Goomba7",  "StarRun",  "Toadette", "Kenta",    "Yuna",
        "Haru",     "Kaito",    "warp42",   "FireBro",  "cappy",    "MarioX",   "Nana",     "Jun",
        "Piranha",  "Tanooki",  "Lakitu",   "kuribo",   "kinoko",   "Daisy",    "Waldo",    "Zack",
        "Benni",    "Coco",     "Fumi",     "Gino",     "Hiro",     "Izumi",    "Jiro",     "Kana",
        "Luca",     "Mei",      "Noa",      "Ollie",    "Pino",     "Rei",      "Shin",     "Toma",
    };
    (void)tier;
    // Bijective stride coprime to 64 guarantees all 34 bots in a match get distinct names
    uint32_t offset = mix32(seed ^ 0xA5A5F00Dull) & 63u;
    uint32_t stride = ((mix32(seed ^ 0x12345678ull) & 31u) * 2u + 1u) & 63u;
    uint32_t idx = (offset + (uint32_t)(slot_index & 63) * stride) & 63u;
    snprintf(out, 34, "%s", k_names[idx]);
}

uint8_t ai_action_to_buttons(uint8_t action, int hold_frame, uint32_t tick) {
    switch (action) {
    case ACT_LEFT:
        return AI_BTN_LEFT;
    case ACT_LEFT_JUMP:
        return AI_BTN_LEFT | (hold_frame < 9 ? AI_BTN_JUMP : 0);
    case ACT_RIGHT_WALK:
        return AI_BTN_RIGHT;
    case ACT_RIGHT_RUN:
        return AI_BTN_RIGHT | AI_BTN_RUN;
    case ACT_RIGHT_JUMP_SHORT:
        return AI_BTN_RIGHT | (hold_frame < 4 ? AI_BTN_JUMP : 0);
    case ACT_RIGHT_JUMP_HIGH:
        return AI_BTN_RIGHT | (hold_frame < 13 ? AI_BTN_JUMP : 0);
    case ACT_RIGHT_RUN_JUMP_SHORT:
        return AI_BTN_RIGHT | AI_BTN_RUN | (hold_frame < 5 ? AI_BTN_JUMP : 0);
    case ACT_RIGHT_RUN_JUMP_HIGH:
        return AI_BTN_RIGHT | AI_BTN_RUN | (hold_frame < 13 ? AI_BTN_JUMP : 0);
    case ACT_FIRE_OR_BRAKE:
        // Pulses B/Run every 4 frames to throw fireballs while easing horizontal momentum
        return ((tick & 3u) < 2u ? AI_BTN_RUN : 0);
    case ACT_IDLE:
    default:
        return 0;
    }
}
