# Building bros35 on Windows (x86-64)

Status: supported on Windows 10 and 11 (x86-64) with a Vulkan 1.3 GPU driver. Builds `build/bros35.exe` and the recompiled game library `build/bros35game.dll`, runs the automated AI and local match test suite (`make check`), and packages a portable standalone `.zip` (`make dist`) that needs no MSYS2 or Python on the player's PC.

## One-time dependency setup

Run in PowerShell from the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File tools\setup_windows.ps1
```

Or from an existing shell with `make`:

```bash
make setup-windows
```

`tools\setup_windows.ps1` is idempotent and installs every required dependency:
- **MSYS2 (`UCRT64` toolchain):** `clang`, `lld`, `make`, `binutils` (`windres`), `pkgconf`, `git`, `zip`, `nasm`, `SDL3`, `FFmpeg`, `Vulkan-Headers` & loader (`vulkan-devel`), `shaderc`, `spirv-tools`, `zstd`, `VulkanMemoryAllocator`, and Khronos validation layers.
- **Python 3.12 (`python.org`):** creates `tools\venv` and installs `capstone`, `unicorn`, and `lz4` for the static AArch64-to-C lifter.
- **Git line endings:** configures `core.autocrlf=false` and `core.eol=lf` in this checkout so shell helper scripts run cleanly.
- **Vendored in-tree (`third_party/`):** Dear ImGui, Vulkan Memory Allocator (`vma/vk_mem_alloc.h`), SMAA, miniz, bcdec, AMD FidelityFX headers, and SIL OFL UI fonts (`PressStart2P`, `Rubik`).

## Building from source

Open an **MSYS2 UCRT64** shell (or Git Bash with `/c/msys64/ucrt64/bin:/c/msys64/usr/bin` prepended to `PATH`):

```bash
export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"

# 1. Place your own extracted Switch game files (v1.0.2 or v1.0.0) in extracted/exefs and extracted/romfs, then lift once:
make gen

# 2. Build build/bros35.exe and build/bros35game.dll:
make -j$(nproc)
```

Without `generated/` (or `extracted/`), `make -j` builds `build/bros35.exe` alone (the start screen can set up and compile the game files later when `primegen` and `zig` are present). `make runtime-objs` compiles all runtime, Vulkan, UI, match, and AI objects as a fast compile check.

Run `build/bros35.exe` with `C:\msys64\ucrt64\bin` on `PATH` (or package a standalone folder via `make dist` below). Passing `CONSOLE=1` (`make -j CONSOLE=1`) builds a console-subsystem executable for live `stderr` logging in terminal sessions.

## Running tests

From an MSYS2 UCRT64 shell:

```bash
make check
```

This compiles and executes:
- `build/tests/test_condvar.exe` — kernel mutex, condvar, and address-arbiter concurrency tests
- `build/tests/test_local_match.exe` — Winsock `127.0.0.1` loopback NEX/PRUDP/WebSocket codecs, Eagle 35-player AI relay battle, Coin Ranking persistence, and lobby cancel / mid-handshake / mid-battle lifecycle cleanup tests
- `build/tests/test_ai_bots.exe` — all SMB35 course archetypes, `0x..5x` `PopEnemy` swarm reactivity, amateur persona hierarchy, 34-bot parallel worker pool latency benchmark, and held-out Worlds 7–8 neural generalization
- `tools/test_recomplauncher.py` — launcher manifest and headless CLI verification against `build/bros35.exe`

## Packaging a standalone Windows `.zip`

To build a self-contained portable release (`build/dist/bros35-<version>-windows.zip`, top folder `bros35/`):

```bash
make deps-windows       # builds pinned LGPL-only FFmpeg 9.0.2 into build/deps-win
make gen-helper         # freezes tools/gen.py into build/helper/primegen/ via PyInstaller
tools/fetch_zig.sh      # fetches pinned Zig compiler into build/zig/ (for player-side setup)
tools/fetch_ffx.sh      # fetches signed AMD FSR 3/4 Vulkan DLLs into build/ffx/
make dist               # -> build/dist/bros35-<version>-windows.zip (contains zero game code/assets)
```

Everything `bros35.exe` writes at run time (`logs/`, `save/`, `ranking.txt`, `bros35.ini`, shader caches) stays portable next to `bros35.exe` (keep the extracted folder outside `Program Files` so it is writable).

## Windows architecture & process lifecycle notes

- **Guest memory (`0x70_0000_0000..0x73_2000_0000`):** reserved with `VirtualAlloc` + `MEM_WRITE_WATCH` and committed on demand (`runtime/platform/windows.c`).
- **Hybrid CPU scheduling:** game update, graphics, and vsync threads opt out of Windows 11 EcoQoS power throttling and prefer P-core CPU sets when available.
- **In-process AI & zero orphan processes:** all 34 AI opponents (`runtime/ai/`) and the offline NEX/Eagle match host (`runtime/match/`) run strictly as in-process threads over `127.0.0.1` loopback sockets (`ws2_32`). External setup compilers spawned via `plat_spawn` are assigned to a kernel Job Object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, guaranteeing zero orphaned or zombie processes if `bros35.exe` exits or crashes.
