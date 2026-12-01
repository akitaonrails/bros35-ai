# bros35

[![release](https://img.shields.io/github/v/release/gminustwo/bros35?filter=v%2A&sort=semver&display_name=tag&label=release&color=orange&include_prereleases)](https://github.com/gminustwo/bros35/releases/latest)
[![downloads](https://img.shields.io/github/downloads/gminustwo/bros35/total?label=downloads&color=brightgreen)](https://github.com/gminustwo/bros35/releases)
[![Discord](https://img.shields.io/discord/1576040809227227343?label=Discord&logo=discord&logoColor=white&color=5865F2)](https://discord.gg/RYY2vqNapH)
[![Patreon](https://img.shields.io/badge/Patreon-support-F96854?logo=patreon&logoColor=white)](https://www.patreon.com/rengar1)
[![Ko-fi](https://img.shields.io/badge/Ko--fi-support-FF5E5B?logo=kofi&logoColor=white)](https://ko-fi.com/rengar12707)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/rengar)

**bros35** runs *Super Mario Bros. 35* (Nintendo Switch, 2020) natively on Windows, macOS (Apple Silicon) and Linux,
including the Steam Deck, with an experimental Android build. The game's code is statically recompiled from your own copy of the game.

Nintendo shut the game's servers down on March 31, 2021. **bros35-ai** brings **35-Player Battle** back completely offline against **34 parallel local AI opponents** that play, stomp, spend coins, and react dynamically to enemy swarms like amateur human players, and **Course Practice** works offline with every course open.

> **No game files are included.** You need your own copy of Super Mario Bros. 35 for Nintendo Switch (v1.0.2 or v1.0.0).

## Reporting a problem

Please report bugs and request features on the [Issues tab](https://github.com/gminustwo/bros35/issues) - not on
Discord or anywhere else - with its **Bug report** or **Feature request** form. The bug report form asks for:

- **The log from the play session where the problem happened.** Each start of bros35 writes a new log in its `logs`
  folder, named by the date and time it started (`bros35_2026-11-28_19-30-05.log`), and keeps the newest 10: attach
  the one from the session with the problem. Your user folder's name is already left out of it. Where it is:
  - Windows: the `logs` folder next to `bros35.exe`
  - macOS: `~/Library/Application Support/io.github.bros35/logs`
  - Linux and Steam Deck: `~/.local/share/bros35/logs`
  - Android: `Android/data/io.github.bros35/files/logs` on the phone's storage
- The version (bottom of the start screen, such as `v1.0.3`).
- What happened, and where: a battle (on a server or against bots), Course Practice (which course), a menu.
- How to make it happen again, if you know.
- Your setup: the controller (and whether you started bros35 from Steam), the display and its aspect ratio, your CPU
  and GPU.
- Screenshots or a video, if you have them.

## Features

**Playing**

- **35-Player Battle offline** against 34 parallel local AI opponents: starts immediately with no internet connection or servers required.
- **Dynamic AI Opponents:** each AI runs in parallel with amateur human personas, reacting dynamically to incoming enemy swarms, using the item roulette, switching targets, and sending defeated enemies into opponents' courses.
- **Spectating** after a knockout, as in the original.
- **Coin Ranking** (the main menu's + button, once the game has unlocked it): local weekly ranking and 10-week results graph kept in `ranking.txt`.
- **Course Practice** offline, with every course open.

**Controls**

- Any controller SDL knows: Xbox, PlayStation, Switch, the Steam Controller and most others, plus keyboard. The
  game's own button prompts are redrawn with your controller's buttons (or keys).
- **Menus** go by the button labels: A / Cross confirms and B / Circle goes back on any controller (Settings >
  Controls > Face buttons changes that).
- **In a course** the face buttons are laid out as on a Switch controller - the bottom one jumps, the left one runs.
  Settings > Controls has a diamond of the four buttons: set each to Jump, Run, Item roulette or Nothing.
- Every button and key can be rebound.
- **Keyboard:** WASD or the arrows move, Left Shift jumps, Left Ctrl runs, X uses the item roulette, Tab and Esc are
  the game's + and -.
- bros35's own menu: **F1**, or on a controller both sticks pressed in, Back + Start, or the Home / Guide button.

**Video**

- Internal resolution up to 4K, SMAA anti-aliasing, AMD FSR upscaling, V-Sync and HDR.
- **Ultrawide** (21:9, 32:9): the game's screen stays in its 16:9 shape in the middle, its background filling the
  sides.

**And**

- **Discord status:** your Discord profile shows that you're playing, and what - a battle (players left, your KOs) or
  Course Practice (the course) - with a "Join the Discord" button under it. Settings > Gameplay turns it off, and has
  the invite too.
- **Game files** from your own dump: the extracted `exefs` and `romfs` folders, or a **.nup** package
  ([the NUP format](https://github.com/a55uka/nup)).
- **Updates** from the start screen (Windows and the AppImage install them in place).
- **Portable** on Windows: everything bros35 writes stays in its folder.

## Requirements

- **Windows:** Windows 10 or 11, 64-bit.
- **Linux:** a 64-bit x86 distribution with glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora 36, Arch, SteamOS on
  the Steam Deck, ...).
- **macOS:** a Mac with Apple Silicon (M1 or newer).
- **Android (experimental):** a 64-bit ARM phone with Vulkan 1.3 (Android 13 or newer) - see [Android](#android).
- A CPU with SSE4.2 (AVX2 runs the game code faster) and a GPU with a Vulkan 1.3 driver.
- About 1 GB of disk space once set up, plus about 2 GB while the setup builds the game code.
- Your own Super Mario Bros. 35 game files (v1.0.2 or v1.0.0): the `exefs` and `romfs` folders extracted from your own dump with your usual Switch tools, or a `.nup` package of it. bros35 never asks for keys.

## Getting started

### Windows

1. Download `bros35-v1.0.3-windows.zip` from [Releases](https://github.com/gminustwo/bros35/releases) and extract it
   somewhere you can write to (Documents or a games folder - not Program Files).
2. Run `bros35.exe`. On the start screen, choose your **game files folder** (the one holding `exefs` and `romfs`) or
   your **.nup package**, then **Set up**. It copies what it needs and recompiles the game on your PC: once, and it
   takes several minutes.
3. Press **Play**.

### macOS (Apple Silicon)

1. Download `bros35-v1.0.3-macOS.dmg` from [Releases](https://github.com/gminustwo/bros35/releases), open it and drag
   **bros35** onto **Applications**.
2. bros35 isn't notarized by Apple, so macOS won't open it as downloaded. Open Terminal once and run:

   ```
   xattr -dr com.apple.quarantine /Applications/bros35.app
   ```

   This clears the "downloaded from the internet" mark from the app and from the tools inside it that recompile the
   game: without this, macOS stops them. Do it again after each update.
3. Open bros35, choose your game files and **Set up**, then **Play**.

Everything it writes goes to `~/Library/Application Support/io.github.bros35`. The first time each effect appears,
MoltenVK compiles its shader for Metal, which can show as a brief hitch.

### Linux

1. Download `bros35-v1.0.3-linux-x86_64.AppImage` from [Releases](https://github.com/gminustwo/bros35/releases) and
   make it executable (`chmod +x`, or in your file manager: Properties -> Permissions -> executable).
2. Run it, choose your game files and **Set up**, then **Play**.

Everything it writes goes to `~/.local/share/bros35`. If the AppImage won't start with a FUSE error, install your
distribution's `fuse3` package.

### Steam Deck

1. In Desktop Mode, put the AppImage in your home folder (for example `~/Games/bros35/`), right-click it -> Properties
   -> Permissions -> "Is executable", and copy your game files onto the Deck or its SD card.
2. Run the AppImage, choose your game files and **Set up** (once; it takes a while on the Deck). Do this in Desktop
   Mode: the file picker is a desktop dialog.
3. Add it to Steam: Games -> Add a Non-Steam Game to My Library -> Browse (set the file type to "All Files") -> the
   AppImage. It then starts from Game Mode.

### Android

The Android build is experimental and hasn't been tried on a phone yet. A phone can't run the setup (it builds the
game code with a compiler), so the game code is built on a computer and copied over with the game files:
[docs/android.md](docs/android.md) has the steps. Controls need a controller.

### Starting without the start screen

`--play` goes straight into the game (for Steam's launch options, Playnite and other launchers). Until the game files
are set up, the start screen opens as usual.

## Building from source (Linux & Windows)

Both **Linux (x86-64, aarch64, Steam Deck)** and **Windows 10/11 (x86-64)** have one-command dependency setup scripts, vendored header libraries (`third_party/`), and automated verification (`make check`):

- **Linux:**
  ```bash
  ./tools/setup_linux.sh    # installs clang, lld, SDL3, FFmpeg, Vulkan, shaderc, zstd + tools/venv
  make gen                  # lifts extracted/exefs (v1.0.2 or v1.0.0) into C
  make -j$(nproc)           # -> build/bros35 + build/bros35game.so
  make check                # runs kernel, local NEX/Eagle match, lifecycle, and 34-bot AI tests
  ```
  Distributions without packaged SDL3 or shaderc can run `make deps-linux` to build pinned dependencies from source, and `make appimage` builds a portable glibc 2.35+ AppImage. Full details: [docs/linux.md](docs/linux.md).

- **Windows (PowerShell + MSYS2 UCRT64):**
  ```powershell
  powershell -ExecutionPolicy Bypass -File tools\setup_windows.ps1
  ```
  Then in an **MSYS2 UCRT64** shell:
  ```bash
  make gen                  # lifts extracted/exefs into C
  make -j$(nproc)           # -> build/bros35.exe + build/bros35game.dll
  make check                # runs the full Windows test suite
  ```
  To package a standalone portable `.zip` with LGPL FFmpeg, `primegen`, `zig`, and FSR DLLs, see [docs/BUILD-windows.md](docs/BUILD-windows.md).

## Credits

bros35 is built on [PrimeRecomp](https://github.com/gminustwo/primerecomp), the Metroid Prime Remastered recompilation,
itself a fork of [LAS Recomp](https://github.com/peiikai/LASRecomp) (MIT).

## Legal

bros35 is a fan project. It is not affiliated with, endorsed by or sponsored by Nintendo or Arika. *Super Mario Bros.*
and *Super Mario Bros. 35* are trademarks of Nintendo. No game files, game code, assets or fonts of the game are
included - not in this repository and not in release builds. You must provide your own legally obtained copy of the
game. All 35-Player Battle sessions run locally on your machine against AI opponents; there is no online play.

## License

bros35's code is open source under the [MIT License](LICENSE) (copyright Peiikai, and the PrimeRecomp and bros35
contributors for their changes). Third-party components keep their own licenses: Dear ImGui (MIT), Vulkan Memory
Allocator (MIT), SMAA (MIT), AMD FSR 1 (MIT), AMD's FSR API headers (MIT), AMD's FSR 3 / 4 runtime in the Windows
release (AMD's license, binary form only: `AMD-FSR-LICENSE.md` next to the executable), bcdec (MIT), miniz (MIT), code
ported from Ryujinx (MIT), the Press Start 2P and Rubik fonts (SIL OFL 1.1), SDL 3 (zlib), FFmpeg (LGPL 2.1+, linked
dynamically), shaderc (Apache 2.0), zstd (BSD), the Zig compiler (MIT; its LLVM / Clang / LLD:
Apache 2.0 with LLVM exceptions; its C library headers keep their own licenses) and the game code generator helper's
bundled libraries listed below (Unicorn is under the GPL: the helper is a separate program the setup runs, and its
sources are this repository plus Unicorn's published sources). The license covers bros35's code only - it grants
nothing for Nintendo's game, which you must supply yourself.

### Source code of bundled third-party components

The Windows release includes these components; their source code for the exact versions shipped is available here:

| Component | Version | License | Source |
|---|---|---|---|
| FFmpeg (LGPL configuration: only the codecs the game's movies use) | 9.0.2 | LGPL 2.1+ | https://ffmpeg.org/releases/ |
| SDL 3 | 3.4.18 | zlib | https://github.com/libsdl-org/SDL/releases/tag/release-3.4.18 |
| shaderc (GLSL to SPIR-V) | 2026.4 | Apache 2.0 | https://github.com/google/shaderc |
| zstd (.nup packages; linked in) | 1.5.7 | BSD | https://github.com/facebook/zstd/releases/tag/v1.5.7 |
| libiconv (used by SDL 3) | 1.19 | LGPL 2.1+ | https://ftp.gnu.org/pub/gnu/libiconv/libiconv-1.19.tar.gz |
| GCC runtime: libgcc, libstdc++ | 16.2.0 | GPL 3.0 with the GCC Runtime Library Exception | https://gcc.gnu.org/ |
| winpthreads (mingw-w64) | 14.0.0 | MIT / BSD | https://www.mingw-w64.org/ |
| Zig (builds the game code during setup; includes LLVM, Clang, LLD) | 0.17.0 | MIT; LLVM: Apache 2.0 with LLVM exceptions | https://ziglang.org/download/0.17.0/zig-0.17.0.tar.xz |
| PyInstaller (packs the game code generator) | 6.22.3 | GPL 2.0+ with bootloader exception | https://github.com/pyinstaller/pyinstaller/releases/tag/v6.22.3 |
| CPython (game code generator) | 3.12.10 | PSF | https://github.com/python/cpython/releases/tag/v3.12.10 |
| Capstone (game code generator) | 5.0.9 | BSD 3-clause | https://pypi.org/project/capstone/5.0.9/ |
| Unicorn (game code generator) | 2.1.4 | GPL 2.0 (Python bindings: BSD) | https://pypi.org/project/unicorn/2.1.4/, https://github.com/unicorn-engine/unicorn |
| python-lz4 (game code generator; includes LZ4) | 4.4.5 | BSD 3-clause; LZ4: BSD 2-clause | https://pypi.org/project/lz4/4.4.5/ |
| Press Start 2P font | 3.000 | SIL OFL 1.1 | https://github.com/google/fonts/tree/main/ofl/pressstart2p |
| Rubik font (SemiBold, from the variable font) | 2.300 | SIL OFL 1.1 | https://github.com/googlefonts/rubik |
| SMAA (shader and lookup textures, built in) | 2013 (repository master) | MIT | https://github.com/iryoku/smaa |
| miniz (its inflater, built in) | 3.1.2 | MIT | https://github.com/richgel999/miniz |
| AMD FSR SDK runtime: `amd_fidelityfx_loader_vk.dll`, `amd_fidelityfx_upscaler_vk.dll` (AMD's signed binaries; FSR 3 / 4) | 2.4.0 | AMD's license (binary redistribution; `AMD-FSR-LICENSE.md`) | https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases/tag/v2.4.0 (`tools/fetch_ffx.sh`) |

The build scripts that fetch and build these (with checksums) are in this repository: `tools/build_deps_windows.sh`
and `tools/primegen.spec`. The Windows build takes SDL 3, shaderc, zstd, libiconv and the compiler runtime
from MSYS2's UCRT64 packages (https://packages.msys2.org, which links each package's source).

The Linux AppImage bundles the same components, built from pinned sources (with checksums) in an Ubuntu 22.04
container by `tools/linux/build_deps.sh` and `tools/linux/gen_helper.sh` - FFmpeg 9.0.2 (the same LGPL configuration),
SDL 3 3.4.16, shaderc 2026.3, Zig 0.17.0, PyInstaller 6.22.3, CPython 3.12.15, Capstone 5.0.9, Unicorn 2.1.4,
python-lz4 4.4.5 and the fonts - with zstd linked in from Ubuntu 22.04's packages. The C / C++ runtime
(glibc, libstdc++), the Vulkan loader and the GPU drivers are the system's and are not bundled. The macOS app
bundles SDL 3, FFmpeg, shaderc, the Vulkan loader and MoltenVK (Apache 2.0) built by `tools/build_deps_macos.sh`, with
zstd linked in from Homebrew. The Android build bundles SDL 3, FFmpeg and shaderc built by
`tools/android/build_deps.sh`.
