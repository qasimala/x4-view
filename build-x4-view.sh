#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

packages=(Qt6Widgets Qt6OpenGLWidgets libswscale libavutil gstreamer-app-1.0)
pkg-config --print-errors --exists "${packages[@]}"
# pkg-config returns a list of compiler and linker arguments.
"${CXX:-g++}" -std=c++20 -O2 -fPIC -Wall -Wextra x4-view.cpp -o x4-view \
    $(pkg-config --cflags --libs "${packages[@]}")
