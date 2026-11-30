# Super Mario Bros. 35 Local AI Research

## 1. Why SMB35 Breaks Standard Super Mario Bros. AI

Most open-source *Super Mario Bros.* (NES) agents optimize for a deterministic single-player race to the flagpole. *Super Mario Bros. 35* (Nintendo Switch, NintendoWare Bezel Engine) breaks that assumption in four fundamental ways:

1. **Continuous Enemy Injection (`PopEnemy`):** Every enemy defeated by an opponent is appended to a targeted player's incoming queue and spawned into their active viewport as they scroll right. A World 1-1 course regularly fills with out-of-context enemies: Hammer Bros, Lakitus, Bloopers, Spinies, Buzzy Beetles, Paratroopas, and multiple real Bowsers.
2. **Time & Coin Economy:** Players start on a shared global countdown (35 s initial, 400 s cap) with no extra lives. Combo stomps, shell chains, fireballs, Star runs, POW blocks, redundant power-ups, and KOs replenish the clock. Spending 20 coins spins the Item Roulette (Mushroom, Fire Flower, Super Star, POW Block), which doubles as an emergency survival tool when swarmed.
3. **Targeting Feedback Loops:** Four targeting modes (`Random`, `Attackers`, `Lowest Time`, `Most Coins`) create dynamic aggro spikes—picking `Attackers` multiplies outgoing enemies to everyone targeting you, escalating density across the whole lobby.
4. **34 Concurrent Opponent Simulations Inside the Switch Engine:** In `bros35`, the recompiled Switch binary (`bros35game`) simulates all 35 courses simultaneously in guest memory (`CLocalPlayer` + 34 `CRemotePlayer` slots) to render the 34 border thumbnails and full-screen Spectate mode. Each opponent course advances frame-by-frame from 6-bit controller inputs (`InputKey` / `RPC_INPUT`) plus match events (`RPC_POP`, `RPC_ATTACK`, `RPC_ROULETTE`, `RPC_ITEM`, `RPC_TARGET`, `RPC_DEAD`).
   - Running an external NES ROM emulator (`smb-vanilla-port` / `nes-py`) for bots **desyncs** from the Switch engine's RNG (7-3 Cheep-Cheeps, 4-1 Lakitu, Hammer Bros, Bowser) and SMB35 physics (Fire -> Super -> Small damage, enemy stomp bounce heights), causing bots to walk into enemies and die in their Switch tiles (`MARIO_DEAD` at `CMario + 0x189`).

---

## 2. Evaluation of Existing Models & Approaches

| Approach / Project | Observation & Architecture | Inference Cost (34 Bots @ 15 Hz) | Enemy-Swarm Reactivity | Verdict for `bros35` |
|---|---|---|---|---|
| **Pixel-CNN RL** (`vietnh1009/Super-mario-bros-PPO-pytorch`, A3C, Double DQN) | 4x84x84 grayscale frames -> 4-conv CNN + linear head (~2.5 MB per stage, 31/32 stages) | ~35-100 ms/s CPU; requires rendering & downscaling 34 separate viewports | **Poor:** memorizes per-stage visual landmarks; collapses when Bowsers/Lakitus/swarms appear in 1-1; trained on `gym-super-mario-bros` PAL-tweaked ROM (3.0 px/f vs 2.5 px/f NTSC) | **Reject** as runtime architecture |
| **Hosted Jev / VLM Decision APIs** (`TypeSafe Jev` `/v1/systemone`, `shantanugoel/mario-jev`, `ddrdushy/Mario-And-Jev`, `JEV-27B-VL`) | Structured RAM-to-JSON ego-centric scene telemetry -> non-autoregressive RLCD `Choice` distribution over macro-actions | Hosted API: ~70-500 ms network latency/call (impossible at 510 decisions/s offline). Local 27B VLM: multi-GB VRAM, >100x over frame budget | **Good conceptually:** structured object/terrain state generalizes across stages and dynamic enemies | **Reject API/27B model**, **Adopt Jev's structured-telemetry + calibrated-choice architecture locally** |
| **RAM-Tile Grid NEAT / Tiny MLP** (`MarI/O`, `super-mario-neat`, `yumouwei` SB3 2x64 MLP) | Ego-centric 13x11 or 16x13 tile + hazard grid -> sparse genome or 2x64 MLP | **~0.02-0.05 ms/frame total** for all 34 bots in pure C | **Moderate:** sees arbitrary enemies as local `-1`/`-2` hazard cells, but reactive-only policies without lookahead mistime multi-enemy jump arcs | **Use as policy backbone**, augmented with kinematic lookahead features |
| **Short-Horizon Kinematic Forward Search** (Robin Baumgarten 2009 Mario AI Championship A* / MPC) | Live Mario `(x, y, vx, vy)` + nearby tiles/pits + dynamic enemy bounding boxes/velocities -> 15-40 frame kinematic rollout scoring | **~0.15-0.30 ms/frame total** in C (staggered 9 bots/frame x ~20 rollouts) | **Excellent:** zero stage memorization; explicitly predicts enemy trajectories, stomp windows, pit clearances, and cornered states | **Core tactical planner + teacher oracle** |

---

## 3. Chosen Architecture: Parallel Local Jev-Style Hybrid ("Tactical Lookahead + Calibrated Micro-MLP")

To make 34 parallel bots play convincingly like **amateur human players** while staying well under **0.5 ms per 60 fps frame** in pure C (zero external runtime dependencies, zero GPU contention with Vulkan):

### 3.1 Clean Two-Layer Separation (`runtime/ai/`)

1. **World State Interface (`AiObs` / `AiWorld`):**
   - Ego-centric structured state around Mario (mirroring `mario-jev`'s structured scene telemetry, in compact C structs):
     - **Self:** `(x, y, vx, vy, on_ground, powerup, invuln_frames, jump_hold_left, coins, timer_s)`
     - **Terrain ahead/below:** local 16x13 collision grid + explicit nearest pit `(dx_start, dx_end)` and step/pipe height `(dx, height)`
     - **Dynamic Threats (up to 12 nearest active enemies, native + `PopEnemy`):** `(kind, dx, dy, vx, vy, stompable, lethal_top, shell_kicked, is_injected)` sorted by time-to-encounter
     - **Match Pressure:** `(players_left, attackers_count, incoming_queue_depth, current_target_mode)`
   - This interface runs identically against:
     - **Built-in Lightweight C Course + Swarm Arena (`ai_sim.c`)** for unit testing, parallel offline training, and immediate match play; and
     - **Direct Switch Guest-RAM Sensor (`ai_guest_bridge.c`)** reading `CRemotePlayer` (`self`, `CMario` at `self + 0x28`, active course enemy list, and tile collision map) once the user's Switch v1.0.2 game code is generated (`make gen`).

2. **Decision Brain (`ai_brain.c` + `ai_mlp.c`):**
   - **Macro-Action Vocabulary (10 actions):**
     `IDLE`, `LEFT`, `LEFT_JUMP`, `RIGHT_WALK`, `RIGHT_RUN`, `RIGHT_JUMP_SHORT`, `RIGHT_JUMP_HIGH`, `RIGHT_RUN_JUMP_SHORT`, `RIGHT_RUN_JUMP_HIGH`, `FIRE_OR_BRAKE` — plus separate **Item Roulette** (`X`) and **Target Mode** (`Random` / `Attackers` / `Lowest Time` / `Most Coins`) heads.
   - **Short-Horizon Kinematic Evaluator:** Simulates candidate macro-actions 12-36 frames ahead against live moving enemies and pits to compute per-action survival/stomp/progress scores.
   - **Compact Jev-Style Calibrated MLP (`96 -> 128 -> 64 -> 10 + 2`, ~21K float32 params = 84 KB):**
     - Pure C forward pass (fits entirely in L2 cache across all 34 bots).
     - Trained via **Imitation Distillation (DAgger)** from the full-horizon search oracle under randomized `PopEnemy` floods + **PPO Self-Play** (`tools/train_ai_mlp.py`), producing calibrated action logits that blend seamlessly with a 1-step kinematic safety check.

### 3.2 Making Bots Feel Like "Amateur Real Players" (`ai_persona.c`)

Rigid optimal play looks robotic and makes 35-player battles drag forever; purely random noise makes bots walk into the first Goomba. Each of the 34 bots receives a deterministic-per-seed **Amateur Persona** sampled across 4 realistic skill bands (`Rookie`, `Casual`, `Regular`, `Strong Amateur`):

- **Lookahead Horizon & Threat Cap:** Rookies only track the closest 2-3 enemies and 14 frames ahead (getting surprised by fast shells, Lakitus, or dense `PopEnemy` waves); Strong Amateurs track 10+ enemies and 34 frames ahead.
- **Human Reaction Delay & Action Commitment:** Decisions update every `3..9` frames (50-150 ms human cadence) with occasional hesitation before wide pits or stacked Hammer Bros/Bowsers.
- **Calibrated Softmax Temperature:** Actions are sampled from `softmax(logits / T)` rather than `argmax`, producing natural jump-timing variance and occasional greedy stomp attempts.
- **Human Roulette & Targeting Habits:** Some players hoard coins until damaged/cornered ("panic X"); others spin immediately at 20 coins; targeting rotates naturally between `Attackers` (when piled on), `Lowest Time` (fishing for KOs), `Most Coins`, and `Random`.

---

## 4. Training Pipeline (`tools/train_ai_mlp.py`)

Because the observation vector is structured ego-centric telemetry (`96` floats) rather than `4x84x84` pixels:

1. **Zero Visual Domain Gap:** Training runs at **>50,000 steps/sec on CPU** against the C `ai_sim` SMB35 swarm arena (compiled as a shared library loaded via `ctypes`—no heavy emulator wrapper required, or optionally PyTorch on GPU).
2. **Stage-Agnostic + Swarm Curriculum:**
   - **Stage 1 (DAgger Imitation):** Collect 250k+ states across varied terrain (pits, pipes, stairs, platforms) and 0x-5x `PopEnemy` enemy swarms (Goombas, Koopas, Spinies, Hammer Bros, Lakitus, Bowsers) labeled by the deep-horizon tactical search oracle, including deliberate recovery states from noisy amateur rollouts.
   - **Stage 2 (PPO Policy Refinement):** Fine-tune the calibrated actor-critic head on survival time, forward progress, stomp combos, and roulette economy under escalating enemy density.
   - **Export:** Writes a tiny, header-versioned binary/C weight table (`runtime/ai/ai_weights_data.inc`) compiled directly into `bros35`—no external `.onnx` runtime or Python needed at play time.
