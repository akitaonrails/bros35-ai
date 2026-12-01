# Building and Running bros35 on Linux (x86-64, aarch64, Steam Deck)

Status: **x86-64 builds, passes `make check`, and runs at 60 fps on Vulkan** (including offline **35-Player Battle** against 34 parallel local AI opponents and **Course Practice**). Portable glibc 2.35+ AppImages can also be built via `make appimage`.

## One-time dependency setup

Run from the repository root:

```bash
./tools/setup_linux.sh
# or:
make setup-linux
```

`tools/setup_linux.sh` automatically detects `apt-get` (Ubuntu / Debian), `pacman` (Arch / Omarchy / SteamOS), or `dnf` (Fedora), installs the native build dependencies, and creates `tools/venv` with `capstone`, `unicorn`, and `lz4` for the static AArch64 lifter.

### Manual package list (if installing by hand)

- **Ubuntu 24.04+ / Debian 13+:**
  ```bash
  sudo apt install clang lld make pkg-config python3 python3-venv python3-pip \
      libsdl3-dev libavformat-dev libavcodec-dev libavutil-dev libswscale-dev \
      libvulkan-dev libshaderc-dev libzstd-dev vulkan-tools
  ```
- **Arch Linux / Omarchy / SteamOS:**
  ```bash
  sudo pacman -S --needed clang lld make pkgconf python \
      sdl3 ffmpeg vulkan-headers vulkan-icd-loader shaderc zstd vulkan-tools
  ```
- **Fedora 41+:**
  ```bash
  sudo dnf install clang lld make pkgconf-pkg-config python3 \
      SDL3-devel ffmpeg-free-devel vulkan-loader-devel vulkan-headers libshaderc-devel libzstd-devel vulkan-tools
  ```
- **Older distributions without packaged SDL3 / shaderc (e.g., Ubuntu 22.04):**
  Run `make deps-linux` (requires `cmake`, `ninja`, `curl`, `git`, `python3`, `clang`, `lld`) to fetch and compile checksummed `SDL3 3.4.16`, LGPL `FFmpeg 9.0.2`, `shaderc 2026.3`, `Vulkan-Headers 1.4.350.1`, and `VMA 3.3.0` into `build/linux/<arch>/deps/`, which the `Makefile` picks up automatically.
- **Vendored in-tree (`third_party/`):** Dear ImGui, Vulkan Memory Allocator (`third_party/vma/vma/vk_mem_alloc.h`), SMAA, miniz, bcdec, AMD FidelityFX headers, and SIL OFL UI fonts (`PressStart2P`, `Rubik`).

## Building from source

From the repository root:

```bash
# 1. Ensure tools/venv exists (already done if you ran ./tools/setup_linux.sh):
python3 -m venv tools/venv && tools/venv/bin/pip install lz4 capstone unicorn

# 2. Place your extracted Switch game files (v1.0.2 or v1.0.0) in extracted/exefs and extracted/romfs, then lift once:
make gen

# 3. Compile build/bros35 and build/bros35game.so:
make -j$(nproc)
```

Run `./build/bros35` (or `./build/bros35 --play` to skip the launcher window and boot straight into the game). When `extracted/` is present in the working directory, `bros35` runs in dev mode and keeps saves, `ranking.txt`, settings, and `build/logs/` locally rather than under `~/.local/share/bros35`.

## Running tests

```bash
make check
```

Runs:
- `build/tests/test_condvar` — kernel synchronization and address-arbiter unit tests
- `build/tests/test_local_match` — `127.0.0.1` loopback NEX/PRUDP/WebSocket codecs, live 35-player Eagle relay battle, Coin Ranking persistence, and lobby cancel / mid-handshake / mid-battle lifecycle cleanup tests
- `build/tests/test_ai_bots` — all SMB35 course archetypes, `0x..5x` `PopEnemy` swarm reactivity, amateur persona hierarchy, 34-bot parallel worker pool latency benchmark (`< 0.50 ms/frame`), and held-out Worlds 7–8 neural generalization
- `tools/test_recomplauncher.py` — launcher manifest and CLI contract tests

## Packaging an AppImage

Needs `podman` (and `qemu-user-binfmt` when cross-building `aarch64` on `x86_64`):

```bash
make appimage                # -> build/dist/bros35-<version>-linux-x86_64.AppImage
make appimage ARCH=aarch64   # -> build/dist/bros35-<version>-linux-aarch64.AppImage
```

Built inside an Ubuntu 22.04 container (`tools/linux/Containerfile`) so the resulting AppImage runs on any distribution with `glibc >= 2.35` and a Vulkan 1.3 GPU driver (Mesa RADV / ANV / NVK / Turnip or NVIDIA proprietary), including SteamOS on the Steam Deck. No game code or assets are bundled inside the AppImage; player-side setup uses the bundled `primegen` + `zig cc` helper to compile the user's own game files into `~/.local/share/bros35`.

If an AppImage fails to mount due to missing FUSE, install `fuse3` or run with `--appimage-extract-and-run`.

## Linux architecture & lifecycle notes

- **Guest address space (`0x70_0000_0000..0x73_2000_0000`):** mapped once with `MAP_NORESERVE` (`runtime/platform/linux.c`). Where `/dev/udmabuf` and Linux 6.7+ `PAGEMAP_SCAN` are available (including SteamOS and modern Arch/Fedora/Ubuntu kernels), the guest heap is imported into Vulkan via dma-bufs with async write-watch page tracking.
- **In-process AI & zero zombie processes:** all 34 AI bots (`runtime/ai/`) and the local match host (`runtime/match/`) run strictly as threads and `127.0.0.1` loopback sockets inside the single `bros35` process — zero child processes are spawned during gameplay, so quitting or crashing can never leave background AI processes behind. External compiler helpers spawned during initial game setup (`runtime/gamebuild.c`) run in dedicated process groups cleaned up on normal exit, signals (`SIGINT`/`SIGTERM`/`SIGHUP`), and crash handlers (`rt_fatal_trace`).
