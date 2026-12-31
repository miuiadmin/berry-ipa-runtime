#!/usr/bin/env bash
# M1 原生 ARM64 Mach-O 执行与 ObjC 2.0 集成测试（主要供 GitHub Actions ubuntu-24.04-arm 执行）：
#   1) 静态编译 build/bir-linux (aarch64-linux-musl)
#   2) 生成真实 ARM64 Mach-O 64-bit 可执行文件
#   3) 以非特权 nobody 在 bir 中直接装载并执行该 ARM64 Mach-O，验证 _objc_msgSend + NSString + NSLog！
set -euo pipefail
cd "$(dirname "$0")/.."

BIR_LINUX_STATIC=1 bash runtime/build.sh
python3 tests/gen_macho_test.py build/test_arm64.macho

OUT="$(docker run --rm --platform linux/arm64 \
  -v "$(pwd)/build:/work:ro" \
  alpine:3.21 sh -eu -c '
    apk add --no-cache su-exec >/dev/null
    BIR_ONESHOT=1 su-exec nobody /work/bir-linux /work/test_arm64.macho 2>&1
  ')"

echo "$OUT"
echo "$OUT" | grep -q "Hello from real ARM64 Mach-O inside Berry iOS Wine!"
echo "=== M1 REAL ARM64 MACH-O EXECUTION TEST PASSED ==="
