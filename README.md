# bros35-ai

**bros35-ai** is an offline, AI-opponent fork of [**bros35**](https://github.com/gminustwo/bros35) that brings *Super Mario Bros. 35* (Nintendo Switch, 2020) back as a complete, self-contained single-player experience on **Linux** (including Steam Deck), **Windows 10/11**, and **macOS (Apple Silicon)** via static AArch64-to-C recompilation and Vulkan 1.3.

![Live 35-Player Battle against 34 local AI opponents](docs/screenshots/battle-35-ai.png)

Nintendo shut down the *Super Mario Bros. 35* servers on March 31, 2021, and the original Switch release had **zero CPU opponents** — matchmaking was strictly human-only. **bros35-ai** removes all online multiplayer and external server code and replaces it with **34 parallel, closed-loop local AI opponents** that run, jump, stomp, spend coins on the item roulette, switch targeting strategies, and react dynamically to escalating waves of opponent-pushed enemies like a real lobby of amateur human players.

> **No game files or assets are included.** You must supply your own legally obtained copy of *Super Mario Bros. 35* for Nintendo Switch (`v1.0.2` or `v1.0.0`, extracted `exefs/` + `romfs/` folders or `.nup`). No cryptographic keys are ever requested.

---

## Screenshots

| Instant 35/35 Offline AI Lobby (~2.5s) | Dynamic `PopEnemy` Swarm Pressure |
| :---: | :---: |
| ![Offline 35/35 AI Lobby](docs/screenshots/lobby-35-ai.png) | ![AI Enemy Swarm in World 1-1](docs/screenshots/battle-swarm.png) |
| **Configurable AI Skill Mix (`F1` Menu)** | **All 32 Courses Unlocked Offline** |
| ![AI Opponents Settings](docs/screenshots/settings-ai.png) | ![All Courses Unlocked](docs/screenshots/courses-unlocked.png) |

---

## What's New in This Fork

- **34 Parallel Real-Time AI Opponents (`runtime/ai/`):** Every opponent tile is driven by an independent closed-loop agent rather than static ghost replays. Bots clear courses, stomp enemies to push `PopEnemy` waves into rivals' stages, trigger the item roulette when threatened, and suffer natural knockouts from `35 -> 1`.
- **100% Offline & Zero External Processes (`runtime/match/`):** All online networking (`server/`, Nextendo sign-in, OpenSSL) has been removed. The Switch game's NEX/PRUDP matchmaking and Eagle WebSocket relay run strictly in-process over `127.0.0.1` ephemeral loopback ports — zero internet traffic, zero accounts, and zero background/orphan processes when quitting.
- **Fast ~2.5s Lobby Start:** Cuts Nintendo's hardcoded 10-second post-full lobby wait so **35-Player Battle** launches in ~2.5 seconds instead of ~15 seconds.
- **Dual Game Version Support:** Works out of the box with both the base **v1.0.0** Switch release and the **v1.0.2** update.
- **Amateur Lobby Difficulty Presets:** Tune the 34-bot skill distribution anytime under **Settings (`F1`) > Gameplay > AI opponents** (`Amateur mix`, `Casual`, `Challenging`, `Chaotic`).
- **Full Offline Progression:** Local **Coin Ranking** (`+` on the main menu, persisted in `ranking.txt`), post-knockout **Spectate Mode** (automatically tracking active AI survivors), and **Course Practice** with all 32 courses (`1-1` through `8-4`) unlocked.

---

## How the AI Opponents Work

Standard *Super Mario Bros.* bots (such as memorized frame-rule scripts or static `.ghost` recordings) break down in *Super Mario Bros. 35* because **every player mutates every other player's stage**: stomping or shelling enemies sends gray Goombas, Koopas, Spinies, Lakitus, Hammer Bros, Blooper, and Bowser waves into targeted opponents' courses.

**bros35-ai** solves this with a 4-layer hybrid architecture (detailed in [docs/AI_RESEARCH.md](docs/AI_RESEARCH.md)):

1. **Lock-Free Guest-RAM Sensor Bridge (`runtime/match/guest_tiles.c`):**
   Hooks `CRemotePlayer` and `CMario` in recompiled Switch memory via a lock-free seqlock, reading each bot's live RomFS collision grid (pits, pipes, stairs, moving platforms), exact Mario coordinates/velocity/power-up state, and active nearby enemies, then streaming genuine 6-bit controller inputs (`RPC_INPUT`) back into all 34 tiles at 60 Hz.
2. **Receding-Horizon Kinematic Planner (`runtime/ai/ai_planner.c`):**
   Evaluates candidate macro-actions (`Right+Run`, `Short/Mid/Full Jump`, `Brake`, `Retreat+Jump`, `Fireball`) over a forward physics rollout, verifying pit/pipe clearance, lining up safe multi-stomp chains on stompable enemies, and avoiding un-stompable hazards (Spinies, Bowser flames, Pirahna Plants) unless Fire Mario or Starman is active.
3. **Calibrated Jev-Style Micro-MLP (`runtime/ai/ai_mlp.c`, `tools/train_ai_mlp.py`):**
   A compact `96 -> 128 -> 64 -> 11` neural network (`21,067` float32 parameters, ~84 KB in L1/L2 cache) trained via behavior cloning + DAgger across procedural and SMB35 courses under `0x..5x` `PopEnemy` swarm densities. Blending MLP policy priors with the kinematic safety filter gives smooth generalization in chaotic late-game swarms.
4. **Amateur Human Personas & Worker Pool (`runtime/ai/ai_persona.c`, `runtime/ai/ai_pool.c`):**
   Each match samples 34 distinct bots across 4 human-like tiers (**Rookie**, **Casual**, **Regular**, **Strong**) with reaction-period jitter (3–10 frames), softmax action temperature, occasional hesitation, item-roulette discipline, and dynamic target switching (`Random`, `Attackers`, `Lowest Time`, `Most Coins`). A persistent 4-thread worker pool steps all 34 bots in **`~0.007 ms/frame`** (< 0.05% of a 16.67 ms 60 fps frame budget).

---

## Installation & Building

### Requirements

- **OS:** Linux x86-64 (`glibc >= 2.35`, including Arch, Ubuntu/Debian, Fedora, and SteamOS / Steam Deck), Windows 10/11 x64, or macOS (Apple Silicon).
- **Hardware:** x86-64 CPU with SSE4.2 (AVX2 recommended) or ARM64, and a **Vulkan 1.3** GPU driver (Mesa RADV/ANV/NVK or NVIDIA on Linux; latest NVIDIA/AMD/Intel driver on Windows).
- **Game Files:** Your own extracted *Super Mario Bros. 35* (`v1.0.2` or `v1.0.0`) Switch dump containing `exefs/` and `romfs/` (or an unpacked `.nup`).

### Building & Installing on Linux

1. **Clone and install build dependencies** (supports `apt-get` on Ubuntu/Debian, `pacman` on Arch/Omarchy/SteamOS, and `dnf` on Fedora, plus creates `tools/venv`):
   ```bash
   git clone https://github.com/akitaonrails/bros35-ai.git
   cd bros35-ai
   ./tools/setup_linux.sh
   ```
   *(On older distributions without packaged `SDL3` or `shaderc`, run `make deps-linux` to compile pinned checksummed dependencies from source.)*

2. **Place your game files in `extracted/`** so `extracted/exefs/main` and `extracted/romfs/` exist, then lift and compile:
   ```bash
   make gen          # translates Switch AArch64 binaries in extracted/exefs/ into C (once)
   make -j$(nproc)   # builds build/bros35 and build/bros35game.so
   ```

3. **Run the test suite (optional) and play:**
   ```bash
   make check
   ./build/bros35 --play
   ```

*(To build a portable `glibc 2.35+` AppImage via `podman`, run `make appimage` — see [docs/linux.md](docs/linux.md) for Steam Deck and AppImage details.)*

### Building & Installing on Windows (10 / 11 x64)

1. **Run the one-time PowerShell setup** from the repository root (installs MSYS2 UCRT64 `clang`, `lld`, `SDL3`, `FFmpeg`, `Vulkan`, `shaderc`, `zstd`, and Python 3.12 `tools\venv`):
   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\setup_windows.ps1
   ```

2. **Open an MSYS2 UCRT64 shell**, place your extracted `exefs/` and `romfs/` folders inside `extracted/`, and build:
   ```bash
   export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
   make gen          # translates Switch AArch64 binaries into C (once)
   make -j$(nproc)   # builds build/bros35.exe and build/bros35game.dll
   make check        # runs kernel, Winsock loopback match, lifecycle, and 34-bot AI tests
   ```

3. **Play:** Launch `build/bros35.exe --play` (or build a self-contained portable `.zip` with `make dist` — full steps in [docs/BUILD-windows.md](docs/BUILD-windows.md)).

### Controls & Overlay Menu

- **Gamepads:** Xbox, PlayStation (DualShock 4 / DualSense), Switch Pro / Joy-Con, Steam Deck, 8BitDo, and any SDL3 controller work plug-and-play with matching on-screen button glyphs.
- **Keyboard:** `WASD` or Arrow Keys move, `Left Shift` jumps, `Left Ctrl` runs/fires, `X` triggers the item roulette, `Tab` / `Esc` map to `+` / `-`.
- **Settings Overlay (`F1`):** Press **F1** (or `L3 + R3` / `Back + Start` / `Guide` on a controller) at any time to adjust **AI opponents** difficulty, internal resolution (up to 4K), SMAA, AMD FSR, V-Sync, HDR, ultrawide, audio, or button bindings.

---

## Contributing

Contributions, bug reports, hardware test feedback, and AI improvements are welcome! Please read [**CONTRIBUTING.md**](CONTRIBUTING.md) before opening a pull request.

1. **Strict Zero-Nintendo-Files Policy:** Never commit or attach ROMs/NSPs, cryptographic keys, `extracted/`, `generated/`, `bros35game.*`, or any Nintendo game asset.
2. **Verify Every Change:**
   - Run `make check` — executes kernel synchronization tests (`test_condvar`), live `127.0.0.1` NEX/Eagle 35-player battle & cancellation/reboot lifecycle stress tests (`test_local_match`), 34-bot swarm reactivity & latency benchmarks (`test_ai_bots`), and launcher CLI checks (`test_recomplauncher.py`).
   - If modifying the AI observation vector or neural architecture (`runtime/ai/`), retrain and re-export weights via `python3 tools/train_ai_mlp.py` and verify held-out Worlds 7–8 generalization in `test_ai_bots`.
3. **Clean Lifecycles:** Any per-boot host state must register an `RT_ON_RESET` handler (`runtime/hle.h`) so in-place reboots and exits leave zero stale pointers, threads, or child processes.

---

## Credits & Acknowledgments

- **[bros35](https://github.com/gminustwo/bros35)** by **gminustwo** — the original *Super Mario Bros. 35* PC static recompilation, HLE Horizon OS runtime, Maxwell-to-GLSL Vulkan 1.3 renderer, controller/UI layer, and local NEX/Eagle protocol research that made this fork possible.
- **[PrimeRecomp](https://github.com/gminustwo/primerecomp)** by **gminustwo** and **[LAS Recomp](https://github.com/peiikai/LASRecomp)** by **Peiikai** — the foundational Switch static recompilation architecture on which `bros35` is built.
- **bros35-ai contributors** — parallel 34-bot closed-loop AI engine, guest-RAM sensor bridge, calibrated micro-MLP policy, fast offline lobby & lifecycle hardening.

---

## Legal & License

**bros35-ai** is an independent, non-commercial fan project and is not affiliated with, endorsed by, or sponsored by Nintendo or Arika. *Super Mario Bros.* and *Super Mario Bros. 35* are trademarks of Nintendo. Zero Nintendo code, assets, or keys are included in this repository or its builds. All 35-Player Battle sessions run strictly locally on your machine against AI opponents.

`bros35-ai` source code is licensed under the [MIT License](LICENSE) (copyright Peiikai, the PrimeRecomp and bros35 contributors, and bros35-ai contributors). Third-party components retain their respective licenses: Dear ImGui (MIT), Vulkan Memory Allocator (MIT), SMAA (MIT), AMD FSR 1 & FidelityFX headers (MIT), bcdec (MIT), miniz (MIT), Ryujinx-derived shader/audio helpers (MIT), Press Start 2P and Rubik fonts (SIL OFL 1.1), SDL 3 (zlib), FFmpeg (LGPL 2.1+, dynamically linked), shaderc (Apache 2.0), zstd (BSD), Zig (MIT / Apache 2.0 with LLVM exceptions), Capstone (BSD), Unicorn (GPL 2.0 in standalone generator helper only), and python-lz4 (BSD).
