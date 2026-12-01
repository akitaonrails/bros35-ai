# Contributing to bros35-ai

Thanks for wanting to help! Bug reports, AI tuning, testing across GPUs/controllers, and code contributions are all welcome.

## The one hard rule: no Nintendo game files or assets

Nothing copyrighted by Nintendo may ever be committed or attached to an issue or pull request:

- No copies of *Super Mario Bros. 35* (`.nsp`, `.xci`, `.nup`, etc.) or cryptographic keys (`prod.keys`, `title.keys`).
- No extracted game files (`extracted/`), no lifted C output (`generated/`), and no compiled game libraries (`bros35game.so`, `bros35game.dll`, `bros35game.dylib`).
- No extracted game assets of any kind (textures, audio, fonts, level archives, strings) — not even a single test file.

Pull requests containing Nintendo files cannot be merged. Screenshots and short gameplay clips illustrating behavior or bugs are fine.

## Bug reports & feature requests

Please open an issue on [GitHub Issues](https://github.com/akitaonrails/bros35-ai/issues) and include:

- **Session log:** each run writes a timestamped log in `logs/` (`bros35_YYYY-MM-DD_HH-MM-SS.log`, keeping the newest 10):
  - Dev checkout (with `extracted/` in the repo root): `build/logs/`
  - Windows portable folder: `logs/` next to `bros35.exe`
  - Linux / Steam Deck: `~/.local/share/bros35/logs`
  - macOS: `~/Library/Application Support/io.github.bros35/logs`
- **Platform details:** OS/distro, CPU, GPU + Vulkan driver, controller model, and game dump version (`v1.0.2` or `v1.0.0`).
- **What happened:** whether in **35-Player Battle**, **Spectate**, **Course Practice**, or menus, plus screenshots if visual.

## Building & running tests

- **Linux:** `./tools/setup_linux.sh && make gen && make -j$(nproc) && make check` (see [docs/linux.md](docs/linux.md))
- **Windows:** `powershell -ExecutionPolicy Bypass -File tools\setup_windows.ps1`, then in MSYS2 UCRT64: `make gen && make -j$(nproc) && make check` (see [docs/BUILD-windows.md](docs/BUILD-windows.md))
- **macOS (Apple Silicon):** see [docs/macos.md](docs/macos.md)

## Repository architecture

- `tools/` — AArch64-to-C static recompiler (`gen.py`, `lifter.py`, `patches.py`, `simd_c.py`), neural policy trainer (`train_ai_mlp.py`), setup scripts (`setup_linux.sh`, `setup_windows.ps1`), and automated test suites (`test_ai_bots.c`, `test_local_match.c`, `test_condvar.c`, `test_recomplauncher.py`).
- `runtime/ai/` — parallel 34-bot SMB35 AI engine:
  - `ai_sim.c` — 60 Hz course physics, hazards, item roulette, `PopEnemy` wave injection, and lock-free guest-RAM state synchronization (`ai_sim_sync_guest`).
  - `ai_planner.c` — receding-horizon kinematic trajectory rollouts + tactical enemy stomp/evasion scoring.
  - `ai_mlp.c` / `ai_weights_data.inc` — calibrated `96 -> 128 -> 64 -> 11` micro-MLP policy distilled from oracle rollouts under `0x..5x` enemy swarms.
  - `ai_persona.c` — amateur human skill tiers (`Rookie`, `Casual`, `Regular`, `Strong`), reaction jitter, hesitation, and target-mode switching.
  - `ai_pool.c` — persistent worker thread pool stepping all 34 bots in `< 0.01 ms/frame`.
- `runtime/match/` — `127.0.0.1` loopback NEX/PRUDP + Eagle WebSocket match host (`match_host.c`, `match_nex.c`, `match_session.c`, `match_bots.c`, `match_ranking.c`) and Switch guest-RAM tile sensor/spectate hooks (`guest_tiles.c`).
- `runtime/kernel.c`, `runtime/loader.c`, `runtime/services/`, `runtime/hle/` — Horizon OS & Switch SDK high-level emulation.
- `runtime/nvn/` — Maxwell shader translator (`maxwell/`) and Vulkan 1.3 renderer (`vulkan/`).
- `runtime/ui/` — Dear ImGui launcher and in-game `F1` settings overlay.
- `runtime/platform/` — host OS layers (`linux.c`, `windows.c`, `macos.c`, `posix.c`).

## Guidelines for changes

- **Zero guessed guest addresses:** every guest hook or instruction patch must verify original instruction words against the NSO binary (`v1.0.2` and `v1.0.0`) so mismatches fail safely.
- **Lifecycle & reboot safety:** per-boot host state must register an `RT_ON_RESET` hook (`runtime/hle.h`) so in-place reboots leave no stale guest pointers or leaked sessions, and threads/subprocesses must terminate cleanly on exit or crash.
- **Verify with `make check` and in-game:** run `make check` (and `tools/train_ai_mlp.py` if modifying observation dimensions or MLP architecture) and test live gameplay before opening a PR.

## License

By contributing, you agree that your contributions are licensed under the project's [MIT License](LICENSE).
