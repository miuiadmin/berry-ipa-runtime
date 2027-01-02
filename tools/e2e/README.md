# Berry IPA Runtime E2E 自动化框架

本地模拟器 + APK 内嵌控制通道 + 结构化 UI 树 + 高速触摸注入。

## 组成
- `emulator.py`：管理本机 arm64 AVD（默认 `bhr-api35`，1080×2400）headless 启动/等待/停止。
- `bir_e2e.py`：主机侧驱动；支持 adb 壳层 UI（uiautomator XML）与客人 iOS UI（runtime 导出 JSON 树）。
- APK 内 `bir_ctl` 抽象 Unix socket（debug 构建由 `MainActivity` 自动启动）：
  - `PING` / `STATUS` / `TAIL <n>` / `QUIT`
  - `IMPORT <space> <size>`：`READY` 后接原始 IPA 字节，直接安装并返回 `bundle_id/label/version/macho_path`
  - `UI_DUMP`：返回最近 UI 快照 JSON（节点含 `class/text/x/y/w/h/cx/cy/clickable/visible/has_actions`）
  - `TAP x y` / `TOUCH phase x y` / `SWIPE x1 y1 x2 y2 steps ms` / `TEXT utf8`
- `MainActivity` 接受调试意图额外字段 `bir_e2e_space / bir_e2e_label / bir_e2e_macho`，直接拉起 `AppSessionActivity`。

## 快速使用
```bash
# 1. 启动本机模拟器（headless）
python3 tools/e2e/emulator.py start --avd bhr-api35

# 2. 检查 adb / 设备
python3 tools/e2e/bir_e2e.py doctor

# 3. 构建并安装 debug APK 后跑 Telegram 冒烟：安装 APK → 导入 IPA → 启动 → 读取客人 UI 树
(cd android && ./gradlew :app:assembleDebug --console=plain --no-daemon)
python3 tools/e2e/bir_e2e.py smoke \
  --apk android/app/build/outputs/apk/debug/app-debug.apk \
  --ipa /Users/murongcheng/code/berry-ipa-samples/Telegram_11.12.1_ios_12.2.ipa \
  --label Telegram --timeout 60

# 4. 查看/点击客人 UI
python3 tools/e2e/bir_e2e.py dump-guest
python3 tools/e2e/bir_e2e.py tap-guest --text "Continue"
python3 tools/e2e/bir_e2e.py dump-shell --json
```

## 单测
```bash
python3 -m unittest tools/e2e/test_bir_e2e.py -v
```
