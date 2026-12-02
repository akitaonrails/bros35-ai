// Parallel worker pool & match controller for up to 34 simultaneous local AI opponents.
#pragma once
#include "ai_sim.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AI_MAX_BOTS         34
#define AI_MAX_STEP_FRAMES  48

typedef struct {
    bool active;
    int player_id;          // 0..34
    AiPersona persona;
    AiSim sim;
    uint64_t rng;
    uint8_t current_action;
    uint8_t action_age;
    uint8_t jump_cooldown;   // Enforces >= 4 frames of JUMP=0 between jumps so buffered CRemotePlayer always sees 0->1
    uint8_t jump_hold_sent;  // Consecutive frames AI_BTN_JUMP has been emitted on the current jump
    bool was_on_ground;      // Persists across guest-synced ticks so touchdown triggers immediate re-plan & 0->1 edge
    uint16_t stuck_frames;   // Consecutive frames without rightward progress past max X (triggers backstep + high jump)
    float last_progress_x;
    uint8_t target_mode;
    uint16_t since_retarget;
    uint8_t frame_buttons[AI_MAX_STEP_FRAMES];
    int frame_buttons_count;
    AiSimStepEvents tick_ev; // Accumulated events over a batch of frames
} AiBotSlot;

typedef struct AiMatchPool AiMatchPool;

// Lifecycle of the reusable parallel worker pool (4 background worker threads).
AiMatchPool *ai_pool_acquire(void);
void ai_pool_step_bots(AiMatchPool *pool, AiBotSlot *slots, int nslots, int frames_to_step,
                       int players_left, const uint8_t attackers_per_id[35]);

#ifdef __cplusplus
}
#endif
