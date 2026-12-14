#!/usr/bin/env sh
# Build spotcord on Linux or macOS.
#
#   Debian/Ubuntu: sudo apt install build-essential cmake libglfw3-dev libgl1-mesa-dev libcurl4-openssl-dev
#   Fedora:        sudo dnf install gcc-c++ cmake glfw-devel mesa-libGL-devel libcurl-devel
#   Arch:          sudo pacman -S base-devel cmake glfw mesa curl
#   macOS:         brew install cmake glfw curl pkg-config
#
# libcurl must be 7.86 or newer with WebSocket support: the Discord gateway
# depends on it, and CMake stops with a clear message if it is missing.

set -eu
cd "$(dirname "$0")"

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"

echo "Built build/spotcord"
