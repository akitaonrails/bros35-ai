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
