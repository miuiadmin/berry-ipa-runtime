#!/usr/bin/env bash
# 一键全栈构建（主要供 CI 与后续发布使用）：runtime/bir + libbir_native.so + :shared:test + arm64 Debug APK
set -euo pipefail
cd "$(dirname "$0")"

export JAVA_HOME="${JAVA_HOME:-/opt/homebrew/opt/openjdk@21}"
mkdir -p build

echo "==> [1/2] Building ARM64 Mach-O runtime (bir) and Android NDK JNI bridge..."
bash native/build.sh

echo "==> [2/2] Running :shared:test and assembling arm64 debug APK..."
./gradlew :shared:test :app:assembleDebug --console=plain --no-daemon

cp -f app/build/outputs/apk/debug/app-debug.apk build/berry-ipa-runtime-debug.apk
echo "==> Done: build/berry-ipa-runtime-debug.apk ($(wc -c < build/berry-ipa-runtime-debug.apk | tr -d ' ') bytes)"
