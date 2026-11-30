// Pure-C forward inference for the Jev-style calibrated micro-MLP (96 -> 128 -> 64 -> 11).
#include "ai_mlp.h"

#include "ai_weights_data.inc"

const AiMlpWeights *ai_mlp_default_weights(void) {
    return &k_default_mlp_weights;
}

void ai_mlp_forward(const AiMlpWeights *w, const float in[AI_MLP_IN], float out_logits[AI_MLP_OUT]) {
    float h1[AI_MLP_H1];
    float h2[AI_MLP_H2];

    for (int i = 0; i < AI_MLP_H1; i++) {
        float acc = w->b1[i];
        const float *row = &w->w1[i * AI_MLP_IN];
        for (int j = 0; j < AI_MLP_IN; j++) {
            acc += row[j] * in[j];
        }
        h1[i] = acc > 0.0f ? acc : 0.0f;
    }

    for (int i = 0; i < AI_MLP_H2; i++) {
        float acc = w->b2[i];
        const float *row = &w->w2[i * AI_MLP_H1];
        for (int j = 0; j < AI_MLP_H1; j++) {
            acc += row[j] * h1[j];
        }
        h2[i] = acc > 0.0f ? acc : 0.0f;
    }

    for (int i = 0; i < AI_MLP_OUT; i++) {
        float acc = w->b3[i];
        const float *row = &w->w3[i * AI_MLP_H2];
        for (int j = 0; j < AI_MLP_H2; j++) {
            acc += row[j] * h2[j];
        }
        out_logits[i] = acc;
    }
}
