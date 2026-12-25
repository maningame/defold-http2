#!/usr/bin/env bash
# Desktop test of the shared C++ layer (http2.cpp, http2_queue.cpp) on Lua 5.1,
# built with AddressSanitizer and UndefinedBehaviorSanitizer. Built twice: the
# stub dmsdk stands for Defold 1.14.2, then with HTTP2_TEST_LEGACY for the
# extension declaration and app events of 1.12.4-1.14.1. A third build runs
# the same cases under ThreadSanitizer.
# Needs g++ and liblua5.1-0-dev (apt install liblua5.1-0-dev).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${HTTP2_TEST_CACHE:-/var/tmp/defold-http2-test}/native"
mkdir -p "$OUT"

run() { # run <binary name> <title> [flags]
  local name=$1 title=$2
  shift 2

  g++ -std=c++11 -g -O1 -Wall -Wno-unused-parameter -fsanitize="$SANITIZE" -fno-omit-frame-pointer "$@" \
    -I"$ROOT/test/native" -I"$ROOT/http2/src" -I/usr/include/lua5.1 \
    "$ROOT/test/native/test_main.cpp" \
    "$ROOT/http2/src/http2.cpp" \
    "$ROOT/http2/src/http2_queue.cpp" \
    -llua5.1-c++ -lpthread -o "$OUT/$name"

  {
  echo "== $title"
  ASAN_OPTIONS=detect_leaks=1 "$OUT/$name" "$ROOT/test/native/test.lua"
  } > "$OUT/$name.log" 2>&1
}

# At once. ThreadSanitizer cannot be combined with AddressSanitizer
SANITIZE=thread run http2_native_test_threads "ThreadSanitizer" & THREADS=$!
SANITIZE=address,undefined
run http2_native_test "Defold 1.14.2" & CURRENT=$!
run http2_native_test_legacy "Defold 1.12.4-1.14.1" -DHTTP2_TEST_LEGACY & LEGACY=$!

STATUS=0
wait $CURRENT || STATUS=1
wait $LEGACY || STATUS=1
wait $THREADS || STATUS=1
cat "$OUT/http2_native_test.log" "$OUT/http2_native_test_legacy.log" "$OUT/http2_native_test_threads.log"
exit $STATUS
