# Berry IPA Runtime（iOS Wine）v1.0.0 GA 分层架构与子系统覆盖矩阵

> 完整发布摘要见 [docs/v1.0.0-release-notes.md](v1.0.0-release-notes.md)，Material 3 界面规范见 [docs/ui-design.md](ui-design.md)，预编译 APK 与示例 `.ipa` 见 [GitHub Releases](https://github.com/miuiadmin/berry-ipa-runtime/releases)。

## 1. 核心原则

- **核心引擎（`core/`）100% 纯原生 C++20 + ARM64 汇编**：零 Java/JVM 依赖、`-fno-exceptions -fno-rtti`，在 `-Wall -Wextra -Werror` 下跨 x86_64、ARM64 Linux 与 Android NDK 28.2 `aarch64` 全量构建通过；直接对齐 iOS C / Objective-C / Swift / `libc++` ABI，全面兼容 Android 4 KB / 16 KB 内存页（`-Wl,-z,max-page-size=16384`），并提供类 Wine 的独立原生 CLI（`bir info|install|run <path.ipa|path.macho>`）。
- **Android 极薄壳（`android/`）仅负责壳层交互、诊断与原生表面透传**：采用 **Material Design 3 Expressive + Monet 动态取色** 与 **`RuntimeDiagnosticsSheet`** 运行时诊断面板（详见 [docs/ui-design.md](ui-design.md)），经 CMake `externalNativeBuild` 直接静态链接 `libbir_core.a`，透传 `ASurfaceControl` / `AHardwareBuffer` / `AAudio` / Android `SensorBridge`，Kotlin 层零 `.ipa`/Plist/Mach-O 解析逻辑。
- **零 Apple 固件洁净室**：默认内置全栈洁净室垫片（零 Apple 固件、IPSW 或专有资产即可开箱运行），支持 `BIR_STUB_MISSING` Wine 风格缺失符号中继桩诊断；不依赖、不导入任何 iOS 固件（与 Wine 不导入 Windows 固件同理）。

## 2. 六层运行栈总览

```text
+-----------------------------------------------------------------------------+
|  Layer 6 · Android 极薄壳 (android/) & Wine-like CLI (core/cli/)            |
|  Material 3 Expressive + Monet · RuntimeDiagnosticsSheet · bir info/install/run |
|  ASurfaceControl · AHardwareBuffer · AAudio · Android SensorBridge          |
+----------------------------------- JNI -------------------------------------+
|  Layer 5 · iOS 框架与系统库洁净室 (core/frameworks/)                        |
|  CoreFoundation · Foundation(%@/KVC/KVO/Regex/Archiver/HTTPS+TLS/Chunked)   |
|  CoreData(SQLite ORM/NSPredicate) · CoreGraphics(Paths/Gradients/Transform) |
|  CoreText/FreeType · CoreImage · UIKit(AutoLayout/UIStackView/Table/        |
|  Collection/TabBar/Scroll/Gestures/WKWebView) · 60Hz CoreAnimation          |
|  Metal->Vulkan 1.3 SPIR-V(VkDevice/VkPipeline/VkRenderPass) · OpenGL ES     |
|  AVPlayer/CoreMedia · CoreAudio->AAudio · CoreMotion/Haptics/GameController |
|  Commercial Kits(LocalAuth/StoreKit/ATT/Photos/MapKit) · SQLite3/AES/libz   |
+-----------------------------------------------------------------------------+
|  Layer 4 · 语言运行时与基础 C++/XML/编码库 (core/objc/, core/swift/)        |
|  ARM64 ASM _objc_msgSend/_objc_msgSendSuper2 · Associated/Swizzle/ARC Weak  |
|  Blocks ABI · Swift 5/6 + Concurrency + String/Collections Bridge           |
|  libc++abi · libiconv · libxml2                                             |
+-----------------------------------------------------------------------------+
|  Layer 3 · Darwin XNU 内核与 libSystem ABI (core/kernel/)                   |
|  ARM64 svc #0x80 Carry-flag 陷阱 · ___error/___*_chk/os_unfair_lock         |
|  沙箱路径/O_*/MAP_*/errno 映射 · Mach IPC · GCD (Blocks)                    |
+-----------------------------------------------------------------------------+
|  Layer 2 · Modern Xcode Mach-O / dyld 加载器 (core/loader/)                 |
|  Mach-O 64/Fat · LC_DYLD_CHAINED_FIXUPS(PAC) · __mod_init_func · @rpath     |
|  Multi-Dylib 递归绑定 · libdyld · Wine Relay Stubs · dyld_shared_cache 索引 |
+-----------------------------------------------------------------------------+
|  Layer 1 · 纯 C++20 包解析与容器层 (core/ipa/)                              |
|  Safe ZipReader · RFC 1951 Inflate · bplist00/XML · CgBI · SpaceStore       |
+-----------------------------------------------------------------------------+
```

## 3. v0.1.1-beta.5 CI 验证基线（105/105 项 C++20 单元测试 + 7 项原生 ARM64 CI 门禁）

- **105/105 项 C++20 单元测试（`bir_unit_tests`, v0.1.1-beta.5）**：在 `-Wall -Wextra -Werror` 下跨 **x86_64 Linux**、**ARM64 Linux** 与 **Android NDK 28.2 `aarch64`** 全量编译通过，覆盖 IPA/CgBI/Plist、Mach-O/Chained Fixups/多动态库 `@rpath`/Wine 中继桩、Darwin 系统调用与 `libSystem` ABI、`libobjc`（Associated Objects/Swizzling/ARC Weak）、Swift 5/6（Concurrency + mangled `String`/集合桥接 + **SwiftUI→UIKit 桥接、Swift 标准库 mangled 操作与 Metadata/Witness、Swift Foundation 覆盖层 + Combine 引擎、Dispatch/`os` 覆盖层**）、Foundation/CoreData/Archiver/Reachability、`libsqlite3`、CoreGraphics/CoreText/CoreImage、UIKit（Auto Layout/`UIStackView`/`UITableView`/`UICollectionView`/`UITabBarController`/手势）、Metal → Vulkan 1.3 SPIR-V / OpenGL ES、AVPlayer/CoreAudio、CoreMotion/Haptics、Commercial Kits、AES-128/HMAC-SHA256/`libz` 以及 `libc++abi`/`libiconv`/`libxml2`，以及 M28 原生诊断日志/崩溃捕获子系统（`core/diag/diag.cc` + `bir_diag_*` C API，日志尾部/会话结束/崩溃报告均纳入 #102 单测）与 M29 现代/经典 dyld 装载补齐（`LC_DYLD_INFO_ONLY` rebase/bind/weak/lazy + export trie 符号注册 + `__PAGEZERO` 段索引对齐、Swift 6 相对符号 mangled metadata 与类元数据泛型槽/字段偏移向量、`Array._allocateUninitialized`/`Dictionary(dictionaryLiteral:)`、Foundation/Combine 结构化 metadata Swift ABI VWT 对齐、ObjC category 目标类指针解析、宿主 libc 白名单回退、最小范围模块映射与崩溃保守栈回溯，纳入 #104/#105 单测）。
- **全部 6 项原生 ARM64 Docker 非特权（`nobody`）CI 门禁（`tests/run-arm64-docker.sh`）**：
  1. **门禁 #1 — Console Mach-O**（`tests/gen_macho_test.py`）：加载真实 64-bit ARM64 Mach-O，经 `bir` 验证 `_objc_msgSend` + `NSString` + `NSLog` 控制台输出。
  2. **门禁 #2 — 2-Frame 交互式 `UIButton` 触摸 + `CgBI`**（`tools/build-demo-ipa.py` + `tests/test_uikit_host_loopback.cc`）：打包真实 `BerryUIKitDemo.ipa`，解码 Apple `CgBI` PNG、光栅化第 1 帧、注入合成触摸触发 `UIButton` 回调并校验第 2 帧宿主像素变化。
  3. **门禁 #3 — Modern Xcode ChainedFixups + ObjC + Super2**（`tests/gen_xcode_objc_macho.py`）：完整实测 `LC_DYLD_CHAINED_FIXUPS`、`__mod_init_func`、`__objc_classlist` small relative `method_t`、`__cfstring` 与 `_objc_msgSendSuper2`。
  4. **门禁 #4 — 真实 Swift 5/6 Mach-O**（`tests/gen_swift_macho.py`）：执行真实 ARM64 Swift 5/6 PIE Mach-O，验证 `LC_DYLD_CHAINED_FIXUPS`、`swift_once`、ARC 与 Swift `String` → `NSString` → `NSLog` 桥接。
  5. **门禁 #5 — 多动态库 `@rpath` Mach-O**（`tests/gen_dylib_e2e.py`）：加载真实 ARM64 客户端与嵌入 `@rpath` 动态库，验证跨镜像 `LC_DYLD_CHAINED_FIXUPS` 符号解析与调用链。
  6. **门禁 #6 — 真实 Metal → Vulkan 1.3 SPIR-V Lavapipe GPU 管线**：在 Mesa Lavapipe Vulkan 1.3 ICD 上端到端驱动 Metal 命令编码、内嵌 SPIR-V `VkShaderModule` / `VkPipeline`、离屏 `VkRenderPass` 与 Staging Buffer 像素回读校验。

## 4. v1.0.0 GA 里程碑与子系统覆盖矩阵（M0–M21+）

| 里程碑 | 子系统 | 目录 / 关键模块 | v1.0.0 GA 洁净室能力覆盖 |
|---|---|---|---|
| **M0** | 工程基建与 CLI | `CMakeLists.txt`, `core/cli/main.cc` | 纯 C++20 + ARM64 ASM 静态库 `libbir_core.a`、`-Wall -Wextra -Werror` 三端构建、4 KB / 16 KB 页对齐 |
| **M1** | IPA 解包与资源解码 | `core/ipa/` (`zip_reader.cc`, `deflate_min.cc`, `plist.cc`, `cgbi.cc`, `macho_inspect.cc`) | 安全 `ZipReader`、纯 C++20 RFC 1951 `Inflate`、`bplist00` + XML `Info.plist`、Apple `CgBI` PNG、ARM64/ARM64e Mach-O 与 FairPlay `cryptid` 校验 |
| **M2** | 多空间沙箱容器 | `core/ipa/` (`ipa_installer.cc`, `ipa_bundle.cc`) | `SpaceStore` 多空间安装器，自动隔离 `Bundle/Application` 与 `Data/Application/<UUID>` |
| **M3** | Modern Xcode Mach-O 加载 | `core/loader/` (`macho_loader.cc`, `chained_fixups.cc`) | 64-bit Mach-O / Fat Universal 动态页映射、`LC_DYLD_CHAINED_FIXUPS`（arm64 + arm64e PAC 剥离）、`LC_DYLD_INFO_ONLY`、`__got`/`__la_symbol_ptr` 重定位 |
| **M4** | 动态库、初始化与缓存索引 | `core/loader/` (`dylib_loader.cc`, `dyld_resolver.cc`, `dyld_cache.cc`) | 递归 `@rpath` / `@executable_path` / `@loader_path` 内嵌 dylib 加载、`__mod_init_func`、dyld 符号总路由、可选 `dyld_shared_cache` 索引器 |
| **M5** | Darwin XNU 内核与 GCD | `core/kernel/` (`darwin_syscalls.cc`, `darwin_bsd.cc`, `mach_ipc.cc`, `dispatch.cc`) | ARM64 `svc #0x80` 系统调用分发、沙箱路径重映射、`O_*`/`MAP_*`/`errno` ABI 翻译、`sysctlbyname`、Mach IPC、支持 Apple Blocks 的 GCD |
| **M6** | Objective-C 2.0 与 Blocks ABI | `core/objc/` (`objc_msg_arm64.S`, `objc_runtime.cc`, `objc_sections.cc`, `blocks.cc`) | ARM64 汇编 `_objc_msgSend` / `_objc_msgSendSuper2`（保留 `x0..x7`/`d0..d7` 尾跳 `br x16`）、`__objc_*` small relative `method_t` / `__cfstring`、Class/SEL/ARC、Apple Blocks ABI |
| **M7** | Swift 5/6 ARM64 运行时 | `core/swift/swift_runtime.cc` | `libswiftCore` ABI 洁净室垫片：`swift_allocObject`/`deallocObject`、强/弱引用 ARC、`swift_once`、独占访问检查、Swift `Error` 与 ObjC 互操作 |
| **M8** | CoreFoundation & Foundation | `core/frameworks/` (`corefoundation.cc`, `foundation.cc`, `foundation_ext.cc`, `network_runloop.cc`) | Toll-free CoreFoundation；`NSJSONSerialization`、沙箱 `NSFileManager`、持久化 `NSUserDefaults`、`NSRunLoop`/`NSTimer`、POSIX HTTP/1.1 `NSURLSession` |
| **M9** | CoreGraphics / QuartzCore & UIKit | `core/frameworks/` (`coregraphics.cc`, `uikit.cc`, `uikit_controls.cc`) | `CGContext` 2D 光栅化器、`CALayer`/`CADisplayLink`/`CABasicAnimation`；`UIWindow`/`UIViewController`/`UINavigationController` 与核心控件 |
| **M10** | Metal → Vulkan 与 CoreAudio → AAudio | `core/frameworks/` (`metal_vk.cc`, `coreaudio.cc`) | 运行时 `dlopen("libvulkan.so")` 硬件 GPU 探测、`MTLBuffer`/`MTLTexture`；`CoreAudio`/`AudioUnit` 桥接 Android `AAudio` |
| **M11** | Security、CommonCrypto 与系统服务 | `core/frameworks/` (`security_crypto.cc`, `platform_services.cc`) | 容器持久化 Keychain + 纯 C++20 `CC_SHA256`/`CC_MD5`；`UIDevice`/`NSLocale`/`CoreLocation`/`UserNotifications`/`AVAudioSession` |
| **M12** | Material 3 Expressive Android 壳 | `android/` (`MainActivity.kt`, `AppSessionActivity.kt`, `BerryMaterialTheme.kt`, `bir_android_jni.cc`) | Jetpack Compose **Material Design 3 Expressive + Monet 动态取色**、Edge-to-Edge、多空间 `FilterChip`、4 列网格、`ASurfaceControl`/`AHardwareBuffer`/`AAudio` JNI 透传 |
| **M13** | SQLite3、ARM64 `svc` 陷阱、Vulkan `VkRenderPass` 与 KVC/KVO | `core/frameworks/` (`sqlite3_shim.cc`, `metal_vk.cc`, `foundation_kvc.cc`), `core/kernel/darwin_signal_trap.cc` | `libsqlite3` 混合引擎、Darwin ARM64 `svc #0x80` Carry-flag 信号陷阱、Metal Vulkan `VkRenderPass`、Foundation `%@` + KVC/KVO |
| **M14** | HTTPS/TLS、`UITableView`、CoreText/FreeType、Swift Concurrency 与 Plist | `core/frameworks/` (`network_runloop.cc`, `uikit_table.cc`, `coretext_ttf.cc`), `core/swift/swift_stdlib_ext.cc` | HTTPS/TLS + Chunked HTTP、`UITableView`（DataSource/Delegate/复用）、CoreText/FreeType、Swift Concurrency ABI、`NSPropertyListSerialization` |
| **M15** | `libdyld`、Wine 中继桩、60Hz CoreAnimation、Metal Pipeline 与 `libSystem` ABI | `core/loader/` (`macho_stubs_arm64.cc`, `dyld_resolver.cc`), `core/frameworks/` (`quartzcore_anim.cc`, `metal_vk.cc`), `core/kernel/darwin_libc_ext.cc` | `libdyld` + `BIR_STUB_MISSING` 中继桩、60Hz CoreAnimation 补间、`MTLLibrary`/`MTLRenderPipelineState`、Darwin `libSystem` ABI（`___error`/`___*_chk`/`os_unfair_lock`） |
| **M16** | Xcode 15/16 E2E、`UIScrollView`/手势、AES-128/HMAC/`libz`、正则与诊断面板 | `tests/gen_xcode_objc_macho.py`, `core/frameworks/` (`uikit_gestures.cc`, `compression_crypto.cc`), `android/.../DiagnosticsSheet.kt` | Modern Xcode ARM64 Mach-O E2E、`UIScrollView` + `UIGestureRecognizer`、FIPS-197 AES-128 / HMAC-SHA256 / `libz`、`NSRegularExpression`、`RuntimeDiagnosticsSheet` |
| **M17** | `libobjc` 高级特性、CG 路径/渐变、CoreImage/AVPlayer/WKWebView 与 `bir` CLI | `core/objc/objc_runtime_ext.cc`, `core/frameworks/` (`coregraphics_paths.cc`, `media_coreimage.cc`), `core/cli/main.cc` | `libobjc` Associated Objects / Swizzling / ARC Weak Table、CG Paths/Gradients/`CGAffineTransform`、CoreImage/`AVPlayer`/`WKWebView`、完整 Wine 风格 `bir` CLI |
| **M18** | OpenGL ES/`EAGLContext` 与 `libc++abi`/`libiconv`/`libxml2` | `core/frameworks/` (`opengles_eagl.cc`, `cf_ext_transforms.cc`), `core/kernel/darwin_cxx_xml_iconv.cc` | OpenGL ES 2.0/3.0 + `EAGLContext`、CF 扩展变换、`libc++abi`/`libiconv`/`libxml2` 系统库垫片 |
| **M19** | 传感器/触感/手柄、Swift 桥接与系统配置 | `core/frameworks/` (`sensors_haptics.cc`, `system_config_pasteboard.cc`), `core/swift/swift_collections_bridge.cc` | `CoreMotion`/Haptics/`GameController` + Android `SensorBridge`、Swift 5/6 mangled `String`/集合 ↔ `NSString` 桥接、Reachability/`UIPasteboard`/`NSProcessInfo`/`NSOperationQueue` |
| **M20** | Swift 5/6 门禁、CoreData ORM、容器控制器与归档 | `tests/gen_swift_macho.py`, `core/frameworks/` (`coredata.cc`, `uikit_containers.cc`, `foundation_archiver.cc`) | 真实 ARM64 Swift 5/6 Mach-O 门禁 #4、**CoreData SQLite ORM + `NSPredicate`**、`UITabBarController`/`UICollectionView`、`NSKeyedArchiver`/Base64/`NSURLComponents` |
| **M21+** | 商业 Kit、Auto Layout、多动态库与 Metal Vulkan 1.3 SPIR-V（v1.0.0 GA） | `core/frameworks/` (`commercial_kits.cc`, `uikit_autolayout.cc`, `metal_vk.cc`), `tests/gen_dylib_e2e.py` | `LocalAuthentication`/`StoreKit`/`ATT`/`Photos`/`MapKit`、真实 **Auto Layout + `UIStackView`**、Multi-Dylib `@rpath` 门禁 #5、**Live Metal → Vulkan 1.3 SPIR-V Lavapipe GPU 门禁 #6** |
| **M26** | Swift 生态扩展（v1.4.0） | `core/swift/` (`swiftui_bridge.cc`, `swift_stdlib_mangled.cc`, `swift_foundation_combine.cc`, `swift_concurrency_dispatch.cc`) | **SwiftUI→UIKit 桥接**（`UIHostingController`/`_UIHostingView`、Text/Color/Image/Stack 与修饰符）、**Swift 标准库 mangled 操作**（String/Array/Dictionary/Set/数值描述，22 个具体实现 + N/Ma/WV/WP 结构记录）、**Swift Foundation 覆盖层 + Combine 发布/订阅引擎**（URL/Data/JSON/UUID/Date/JSONEncoder/Decoder）、**Concurrency/Dispatch/`os` 覆盖层** 与 96/96 `-Werror` 单元测试 |

## 5. 关键技术设计要点

### 5.1 包解析、多空间容器与 Wine 风格 `bir` CLI（`core/ipa/`, `core/cli/`）
- **零外部解压依赖**：`zip_reader.cc` + `deflate_min.cc` 纯 C++20 实现 ZIP 解析与 RFC 1951 Inflate，严格校验 Zip-Slip 与解压上限；`plist.cc` 与 `cgbi.cc` 还原二进制 `bplist00`/XML `Info.plist` 及 Apple `CgBI` PNG。
- **SpaceStore 与 `bir` CLI**：每个虚拟空间独立维护 `Bundle/Application` 与 `Data/Application/<UUID>`；原生 `bir` CLI 直接支持 `bir info <app.ipa>`、`bir install <app.ipa>`、`bir run <app.ipa>` 及直接运行裸 Mach-O。

### 5.2 Modern Xcode Mach-O、多动态库 `@rpath` 与 Wine 中继桩（`core/loader/`）
- **Modern Xcode 15/16 与 Multi-Dylib 兼容**：解析 `LC_DYLD_CHAINED_FIXUPS`（含 `arm64e` PAC 剥离）、旧式 `LC_DYLD_INFO_ONLY`、递归 `@rpath` 多动态库加载与 `__mod_init_func` 静态构造器，支持 `__objc_classlist` small relative `method_t` 与 `__cfstring`。
- **Wine 风格中继桩与混合缓存**：`BIR_STUB_MISSING=1` 动态生成 ARM64 诊断中继桩避免因未实现符号直接崩溃；同时支持挂载可选用户自备 `dyld_shared_cache` 索引器。

### 5.3 Darwin 内核陷阱、`libSystem` ABI 与基础系统库（`core/kernel/`, `core/frameworks/`）
- **ARM64 `svc #0x80` Carry-flag 陷阱**：`darwin_signal_trap.cc` 与 `darwin_syscalls.cc` 捕获并翻译 Darwin `svc #0x80`（正 `x16` BSD / 负 `x16` Mach Trap），按 Darwin ABI 规范置位 Carry 标志并返回正向 Darwin `errno`。
- **底层系统库闭环**：覆盖 `darwin_libc_ext.cc`（`___error`/`___*_chk`/`os_unfair_lock`）、混合 `libsqlite3`、`libc++abi`、`libiconv`、`libxml2` 及纯 C++20 FIPS-197 AES-128 / HMAC-SHA256 / `libz`。

### 5.4 语言运行时（`core/objc/`, `core/swift/`）
- **零破坏 ARM64 消息派发与动态元编程**：`objc_msg_arm64.S` 完整保留 `x0..x7` 与 `d0..d7` 并尾跳 `br x16`；`objc_runtime_ext.cc` 补齐 Associated Objects、Method Swizzling 与 ARC Weak Table。
- **Blocks 与 Swift 5/6 全桥接**：`blocks.cc` 实现完整 Apple Block 布局；`swift_runtime.cc`、`swift_stdlib_ext.cc`、`swift_collections_bridge.cc` 与 v1.4.0 新增的 `swiftui_bridge.cc` / `swift_stdlib_mangled.cc` / `swift_foundation_combine.cc` / `swift_concurrency_dispatch.cc` 提供 ARC、Concurrency/Dispatch/`os` 覆盖层、SwiftUI→UIKit 桥接、mangled Swift `String`/集合与 Metadata/Witness 记录、Combine 发布订阅引擎及 Swift Foundation ↔ `NSString`/Foundation 互操作。

### 5.5 渲染、数据、商业框架与 Android 极薄壳（`core/frameworks/`, `android/`）
- **Foundation、CoreData 与商业框架**：支持 `%@`、KVC/KVO、正则、Plist、`NSKeyedArchiver`、HTTPS/TLS + Chunked `NSURLSession`、`CoreData` SQLite ORM + `NSPredicate`、Reachability/`UIPasteboard`，以及 `LocalAuthentication`/`StoreKit`/`ATT`/`Photos`/`MapKit`。
- **UIKit、排版与 Auto Layout**：`CoreGraphics`（Paths/Gradients/`CGAffineTransform`）、`CoreText`/FreeType、`CoreImage`、60Hz CoreAnimation；UIKit 完整覆盖 `Auto Layout` + `UIStackView`、`UITabBarController`、`UICollectionView`、`UITableView`、`UIScrollView`/手势与 `WKWebView`。
- **实时 GPU、传感器与音视频**：Metal 经 `libvulkan.so` 驱动真实 **Vulkan 1.3 SPIR-V** `VkDevice`/`VkShaderModule`/`VkPipeline`/离屏 `VkRenderPass` 与 Staging Buffer 回读（无 ICD 自动软渲染回落），并支持 OpenGL ES 2.0/3.0、`AVPlayer`/CoreMedia、`CoreAudio` → `AAudio` 及 `CoreMotion`/Haptics/`GameController`。
- **Material 3 Expressive 宿主壳**：详见 [docs/ui-design.md](ui-design.md)，编译步骤见 [docs/building.md](building.md)，v1.0.0 GA 完整变更见 [docs/v1.0.0-release-notes.md](v1.0.0-release-notes.md)。
