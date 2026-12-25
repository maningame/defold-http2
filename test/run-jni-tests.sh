#!/usr/bin/env bash
# The Android transport on a desktop java machine: http2_android.cpp, JNI under
# -Xcheck:jni and OkHttp against a loopback server. Not a run on Android.
# Needs a JDK, g++, python3; takes the jars and classes of run-java-tests.sh.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CACHE="${HTTP2_TEST_CACHE:-/var/tmp/defold-http2-test}"
OUT="$CACHE/jni"
JDK="${JAVA_HOME:-$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")}"
mkdir -p "$OUT/classes"

[ -d "$CACHE/jars" ] || { echo "run test/run-java-tests.sh first: it downloads the jars"; exit 1; }
CP="$(printf ':%s' "$CACHE"/jars/*.jar)"

javac -nowarn -encoding UTF-8 -cp "$CP" -d "$OUT/classes" "$ROOT"/http2/src/java/com/maningame/http2/*.java

g++ -std=c++11 -g -O1 -Wall -Wno-unused-parameter -DDM_PLATFORM_ANDROID \
  -I"$ROOT/test/transport" -I"$ROOT/test/native" -I"$ROOT/http2/src" -I"$JDK/include" -I"$JDK/include/linux" \
  "$ROOT/test/transport/test_main.cpp" "$ROOT/http2/src/http2_android.cpp" \
  -L"$JDK/lib/server" -Wl,-rpath,"$JDK/lib/server" -ljvm -lpthread -o "$OUT/http2_jni_test"

python3 "$ROOT/test/transport/server.py" > "$OUT/port" &
SERVER=$!
trap 'kill $SERVER 2>/dev/null || true' EXIT

for _ in $(seq 50); do
  [ -s "$OUT/port" ] && break
  sleep 0.1
done

STATUS=0
"$OUT/http2_jni_test" "$(cat "$OUT/port")" "$OUT/classes$CP" > "$OUT/log" 2>&1 || STATUS=1
cat "$OUT/log"

# -Xcheck:jni only prints
if grep -qE "WARNING in native method|WARNING: JNI|FATAL ERROR" "$OUT/log"; then
  echo "FAIL -Xcheck:jni reported an error"
  STATUS=1
fi

exit $STATUS
