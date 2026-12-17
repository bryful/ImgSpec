#!/bin/sh
# Build imgspec on Linux / macOS.
set -e
cd "$(dirname "$0")"
CXX="${CXX:-g++}"
"$CXX" -std=c++17 -O2 -Wall -Wextra -o imgspec src/imgspec.cpp
echo "Built: $(pwd)/imgspec"
./imgspec --version
