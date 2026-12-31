# Building Berry IPA Runtime (CMake + Android NDK)

## 1. Pure Native C++20 Core + CLI + Unit Tests (Linux / macOS / ARM64)

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

## 2. Real ARM64 Mach-O Execution Test (Docker ARM64)

```bash
bash tests/run-arm64-docker.sh
```

## 3. Thin Android ARM64 APK Shell

```bash
cd android
./gradlew :app:assembleDebug --console=plain --no-daemon
# Output: android/app/build/outputs/apk/debug/app-debug.apk
```
