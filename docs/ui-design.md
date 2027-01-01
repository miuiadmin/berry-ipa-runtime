# Berry IPA Runtime — Android UI 设计规范（Material Design 3 Expressive）

> **设计原则**：引擎层（`core/`）100% 原生 C++20 追求硬核性能，外壳层（`android/`）必须做到**原生旗舰级 Material Design 3（Material You / M3 Expressive）**体验，对标 [Droidmony](https://github.com/NarYuki/Droidmony) 等现代 Material You 运行时客户端的界面标准。

---

## 1. 色彩系统（Monet Dynamic Color 优先）

- **Android 12+（`minSdk 31`）动态取色**：默认使用 `dynamicLightColorScheme(context)` / `dynamicDarkColorScheme(context)`，随用户壁纸与系统深浅色自动融为一体；
- **兜底品牌色板（Berry Indigo × Coral）**：在非 Monet 设备上回落至完整 M3 5 级 Tonal Surface 阶梯（`surfaceContainerLowest` / `Low` / `Default` / `High` / `Highest`），避免使用旧版 Material 2 的纯白+阴影硬边界；
- **语义状态色**：仅用于引擎状态胶囊（运行中 / 就绪 / 缺失可选底座 / FairPlay 加密拦截提示），保持柔和 Tonal 容器（`primaryContainer` / `secondaryContainer` / `tertiaryContainer` / `errorContainer`）。

## 2. 排版与形状阶梯（M3 Expressive）

- **字阶**：顶栏折叠大标题 `headlineMedium` / `displaySmall`（`SemiBold`），卡片标题 `titleMedium`，应用名 `labelMedium`（单行省略居中），运行状态与元信息 `bodySmall` + `onSurfaceVariant`；
- **圆角体系**：
  - 状态概览卡片 / 设置分组卡片：`24.dp`–`28.dp`；
  - `ModalBottomSheet` 顶角：`28.dp` + 标准 Drag Handle；
  - iOS 应用图标容器：`20.dp`（近似 iOS Squircle 视觉比例，64 dp 图标网格）；
  - 空间切换 `FilterChip` / 胶囊按钮：全圆角（`CircleShape` / `20.dp`）；
  - 主操作按钮：`ExtendedFloatingActionButton`（`18.dp`–`20.dp` 圆角）。

## 3. 页面信息架构

### 3.1 虚拟空间桌面（`MainActivity`）
1. **顶部 `LargeTopAppBar`**（`exitUntilCollapsedScrollBehavior`）：标题「Berry IPA Runtime」，右侧设置图标按钮（进入**独立全屏设置页 `SettingsActivity`**，禁止悬浮抽屉）；
2. **紧凑 Tonal 状态卡**：展示 Berry 3 浏览器同款纯白底深蓝线稿莓果徽标、iOS Wine 引擎版本与当前渲染后端；
3. **横向空间切换 `FilterChip` 栏**：一键切换默认空间 / 克隆空间 + 末尾「+ 新建空间」胶囊；
4. **4 列自适应应用桌面网格**：真实 `.ipa` 图标（经 C++ `CgBI` 还原）+ 本地化名称，单击启动全屏会话，长按呼出**应用管理 `ModalBottomSheet`**（查看 Bundle ID / iOS 版本 / 架构、兼容性审计、清除容器数据、卸载）；
5. **空态引导卡**：空间为空时展示简洁 M3 Tonal 空态卡片，引导点击右下角 `ExtendedFloatingActionButton`（「导入 IPA」）。

### 3.2 全屏设置页（`SettingsActivity`）
- **独立全屏页面**（`enableEdgeToEdge()` + `LargeTopAppBar` + 返回导航 + 分组 `24.dp` Tonal 卡片），严禁以悬浮弹窗或 `ModalBottomSheet` 呈现；
- **默认简体中文 + 多语言切换**：首分组提供 M3 `SingleChoiceSegmentedButtonRow`（**简体中文** / **繁體中文** / **English**），一键切换即时生效并同步刷新主页面；
- 同步承载 iOS Wine 运行时状态、Wine 缺失符号诊断桩开关（`BIR_STUB_MISSING`）、软件更新与 Berry 3 同款品牌关于卡片；不提供任何 iOS 固件 / IPSW / `dyld_shared_cache` 导入入口。

### 3.3 全屏应用会话（`AppSessionActivity`）
- 真正沉浸式 `enableEdgeToEdge()` 全屏 `SurfaceView`；
- 启动过渡遮罩采用 M3 Tonal 背景 + 应用图标 + `LinearProgressIndicator`（`StrokeCap.Round`），首帧到达 `ASurfaceControl` 后 Spring 淡出；
- 系统返回手势直接映射至 iOS 应用退出/返回，平稳退回虚拟空间桌面。

## 4. 禁止清单（Don'ts）
- ❌ 禁止手写 XML 布局或 `LinearLayout`/`TextView` 裸拼 UI；
- ❌ 禁止使用传统生硬的 `AlertDialog` 堆叠大段菜单——一律改用 `ModalBottomSheet`；
- ❌ 禁止在 Kotlin UI 层编写任何 `.ipa`/Plist/Mach-O/iOS 运行时解析代码——UI 只调用 `BirNative`（C++20 `core/`）。
