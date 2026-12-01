#!/bin/bash
# One-time setup of a Linux machine for building bros35 (see docs/linux.md).
# Installs system packages (Ubuntu/Debian apt, Arch/SteamOS pacman, or Fedora dnf) and creates tools/venv
# (lifter: unicorn, capstone, lz4). Safe to re-run.
set -euo pipefail
cd "$(dirname "$0")/.."

SUDO=""
if [ "$(id -u)" -ne 0 ] && command -v sudo >/dev/null 2>&1; then
    SUDO="sudo"
fi

if command -v apt-get >/dev/null 2>&1; then
    echo "[setup] Installing Ubuntu / Debian build dependencies..."
    $SUDO apt-get update
    $SUDO apt-get install -y clang lld make pkg-config python3 python3-venv python3-pip \
        libsdl3-dev libavformat-dev libavcodec-dev libavutil-dev libswscale-dev \
        libvulkan-dev libshaderc-dev libzstd-dev vulkan-tools
elif command -v pacman >/dev/null 2>&1; then
    echo "[setup] Installing Arch / SteamOS build dependencies..."
    $SUDO pacman -S --needed --noconfirm clang lld make pkgconf python \
        sdl3 ffmpeg vulkan-headers vulkan-icd-loader shaderc zstd vulkan-tools
elif command -v dnf >/dev/null 2>&1; then
    echo "[setup] Installing Fedora build dependencies..."
    $SUDO dnf install -y clang lld make pkgconf-pkg-config python3 \
        SDL3-devel ffmpeg-free-devel vulkan-loader-devel vulkan-headers libshaderc-devel libzstd-devel vulkan-tools
else
    echo "[setup] Unknown package manager; ensure clang, lld, make, python3, SDL3, FFmpeg, Vulkan, shaderc, and zstd are installed."
    echo "        (If your distro lacks SDL3 or shaderc packages, run 'make deps-linux' to build them from pinned sources.)"
fi

if [ ! -x tools/venv/bin/python ]; then
    python3 -m venv tools/venv
fi
tools/venv/bin/pip install -q --upgrade pip
tools/venv/bin/pip install -q lz4 capstone unicorn

echo "[setup] Done. Next: place your game's exefs/ and romfs/ under extracted/, then run: make gen && make -j\$(nproc)"
