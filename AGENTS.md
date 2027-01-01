# Berry IPA Runtime — 工程铁律（iOS Wine）

## 一、技术栈定位（已定型：方案 1）
- **核心引擎（`core/`，95% 代码）**：**100% 纯原生 C++20 + ARM64 汇编 + CMake**，零 Java、零 JVM 依赖，可在 Android NDK、Linux ARM64、Docker 与 macOS 上共用同一套源码。
- **Android 宿主壳（`android/`，~5% 代码）**：仅保留系统强制要求的极薄 Activity/SurfaceView 壳与 NDK JNI 胶水，**禁止在 Kotlin/Java 层编写任何 iOS 解析或运行时逻辑**（所有 `.ipa` / `bplist00` / `CgBI` / Mach-O / Darwin / ObjC / Swift / UIKit 全部在 C++20 `core/` 中完成）。
- **混合洁净室策略**：默认纯洁净室逐层补齐 iOS 框架（类似 Wine），同步预留用户自备 iOS IPSW / `dyld_shared_cache` 底座扩展口；仓库严禁包含任何 Apple 专有固件或 `.ipa`。

## 二、Android APK 界面铁律（★ 强制执行 · 最新 Material Design 3）
> 参考标杆：[Droidmony](https://github.com/NarYuki/Droidmony) 等现代 Android Material You 运行时客户端的界面完成度与交互规范，详规见 `docs/ui-design.md`。

1. **必须使用最新 Material Design 3（Material 3 Expressive / Material You）+ Jetpack Compose**：
   - **严禁**使用传统 XML 布局、`LinearLayout`/`TextView` 裸拼界面、Holo/Material 2 风格或硬编码刺眼纯色；
   - Android 12+（`minSdk 31`）**默认启用 Monet 动态取色**（`dynamicLightColorScheme` / `dynamicDarkColorScheme`），自动跟随系统浅色/深色模式，并提供完整的 Tonal Surface 层级（`surfaceContainerLowest` → `surfaceContainerHighest`）兜底色板。
2. **全面屏 Edge-to-Edge 与手势导航**：
   - 所有 Activity 必须调用 `enableEdgeToEdge()`，透明状态栏与手势导航栏，严格消费 `Scaffold` / `WindowInsets`，绝不允许顶部内容撞刘海或底部按钮被手势条遮挡。
3. **现代 M3 组件与微动效规范**：
   - 顶栏使用 `LargeTopAppBar` / `CenterAlignedTopAppBar` + `exitUntilCollapsedScrollBehavior`；
   - 空间切换与状态过滤使用 M3 `FilterChip` / `SingleChoiceSegmentedButtonRow`；
   - 主入口使用 `ExtendedFloatingActionButton`；
   - **设置页必须为独立全屏页面（`SettingsActivity`），严禁使用悬浮 `ModalBottomSheet` 承接设置页**；应用长按管理与兼容审计可使用圆角 `ModalBottomSheet`；
   - 应用图标统一使用 **Berry 3 浏览器同款纯白底深蓝线稿莓果 Adaptive Icon**（含 Android 13+ `<monochrome>` 主题层与多密度 mipmap PNG）；
   - 应用图标卡片使用 iOS Squircle 风格圆角（`20.dp`–`24.dp`）+ Tonal 容器卡片（`24.dp`–`28.dp`），状态切换与启动遮罩统一使用 Spring 弹性过渡动画；
   - **默认界面语言为简体中文**（`values/strings.xml` 为简体中文），并在全屏设置页提供 **简体中文 / 繁體中文 / English** 实时切换，文案简洁自然、无工程师调试黑话暴露给普通用户。

## 三、目录边界（Wine 模块化分层）
- `core/ipa/`：安全 ZIP、`bplist00` + XML Plist、Apple `CgBI` PNG、ARM64/ARM64e Mach-O 与 FairPlay `cryptid` 检查、`dyld_shared_cache` 校验。
- `core/loader/`：ARM64 Mach-O 64-bit / Fat 内存装载器（4K/16K 页）、`LC_DYLD_CHAINED_FIXUPS`（含 `arm64e` 去 PAC）、`LC_DYLD_INFO_ONLY`、`dyld_shared_cache` 索引与符号总路由。
- `core/kernel/`：Darwin XNU BSD 系统调用与沙箱路径翻译（`darwin_bsd.cc` / `darwin_syscalls.cc`）、Mach IPC（`mach_ipc.cc`）、Grand Central Dispatch（`dispatch.cc`）。
- `core/objc/`：ARM64 汇编 `_objc_msgSend` / `_objc_msgSendSuper2`、Objective-C 2.0 运行时与 Mach-O `__objc_*`/`__cfstring` 节装载。
- `core/swift/`：洁净室 Swift 5/6 ARM64 运行时 ABI 垫片。
- `core/frameworks/`：Wine 风格模块化：`corefoundation.cc`、`foundation.cc`、`coregraphics.cc`、`uikit.cc`、`metal_vk.cc`、`coreaudio.cc`。
- `core/cli/`：独立命令行入口 `bir`。
- `android/`：最新 Material 3 Expressive Jetpack Compose 极薄壳 + `android/jni/bir_android_jni.cc`（经 `externalNativeBuild` 直连根 `CMakeLists.txt`）。
