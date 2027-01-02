#!/usr/bin/env python3
"""本地 Android AVD 生命周期管理（arm64-v8a，headless 可跑）。"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

PKG = "com.berry.ipa.runtime"
DEFAULT_SDK_CANDIDATES = [
    os.environ.get("ANDROID_SDK_ROOT"),
    os.environ.get("ANDROID_HOME"),
    "/Users/murongcheng/android-sdk",
    str(Path.home() / "Library/Android/sdk"),
    "/opt/homebrew/share/android-commandlinetools",
]


def find_sdk() -> Path:
    local_props = Path(__file__).resolve().parents[2] / "android" / "local.properties"
    if local_props.is_file():
        for line in local_props.read_text(encoding="utf-8", errors="ignore").splitlines():
            if line.startswith("sdk.dir="):
                p = Path(line.split("=", 1)[1].strip())
                if p.is_dir():
                    return p
    for cand in DEFAULT_SDK_CANDIDATES:
        if cand and Path(cand).is_dir():
            return Path(cand)
    raise SystemExit("Android SDK not found; set ANDROID_SDK_ROOT")


def adb_path(sdk: Path) -> Path:
    p = sdk / "platform-tools" / "adb"
    return p if p.exists() else Path("adb")


def emulator_path(sdk: Path) -> Path:
    p = sdk / "emulator" / "emulator"
    if not p.exists():
        raise SystemExit(f"emulator binary missing: {p}")
    return p


def list_avds(sdk: Path):
    cp = subprocess.run([str(emulator_path(sdk)), "-list-avds"], capture_output=True, text=True)
    return [x.strip() for x in cp.stdout.splitlines() if x.strip()]


def adb_devices(sdk: Path):
    cp = subprocess.run([str(adb_path(sdk)), "devices"], capture_output=True, text=True)
    out = []
    for line in cp.stdout.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device":
            out.append(parts[0])
    return out


def adb(sdk: Path, serial: str, *args: str, timeout: float = 30.0):
    return subprocess.run(
        [str(adb_path(sdk)), "-s", serial, *args],
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def running_emulator_serial(sdk: Path):
    for s in adb_devices(sdk):
        cp = adb(sdk, s, "shell", "getprop", "ro.kernel.qemu")
        if cp.stdout.strip() == "1":
            return s
    return None


def wait_boot(sdk: Path, serial: str, timeout: float = 180.0) -> None:
    deadline = time.time() + timeout
    last = ""
    while time.time() < deadline:
        cp = adb(sdk, serial, "shell", "getprop", "sys.boot_completed", timeout=10)
        last = (cp.stdout or "").strip()
        if last == "1":
            # 等待 package manager 可用
            pm = adb(sdk, serial, "shell", "pm", "path", "android", timeout=10)
            if "package:" in (pm.stdout or ""):
                return
        time.sleep(1.0)
    raise SystemExit(f"emulator boot timeout (last sys.boot_completed={last!r})")


def start(sdk: Path, avd: str, headless: bool = True, gpu: str = "swiftshader_indirect",
          wipe_data: bool = False, extra_args=None) -> str:
    serial = running_emulator_serial(sdk)
    if serial:
        print(serial)
        return serial
    emu = emulator_path(sdk)
    args = [str(emu), "-avd", avd, "-no-audio", "-no-boot-anim",
            "-no-snapshot-save", "-gpu", gpu]
    if headless:
        args.append("-no-window")
    else:
        args.append("-no-snapshot-load")
    if wipe_data:
        args.append("-wipe-data")
    if extra_args:
        args.extend(extra_args)
    log = Path("/tmp/bir-e2e-emulator.log")
    lf = log.open("ab")
    proc = subprocess.Popen(args, stdout=lf, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                            start_new_session=True)
    deadline = time.time() + 60
    while time.time() < deadline:
        if proc.poll() is not None:
            tail = log.read_text(errors="replace")[-2000:]
            raise SystemExit(f"emulator exited rc={proc.returncode}\n{tail}")
        serial = running_emulator_serial(sdk)
        if serial:
            wait_boot(sdk, serial)
            print(serial)
            return serial
        time.sleep(1.0)
    raise SystemExit("emulator did not appear in adb within 60s")


def stop(sdk: Path) -> None:
    for s in adb_devices(sdk):
        if s.startswith("emulator-"):
            adb(sdk, s, "emu", "kill", timeout=10)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    ap.add_argument("--sdk", default=None)
    p = sub.add_parser("list")
    p.set_defaults(func=None)
    p = sub.add_parser("start")
    p.add_argument("--avd", default=os.environ.get("BIR_E2E_AVD", "bhr-api35"))
    p.add_argument("--window", action="store_true")
    p.add_argument("--gpu", default="swiftshader_indirect")
    p.add_argument("--wipe-data", action="store_true")
    p = sub.add_parser("stop")
    p = sub.add_parser("wait")
    p.add_argument("--serial", required=True)
    p.add_argument("--timeout", type=float, default=180.0)
    args = ap.parse_args(argv)
    sdk = Path(args.sdk) if args.sdk else find_sdk()
    if args.cmd == "list":
        print("\n".join(list_avds(sdk)))
    elif args.cmd == "start":
        serial = start(sdk, args.avd, headless=not args.window, gpu=args.gpu,
                       wipe_data=args.wipe_data)
        print(f"BIR_E2E_SERIAL={serial}")
    elif args.cmd == "stop":
        stop(sdk)
    elif args.cmd == "wait":
        wait_boot(sdk, args.serial, args.timeout)
        print(args.serial)
    return 0


if __name__ == "__main__":
    sys.exit(main())
