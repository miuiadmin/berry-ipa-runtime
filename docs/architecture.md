# Berry IPA Runtime — 技术架构设计

## 1. 为什么可以不靠虚拟机在 Android 上拆补 iOS 运行时？

| 维度 | iPhone (iOS 14–18) | Android 12–16 (arm64-v8a) | 拆补策略 |
|---|---|---|---|
| CPU 指令集 | ARM64 (`arm64` / `arm64e` PAC) | ARM64 (`arm64-v8a`) | 原生机器码直跑；对 `arm64e` 指针认证位做解码清洗 |
| 可执行格式 | Mach-O 64-bit (`0xFEEDFACF`) / Fat (`0xCAFEBABE`) | ELF64 | 自研 `bir` Mach-O 加载器直接 `mmap` 段并完成 dyld 符号绑定 |
| C/ABI 调用约定 | AAPCS64（仅变参栈布局与 `x18` 保留略有差异） | AAPCS64 | C/ObjC 常规函数零胶水直调；关键变参函数 (`NSLog`/`printf`) 在桥接层显式对齐 |
| 系统调用 | Darwin `svc #0x80`（正 `x16` = BSD，负 `x16` = Mach Trap） | Linux `svc #0` | `libSystem.B.dylib` 洁净室直连 + 后续 `seccomp`/Mach-O 静态补丁双保险 |
| 面向对象运行时 | Objective-C 2.0 (`objc_msgSend`) + Swift ABI | 无 | 自研 ARM64 汇编 `objc_msgSend` + ObjC 2.0 类/SEL/ARC 运行时；二期接开源 Swift Runtime |
| UI / 图形 | UIKit / QuartzCore / CoreGraphics / Metal | `ASurfaceControl` + Vulkan 1.3 | `UIView`/`CALayer`/`CGContext` 经 `protocol/disp.h` 提交至 12 层 `ASurfaceControl`；Metal 桥接 Vulkan |
| 音频 / 输入 | CoreAudio / AudioUnit / UITouch | `AAudio` + `MotionEvent` | 复用 `BhrDisp`/`BirDisp` 共享内存音频环与非阻塞 `input_event` FIFO |

## 2. 混合架构路线图

- **M0（领域层）**：纯 Kotlin 完成 `.ipa` 解析（`bplist00` + XML `Info.plist`、Apple `CgBI` PNG 解码、ARM64 Mach-O/Fat 与 FairPlay `cryptid` 检查）、iOS 沙箱容器 `SpaceStore`、可选 IPSW/`dyld_shared_cache` 校验导入。
- **M1（ARM64 Mach-O 运行时 `bir`）**：真实 ARM64 Mach-O 64-bit 装载（`LC_SEGMENT_64`、`LC_MAIN`、符号表/GOT 绑定）、Darwin `libSystem` / Mach IPC（`mach_absolute_time`、`sysctlbyname`、`mach_task_self`）、ARM64 汇编 `objc_msgSend` + ObjC 2.0 类注册与消息分发、`NSString`/`UIWindow`/`UIView`/`UIColor`/`UIApplicationMain` 洁净室框架，在原生 arm64 Linux 下实跑真实 Mach-O 二进制并输出图形帧。
- **M2（Android 虚拟空间 APK + 首帧上屏）**：12 层 `ASurfaceControl` + `AAudio` + 触摸管道 `libbir_native.so`，Material 3 Compose 虚拟空间桌面，实测在 Android 15 模拟器上导入 `.ipa` 并拉起真实 ARM64 Mach-O 应用出图与交互。
- **M3（Swift ABI + Metal→Vulkan + 可选 `dyld_shared_cache` 底座）**：接入开源 Swift ARM64 Runtime、完善 `LC_DYLD_CHAINED_FIXUPS` 与 `dyld_shared_cache` 按需映射、实现 Metal 命令缓冲到 Vulkan 1.3 渲染管线翻译。
