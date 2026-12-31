# Building Berry IPA Runtime

## Prerequisites

- **JDK 21** (`JAVA_HOME`)
- **Android SDK** (`compileSdk 36`, `build-tools 36.0.0`) + **Android NDK 28.x** (`ANDROID_HOME`)
- **LLVM Clang + LLD** (18+ on Linux or Homebrew `llvm@21` on macOS)
- **Docker** (arm64 Linux or QEMU `linux/arm64` binfmt) + **Python 3**

## Commands

```bash
# Run pure-Kotlin domain unit tests (bplist00, CgBI PNG, Mach-O, IPA, SpaceStore)
./gradlew :shared:test --console=plain --no-daemon

# Run real ARM64 Mach-O execution + ObjC + UIKit Display loopback test in arm64 Docker
bash tests/run-m1-docker.sh

# Build everything: runtime/bir + native/libbir_native.so + :shared:test + arm64 Debug APK
bash build.sh
```

Output APK: `build/berry-ipa-runtime-debug.apk`.
