#!/usr/bin/env bash
# 编译 Android NDK arm64 JNI 桥接库 libbir_native.so（-static-libstdc++, 16 KB 页对齐），并打包 build/bir -> libbir_exec.so
set -euo pipefail
cd "$(dirname "$0")/.."

bash runtime/build.sh

ANDROID_SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
NDK_DIR="${ANDROID_NDK_HOME:-${ANDROID_NDK_LATEST_HOME:-$(ls -d "$ANDROID_SDK"/ndk/* 2>/dev/null | sort -V | tail -n 1)}}"
[ -d "$NDK_DIR" ] || { echo "Android NDK not found under $ANDROID_SDK/ndk"; exit 1; }

HOST_TAG="darwin-x86_64"
[ -d "$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64" ] && HOST_TAG="linux-x86_64"
[ -d "$NDK_DIR/toolchains/llvm/prebuilt/linux-aarch64" ] && HOST_TAG="linux-aarch64"
CXX="$NDK_DIR/toolchains/llvm/prebuilt/$HOST_TAG/bin/aarch64-linux-android31-clang++"

OUT_DIR="app/src/main/jniLibs/arm64-v8a"
mkdir -p "$OUT_DIR"

"$CXX" -shared -fPIC -O2 -std=c++20 -Wall -Wextra \
  -static-libstdc++ \
  -Iprotocol \
  -Wl,-z,max-page-size=16384 \
  native/bir_bridge.cc \
  -landroid -laaudio -llog \
  -o "$OUT_DIR/libbir_native.so"

cp -f build/bir "$OUT_DIR/libbir_exec.so"
chmod 755 "$OUT_DIR/libbir_exec.so"
ls -la "$OUT_DIR"
