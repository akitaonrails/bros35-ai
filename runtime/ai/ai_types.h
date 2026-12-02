// Core types for the parallel local Super Mario Bros. 35 AI engine (runtime/ai/).
// Structured ego-centric observations decouple the AI decision brain from whether courses are stepped by the
// built-in lightweight C course+swarm simulator (ai_sim.c) or read directly from Switch guest RAM (Milestone 5).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// SMB35 enemy kind IDs (matching Switch v1.0.2 main+0xd91d10 and Eagle RPC_ATTACK / RPC_POP).
enum {
    AI_ENEMY_GOOMBA         = 3,
    AI_ENEMY_KOOPA_G        = 4,
    AI_ENEMY_KOOPA_R        = 5,
    AI_ENEMY_PARATROOPA_G   = 7,
    AI_ENEMY_PARATROOPA_FLY = 8,
    AI_ENEMY_PARATROOPA_R   = 9,
    AI_ENEMY_SPINY          = 11,
    AI_ENEMY_PIRANHA        = 12,
    AI_ENEMY_BUZZY          = 13,
    AI_ENEMY_BULLET_BILL    = 14,
    AI_ENEMY_BLOOPER        = 15,
    AI_ENEMY_LAKITU         = 16,
    AI_ENEMY_HAMMER_BRO     = 17,
    AI_ENEMY_PODOBOO        = 18,
    AI_ENEMY_CHEEP          = 19,
    AI_ENEMY_BOWSER         = 24,
    AI_ENEMY_HAMMER_PROJ    = 30,  // Airborne projectile hazard (Hammer Bro hammer / Bowser flame)
};

enum {
    AI_POWER_SMALL = 0,
    AI_POWER_SUPER = 1,
    AI_POWER_FIRE  = 2,
    AI_POWER_STAR  = 3,
};

// Discrete macro-actions evaluated by both the kinematic lookahead planner and the Jev-style micro-MLP.
enum {
    ACT_IDLE                 = 0,
    ACT_LEFT                 = 1,
    ACT_LEFT_JUMP            = 2,
    ACT_RIGHT_WALK           = 3,
    ACT_RIGHT_RUN            = 4,
    ACT_RIGHT_JUMP_SHORT     = 5,
    ACT_RIGHT_JUMP_HIGH      = 6,
    ACT_RIGHT_RUN_JUMP_SHORT = 7,
    ACT_RIGHT_RUN_JUMP_HIGH  = 8,
    ACT_FIRE_OR_BRAKE        = 9,
    AI_NUM_ACTIONS           = 10,
};

// Controller button bits used internally by the simulator and action mapper.
enum {
    AI_BTN_LEFT  = 1 << 0,
    AI_BTN_RIGHT = 1 << 1,
    AI_BTN_DOWN  = 1 << 2,
    AI_BTN_UP    = 1 << 3,
    AI_BTN_JUMP  = 1 << 4,
    AI_BTN_RUN   = 1 << 5,
};

// SMB35 targeting modes (matching Eagle RPC_TARGET).
enum {
    AI_TARGET_RANDOM    = 0,
    AI_TARGET_ATTACKERS = 1,
    AI_TARGET_LOW_TIME  = 2,
    AI_TARGET_MOST_COIN = 3,
};

// Amateur human skill tiers & lobby presets (Settings.ai_difficulty).
enum {
    AI_TIER_ROOKIE  = 0,
    AI_TIER_CASUAL  = 1,
    AI_TIER_REGULAR = 2,
    AI_TIER_STRONG  = 3,
};

enum {
    AI_DIFF_AMATEUR_MIX = 0,  // Realistic Switch lobby mix (rookies through strong amateurs)
    AI_DIFF_CASUAL      = 1,  // Relaxed pace: mostly rookies and casual players
    AI_DIFF_CHALLENGING = 2,  // Competitive lobby: regular and strong amateurs
    AI_DIFF_CHAOTIC     = 3,  // Aggressive attackers + high enemy-resend pressure
    AI_DIFF_COUNT       = 4,
};

#define AI_MAX_OBS_THREATS 8
#define AI_TERRAIN_SLICES  12
#define AI_PLAN_SLICES     16  // Extended 224 px terrain window (-1..+14 cols) for gap + far-side pipe rollouts
#define AI_OBS_DIM         96  // 16 self/match + 32 terrain + 48 dynamic threats (8 x 6)

typedef struct {
    uint8_t kind;
    float dx, dy;        // Relative to Mario center (pixels; +dx is ahead/right, +dy is below)
    float vx, vy;        // Pixels per frame
    float half_w, half_h;
    bool stompable;      // Safe to land on with downward velocity
    bool lethal_top;     // Spiny, Piranha, Podoboo, projectiles, Bowser (without Star)
    bool is_shell;       // Sliding or stationary shell
    bool is_injected;    // Sent by another player (PopEnemy)
} AiThreat;

typedef struct {
    // Mario kinematics & resources
    float x, y;          // World coordinates (pixels; ground baseline y = 192, +y is downward)
    float vx, vy;
    float ground_y;      // Ground y directly beneath Mario (> 240 if over a pit)
    bool on_ground;
    int jump_hold_left;
    int powerup;         // AI_POWER_*
    int invuln_frames;
    int star_frames;
    int fire_cooldown;
    int coins;
    float timer_s;       // Remaining SMB35 countdown clock (0..400s)
    bool hurry_up;

    // Terrain slices from dx = -16 to +160 px (16 px per column) + extended 16-slice planner band
    bool guest_synced;
    bool underwater;
    float slice_ground_y[AI_TERRAIN_SLICES];  // > 240 means pit
    float slice_step_h[AI_TERRAIN_SLICES];    // Obstacle/pipe height above ground (pixels)
    float slice_ceil_y[AI_TERRAIN_SLICES];    // Overhead block/ceiling bottom Y (0 = open sky)
    bool slice_pit[AI_TERRAIN_SLICES];
    float plan_surf_y[AI_PLAN_SLICES];        // Top walkable surface Y (> 240 = open pit)
    float plan_bot_y[AI_PLAN_SLICES];         // Bottom solid Y of platform (240 = solid ground, < 200 = pit below)
    float plan_ceil_y[AI_PLAN_SLICES];        // Overhead block/ceiling bottom Y (0 = open sky)
    float plan_ceil_thick[AI_PLAN_SLICES];    // Vertical thickness of ceiling span (0 -> default 16 px block)
    float next_pit_dx;                        // Distance to next pit start (999 if none within 224 px)
    float next_pit_width;
    float pit_far_wall_h;                     // Pipe/step height blocking the far landing edge of next pit (px)
    float next_wall_dx;                       // Distance to next pipe/step wall (999 if none)
    float next_wall_h;
    float goal_dx;                            // Remaining horizontal distance to course flagpole/axe/pipe

    // Dynamic threats sorted by encounter urgency
    int num_threats;
    AiThreat threats[AI_MAX_OBS_THREATS];

    // Match-level context
    int players_left;
    int attackers_count;
    int incoming_queue;
    int target_mode;
} AiObs;

typedef struct {
    uint8_t tier;                  // AI_TIER_*
    uint8_t horizon_frames;        // Lookahead horizon (12..38 frames)
    uint8_t max_tracked_enemies;   // Max threats perceived at once (2..8)
    uint8_t decision_period;       // Frames between action updates (3..9)
    float temperature;             // Calibrated softmax sampling temperature (0.20..1.35)
    float mlp_blend;               // Weight of Jev-style MLP logits vs kinematic planner [0..1]
    float hesitation_prob;         // Chance to briefly brake/hesitate before wide pits or dense swarms
    float stomp_greed;             // Bonus weight on chain-stomping enemies for time
    int roulette_coin_threshold;   // Spends 20 coins when coins >= this or when cornered
    bool panic_roulette;           // Hits X immediately when damaged or surrounded with >=20 coins
    uint8_t base_target_mode;      // Preferred AI_TARGET_*
    uint16_t retarget_frames;      // Typical frames between target-mode reconsiderations
} AiPersona;

typedef struct {
    uint8_t action;        // ACT_*
    uint8_t buttons;       // AI_BTN_* for this frame
    bool use_roulette;     // Spend 20 coins on Item Roulette
    int8_t new_target_mode; // -1: unchanged, else AI_TARGET_*
} AiDecision;

void ai_persona_init(AiPersona *p, int slot_index, int difficulty_preset, uint64_t seed);
void ai_persona_name(int slot_index, uint8_t tier, uint64_t seed, char out[34]);
uint8_t ai_action_to_buttons(uint8_t action, int hold_frame, uint32_t tick);

// Tactical kinematic forward-search evaluator & Expert Oracle (ai_planner.c).
void ai_planner_score_actions(const AiObs *obs, const AiPersona *persona, float out_scores[AI_NUM_ACTIONS],
                              bool *out_cornered);
uint8_t ai_oracle_best_action(const AiObs *obs, float out_scores[AI_NUM_ACTIONS]);

// Full bot decision step combining calibrated MLP + kinematic safety/lookahead + amateur persona sampling.
AiDecision ai_decide(const AiObs *obs, const float obs_vec[AI_OBS_DIM], const AiPersona *persona, uint64_t *rng_state);

#ifdef __cplusplus
}
#endif
