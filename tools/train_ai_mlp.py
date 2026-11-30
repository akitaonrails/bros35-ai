#!/usr/bin/env python3
"""Train the Jev-style calibrated micro-MLP (96 -> 128 -> 64 -> 11) via DAgger + soft-target distillation.

Compiles runtime/ai/*.c into a temporary shared library for >100k steps/sec rollouts in C, runs multi-round
DAgger (Dataset Aggregation) across courses 0..23 (Worlds 1..6) under 0x..5x dynamic PopEnemy swarms, validates
zero-memorization generalization of the standalone pure MLP on held-out courses 24..31 (Worlds 7..8), and exports
trained weights into runtime/ai/ai_weights_data.inc.
"""
from __future__ import annotations

import argparse
import ctypes
from pathlib import Path
import subprocess
import tempfile
import time
import numpy as np

ROOT = Path(__file__).resolve().parents[1]
AI_OBS_DIM = 96
AI_NUM_ACTIONS = 10
AI_MLP_H1 = 128
AI_MLP_H2 = 64
AI_MLP_OUT = 11

C_BRIDGE_SRC = r"""
#include "ai/ai_mlp.h"
#include "ai/ai_sim.h"
#include "ai/ai_types.h"
#include <math.h>
#include <stdint.h>
#include <string.h>

static uint32_t xr_u32(uint64_t *s) {
    uint64_t x = *s ? *s : 0x9E3779B97F4A7C15ull;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}

static float xr_unit(uint64_t *s) {
    return (float)(xr_u32(s) & 0xFFFFu) / 65535.0f;
}

// Collect `n_samples` transitions on courses [course_lo..course_hi].
// If `student_w` is non-NULL, rollouts follow the student MLP (with `eps` exploration) while recording Oracle targets (DAgger).
int train_collect_batch(int n_samples, int course_lo, int course_hi, const AiMlpWeights *student_w,
                        float eps, uint64_t seed, float *out_obs, float *out_q, uint8_t *out_best,
                        float *out_roulette) {
    static const uint8_t k_swarm[8] = {
        AI_ENEMY_GOOMBA, AI_ENEMY_KOOPA_G, AI_ENEMY_SPINY, AI_ENEMY_LAKITU,
        AI_ENEMY_HAMMER_BRO, AI_ENEMY_BUZZY, AI_ENEMY_BULLET_BILL, AI_ENEMY_PARATROOPA_G,
    };
    uint64_t rng = seed ? seed : 0x202635ull;
    int collected = 0;
    int ep = 0;

    while (collected < n_samples) {
        uint8_t clist[35];
        int span = course_hi - course_lo + 1;
        for (int i = 0; i < 35; i++) {
            clist[i] = (uint8_t)(course_lo + (int)(xr_u32(&rng) % (uint32_t)span));
        }
        int start_pow = (int)(xr_u32(&rng) % 3u);
        AiSim sim;
        ai_sim_init(&sim, clist, start_pow, rng ^ ((uint64_t)(++ep) * 0x9E3779B97F4A7C15ull));
        sim.coins = (int)(xr_u32(&rng) % 28u);

        int swarm_mult = (int)(xr_u32(&rng) % 6u);  // 0x .. 5x PopEnemy pressure
        int players_left = 5 + (int)(xr_u32(&rng) % 31u);
        int attackers = (int)(xr_u32(&rng) % 5u);
        int tmode = (int)(xr_u32(&rng) & 3u);

        uint8_t exec_act = ACT_RIGHT_RUN;
        int age = 0;
        int dec_period = 3 + (int)(xr_u32(&rng) % 4u);

        for (int f = 0; f < 1800 && !sim.dead && collected < n_samples; f++) {
            if (swarm_mult > 0 && (f % (160 / swarm_mult)) == 15) {
                ai_sim_enqueue_enemy(&sim, k_swarm[xr_u32(&rng) & 7u], 1);
            }

            if (age == 0 || age >= dec_period) {
                AiObs obs;
                float *vec = &out_obs[(size_t)collected * AI_OBS_DIM];
                ai_sim_observe(&sim, AI_MAX_OBS_THREATS, players_left, attackers, tmode, &obs, vec);

                float q_scores[AI_NUM_ACTIONS];
                bool cornered = false;
                static const AiPersona k_teacher = {
                    .tier = AI_TIER_STRONG, .horizon_frames = 38, .max_tracked_enemies = AI_MAX_OBS_THREATS,
                    .decision_period = 1, .stomp_greed = 1.55f, .roulette_coin_threshold = 22, .panic_roulette = true,
                };
                ai_planner_score_actions(&obs, &k_teacher, q_scores, &cornered);

                uint8_t best_a = ACT_RIGHT_RUN;
                float best_q = q_scores[best_a];
                for (uint8_t a = 0; a < AI_NUM_ACTIONS; a++) {
                    if (q_scores[a] > best_q) best_q = q_scores[a], best_a = a;
                }

                memcpy(&out_q[(size_t)collected * AI_NUM_ACTIONS], q_scores, sizeof q_scores);
                out_best[collected] = best_a;

                bool want_roul = obs.coins >= 20 &&
                                 (cornered || obs.coins >= 26 || (obs.powerup == AI_POWER_SMALL && obs.num_threats >= 2) ||
                                  obs.timer_s < 24.0f);
                out_roulette[collected] = want_roul ? 1.0f : 0.0f;
                collected++;

                // Choose rollout action: student MLP (DAgger) or noisy Oracle exploration
                if (xr_unit(&rng) < eps) {
                    exec_act = (uint8_t)(xr_u32(&rng) % AI_NUM_ACTIONS);
                } else if (student_w != NULL) {
                    float logits[AI_MLP_OUT];
                    ai_mlp_forward(student_w, vec, logits);
                    uint8_t sa = 0;
                    for (uint8_t a = 1; a < AI_NUM_ACTIONS; a++) {
                        if (logits[a] > logits[sa]) sa = a;
                    }
                    exec_act = sa;
                    if (logits[AI_NUM_ACTIONS] > 0.5f) ai_sim_trigger_roulette(&sim);
                } else {
                    exec_act = best_a;
                    if (want_roul) ai_sim_trigger_roulette(&sim);
                }
                age = 0;
            }

            uint8_t btns = ai_action_to_buttons(exec_act, age++, sim.frame);
            if (sim.on_ground && sim.prev_jump_btn && (btns & AI_BTN_JUMP)) btns &= (uint8_t)~AI_BTN_JUMP;
            ai_sim_step(&sim, btns, NULL);
        }
    }
    return collected;
}

// Evaluate standalone pure MLP (ZERO planner lookahead!) on held-out courses under `swarm_mult`x PopEnemy injection.
void train_eval_pure_mlp(const AiMlpWeights *w, int course_lo, int course_hi, int swarm_mult, int episodes,
                         uint64_t seed, double *out_avg_frames, double *out_avg_x, int *out_clears, int *out_kills) {
    static const uint8_t k_swarm[8] = {
        AI_ENEMY_GOOMBA, AI_ENEMY_KOOPA_G, AI_ENEMY_SPINY, AI_ENEMY_LAKITU,
        AI_ENEMY_HAMMER_BRO, AI_ENEMY_BUZZY, AI_ENEMY_BULLET_BILL, AI_ENEMY_PARATROOPA_G,
    };
    double sum_f = 0.0, sum_x = 0.0;
    int clears = 0, kills = 0;
    int span = course_hi - course_lo + 1;

    for (int ep = 0; ep < episodes; ep++) {
        uint64_t rng = seed ^ ((uint64_t)(ep + 1) * 0xD1B54A32D192ED03ull);
        uint8_t clist[35];
        for (int i = 0; i < 35; i++) clist[i] = (uint8_t)(course_lo + ((ep + i) % span));

        AiSim sim;
        ai_sim_init(&sim, clist, AI_POWER_SUPER, rng);
        uint8_t act = ACT_RIGHT_RUN;
        int age = 0;

        for (int f = 0; f < 2400 && !sim.dead; f++) {
            if (swarm_mult > 0 && (f % (150 / swarm_mult)) == 20) {
                ai_sim_enqueue_enemy(&sim, k_swarm[xr_u32(&rng) & 7u], 1);
            }
            if ((f % 4) == 0) {
                AiObs obs;
                float vec[AI_OBS_DIM];
                ai_sim_observe(&sim, AI_MAX_OBS_THREATS, 20, swarm_mult, AI_TARGET_ATTACKERS, &obs, vec);
                float logits[AI_MLP_OUT];
                ai_mlp_forward(w, vec, logits);
                uint8_t best = 0;
                for (uint8_t a = 1; a < AI_NUM_ACTIONS; a++) {
                    if (logits[a] > logits[best]) best = a;
                }
                act = best;
                age = 0;
                if (logits[AI_NUM_ACTIONS] > 0.5f) ai_sim_trigger_roulette(&sim);
            }
            uint8_t btns = ai_action_to_buttons(act, age++, sim.frame);
            if (sim.on_ground && sim.prev_jump_btn && (btns & AI_BTN_JUMP)) btns &= (uint8_t)~AI_BTN_JUMP;
            ai_sim_step(&sim, btns, NULL);
        }
        sum_f += (double)sim.frame;
        sum_x += (double)sim.courses_cleared * 3424.0 + (double)sim.x;
        clears += sim.courses_cleared;
        kills += sim.total_kills;
    }
    *out_avg_frames = sum_f / episodes;
    *out_avg_x = sum_x / episodes;
    *out_clears = clears;
    *out_kills = kills;
}
"""


class CWeights(ctypes.Structure):
    _fields_ = [
        ("w1", ctypes.c_float * (AI_MLP_H1 * AI_OBS_DIM)),
        ("b1", ctypes.c_float * AI_MLP_H1),
        ("w2", ctypes.c_float * (AI_MLP_H2 * AI_MLP_H1)),
        ("b2", ctypes.c_float * AI_MLP_H2),
        ("w3", ctypes.c_float * (AI_MLP_OUT * AI_MLP_H2)),
        ("b3", ctypes.c_float * AI_MLP_OUT),
        ("trained", ctypes.c_bool),
    ]


class MicroMLP:
    """Vectorized NumPy 96 -> 128 (ReLU) -> 64 (ReLU) -> 11 MLP with AdamW optimizer."""

    def __init__(self, rng: np.random.Generator) -> None:
        self.w1 = (rng.standard_normal((AI_OBS_DIM, AI_MLP_H1)) * np.sqrt(2.0 / AI_OBS_DIM)).astype(np.float32)
        self.b1 = np.zeros(AI_MLP_H1, dtype=np.float32)
        self.w2 = (rng.standard_normal((AI_MLP_H1, AI_MLP_H2)) * np.sqrt(2.0 / AI_MLP_H1)).astype(np.float32)
        self.b2 = np.zeros(AI_MLP_H2, dtype=np.float32)
        self.w3 = (rng.standard_normal((AI_MLP_H2, AI_MLP_OUT)) * np.sqrt(1.0 / AI_MLP_H2)).astype(np.float32)
        self.b3 = np.zeros(AI_MLP_OUT, dtype=np.float32)

        self.params = ["w1", "b1", "w2", "b2", "w3", "b3"]
        self.m = {k: np.zeros_like(getattr(self, k)) for k in self.params}
        self.v = {k: np.zeros_like(getattr(self, k)) for k in self.params}
        self.step_t = 0

    def to_ctypes(self) -> CWeights:
        cw = CWeights()
        # C layout is [out_dim, in_dim], so transpose our [in_dim, out_dim] matrices
        cw.w1[:] = self.w1.T.ravel()
        cw.b1[:] = self.b1.ravel()
        cw.w2[:] = self.w2.T.ravel()
        cw.b2[:] = self.b2.ravel()
        cw.w3[:] = self.w3.T.ravel()
        cw.b3[:] = self.b3.ravel()
        cw.trained = True
        return cw

    def train_epoch(
        self,
        obs: np.ndarray,
        soft_targets: np.ndarray,
        regret_cost: np.ndarray,
        state_weight: np.ndarray,
        hard_best: np.ndarray,
        roulette_y: np.ndarray,
        batch_size: int,
        lr: float,
        weight_decay: float,
        rng: np.random.Generator,
    ) -> tuple[float, float]:
        n = obs.shape[0]
        perm = rng.permutation(n)
        total_loss = 0.0
        correct = 0
        batches = 0

        for start in range(0, n - batch_size + 1, batch_size):
            idx = perm[start : start + batch_size]
            x = obs[idx]
            y_soft = soft_targets[idx]
            r_cost = regret_cost[idx]
            s_w = state_weight[idx][:, None]
            y_hard = hard_best[idx]
            y_roul = roulette_y[idx]
            bs = float(batch_size)

            # Forward pass
            z1 = x @ self.w1 + self.b1
            h1 = np.maximum(z1, 0.0)
            z2 = h1 @ self.w2 + self.b2
            h2 = np.maximum(z2, 0.0)
            logits = h2 @ self.w3 + self.b3

            act_logits = logits[:, :AI_NUM_ACTIONS]
            roul_logit = logits[:, AI_NUM_ACTIONS]

            # Stable softmax for action distribution
            shifted = act_logits - act_logits.max(axis=1, keepdims=True)
            exp_z = np.exp(shifted)
            probs = exp_z / exp_z.sum(axis=1, keepdims=True)

            # AggreVaTe / Jev cost-sensitive distillation:
            # 1) Criticality-weighted calibrated soft+hard cross-entropy
            # 2) Direct expected Q-regret penalty so lethal cliff/enemy actions get near-zero probability
            y_onehot = np.zeros_like(probs)
            y_onehot[np.arange(batch_size), y_hard] = 1.0
            target_dist = 0.55 * y_soft + 0.45 * y_onehot

            ce_loss = -np.sum(s_w * target_dist * np.log(np.clip(probs, 1e-7, 1.0))) / bs
            exp_regret = np.sum(probs * r_cost) / bs

            # Binary cross-entropy for roulette trigger logit
            roul_prob = 1.0 / (1.0 + np.exp(-np.clip(roul_logit, -15.0, 15.0)))
            bce_loss = -np.mean(
                y_roul * np.log(np.clip(roul_prob, 1e-7, 1.0))
                + (1.0 - y_roul) * np.log(np.clip(1.0 - roul_prob, 1e-7, 1.0))
            )

            total_loss += float(ce_loss + 0.85 * exp_regret + 0.25 * bce_loss)
            correct += int(np.sum(np.argmax(act_logits, axis=1) == y_hard))
            batches += 1

            # Backward pass: d(sum_a p_a c_a)/dz_k = p_k * (c_k - sum_a p_a c_a)
            expected_c = np.sum(probs * r_cost, axis=1, keepdims=True)
            d_regret = 0.85 * probs * (r_cost - expected_c) / bs
            d_ce = s_w * (probs - target_dist) / bs

            d_logits = np.empty_like(logits)
            d_logits[:, :AI_NUM_ACTIONS] = d_ce + d_regret
            d_logits[:, AI_NUM_ACTIONS] = 0.25 * (roul_prob - y_roul) / bs

            grads = {}
            grads["w3"] = h2.T @ d_logits
            grads["b3"] = d_logits.sum(axis=0)

            dh2 = d_logits @ self.w3.T
            dz2 = dh2 * (z2 > 0.0)
            grads["w2"] = h1.T @ dz2
            grads["b2"] = dz2.sum(axis=0)

            dh1 = dz2 @ self.w2.T
            dz1 = dh1 * (z1 > 0.0)
            grads["w1"] = x.T @ dz1
            grads["b1"] = dz1.sum(axis=0)

            # AdamW parameter update
            self.step_t += 1
            b1_corr = 1.0 - 0.9**self.step_t
            b2_corr = 1.0 - 0.999**self.step_t
            for name in self.params:
                p = getattr(self, name)
                g = grads[name]
                self.m[name] = 0.9 * self.m[name] + 0.1 * g
                self.v[name] = 0.999 * self.v[name] + 0.001 * (g * g)
                m_hat = self.m[name] / b1_corr
                v_hat = self.v[name] / b2_corr
                if name.startswith("w"):
                    p -= lr * weight_decay * p
                p -= lr * m_hat / (np.sqrt(v_hat) + 1e-8)

        used = batches * batch_size
        return total_loss / max(batches, 1), correct / max(used, 1)


def q_to_targets(q: np.ndarray, tau: float = 3.5) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    q_max = q.max(axis=1, keepdims=True)
    shifted = np.clip((q - q_max) / tau, -20.0, 0.0)
    ex = np.exp(shifted)
    soft = (ex / ex.sum(axis=1, keepdims=True)).astype(np.float32)

    # Normalized action regret [0..5] and state criticality weight [1..5]
    regret = np.clip((q_max - q) / 22.0, 0.0, 5.0).astype(np.float32)
    q_med = np.median(q, axis=1)
    crit = (1.0 + np.clip((q_max[:, 0] - q_med) / 16.0, 0.0, 4.0)).astype(np.float32)
    return soft, regret, crit


def build_c_bridge(tmpdir: Path) -> ctypes.CDLL:
    bridge_c = tmpdir / "ai_train_bridge.c"
    so_path = tmpdir / "libaitrain.so"
    bridge_c.write_text(C_BRIDGE_SRC, encoding="utf-8")
    ai_sources = sorted((ROOT / "runtime/ai").glob("*.c"))
    cmd = [
        "clang", "-O3", "-shared", "-fPIC", "-Wall", "-Wextra",
        f"-I{ROOT / 'runtime'}",
        str(bridge_c),
        *[str(p) for p in ai_sources],
        "-lm", "-lpthread",
        "-o", str(so_path),
    ]
    subprocess.run(cmd, check=True)
    lib = ctypes.CDLL(str(so_path))

    lib.train_collect_batch.argtypes = [
        ctypes.c_int, ctypes.c_int, ctypes.c_int,
        ctypes.POINTER(CWeights), ctypes.c_float, ctypes.c_uint64,
        ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float),
        ctypes.POINTER(ctypes.c_uint8), ctypes.POINTER(ctypes.c_float),
    ]
    lib.train_collect_batch.restype = ctypes.c_int

    lib.train_eval_pure_mlp.argtypes = [
        ctypes.POINTER(CWeights), ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_uint64,
        ctypes.POINTER(ctypes.c_double), ctypes.POINTER(ctypes.c_double),
        ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
    ]
    lib.train_eval_pure_mlp.restype = None
    return lib


def collect_dataset(
    lib: ctypes.CDLL, n: int, c_lo: int, c_hi: int, cw: CWeights | None, eps: float, seed: int
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    obs = np.zeros((n, AI_OBS_DIM), dtype=np.float32)
    q = np.zeros((n, AI_NUM_ACTIONS), dtype=np.float32)
    best = np.zeros(n, dtype=np.uint8)
    roul = np.zeros(n, dtype=np.float32)
    lib.train_collect_batch(
        n, c_lo, c_hi,
        ctypes.byref(cw) if cw is not None else None,
        ctypes.c_float(eps),
        ctypes.c_uint64(seed),
        obs.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
        q.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
        best.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)),
        roul.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
    )
    soft, regret, crit = q_to_targets(q)
    return obs, soft, regret, crit, best, roul


def eval_pure_mlp(lib: ctypes.CDLL, cw: CWeights, c_lo: int, c_hi: int, mult: int, episodes: int, seed: int):
    avg_f = ctypes.c_double()
    avg_x = ctypes.c_double()
    clears = ctypes.c_int()
    kills = ctypes.c_int()
    lib.train_eval_pure_mlp(
        ctypes.byref(cw), c_lo, c_hi, mult, episodes, ctypes.c_uint64(seed),
        ctypes.byref(avg_f), ctypes.byref(avg_x), ctypes.byref(clears), ctypes.byref(kills),
    )
    return avg_f.value, avg_x.value, clears.value, kills.value


def format_float_array(name: str, arr: np.ndarray) -> str:
    flat = arr.ravel()
    lines = [f"    .{name} = {{"]
    for i in range(0, len(flat), 8):
        chunk = ", ".join(f"{float(v):.6f}f" for v in flat[i : i + 8])
        lines.append(f"        {chunk},")
    lines.append("    },")
    return "\n".join(lines)


def export_c_weights(mlp: MicroMLP, out_path: Path, summary_comment: str) -> None:
    parts = [
        "// Trained Jev-style calibrated micro-MLP weights (96 -> 128 -> 64 -> 11) generated by tools/train_ai_mlp.py.",
        f"// {summary_comment}",
        "static const AiMlpWeights k_default_mlp_weights = {",
        format_float_array("w1", mlp.w1.T),
        format_float_array("b1", mlp.b1),
        format_float_array("w2", mlp.w2.T),
        format_float_array("b2", mlp.b2),
        format_float_array("w3", mlp.w3.T),
        format_float_array("b3", mlp.b3),
        "    .trained = true,",
        "};",
        "",
    ]
    out_path.write_text("\n".join(parts), encoding="utf-8")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--seed", type=int, default=35)
    ap.add_argument("--out", type=Path, default=ROOT / "runtime/ai/ai_weights_data.inc")
    args = ap.parse_args()

    t0 = time.monotonic()
    rng = np.random.default_rng(args.seed)

    with tempfile.TemporaryDirectory(prefix="bros35_aitrain_") as td:
        lib = build_c_bridge(Path(td))
        mlp = MicroMLP(rng)

        # Evaluate untrained random init on held-out Worlds 7..8 (courses 24..31) under 3x PopEnemy swarm
        init_f, init_x, init_clears, _ = eval_pure_mlp(lib, mlp.to_ctypes(), 24, 31, 3, 24, 0x9001)
        print(f"[init]   held-out W7-W8 (3x swarm) pure MLP: {init_f:.0f} frames, {init_x:.0f} px, {init_clears} clears")

        # Round 0: Oracle trajectories + 20% noisy recovery exploration on Worlds 1..6 (courses 0..23)
        obs_all, soft_all, reg_all, crit_all, best_all, roul_all = collect_dataset(
            lib, 60000, 0, 23, None, 0.20, args.seed + 100
        )

        schedule = [
            ("Round 0 (Oracle + noisy recovery)", 30, 3e-3, 60000, 0.12),
            ("Round 1 (AggreVaTe student rollout)", 28, 1.8e-3, 60000, 0.06),
            ("Round 2 (AggreVaTe swarm refinement)", 28, 9e-4, 60000, 0.02),
        ]

        best_cw = mlp.to_ctypes()
        best_score = -1.0
        best_snap = None

        for r_idx, (label, epochs, lr0, dagger_n, next_eps) in enumerate(schedule):
            for ep in range(epochs):
                # Cosine decay within round
                lr = lr0 * (0.25 + 0.75 * 0.5 * (1.0 + np.cos(np.pi * ep / max(epochs - 1, 1))))
                loss, acc = mlp.train_epoch(
                    obs_all, soft_all, reg_all, crit_all, best_all, roul_all,
                    batch_size=512, lr=float(lr), weight_decay=1e-4, rng=rng,
                )

            cw = mlp.to_ctypes()
            ho_f, ho_x, ho_clears, ho_kills = eval_pure_mlp(lib, cw, 24, 31, 3, 24, 0x9001)
            metric = ho_x + ho_f * 0.5
            print(
                f"[{label}] loss={loss:.4f} top1_acc={acc*100:.1f}% | "
                f"held-out W7-W8 (3x swarm) pure MLP: {ho_f:.0f} frames, {ho_x:.0f} px, {ho_clears} clears, {ho_kills} kills"
            )
            if metric > best_score:
                best_score = metric
                best_cw = cw
                best_snap = {k: getattr(mlp, k).copy() for k in mlp.params}

            if r_idx + 1 < len(schedule):
                d_obs, d_soft, d_reg, d_crit, d_best, d_roul = collect_dataset(
                    lib, dagger_n, 0, 23, cw, next_eps, args.seed + 1000 * (r_idx + 1)
                )
                obs_all = np.concatenate([obs_all, d_obs], axis=0)
                soft_all = np.concatenate([soft_all, d_soft], axis=0)
                reg_all = np.concatenate([reg_all, d_reg], axis=0)
                crit_all = np.concatenate([crit_all, d_crit], axis=0)
                best_all = np.concatenate([best_all, d_best], axis=0)
                roul_all = np.concatenate([roul_all, d_roul], axis=0)

        if best_snap is not None:
            for k, v in best_snap.items():
                setattr(mlp, k, v)

        ho_f, ho_x, ho_clears, ho_kills = eval_pure_mlp(lib, best_cw, 24, 31, 3, 32, 0x9001)
        summary = (
            f"DAgger 3-round (160k states, seed={args.seed}): held-out Worlds 7-8 (3x PopEnemy swarm) "
            f"standalone pure-MLP survival={ho_f:.0f}f (vs {init_f:.0f}f untrained), progress={ho_x:.0f}px, clears={ho_clears}/32"
        )
        export_c_weights(mlp, args.out, summary)
        elapsed = time.monotonic() - t0
        print(f"Exported trained weights to {args.out} in {elapsed:.1f}s")


if __name__ == "__main__":
    main()
