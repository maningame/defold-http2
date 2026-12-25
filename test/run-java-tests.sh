#!/usr/bin/env bash
# JVM tests of the Java side (OkHttp + MockWebServer, no Android needed).
# Jars are downloaded once into $HTTP2_TEST_CACHE (default /var/tmp/defold-http2-test).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CACHE="${HTTP2_TEST_CACHE:-/var/tmp/defold-http2-test}"
OKHTTP=5.5.1
OKIO=3.18.1
KOTLIN=2.1.21
MAVEN=https://repo1.maven.org/maven2

JARS=(
  "com/squareup/okhttp3/okhttp-jvm/$OKHTTP/okhttp-jvm-$OKHTTP.jar"
  "com/squareup/okhttp3/mockwebserver3/$OKHTTP/mockwebserver3-$OKHTTP.jar"
  "com/squareup/okio/okio-jvm/$OKIO/okio-jvm-$OKIO.jar"
  "org/jetbrains/kotlin/kotlin-stdlib/$KOTLIN/kotlin-stdlib-$KOTLIN.jar"
)

mkdir -p "$CACHE/jars"
CP=""

for jar in "${JARS[@]}"; do
  file="$CACHE/jars/$(basename "$jar")"

  if [ ! -f "$file" ]; then
    curl -sSfL "$MAVEN/$jar" -o "$file.tmp"
    mv "$file.tmp" "$file"
  fi

  CP="$CP:$file"
done

OUT="$CACHE/classes"
rm -rf "$OUT"
mkdir -p "$OUT"

javac -nowarn -encoding UTF-8 -cp "$CP" -d "$OUT" \
  "$ROOT"/http2/src/java/com/maningame/http2/*.java \
  "$ROOT"/test/java/com/maningame/http2/Http2Test.java

# JNI names and signatures used by the native side must match the compiled classes
CPP="$ROOT/http2/src/http2_android.cpp"
JNI_OK=1

check_jni() {
  local class="$1" method="$2" signature="$3"

  if [ -z "$signature" ] || ! javap -s -p -cp "$OUT" "com.maningame.http2.$class" | grep -A1 -E "[ .]$method\(" | grep -qF "descriptor: $signature"; then
    echo "JNI mismatch: $class.$method $signature"
    JNI_OK=0
  fi
}

check_jni Http2Bridge nativeResult "$(grep -oP 'native_methods\[0\].signature = \(char\*\)"\K[^"]+' "$CPP")"
check_jni Http2Bridge nativeProgress "$(grep -oP 'native_methods\[1\].signature = \(char\*\)"\K[^"]+' "$CPP")"
check_jni Http2Bridge create "$(grep -oP 'GetStaticMethodID\(bridge, "create", "\K[^"]+' "$CPP")"

for method in request cancel cancelAll evictIdle; do
  check_jni Http2 "$method" "$(grep -oP "GetMethod\\(env, http2_class, \"$method\", \"\\K[^\"]+" "$CPP")"
done

grep -q 'LoadClass(env, "com.maningame.http2.Http2Bridge")' "$CPP" || { echo "JNI mismatch: Http2Bridge class name"; JNI_OK=0; }

if [ "$JNI_OK" != 1 ]; then
  exit 1
fi

echo "ok  JNI names and signatures match the classes"

# Independent parts at the same time
PARTS=4
PIDS=()

for ((i = 0; i < PARTS; i++)); do
  java -cp "$OUT$CP" com.maningame.http2.Http2Test "$i/$PARTS" > "$CACHE/part$i.log" 2>&1 &
  PIDS+=($!)
done

STATUS=0

for ((i = 0; i < PARTS; i++)); do
  wait "${PIDS[$i]}" || STATUS=1
  cat "$CACHE/part$i.log"
done

exit $STATUS
