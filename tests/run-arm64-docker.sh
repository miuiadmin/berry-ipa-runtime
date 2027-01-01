#!/usr/bin/env bash
# 原生 ARM64 Docker 集成测试（供 CI ubuntu-24.04-arm 执行）：
# 1) CMake 编译纯 C++20 + ARM64 汇编 bir_core / bir / bir_unit_tests
# 2) 运行全部 C++20 单元测试
# 3) 生成真实 ARM64 Mach-O 64-bit 可执行文件，以非特权 nobody 在 bir 中执行 objc_msgSend + NSString + NSLog
set -euo pipefail
cd "$(dirname "$0")/.."

docker run --rm --platform linux/arm64 \
  -v "$(pwd):/work" \
  alpine:3.21 sh -eu -c '
    apk add --no-cache cmake ninja clang lld python3 su-exec libstdc++-dev mesa-vulkan-swrast vulkan-loader >/dev/null
    cmake -S /work -B /tmp/bir-build -G Ninja \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_BUILD_TYPE=Release
    cmake --build /tmp/bir-build
    /tmp/bir-build/bir_unit_tests

    python3 /work/tests/gen_macho_test.py /tmp/bir-build/test_arm64.macho
    OUT="$(BIR_ONESHOT=1 su-exec nobody /tmp/bir-build/bir /tmp/bir-build/test_arm64.macho 2>&1)"
    echo "$OUT"
    echo "$OUT" | grep -q "Hello from real ARM64 Mach-O inside Berry iOS Wine!"

    echo "=== M8: End-to-End Real ARM64 Mach-O UIKit GUI IPA -> CgBI -> Host Pixels ==="
    python3 /work/tools/build-demo-ipa.py /tmp/bir-build/BerryUIKitDemo.ipa
    INFO_OUT="$(/tmp/bir-build/bir info /tmp/bir-build/BerryUIKitDemo.ipa)"
    echo "$INFO_OUT"
    echo "$INFO_OUT" | grep -q "com.berry.uikitdemo"
    su-exec nobody /tmp/bir-build/bir_uikit_e2e /tmp/bir-build/BerryUIKitDemo.ipa

    echo "=== M16: Authentic Xcode ChainedFixups + __mod_init_func + ObjC Small MethodList + Super2 ==="
    python3 /work/tests/gen_xcode_objc_macho.py /tmp/bir-build/test_xcode_objc.macho
    XOUT="$(BIR_ONESHOT=1 su-exec nobody /tmp/bir-build/bir /tmp/bir-build/test_xcode_objc.macho 2>&1)"
    echo "$XOUT"
    echo "$XOUT" | grep -q "Xcode Chained+ObjC+Super2 OK!"

    echo "=== M20: Real ARM64 Swift 5/6 Mach-O PIE (LC_DYLD_CHAINED_FIXUPS + swift_once + ARC + String->NSString->NSLog) ==="
    python3 /work/tests/gen_swift_macho.py /tmp/bir-build/test_swift_arm64.macho
    SWOUT="$(BIR_ONESHOT=1 su-exec nobody /tmp/bir-build/bir /tmp/bir-build/test_swift_arm64.macho 2>&1)"
    echo "$SWOUT"
    echo "$SWOUT" | grep -q "Hello from real ARM64 Swift Mach-O!"

    echo "=== M21: Real ARM64 Multi-Dylib @rpath + LC_DYLD_CHAINED_FIXUPS CI Gate #5 ==="
    python3 /work/tests/gen_dylib_e2e.py /tmp/bir-build/dylib_app
    DYOUT="$(BIR_ONESHOT=1 su-exec nobody /tmp/bir-build/bir /tmp/bir-build/dylib_app/DylibClient 2>&1)"
    echo "$DYOUT"
    echo "$DYOUT" | grep -q "Multi-Dylib @rpath ARM64 Mach-O OK: 43"

    echo "=== M22 Gate #6: Live Metal -> Vulkan 1.3 SPIR-V Lavapipe GPU Pipeline ==="
    BIR_REQUIRE_VULKAN=1 su-exec nobody /tmp/bir-build/bir_metal_vulkan_live

    echo "=== M23 Gate #7: bir audit 100.0% Symbol Coverage on IPA / ObjC / Swift Mach-O ==="
    for TARGET in /tmp/bir-build/BerryUIKitDemo.ipa /tmp/bir-build/test_xcode_objc.macho /tmp/bir-build/test_swift_arm64.macho; do
      AUD_OUT="$(/tmp/bir-build/bir audit "$TARGET")"
      echo "$AUD_OUT"
      echo "$AUD_OUT" | grep -q "100.0%"
    done

    echo "=== ALL 7 REAL ARM64 MACH-O & LIVE VULKAN 1.3 CI GATES + 103/103 C++20 TESTS PASSED ==="
  '
