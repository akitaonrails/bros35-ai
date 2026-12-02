// Fast 60 Hz C Super Mario Bros. 35 course & dynamic enemy-swarm simulator (ai_sim.c).
// Models all 32 SMB1 course archetypes, NTSC/SMB35 Mario physics, combo stomps, shell chains, fireballs, item
// roulette, countdown clock, and continuous PopEnemy swarm injection so 34 AI bots play genuine closed-loop SMB35
// courses in parallel (< 0.1 ms/frame total) and train policies at >50,000 steps/sec.
#pragma once
#include "ai_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AI_SIM_MAX_ENEMIES  16
#define AI_SIM_MAX_QUEUE    32
#define AI_SIM_MAX_FIREBALL 2
#define AI_SIM_TILE         16
#define AI_SIM_SYNTH_COLS   224  // 3584 px default synthetic course length (~14 NES screens)
#define AI_SIM_MAP_COLS     416  // 6656 px max course width (fits widest real SMB1 RomFS courses, e.g. 8-1)

typedef struct {
    bool active;
    uint8_t kind;
    int8_t hp;
    uint8_t from_player;   // 0..34 if injected via PopEnemy, 127 if native course enemy
    bool shell_idle;
    bool shell_sliding;
    float x, y, vx, vy;
    float anchor_x, anchor_y;
    uint16_t timer;
} AiSimEnemy;

typedef struct {
    bool active;
    float x, y, vx, vy;
} AiFireball;

typedef struct {
    uint8_t kind;
    uint8_t from_player;
} AiQueuedEnemy;

// Events emitted during a single frame or multi-frame step of AiSim.
typedef struct {
    int defeated_count;
    uint8_t defeated_kinds[16];  // Enemies killed by Mario -> sent as RPC_ATTACK to target(s)
    int popped_count;
    AiQueuedEnemy popped[8];     // Injected enemies spawned into the viewport -> RPC_POP
    bool used_roulette;
    uint8_t item_gained;         // 1=Mushroom, 2=Fire, 3=Star, 4=POW
    bool course_cleared;
    bool died;
    uint8_t killer_id;           // 0..34 opponent KO credit, or 127 (pit/clock/native enemy)
} AiSimStepEvents;

typedef struct {
    uint64_t rng;
    uint32_t frame;
    uint8_t courses[35];
    int course_idx;
    uint8_t current_course;      // 0..31 (world * 4 + stage)

    // Terrain columns (16 px each): ground_y (>240 = pit), obstacle height, bottom solid Y, and ceiling Y
    float ground_y[AI_SIM_MAP_COLS];
    float obstacle_h[AI_SIM_MAP_COLS];
    float bot_y[AI_SIM_MAP_COLS];
    float ceil_y[AI_SIM_MAP_COLS];
    float ceil_thick[AI_SIM_MAP_COLS];
    bool has_piranha[AI_SIM_MAP_COLS];
    float goal_x;                // Flagpole / axe X coordinate (pixels)
    bool guest_synced;           // True when synchronized to a live CRemotePlayer in Switch guest RAM
    bool underwater;             // True in underwater courses (2-2, 7-2, underwater sub-areas)
    uint64_t guest_grid_id;      // Last CCourseWorld grid pointer observed in guest RAM
    uint8_t spawned_col;         // Furthest column whose native enemies have been spawned

    // Mario state
    float x, y, vx, vy;
    bool on_ground;
    int jump_hold;
    bool prev_jump_btn;
    bool prev_run_btn;
    int powerup;                 // AI_POWER_*
    int invuln_frames;
    int star_frames;
    int freeze_frames;           // Powerup/transition timer-freeze frames
    int fire_cooldown;
    int stomp_combo;
    int roulette_frames;         // Spinning roulette countdown before item lands

    // Match resources
    int coins;
    float timer_s;               // Starts at 35s (or +start bonus), caps at 400s
    bool hurry_up;
    bool dead;
    uint8_t killer_id;
    uint8_t last_hit_from;       // Opponent who injected the enemy that most recently hit/threatened Mario
    uint32_t last_hit_frame;

    // Active entities & incoming PopEnemy queue
    AiSimEnemy enemies[AI_SIM_MAX_ENEMIES];
    AiFireball fireballs[AI_SIM_MAX_FIREBALL];
    AiQueuedEnemy queue[AI_SIM_MAX_QUEUE];
    int q_head, q_count;

    // Cumulative stats for tests/telemetry
    int courses_cleared;
    int total_kills;
    int injected_kills;
} AiSim;

typedef struct {
    uint8_t kind;
    float x, y, vx, vy;
} AiGuestEnemy;

typedef struct AiGuestSyncState {
    bool valid;
    bool dead;
    bool underwater;
    uint64_t grid_id;
    int map_cols;
    float goal_x;
    float ground_y[AI_SIM_MAP_COLS];
    float obstacle_h[AI_SIM_MAP_COLS];
    float bot_y[AI_SIM_MAP_COLS];
    float ceil_y[AI_SIM_MAP_COLS];
    float ceil_thick[AI_SIM_MAP_COLS];
    float x, y, vx, vy;
    bool on_ground;
    int powerup;
    int num_enemies;
    AiGuestEnemy enemies[AI_SIM_MAX_ENEMIES];
} AiGuestSyncState;

void ai_sim_init(AiSim *sim, const uint8_t courses[35], int start_powerup, uint64_t seed);
void ai_sim_sync_guest(AiSim *sim, const AiGuestSyncState *gs);
void ai_sim_enqueue_enemy(AiSim *sim, uint8_t kind, uint8_t from_player);
bool ai_sim_trigger_roulette(AiSim *sim);
void ai_sim_grant_ko_bonus(AiSim *sim, float victim_timer_s, int victim_coins);
void ai_sim_step(AiSim *sim, uint8_t buttons, AiSimStepEvents *ev);
void ai_sim_observe(const AiSim *sim, int max_enemies, int players_left, int attackers_count, int target_mode,
                    AiObs *out_obs, float out_vec[AI_OBS_DIM]);

// Enemy classification helpers shared with ai_planner.c.
bool ai_enemy_stompable(uint8_t kind, bool shell_sliding);
bool ai_enemy_lethal_top(uint8_t kind);
void ai_enemy_half_extents(uint8_t kind, float *hw, float *hh);

#ifdef __cplusplus
}
#endif
