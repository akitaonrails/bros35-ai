# bros35-ai Roadmap

Goal: Transform `bros35` into a clean, self-contained **single-player Super Mario Bros. 35 experience** where all online multiplayer code is deleted and up to **34 parallel local AI opponents** play dynamically like amateur human players, reacting in real time to increasing waves of pushed enemies.

---

## Architecture & Non-Guessing Principle

1. **Zero Online Surface:** Remove all remote server networking, standalone `bros35-server`, cloud/Linux service deployment, OpenSSL TLS, HTTP `/runs` & `/habits` & `/ranking` sync, and `.ghost` static replay machinery.
2. **In-Process Match Loopback Only:** Keep only the minimal localhost (`127.0.0.1` ephemeral port) NEX + Eagle protocol harness that the recompiled Switch binary (`CSceneGameBattle`) uses to boot a 35-Player Battle and render the 34 opponent tiles + Spectate view + local Coin Ranking.
3. **Parallel Local AI (`runtime/ai/`):** Run up to 34 lightweight C AI instances in parallel (< 0.5 ms/frame total budget), combining structured ego-centric scene telemetry, short-horizon kinematic threat lookahead, a trained Jev-style calibrated micro-MLP, and 34 distinct amateur player personas.
4. **No Guessed Guest Addresses:** Never fabricate Switch v1.0.2 guest memory offsets. Known offsets from `runtime/net/bots.c`, `runtime/hle/playpad.c`, `tools/patches.py`, and git history (`7c73311`) are verified; deeper `CMario` / `CCourseWorld` live entity offsets are gated on Milestone 5 once `extracted/exefs/main` + `extracted/romfs` (Switch v1.0.2 dump) are provided locally.

---

## Milestones

### Milestone 1: Linux Build & Test Hygiene — **DONE**
- [x] Fix `Makefile` `.DEFAULT_GOAL := all` so plain `make -j` builds the full executable instead of stopping at `log.o`.
- [x] Vendor single-header MIT `VulkanMemoryAllocator` 3.3.0 (`third_party/vma/vma/vk_mem_alloc.h`) so fresh Linux checkouts build without manual header downloads.
- [x] Auto-detect `libshaderc_shared` vs `libshaderc` and shared `libzstd` on Linux; add `-Wno-nullability-completeness` for Clang 23.
- [x] Fix unused-variable warnings in `runtime/nup.c`, stale help text in `runtime/launcher_cli.c`, `fnprof_hit` signature + `-lm` in `tools/test_simd*`, and stale PrimeRecomp entries in `recomplauncher.json` & `tools/test_recomplauncher.py`.
- [x] Add `make check` target running headless C and Python test suites cleanly.
- **Verification Gate:** `rm -rf build && make -j8 && make check` + `test_simd.py` pass with 0 errors and 0 warnings.

### Milestone 2: Unwire & Delete All Online Multiplayer Code — **IN PROGRESS**
- [ ] Delete standalone server & deployment files: `server/main.c`, `server/cloud/`, `server/linux/`, `server/probe.py`, `docs/server.md`, and the `Makefile` `server` target.
- [ ] Delete remote server client & ghost-sharing subsystems: `runtime/net/online.c`, `runtime/net/online.h`, `server/ghosts.c`, `server/habits.c`, HTTP `/status`/`/runs`/`/habits`/`/ranking` endpoints in `server/conn.c`, and background upload/download threads in `runtime/net/localnex.c`.
- [ ] Remove OpenSSL dependency (`-DHAVE_OPENSSL`, `-lssl`, `-lcrypto`) and simplify `runtime/services/ssl.c` to a clean plain-socket passthrough for the Switch binary's local loopback session.
- [ ] Remove online server UI & settings (`online_server`, `Reset server`, `Bot matches: Auto/Always/Players only`, `Wait for players`) from `runtime/settings.*`, `runtime/ui/menu.mm`, `runtime/hle/offline.c`, `runtime/discord.c`, and `recomplauncher.json`.
- [ ] Consolidate the remaining local 1-human + 34-bot loopback protocol harness into a clean, minimal module (`runtime/match/`) with local Coin Ranking (`ranking.txt`) preserved.
- [ ] Add unit tests (`tools/test_local_match.c`) covering NEX/Eagle wire codecs, local handshake, and local ranking persistence.
- **Verification Gate:** Clean build with zero OpenSSL/remote-network symbols; `make check` including `test_local_match` passes.

### Milestone 3: Parallel 34-Bot Local AI Engine & Amateur Personas — **PENDING**
- [ ] Create `runtime/ai/` with clean module boundaries:
  - `ai_types.h`: structured ego-centric observation (`AiObs`), dynamic enemy threat descriptors (`AiEnemy`), macro-actions, roulette/target commands, and bot persona configs.
  - `ai_sim.c`: fast C SMB35 course + dynamic enemy-swarm physics arena (authentic 32-stage terrain profiles, pits, pipes, stairs, Goombas, Koopas, shells, Spinies, Piranhas, Bloopers, Lakitus, Hammer Bros, Podoboos, Bullet Bills, Cheep-Cheeps, Bowsers, `PopEnemy` spawning, coin roulette, countdown clock).
  - `ai_persona.c`: 34 amateur human personas (`Rookie`, `Casual`, `Regular`, `Strong Amateur`) with human reaction cadence, jump-arc variance, softmax temperature, panic roulette habits, and dynamic retargeting (`Random`, `Attackers`, `Lowest Time`, `Most Coins`).
  - `ai_planner.c`: short-horizon kinematic trajectory evaluator that reacts dynamically to dense enemy swarms without stage memorization.
  - `ai_pool.c`: parallel POSIX/Win32 worker thread pool stepping all active bots concurrently and streaming 6-bit `RPC_INPUT` + `RPC_POP` + `RPC_ATTACK` + `RPC_ROULETTE` + `RPC_ITEM` + `RPC_TARGET` + `RPC_DEAD` into `runtime/match/`, synchronized with Switch tile-death detection (`MARIO_DEAD`).
- [ ] Add **AI Opponents** settings (`AI skill`: `Amateur Mix` / `Casual` / `Challenging` / `Chaotic`) in `Settings > Gameplay` (`runtime/ui/menu.mm`, `runtime/settings.*`, `recomplauncher.json`).
- [ ] Build `tools/test_ai_bots.c` verifying:
  - Dynamic reaction to 0x, 1x, 3x, and 5x injected enemy floods (`PopEnemy` survival & stomp resend rates).
  -Monotonic skill differentiation (`Strong Amateur > Regular > Casual > Rookie`).
  - Full 35-player simulated battle progression (natural attrition from 35 -> 1, KOs, target switches, roulette usage).
  - Parallel latency benchmark (< 0.5 ms per 60 Hz frame for 34 simultaneous bots).
- **Verification Gate:** `make -j8 && make check` passes all AI unit, swarm-reactivity, persona, and latency benchmarks.

### Milestone 4: Jev-Style Calibrated Micro-MLP Training & Integration — **PENDING**
- [ ] Implement pure-C SIMD-friendly micro-MLP inference (`runtime/ai/ai_mlp.c`: `96 -> 128 -> 64 -> 12` heads for movement, roulette, and targeting).
- [ ] Write reproducible training & evaluation pipeline (`tools/train_ai_mlp.py`) using `ctypes` against `ai_sim.c` (DAgger imitation distillation from deep-horizon search + PPO policy refinement under randomized `PopEnemy` enemy swarms) and export `runtime/ai/ai_weights_data.inc`.
- [ ] Train weights, validate held-out course + swarm survival metrics, and integrate the calibrated MLP + 1-step kinematic safety filter as the default fast brain in `runtime/ai/`.
- **Verification Gate:** Trained MLP beats random/heuristic baselines by wide margins on held-out 3x enemy-swarm courses, matches amateur human survival/KO distributions, and keeps 34-bot parallel inference well under 0.5 ms/frame in `make check`.

### Milestone 5: Direct Switch Guest-RAM Sensor Bridge & Live In-Game Verification — **BLOCKED ON USER GAME FILES**
*Requires user-supplied Super Mario Bros. 35 v1.0.2 Switch files (`extracted/exefs` + `extracted/romfs` or `.nup`, never committed per `CONTRIBUTING.md`).*
- [ ] Run `make gen && make -j8` to generate lifted C in `generated/main/*.c`.
- [ ] Inspect lifted functions around known anchors (`0x700004ca60` `CRemotePlayer::IsWaiting`, `0x700004cb20` `CRemotePlayer::Step`, `0x70000408a0` `CMario::Kill`, `0x7000053a00` `CourseControls`, `0x70000a7e70` `CourseAreaLoad`) to extract exact `CMario` `(x, y, vx, vy, powerup)` and `CCourseWorld` live active-enemy & tilemap offsets.
- [ ] Implement `runtime/ai/ai_guest_bridge.c` to populate `AiObs` directly from each `CRemotePlayer` course in Switch guest memory every decision tick and reduce `CRemotePlayer`'s 30-frame jitter buffer (`self + 0x228`) to near-zero latency for local AI slots.
- [ ] Run live 35-Player Battle and Spectate verification sessions, tuning stomp/KO pacing and visual smoothness across all 32 stages.
