# Berry IPA Runtime（iOS Wine）v0.2.0 分层架构与子系统覆盖矩阵

## 1. 核心原则

- **核心引擎（`core/`）100% 纯原生 C++20 + ARM64 汇编**：零 Java/JVM 依赖、`-fno-exceptions -fno-rtti`，直接匹配 iOS C / Objective-C / Swift / `libc++` ABI，并全面兼容 Android 4 KB / 16 KB 内存页（`-Wl,-z,max-page-size=16384`）。
- **Android 极薄壳（`android/`）仅负责壳层交互与原生表面透传**：采用最新 **Material Design 3 Expressive + Monet 动态取色**（详见 [docs/ui-design.md](ui-design.md)），通过 CMake `externalNativeBuild` 直接静态链接 `libbir_core.a`，Kotlin 层零 `.ipa`/Plist/Mach-O 解析逻辑。
- **混合洁净室（Hybrid Clean-Room）策略**：默认内置全栈洁净室垫片（零 Apple 专有资产即可开箱运行），同时提供可选用户自备 `dyld_shared_cache` 索引器接口以扩展复杂商业 `.ipa` 兼容性。预编译 APK 与测试用 `.ipa` 见 [GitHub Releases](https://github.com/miuiadmin/berry-ipa-runtime/releases)。

## 2. 六层运行栈总览

```text
+-----------------------------------------------------------------------------+
|  Layer 6 · Android 极薄壳 (android/)                                        |
|  Material 3 Expressive + Monet · ASurfaceControl · AHardwareBuffer · AAudio |
+----------------------------------- JNI -------------------------------------+
|  Layer 5 · iOS 框架洁净室 (core/frameworks/)                                |
|  CoreFoundation · Foundation(+HTTP/1.1) · CoreGraphics/QuartzCore · UIKit   |
|  Metal->Vulkan · CoreAudio->AAudio · Security/CommonCrypto · System Services|
+-----------------------------------------------------------------------------+
|  Layer 4 · 语言运行时 (core/objc/, core/swift/)                             |
|  ARM64 ASM _objc_msgSend/_objc_msgSendSuper2 · __objc_* · Blocks · Swift 5/6|
+-----------------------------------------------------------------------------+
|  Layer 3 · Darwin XNU 内核翻译层 (core/kernel/)                             |
|  svc #0x80 分发 · 沙箱路径/O_*/MAP_*/errno 映射 · Mach IPC · GCD (Blocks)   |
+-----------------------------------------------------------------------------+
|  Layer 2 · Modern Xcode Mach-O / dyld 加载器 (core/loader/)                 |
|  Mach-O 64/Fat · LC_DYLD_CHAINED_FIXUPS(PAC) · LC_DYLD_INFO_ONLY · @rpath   |
+-----------------------------------------------------------------------------+
|  Layer 1 · 纯 C++20 包解析与容器层 (core/ipa/)                              |
|  Safe ZipReader · RFC 1951 Inflate · bplist00/XML · CgBI · SpaceStore       |
+-----------------------------------------------------------------------------+
```

## 3. v0.2.0 里程碑与子系统覆盖矩阵（M0–M12）

| 里程碑 | 子系统 | 目录 / 关键模块 | v0.2.0 洁净室能力覆盖 |
|---|---|---|---|
| **M0** | 工程基建与 CLI | `CMakeLists.txt`, `core/cli/` | 纯 C++20 + ARM64 ASM 静态库 `libbir_core.a`、独立 `bir` CLI、宿主与 ARM64 Docker 端到端测试、16 KB 页对齐链接 |
| **M1** | IPA 解包与资源解码 | `core/ipa/` (`zip_reader.cc`, `deflate_min.cc`, `plist.cc`, `cgbi.cc`, `macho_inspect.cc`) | 安全 `ZipReader`（防路径穿越/越界校验）、纯 C++20 RFC 1951 裸 Deflate `Inflate`、`bplist00` + XML `Info.plist` 解析、完整 Apple `CgBI` PNG（`BGRA → RGBA` + 去预乘）解码、ARM64/ARM64e Mach-O 与 FairPlay `cryptid` 检查 |
| **M2** | 多空间沙箱容器 | `core/ipa/ipa_installer.cc`, `ipa_bundle.cc` | `SpaceStore` 多空间安装器，自动构建隔离的 `Bundle/Application` 与 `Data/Application/<UUID>` 沙箱容器，支持列举、清数据与卸载 |
| **M3** | Modern Xcode Mach-O 加载 | `core/loader/` (`macho_loader.cc`, `chained_fixups.cc`) | 64-bit Mach-O / Fat Universal 动态页映射、`LC_DYLD_CHAINED_FIXUPS`（arm64 + arm64e PAC 剥离、rebase/bind）、`LC_DYLD_INFO_ONLY` 绑定、`__got`/`__la_symbol_ptr` 重定位 |
| **M4** | 动态库、初始化与缓存索引 | `core/loader/` (`dylib_loader.cc`, `dyld_resolver.cc`, `dyld_cache.cc`) | 递归 `@rpath` / `@executable_path` / `@loader_path` 内嵌 dylib 加载、`__mod_init_func` 静态构造器执行、dyld 符号总路由、可选 `dyld_shared_cache` 头校验与镜像索引器 |
| **M5** | Darwin XNU 内核与 GCD | `core/kernel/` (`darwin_syscalls.cc`, `darwin_bsd.cc`, `mach_ipc.cc`, `dispatch.cc`) | ARM64 `svc #0x80` 系统调用分发、iOS 沙箱路径重映射、`O_*` / `MAP_*` / `errno` ABI 翻译、`sysctlbyname` BSD 垫片、Mach IPC（`mach_absolute_time`/Port/Semaphore）、支持 Apple Blocks 的 GCD（`dispatch_once`/`async`/`sync`/Queue/Semaphore/Group） |
| **M6** | Objective-C 2.0 与 Blocks ABI | `core/objc/` (`objc_msg_arm64.S`, `objc_runtime.cc`, `objc_sections.cc`, `blocks.cc`) | ARM64 汇编 `_objc_msgSend` / `_objc_msgSendSuper2`（完整保留 `x0..x7`/`d0..d7` 尾跳 `br x16`）、Mach-O `__objc_*` 段自动注册、Class/SEL/Method/ARC、Apple Blocks ABI（`_Block_copy`/`_Block_release`、栈/全局/堆 Block） |
| **M7** | Swift 5/6 ARM64 运行时 | `core/swift/swift_runtime.cc` | `libswiftCore` ABI 洁净室垫片：`swift_allocObject`/`deallocObject`、强/弱引用 ARC、`swift_once`、独占访问检查、Swift `Error` 与 ObjC 互操作桥接 |
| **M8** | CoreFoundation & Foundation | `core/frameworks/` (`corefoundation.cc`, `foundation.cc`, `foundation_ext.cc`, `network_runloop.cc`) | Toll-free 桥接 `CFString`/`CFArray`/`CFDictionary`/`CFData`/`CFNumber`；`NSString`/`NSArray`/`NSDictionary`/`NSNumber`/`NSData`/`NSDate`/`NSError`/`NSBundle`/`NSNotificationCenter`；纯 C++20 双向 `NSJSONSerialization`、沙箱 `NSFileManager`、持久化 `NSUserDefaults`、`NSRunLoop`/`NSTimer`、真 POSIX HTTP/1.1 `NSURLSession`（含 Block 回调） |
| **M9** | CoreGraphics / QuartzCore & UIKit | `core/frameworks/` (`coregraphics.cc`, `uikit.cc`, `uikit_controls.cc`) | `CGContext` 2D 光栅化器（Porter-Duff `SrcOver` 混合、圆角裁剪、内建 `5×7` 字体）、`CALayer` / `CADisplayLink`（60 Hz） / `CABasicAnimation`；`UIWindow` / `UIViewController` / `UINavigationController` / `UILabel` / `UIButton` / `UIImageView`（实时解码 PNG/CgBI） / `UITextField` / `UISwitch` / `UIActivityIndicatorView` / `UIAlertController` |
| **M10** | Metal → Vulkan 与 CoreAudio → AAudio | `core/frameworks/` (`metal_vk.cc`, `coreaudio.cc`) | 运行时 `dlopen("libvulkan.so")` 硬件 GPU 探测（Adreno / Mali / Lavapipe 物理设备识别 + 软渲染回落）、`MTLBuffer`/`MTLTexture`/`MTLRenderPassDescriptor` 光栅化管线；`AudioComponent`/`AudioUnit`（48 kHz 立体声 RenderCallback）桥接 Android `AAudio` |
| **M11** | Security、CommonCrypto 与系统服务 | `core/frameworks/security_crypto.cc` 及系统服务垫片 | 容器持久化 `Security` Keychain 垫片 + 纯 C++20 `CC_SHA256`（FIPS 180-4）/ `CC_MD5`（RFC 1321）；设备与系统服务：`UIDevice`、`NSLocale`、`CoreLocation`、`UserNotifications`、`AVAudioSession` |
| **M12** | Material 3 Expressive Android 壳 | `android/` (`MainActivity.kt`, `AppSessionActivity.kt`, `BerryMaterialTheme.kt`, `bir_android_jni.cc`) | Jetpack Compose **Material Design 3 Expressive + Monet 动态取色**、Edge-to-Edge、`LargeTopAppBar`、多空间 `FilterChip`、4 列应用网格、`ModalBottomSheet`、`ExtendedFloatingActionButton`、全屏 `SurfaceView` / `ASurfaceControl` / `AAudio` JNI 透传（详规见 [docs/ui-design.md](ui-design.md)） |

## 4. 关键技术设计要点

### 4.1 包解析与容器隔离（`core/ipa/`）
- **零外部解压依赖**：`zip_reader.cc` + `deflate_min.cc` 纯 C++20 实现 EOCD/Central Directory 解析与 RFC 1951 Inflate，严格拦截 `..`/绝对路径 Zip-Slip 与解压炸弹上限。
- **图像与配置还原**：支持二进制 `bplist00` 与 XML `Info.plist`；`cgbi.cc` 完整处理 Apple 私有 `CgBI` PNG 块（裸 Deflate 重解压、`BGRA → RGBA` 通道交换、预乘 Alpha 还原），供桌面图标与 `UIImageView` 共享。
- **SpaceStore 容器**：每个虚拟空间按 `spaces/<space_id>/` 维护独立应用目录与 `Data/Application/<UUID>`，支持多开克隆与一键清理容器数据。

### 4.2 现代 Xcode Mach-O 加载链（`core/loader/`）
- **指针与 PAC 适配**：针对 Xcode 12+ 默认生成的 `LC_DYLD_CHAINED_FIXUPS`，解析导入表并按指针格式完成 rebase/bind，同时对 `arm64e` 认证指针执行 PAC 高位剥离；兼容旧式 `LC_DYLD_INFO_ONLY` opcode 绑定。
- **递归依赖与初始化**：按 `@rpath`、`@executable_path`、`@loader_path` 展开候选路径递归加载应用内嵌 `.framework`/`.dylib`，按依赖拓扑执行 `__mod_init_func` 静态构造器，并优先路由至 `core/` 洁净室导出表。
- **可选底座挂载**：`dyld_cache.cc` 支持识别用户自备 `dyld_shared_cache` 映射表与镜像清单，在未提供底座时自动完全走洁净室路径。

### 4.3 Darwin 内核翻译与语言运行时（`core/kernel/`, `core/objc/`, `core/swift/`）
- **ABI 差异屏蔽**：统一转换 Darwin 与 Linux ARM64 之间的系统调用号（正 `x16` BSD / 负 `x16` Mach Trap）、`open()` 的 `O_*` 标志位、`mmap()` 的 `MAP_*` 标志位以及 `errno` 编号，并将 `/var/mobile/Containers/...` 等访客路径重定向至宿主沙箱目录。
- **零破坏 ARM64 消息派发**：`objc_msg_arm64.S` 在查询 IMP 前后完整保存/恢复 `x0..x7` 与 `d0..d7` 浮点参数寄存器，通过 `br x16` 尾跳执行目标实现；`_objc_msgSendSuper2` 正确解包 `objc_super2` 并将 `x0` 替换为 `receiver` 后跳转父类 IMP。
- **Blocks 与 Swift 互通**：`blocks.cc` 实现 Apple Block 内存布局与拷贝/释放语义，同时服务于 GCD、`NSURLSession` 与 `UIAlertAction` 回调；`swift_runtime.cc` 提供标准 16 字节 `SwiftHeapObject` 头布局与 ARC/互操作入口。

### 4.4 框架渲染、网络与宿主桥接（`core/frameworks/`, `android/`）
- **声明式 UI 与动画**：UIKit 控件树通过 `CGContext` 光栅化到共享帧缓冲并结合 `CADisplayLink` / `CABasicAnimation` 驱动刷新；触摸与文本输入由 Android `SurfaceView` 经 JNI 透传至 `UIWindow` 与焦点 `UITextField`。
- **硬件探测与降级**：Metal 桥接在运行时动态加载宿主 `libvulkan.so` 读取真实物理 GPU（Adreno/Mali/Lavapipe）并暴露给 `MTLDevice.name`，无 Vulkan ICD 环境无缝降级至洁净室 `MTLTexture` 软光栅化器。
- **真实网络与安全存储**：`NSURLSession` 直接基于宿主 POSIX Socket 执行 HTTP/1.1 请求并通过 Apple Block 回调交付响应；`NSUserDefaults` 与 `Security` Keychain 均持久化于应用独立沙箱容器目录。
- **极薄 M3 壳层**：Android 端交互规范、色彩阶梯与组件选型见 [docs/ui-design.md](ui-design.md)，编译步骤见 [docs/building.md](building.md)。
