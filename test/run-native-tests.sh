#!/usr/bin/env bash
# Desktop test of the shared C++ layer (http2.cpp, http2_queue.cpp) on Lua 5.1,
# built with AddressSanitizer and UndefinedBehaviorSanitizer.
# Needs g++ and liblua5.1-0-dev (apt install liblua5.1-0-dev).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${HTTP2_TEST_CACHE:-/var/tmp/defold-http2-test}/native"
mkdir -p "$OUT"

g++ -std=c++11 -g -O1 -Wall -Wno-unused-parameter -fsanitize=address,undefined -fno-omit-frame-pointer \
  -I"$ROOT/test/native" -I"$ROOT/http2/src" -I/usr/include/lua5.1 \
  "$ROOT/test/native/test_main.cpp" \
  "$ROOT/http2/src/http2.cpp" \
  "$ROOT/http2/src/http2_queue.cpp" \
  -llua5.1-c++ -lpthread -o "$OUT/http2_native_test"

ASAN_OPTIONS=detect_leaks=1 "$OUT/http2_native_test" "$ROOT/test/native/test.lua"
