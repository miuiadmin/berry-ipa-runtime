# Berry IPA Runtime（iOS Wine）v0.6.0 分层架构与子系统覆盖矩阵

## 1. 核心原则

- **核心引擎（`core/`）100% 纯原生 C++20 + ARM64 汇编**：零 Java/JVM 依赖、`-fno-exceptions -fno-rtti`，直接对齐 iOS C / Objective-C / Swift / `libc++` ABI，全面兼容 Android 4 KB / 16 KB 内存页（`-Wl,-z,max-page-size=16384`），并提供类 Wine 的独立原生 CLI（`bir info|install|run <path.ipa|path.macho>`）。
- **Android 极薄壳（`android/`）仅负责壳层交互、诊断与原生表面透传**：采用 **Material Design 3 Expressive + Monet 动态取色** 与 **`RuntimeDiagnosticsSheet`** 运行时诊断面板（详见 [docs/ui-design.md](ui-design.md)），经 CMake `externalNativeBuild` 直接静态链接 `libbir_core.a`，Kotlin 层零 `.ipa`/Plist/Mach-O 解析逻辑。
- **混合洁净室（Hybrid Clean-Room）+ Wine 中继桩策略**：默认内置全栈洁净室垫片（零 Apple 专有资产即可开箱运行），支持 `BIR_STUB_MISSING` Wine 风格缺失符号中继桩诊断，并预留可选用户自备 `dyld_shared_cache` 索引器接口。预编译 APK 与测试用 `.ipa` 见 [GitHub Releases](https://github.com/miuiadmin/berry-ipa-runtime/releases)。

## 2. 六层运行栈总览

```text
+-----------------------------------------------------------------------------+
|  Layer 6 · Android 极薄壳 (android/) & Wine-like CLI (core/cli/)            |
|  Material 3 Expressive + Monet · RuntimeDiagnosticsSheet · bir info/install/run |
|  ASurfaceControl · AHardwareBuffer · AAudio                                 |
+----------------------------------- JNI -------------------------------------+
|  Layer 5 · iOS 框架与系统库洁净室 (core/frameworks/)                        |
|  CoreFoundation · Foundation(%@/KVC/KVO/Regex/Plist/HTTPS+TLS/Chunked)      |
|  CoreGraphics(Paths/Gradients/Transform) · CoreText/FreeType · CoreImage    |
|  UIKit(UITableView/UIScrollView/Gestures/WKWebView) · 60Hz CoreAnimation    |
|  Metal->Vulkan(VkRenderPass/MTLLibrary/Pipeline) · OpenGL ES(EAGLContext)   |
|  AVPlayer/CoreMedia · CoreAudio->AAudio · libsqlite3 · AES-128/HMAC/libz    |
+-----------------------------------------------------------------------------+
|  Layer 4 · 语言运行时与基础 C++/XML/编码库 (core/objc/, core/swift/)        |
|  ARM64 ASM _objc_msgSend/_objc_msgSendSuper2 · Associated/Swizzle/ARC Weak  |
|  Blocks ABI · Swift 5/6 + Concurrency · libc++abi · libiconv · libxml2      |
+-----------------------------------------------------------------------------+
|  Layer 3 · Darwin XNU 内核与 libSystem ABI (core/kernel/)                   |
|  ARM64 svc #0x80 Carry-flag 陷阱 · ___error/___*_chk/os_unfair_lock         |
|  沙箱路径/O_*/MAP_*/errno 映射 · Mach IPC · GCD (Blocks)                    |
+-----------------------------------------------------------------------------+
|  Layer 2 · Modern Xcode Mach-O / dyld 加载器 (core/loader/)                 |
|  Mach-O 64/Fat · LC_DYLD_CHAINED_FIXUPS(PAC) · __mod_init_func · @rpath     |
|  libdyld · Wine Relay Stubs (BIR_STUB_MISSING) · dyld_shared_cache 索引     |
+-----------------------------------------------------------------------------+
|  Layer 1 · 纯 C++20 包解析与容器层 (core/ipa/)                              |
|  Safe ZipReader · RFC 1951 Inflate · bplist00/XML · CgBI · SpaceStore       |
+-----------------------------------------------------------------------------+
```

## 3. CI 验证基线（58 项 C++20 单元测试 + 3 项真实 ARM64 Mach-O 端到端测试）

- **58 项 C++20 单元测试（`bir_unit_tests`）**：在 x86_64 与 ARM64 CI 上并行构建执行，覆盖 IPA/CgBI/Plist、Mach-O/Chained Fixups/Wine 中继桩、Darwin 系统调用与 `libSystem` ABI、`libobjc`（Associated Objects/Swizzling/ARC Weak）、Swift Concurrency、Foundation（`%@`/KVC/KVO/Regex/Plist/HTTPS+Chunked）、`libsqlite3`、CoreGraphics/CoreText/CoreImage、UIKit/CoreAnimation、Metal/OpenGL ES、AVPlayer/CoreAudio、AES-128/HMAC-SHA256/`libz` 以及 `libc++abi`/`libiconv`/`libxml2`。
- **3 项原生 ARM64 Docker 非特权（`nobody`）真实 Mach-O 端到端测试（`tests/run-arm64-docker.sh`）**：
  1. **Console `NSLog` 执行测试**（`tests/gen_macho_test.py`）：生成真实 64-bit ARM64 Mach-O，经 `bir` 加载并调用 `_objc_msgSend` + `NSString` + `NSLog` 验证控制台输出。
  2. **2-Frame 交互式 `UIButton` 触摸 + `CgBI` 渲染闭环**（`tools/build-demo-ipa.py` + `tests/test_uikit_host_loopback.cc`）：打包真实 `BerryUIKitDemo.ipa`，经 `bir info` 校验并由 `bir_uikit_e2e` 解码 Apple `CgBI` PNG、光栅化第 1 帧、注入合成触摸触发 `UIButton` 回调并校验第 2 帧宿主像素变化。
  3. **Modern Xcode 15/16 Mach-O 全特性测试**（`tests/gen_xcode_objc_macho.py`）：完整覆盖 `LC_DYLD_CHAINED_FIXUPS`、`__mod_init_func` 静态构造器、`__objc_classlist` small relative `method_t`、`__cfstring` 常量字面量与 `_objc_msgSendSuper2` 父类派发。

## 4. v0.6.0 里程碑与子系统覆盖矩阵（M0–M18）

| 里程碑 | 子系统 | 目录 / 关键模块 | v0.6.0 洁净室能力覆盖 |
|---|---|---|---|
| **M0** | 工程基建与 CLI | `CMakeLists.txt`, `core/cli/main.cc` | 纯 C++20 + ARM64 ASM 静态库 `libbir_core.a`、宿主与 ARM64 Docker 端到端测试、4 KB / 16 KB 页对齐链接 |
| **M1** | IPA 解包与资源解码 | `core/ipa/` (`zip_reader.cc`, `deflate_min.cc`, `plist.cc`, `cgbi.cc`, `macho_inspect.cc`) | 安全 `ZipReader`（防路径穿越/越界）、纯 C++20 RFC 1951 裸 Deflate `Inflate`、`bplist00` + XML `Info.plist`、Apple `CgBI` PNG（`BGRA → RGBA` + 去预乘）、ARM64/ARM64e Mach-O 与 FairPlay `cryptid` 校验 |
| **M2** | 多空间沙箱容器 | `core/ipa/` (`ipa_installer.cc`, `ipa_bundle.cc`) | `SpaceStore` 多空间安装器，自动隔离 `Bundle/Application` 与 `Data/Application/<UUID>`，支持列举、清数据与卸载 |
| **M3** | Modern Xcode Mach-O 加载 | `core/loader/` (`macho_loader.cc`, `chained_fixups.cc`) | 64-bit Mach-O / Fat Universal 动态页映射、`LC_DYLD_CHAINED_FIXUPS`（arm64 + arm64e PAC 剥离、rebase/bind）、`LC_DYLD_INFO_ONLY` 绑定、`__got`/`__la_symbol_ptr` 重定位 |
| **M4** | 动态库、初始化与缓存索引 | `core/loader/` (`dylib_loader.cc`, `dyld_resolver.cc`, `dyld_cache.cc`) | 递归 `@rpath` / `@executable_path` / `@loader_path` 内嵌 dylib 加载、`__mod_init_func` 构造器、dyld 符号总路由、可选 `dyld_shared_cache` 索引器 |
| **M5** | Darwin XNU 内核与 GCD | `core/kernel/` (`darwin_syscalls.cc`, `darwin_bsd.cc`, `mach_ipc.cc`, `dispatch.cc`) | ARM64 `svc #0x80` 系统调用分发、沙箱路径重映射、`O_*`/`MAP_*`/`errno` ABI 翻译、`sysctlbyname`、Mach IPC、支持 Apple Blocks 的 GCD |
| **M6** | Objective-C 2.0 与 Blocks ABI | `core/objc/` (`objc_msg_arm64.S`, `objc_runtime.cc`, `objc_sections.cc`, `blocks.cc`) | ARM64 汇编 `_objc_msgSend` / `_objc_msgSendSuper2`（完整保留 `x0..x7`/`d0..d7` 尾跳 `br x16`）、`__objc_*` 段加载（含 small relative `method_t` 与 `__cfstring`）、Class/SEL/ARC、Apple Blocks ABI |
| **M7** | Swift 5/6 ARM64 运行时 | `core/swift/swift_runtime.cc` | `libswiftCore` ABI 洁净室垫片：`swift_allocObject`/`deallocObject`、强/弱引用 ARC、`swift_once`、独占访问检查、Swift `Error` 与 ObjC 互操作 |
| **M8** | CoreFoundation & Foundation | `core/frameworks/` (`corefoundation.cc`, `foundation.cc`, `foundation_ext.cc`, `network_runloop.cc`) | Toll-free `CFString`/`CFArray`/`CFDictionary`/`CFData`/`CFNumber`；`NSJSONSerialization`、沙箱 `NSFileManager`、持久化 `NSUserDefaults`、`NSRunLoop`/`NSTimer`、POSIX HTTP/1.1 `NSURLSession`（含 Block 回调） |
| **M9** | CoreGraphics / QuartzCore & UIKit | `core/frameworks/` (`coregraphics.cc`, `uikit.cc`, `uikit_controls.cc`) | `CGContext` 2D 光栅化器（`SrcOver`、圆角裁剪）、`CALayer`/`CADisplayLink`/`CABasicAnimation`；`UIWindow`/`UIViewController`/`UINavigationController`/`UILabel`/`UIButton`/`UIImageView`/`UITextField`/`UISwitch`/`UIActivityIndicatorView`/`UIAlertController` |
| **M10** | Metal → Vulkan 与 CoreAudio → AAudio | `core/frameworks/` (`metal_vk.cc`, `coreaudio.cc`) | 运行时 `dlopen("libvulkan.so")` 硬件 GPU 探测（Adreno/Mali/Lavapipe + 软渲染回落）、`MTLBuffer`/`MTLTexture`；`CoreAudio`/`AudioUnit`（48 kHz 立体声 RenderCallback）桥接 Android `AAudio` |
| **M11** | Security、CommonCrypto 与系统服务 | `core/frameworks/` (`security_crypto.cc`, `platform_services.cc`) | 容器持久化 Keychain + 纯 C++20 `CC_SHA256`/`CC_MD5`；`UIDevice`/`NSLocale`/`CoreLocation`/`UserNotifications`/`AVAudioSession` |
| **M12** | Material 3 Expressive Android 壳 | `android/` (`MainActivity.kt`, `AppSessionActivity.kt`, `BerryMaterialTheme.kt`, `bir_android_jni.cc`) | Jetpack Compose **Material Design 3 Expressive + Monet 动态取色**、Edge-to-Edge、`LargeTopAppBar`、多空间 `FilterChip`、4 列应用网格、`ModalBottomSheet`、`ExtendedFloatingActionButton`、全屏 `SurfaceView`/`ASurfaceControl`/`AAudio` JNI 透传 |
| **M13** | SQLite3、ARM64 `svc` 陷阱、Vulkan `VkRenderPass` 与 KVC/KVO | `core/frameworks/` (`sqlite3_shim.cc`, `metal_vk.cc`, `foundation_kvc.cc`), `core/kernel/darwin_signal_trap.cc` | **`libsqlite3` 混合引擎**（优先 `dlopen` 宿主 `libsqlite3.so` + 洁净室回落）、**Darwin ARM64 `svc #0x80` Carry-flag 信号陷阱**、Metal 真实 **Vulkan `VkRenderPass`**、Foundation **`%@` 格式化 + KVC/KVO** |
| **M14** | HTTPS/TLS、`UITableView`、CoreText/FreeType、Swift Concurrency 与 Plist | `core/frameworks/` (`network_runloop.cc`, `uikit_table.cc`, `coretext_ttf.cc`), `core/swift/swift_stdlib_ext.cc` | **HTTPS/TLS + Chunked HTTP** `NSMutableURLRequest`、完整 **`UITableView`**（`DataSource`/`Delegate`/cell 复用）、**CoreText / FreeType** 矢量字体渲染、**Swift Concurrency** ABI 扩展、**`NSPropertyListSerialization`** |
| **M15** | `libdyld`、Wine 中继桩、60Hz CoreAnimation、Metal Pipeline 与 `libSystem` ABI | `core/loader/` (`macho_stubs_arm64.cc`, `dyld_resolver.cc`), `core/frameworks/` (`quartzcore_anim.cc`, `metal_vk.cc`), `core/kernel/darwin_libc_ext.cc` | **`libdyld` + Wine 风格中继桩**（`BIR_STUB_MISSING` 动态生成 ARM64 诊断跳板）、**60Hz CoreAnimation 补间引擎** + `UIView` tag/层级树、Metal **`MTLLibrary`/`MTLRenderPipelineState`**、Darwin **`libSystem` ABI**（`___error`、`___*_chk`、`os_unfair_lock`） |
| **M16** | Xcode 15/16 E2E、`UIScrollView`/手势、AES-128/HMAC/`libz`、正则与诊断面板 | `tests/gen_xcode_objc_macho.py`, `core/frameworks/` (`uikit_gestures.cc`, `compression_crypto.cc`), `android/.../DiagnosticsSheet.kt` | **Modern Xcode 15/16 ARM64 Mach-O E2E**、`UIScrollView` + **`UIGestureRecognizer`**、纯 C++20 **FIPS-197 AES-128 / HMAC-SHA256 / `libz`**、**`NSRegularExpression`**、Material 3 Expressive **`RuntimeDiagnosticsSheet`** |
| **M17** | `libobjc` 高级特性、CG 路径/渐变、CoreImage/AVPlayer/WKWebView 与 Wine-like `bir` CLI | `core/objc/objc_runtime_ext.cc`, `core/frameworks/` (`coregraphics_paths.cc`, `media_coreimage.cc`), `core/cli/main.cc` | **`libobjc` Associated Objects / Method Swizzling / ARC Weak Table**、CoreGraphics **Paths / Gradients / `CGAffineTransform`**、**CoreImage 滤镜** + **`AVPlayer`/CoreMedia** + **`WKWebView`**、完整 Wine 风格 **`bir` CLI**（`info` / `install` / `run <path.ipa>`） |
| **M18** | OpenGL ES/`EAGLContext` 与 `libc++abi`/`libiconv`/`libxml2` 系统库 | `core/frameworks/`, `core/kernel/` | **OpenGL ES / `EAGLContext`** 图形上下文与缓冲桥接、**`libc++abi` / `libiconv` / `libxml2`** 运行时与解析垫片，补齐商业与跨平台引擎 `.ipa` 的底层系统库依赖 |

## 5. 关键技术设计要点

### 5.1 包解析、多空间容器与 Wine 风格 `bir` CLI（`core/ipa/`, `core/cli/`）
- **零外部解压依赖**：`zip_reader.cc` + `deflate_min.cc` 纯 C++20 实现 ZIP 解析与 RFC 1951 Inflate，严格校验 Zip-Slip 与解压上限；`plist.cc` 与 `cgbi.cc` 还原二进制 `bplist00`/XML `Info.plist` 及 Apple `CgBI` PNG。
- **SpaceStore 与 `bir` CLI**：每个虚拟空间独立维护 `Bundle/Application` 与 `Data/Application/<UUID>`；原生 `bir` CLI 直接支持 `bir info <app.ipa>`、`bir install <app.ipa>`、`bir run <app.ipa>`（自动装入临时/指定空间并启动）及直接运行裸 Mach-O。

### 5.2 Modern Xcode Mach-O 加载链、`libdyld` 与 Wine 中继桩（`core/loader/`）
- **Modern Xcode 15/16 兼容**：解析 `LC_DYLD_CHAINED_FIXUPS`（含 `arm64e` PAC 剥离）、旧式 `LC_DYLD_INFO_ONLY`、递归 `@rpath` dylib 与 `__mod_init_func` 静态构造器，支持 `__objc_classlist` small relative `method_t` 与 `__cfstring`。
- **Wine 风格中继桩（`BIR_STUB_MISSING`）**：当商业二进制导入尚未实现的符号时，开启 `BIR_STUB_MISSING=1`（或在 Android `RuntimeDiagnosticsSheet` 中切换）可动态分发 ARM64 中继桩记录调用轨迹而不直接崩溃，便于增量补齐符号。

### 5.3 Darwin 内核陷阱、`libSystem` ABI 与基础系统库（`core/kernel/`, `core/frameworks/`）
- **ARM64 `svc #0x80` Carry-flag 陷阱**：`darwin_signal_trap.cc` 与 `darwin_syscalls.cc` 捕获并翻译 Darwin `svc #0x80`（正 `x16` BSD / 负 `x16` Mach Trap），按 Darwin ABI 规范在错误返回时置位 ARM64 PSTATE Carry 标志并在 `x0` 返回正向 Darwin `errno`。
- **`libSystem` 与 C++/数据系统库**：`darwin_libc_ext.cc` 提供 `___error`、Fortify `___*_chk` 系列与 32-bit 原子 `os_unfair_lock`；`sqlite3_shim.cc` 以混合模式桥接 `libsqlite3`；M18 进一步补齐 `libc++abi`、`libiconv` 与 `libxml2` 垫片，结合 `compression_crypto.cc`（FIPS-197 AES-128 / HMAC-SHA256 / `libz`）覆盖常见原生依赖。

### 5.4 语言运行时（`core/objc/`, `core/swift/`）
- **零破坏 ARM64 消息派发与动态元编程**：`objc_msg_arm64.S` 在 `_objc_msgSend` / `_objc_msgSendSuper2` 路径中完整保留 `x0..x7` 与 `d0..d7` 并通过 `br x16` 尾跳；`objc_runtime_ext.cc` 补齐 Associated Objects（`objc_setAssociatedObject`/`getAssociatedObject`）、Method Swizzling（`method_exchangeImplementations`）与 ARC Weak Table（对象释放自动清零弱引用）。
- **Blocks 与 Swift 5/6 Concurrency**：`blocks.cc` 实现完整 Apple Block 内存布局；`swift_runtime.cc` 与 `swift_stdlib_ext.cc` 提供 `SwiftHeapObject` ARC、Swift Concurrency ABI 扩展及 ObjC 互操作。

### 5.5 渲染、多媒体、网络与 Android 极薄壳（`core/frameworks/`, `android/`）
- **Foundation 与网络**：支持 `%@` 格式化、KVC/KVO、`NSRegularExpression`、`NSPropertyListSerialization`、持久化 `NSUserDefaults`/Keychain，以及基于 POSIX Socket 的 **HTTPS/TLS + Chunked HTTP** `NSURLSession` / `NSMutableURLRequest`。
- **图形、排版与 UIKit 交互**：`CoreGraphics` 补齐 Paths / Gradients / `CGAffineTransform`，`CoreText` 集成 FreeType 排版，`CoreImage` 提供图像滤镜；`UIKit` 覆盖 `UITableView`、`UIScrollView` + `UIGestureRecognizer`、`WKWebView` 与 **60Hz CoreAnimation 补间引擎**。
- **GPU 与音视频桥接**：Metal 经运行时 `libvulkan.so` 驱动真实 Vulkan `VkRenderPass` / `MTLLibrary` / `MTLRenderPipelineState`（无 ICD 自动软渲染回落），并新增 **OpenGL ES / `EAGLContext`** 支持；音频由 `CoreAudio` 经 `AAudio` 输出，媒体层支持 **`AVPlayer` / CoreMedia**。
- **Material 3 Expressive 宿主壳**：提供多空间应用网格、键盘输入面板及 **`RuntimeDiagnosticsSheet`**（展示核心版本、探测到的 Vulkan GPU、`BIR_STUB_MISSING` 开关与 `dyld_shared_cache` 底座导入）。界面规范见 [docs/ui-design.md](ui-design.md)，编译指南见 [docs/building.md](building.md)。
