#!/usr/bin/env bash
# 编译无 Root ARM64 iOS Mach-O 用户态运行时 build/bir（静态 musl 或 Android NDK ARM64，16 KB 页对齐）
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build

# 优先使用 Android NDK 编译供 APK 打包的原生 Android arm64 二进制；无 NDK 时回退 Docker aarch64-linux-musl 静态编译
ANDROID_SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
NDK_DIR="${ANDROID_NDK_HOME:-${ANDROID_NDK_LATEST_HOME:-$(ls -d "$ANDROID_SDK"/ndk/* 2>/dev/null | sort -V | tail -n 1 || true)}}"

if [ -n "${BIR_LINUX_STATIC:-}" ] || [ ! -d "${NDK_DIR:-}" ]; then
  docker run --rm --platform linux/arm64 \
    -v "$(pwd):/work" \
    alpine:3.21 sh -eu -c '
      apk add --no-cache clang lld libstdc++-dev >/dev/null
      clang++ -O2 -std=c++20 -Wall -Wextra -fno-exceptions -fno-rtti \
        -static -fuse-ld=lld -Wl,-z,max-page-size=16384 \
        -I/work/protocol \
        /work/runtime/objc_msg.S /work/runtime/darwin_frameworks.cc /work/runtime/macho_loader.cc \
        -o /work/build/bir-linux
    '
  cp -f build/bir-linux build/bir
  ls -lh build/bir
else
  HOST_TAG="darwin-x86_64"
  [ -d "$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64" ] && HOST_TAG="linux-x86_64"
  [ -d "$NDK_DIR/toolchains/llvm/prebuilt/linux-aarch64" ] && HOST_TAG="linux-aarch64"
  CXX="$NDK_DIR/toolchains/llvm/prebuilt/$HOST_TAG/bin/aarch64-linux-android31-clang++"
  "$CXX" -O2 -std=c++20 -Wall -Wextra -fno-exceptions -fno-rtti \
    -static-libstdc++ -Wl,-z,max-page-size=16384 \
    -Iprotocol \
    runtime/objc_msg.S runtime/darwin_frameworks.cc runtime/macho_loader.cc \
    -o build/bir
  ls -lh build/bir
fi
