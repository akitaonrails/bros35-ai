// Compact Jev-style calibrated micro-MLP policy head (96 -> 128 -> 64 -> 11) in pure C.
// Evaluates structured ego-centric scene telemetry in ~3 microseconds with zero heap allocations.
#pragma once
#include "ai_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AI_MLP_IN   AI_OBS_DIM  // 96
#define AI_MLP_H1   128
#define AI_MLP_H2   64
#define AI_MLP_OUT  11          // 10 movement macro-actions + 1 roulette trigger logit

typedef struct {
    float w1[AI_MLP_H1 * AI_MLP_IN];
    float b1[AI_MLP_H1];
    float w2[AI_MLP_H2 * AI_MLP_H1];
    float b2[AI_MLP_H2];
    float w3[AI_MLP_OUT * AI_MLP_H2];
    float b3[AI_MLP_OUT];
    bool trained;
} AiMlpWeights;

const AiMlpWeights *ai_mlp_default_weights(void);
void ai_mlp_forward(const AiMlpWeights *w, const float in[AI_MLP_IN], float out_logits[AI_MLP_OUT]);

#ifdef __cplusplus
}
#endif
