#!/usr/bin/env bash
# macOS only: the iOS transport (http2_ios.mm) against a loopback server, under
# AddressSanitizer. NSURLSession is the same system framework on macOS and iOS;
# this is not a run on a device. Needs Xcode command line tools and python3.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${HTTP2_TEST_CACHE:-/tmp/defold-http2-test}/apple"
mkdir -p "$OUT"

clang++ -std=c++11 -g -O1 -Wall -Wno-unused-parameter -fsanitize=address,undefined -DDM_PLATFORM_IOS \
  -I"$ROOT/test/transport" -I"$ROOT/test/native" -I"$ROOT/http2/src" \
  "$ROOT/test/transport/test_main.cpp" "$ROOT/http2/src/http2_ios.mm" \
  -framework Foundation -o "$OUT/http2_apple_test"

python3 "$ROOT/test/transport/server.py" > "$OUT/port" &
SERVER=$!
trap 'kill $SERVER 2>/dev/null || true' EXIT

for _ in $(seq 50); do
  [ -s "$OUT/port" ] && break
  sleep 0.1
done

"$OUT/http2_apple_test" "$(cat "$OUT/port")"
