# Berry IPA Runtime（iOS Wine）— 纯 C++20 + ARM64 汇编分层架构

## 1. 核心原则
- **核心引擎（`core/`）100% 原生 C++20 + ARM64 汇编**，零 Java/JVM 依赖；
- **Android 壳（`android/`）仅做窗口与生命周期透传**，通过 `CMakeLists.txt` 直接链接 `libbir_core.a`；
- **Wine 风格逐层拆补**：每个 iOS 系统库 / Framework 对应 `core/` 内独立模块，按真实 `.ipa` 缺失符号列表增量补齐。

## 2. 六层运行栈

1. **包与容器层（`core/ipa/`）**：安全解包 `.ipa`，解析 `bplist00`/XML `Info.plist`、还原 Apple `CgBI` PNG、校验 ARM64/ARM64e Mach-O 与 FairPlay `cryptid`、维护 iOS `Bundle/Application` + `Data/Application/<UUID>` 沙箱容器。
2. **动态加载层（`core/loader/`）**：64 位 Mach-O / Fat Universal `mmap` 映射（兼容 4 KB/16 KB 页）、`__got` / `__la_symbol_ptr` / `LC_DYLD_CHAINED_FIXUPS` 绑定、`__objc_classlist` 自动注册，以及可选用户自备 `dyld_shared_cache` 按需映射接口。
3. **Darwin 内核翻译层（`core/kernel/`）**：BSD 系统调用与 `errno`/路径/sysctl 映射、Mach Trap & Port IPC、Grand Central Dispatch（后续接入 Apple 开源 `swift-corelibs-libdispatch`）。
4. **语言运行时层（`core/objc/`，二期 `core/swift/`）**：ARM64 汇编 `_objc_msgSend` + Objective-C 2.0 类/元类/协议/ARC；二期接入开源 Swift ARM64 Runtime。
5. **框架补全层（`core/frameworks/`）**：
   - `Foundation` / `CoreFoundation`
   - `CoreGraphics` / `CoreText` / `QuartzCore`（后续接 Skia + FreeType + HarfBuzz）
   - `UIKit`（事件循环、视图树、触摸/手势、生命周期）
   - `Metal → Vulkan`（后续接 AIR/MSL → SPIR-V 翻译器 + Android 硬件 Vulkan / Lavapipe）
   - `CoreAudio / AudioUnit → AAudio`
6. **Android 极薄壳（`android/`）**：`ASurfaceControl` 12 层合成、`AHardwareBuffer`、`AAudio`、`SurfaceView` 触摸透传。
