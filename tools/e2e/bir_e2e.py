#!/usr/bin/env python3
"""Berry IPA Runtime 自动化调试驱动。

分层能力：
1. adb 控制模拟器/真机：安装 APK、启动壳、截图、拉取诊断日志；
2. APK 内 `bir_ctl` 控制通道：IMPORT IPA 字节、读取结构化客人 UI 树、毫秒级注入触摸/文本；
3. Android 壳层 UI：uiautomator dump 转结构化节点，用于导入/设置等 Compose 页面点击；
4. 通用 Locator：按 text/class/id/desc/clickable 查找节点，tap 中心点，等待出现/消失；
5. 失败自动收集：客人 UI 树、壳 UI 树、PNG 截图、session 日志/崩溃记录。

用法示例：
    python3 tools/e2e/bir_e2e.py doctor
    python3 tools/e2e/bir_e2e.py smoke --apk out.apk --ipa Telegram.ipa --label Telegram
    python3 tools/e2e/bir_e2e.py dump-guest
    python3 tools/e2e/bir_e2e.py tap-guest --text "Continue"
    python3 tools/e2e/bir_e2e.py dump-shell
"""
from __future__ import annotations

import argparse
import base64
import dataclasses
import json
import os
import re
import socket
import struct
import subprocess
import sys
import time
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any, Callable, Dict, Iterable, List, Optional, Sequence, Tuple

PKG = "com.berry.ipa.runtime"
MAIN_ACTIVITY = "com.berry.ipa.runtime/com.berry.iparuntime.MainActivity"
AUTO_SOCKET = "bir_ctl"
CONTROL_PORT_DEFAULT = None


class E2EError(RuntimeError):
    pass


def run_cmd(
    argv: Sequence[str],
    *,
    timeout: float = 60.0,
    input_bytes: Optional[bytes] = None,
    check: bool = False,
) -> subprocess.CompletedProcess:
    try:
        cp = subprocess.run(
            list(argv),
            input=input_bytes,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
            check=False,
        )
    except FileNotFoundError as exc:
        raise E2EError(f"command not found: {argv[0]}") from exc
    except subprocess.TimeoutExpired as exc:
        raise E2EError(f"command timeout ({timeout}s): {' '.join(argv[:4])}") from exc
    if check and cp.returncode != 0:
        raise E2EError(
            f"command failed rc={cp.returncode}: {' '.join(argv[:4])}\n"
            f"{cp.stdout.decode('utf-8', 'replace')}\n{cp.stderr.decode('utf-8', 'replace')}"
        )
    return cp


def parse_bounds(bounds: str) -> Tuple[int, int, int, int]:
    m = re.match(r"\[(-?\d+),(-?\d+)\]\[(-?\d+),(-?\d+)\]", bounds or "")
    if not m:
        return (0, 0, 0, 0)
    x1, y1, x2, y2 = map(int, m.groups())
    return (x1, y1, max(0, x2 - x1), max(0, y2 - y1))


@dataclasses.dataclass
class UiNode:
    id: int
    parent: int
    depth: int
    cls: str
    text: str
    x: int
    y: int
    w: int
    h: int
    clickable: bool = False
    has_actions: bool = False
    visible: bool = True
    hidden: bool = False
    extra: Dict[str, Any] = dataclasses.field(default_factory=dict)

    @property
    def cx(self) -> int:
        return self.x + self.w // 2

    @property
    def cy(self) -> int:
        return self.y + self.h // 2

    @property
    def desc(self) -> str:
        return str(self.extra.get("content_desc") or "")

    @property
    def resource_id(self) -> str:
        return str(self.extra.get("resource_id") or self.extra.get("id_name") or "")

    @property
    def label(self) -> str:
        return self.text or self.desc or self.resource_id or self.cls

    def to_dict(self) -> Dict[str, Any]:
        d = {
            "id": self.id,
            "parent": self.parent,
            "depth": self.depth,
            "class": self.cls,
            "text": self.text,
            "x": self.x,
            "y": self.y,
            "w": self.w,
            "h": self.h,
            "cx": self.cx,
            "cy": self.cy,
            "clickable": self.clickable,
            "visible": self.visible,
        }
        d.update(self.extra)
        return d

    def matches(
        self,
        *,
        text: Optional[str] = None,
        text_contains: Optional[str] = None,
        cls: Optional[str] = None,
        cls_contains: Optional[str] = None,
        desc: Optional[str] = None,
        desc_contains: Optional[str] = None,
        resource_id: Optional[str] = None,
        clickable: Optional[bool] = None,
        visible: Optional[bool] = None,
        case_sensitive: bool = True,
    ) -> bool:
        def eq_or_contains(val: str, exact: Optional[str], contains: Optional[str]) -> bool:
            if exact is not None:
                if case_sensitive:
                    if val != exact: return False
                elif val.lower() != exact.lower():
                    return False
            if contains is not None:
                if case_sensitive:
                    if contains not in val: return False
                elif contains.lower() not in val.lower():
                    return False
            return True

        if not eq_or_contains(self.text, text, text_contains): return False
        if not eq_or_contains(self.cls, cls, cls_contains): return False
        if desc is not None and self.desc != desc: return False
        if desc_contains is not None and desc_contains not in self.desc: return False
        if resource_id is not None and self.resource_id != resource_id: return False
        if clickable is not None and self.clickable != clickable: return False
        if visible is not None and self.visible != visible: return False
        return True


def flatten_guest_tree(tree: Dict[str, Any]) -> List[UiNode]:
    nodes: List[UiNode] = []
    for raw in tree.get("nodes", []) or []:
        try:
            w = float(raw.get("w", 0))
            h = float(raw.get("h", 0))
            x = float(raw.get("x", 0))
            y = float(raw.get("y", 0))
            extra = {
                k: v for k, v in raw.items()
                if k not in {
                    "id", "parent", "depth", "class", "text", "x", "y", "w", "h",
                    "clickable", "has_actions", "visible", "hidden", "cx", "cy",
                    "local_x", "local_y", "corner_radius", "bg_rgba", "text_rgba",
                    "image", "child_count",
                }
            }
            for k in ("corner_radius", "bg_rgba", "text_rgba", "image", "child_count"):
                if k in raw:
                    extra[k] = raw[k]
            nodes.append(UiNode(
                id=int(raw.get("id", 0)),
                parent=int(raw.get("parent", 0)),
                depth=int(raw.get("depth", 0)),
                cls=str(raw.get("class", "")),
                text=str(raw.get("text", "")),
                x=int(round(x)), y=int(round(y)),
                w=int(round(w)), h=int(round(h)),
                clickable=bool(raw.get("clickable", False)),
                has_actions=bool(raw.get("has_actions", False)),
                visible=bool(raw.get("visible", True)),
                hidden=bool(raw.get("hidden", False)),
                extra=extra,
            ))
        except Exception:
            continue
    return nodes


def parse_uiautomator_xml(xml_text: str) -> List[UiNode]:
    nodes: List[UiNode] = []
    try:
        root = ET.fromstring(xml_text)
    except ET.ParseError:
        return nodes
    idx_counter = 0

    def walk(el: ET.Element, parent_id: int, depth: int) -> None:
        nonlocal idx_counter
        my_id = parent_id
        my_depth = depth
        if el.tag == "node":
            idx_counter += 1
            nid = idx_counter
            my_id = nid
            my_depth = depth
            x, y, w, h = parse_bounds(el.attrib.get("bounds", ""))
            attrs = el.attrib
            nodes.append(UiNode(
                id=nid,
                parent=parent_id,
                depth=depth,
                cls=attrs.get("class", ""),
                text=attrs.get("text", ""),
                x=x, y=y, w=w, h=h,
                clickable=attrs.get("clickable") == "true",
                has_actions=attrs.get("clickable") == "true",
                visible=attrs.get("visible-to-user", "true") != "false",
                extra={
                    "resource_id": attrs.get("resource-id", ""),
                    "content_desc": attrs.get("content-desc", ""),
                    "package": attrs.get("package", ""),
                    "enabled": attrs.get("enabled", "true") == "true",
                    "selected": attrs.get("selected", "false") == "true",
                    "checked": attrs.get("checked", "false") == "true",
                    "focused": attrs.get("focused", "false") == "true",
                },
            ))
        for ch in el:
            walk(ch, my_id, my_depth + 1)

    walk(root, 0, 0)
    return nodes


def find_nodes(
    nodes: Iterable[UiNode],
    *,
    text: Optional[str] = None,
    text_contains: Optional[str] = None,
    cls: Optional[str] = None,
    cls_contains: Optional[str] = None,
    desc: Optional[str] = None,
    desc_contains: Optional[str] = None,
    resource_id: Optional[str] = None,
    clickable: Optional[bool] = None,
    visible: Optional[bool] = True,
    case_sensitive: bool = True,
    prefer_clickable: bool = True,
) -> List[UiNode]:
    out = [
        n for n in nodes
        if n.matches(
            text=text, text_contains=text_contains, cls=cls, cls_contains=cls_contains,
            desc=desc, desc_contains=desc_contains, resource_id=resource_id,
            clickable=clickable, visible=visible, case_sensitive=case_sensitive,
        )
    ]
    if prefer_clickable:
        out.sort(key=lambda n: (0 if n.clickable else 1, -n.w * n.h, n.depth))
    return out


class Adb:
    def __init__(self, serial: Optional[str] = None, adb: str = "adb"):
        self.adb = adb
        self.serial = serial or os.environ.get("ANDROID_SERIAL") or os.environ.get("BIR_E2E_SERIAL")

    def prefix(self) -> List[str]:
        return [self.adb] + (["-s", self.serial] if self.serial else [])

    def cmd(self, *args: str, timeout: float = 60.0, input_bytes: Optional[bytes] = None,
            check: bool = False) -> subprocess.CompletedProcess:
        return run_cmd(self.prefix() + list(args), timeout=timeout, input_bytes=input_bytes, check=check)

    def shell(self, *args: str, timeout: float = 60.0, binary: bool = False,
              check: bool = False) -> Any:
        cp = self.cmd("shell", *args, timeout=timeout, check=check)
        if binary:
            return cp.stdout
        return cp.stdout.decode("utf-8", "replace")

    def exec_out(self, *args: str, timeout: float = 60.0) -> bytes:
        return self.cmd("exec-out", *args, timeout=timeout).stdout

    def devices(self) -> List[str]:
        cp = run_cmd([self.adb, "devices"], timeout=20)
        out = cp.stdout.decode("utf-8", "replace")
        serials = []
        for line in out.splitlines()[1:]:
            parts = line.split()
            if len(parts) >= 2 and parts[1] == "device":
                serials.append(parts[0])
        return serials

    def ensure_device(self) -> str:
        if not self.serial:
            devs = self.devices()
            if not devs:
                raise E2EError("no adb device/emulator online")
            self.serial = devs[0]
        return self.serial

    def install_apk(self, apk: str, reinstall: bool = True) -> None:
        args = ["install", "-t", "-g"]
        if reinstall:
            args.append("-r")
        args.append(str(apk))
        cp = self.cmd(*args, timeout=180)
        out = (cp.stdout + cp.stderr).decode("utf-8", "replace")
        if cp.returncode != 0 or "Success" not in out:
            raise E2EError(f"adb install failed:\n{out}")

    def force_stop(self) -> None:
        self.shell("am", "force-stop", PKG, timeout=20)

    def start_main(self, extras: Optional[Sequence[str]] = None) -> None:
        args = ["am", "start", "-n", MAIN_ACTIVITY]
        if extras:
            args += list(extras)
        cp = self.shell(*args, timeout=30)
        if "Error" in cp:
            raise E2EError(f"start MainActivity failed:\n{cp}")

    def screenshot(self, path: Path) -> Path:
        path.parent.mkdir(parents=True, exist_ok=True)
        cp = self.cmd("exec-out", "screencap", "-p", timeout=30)
        if cp.returncode != 0 or not cp.stdout.startswith(b"\x89PNG"):
            raise E2EError("screencap failed")
        path.write_bytes(cp.stdout)
        return path

    def dump_shell_nodes(self) -> List[UiNode]:
        remote = "/sdcard/bir_e2e_window.xml"
        last_err = ""
        for attempt in range(4):
            cp = self.cmd("shell", "uiautomator", "dump", remote, timeout=30)
            out = (cp.stdout or b"").decode("utf-8", "replace") + (cp.stderr or b"").decode("utf-8", "replace")
            if "dumped to" in out:
                xml = self.exec_out("cat", remote, timeout=20).decode("utf-8", "replace")
                nodes = parse_uiautomator_xml(xml)
                if nodes:
                    return nodes
            last_err = out.strip()
            time.sleep(0.3 + attempt * 0.2)
        raise E2EError(f"uiautomator dump failed: {last_err}")

    def pull_text_file(self, remote_path: str, timeout: float = 20.0) -> str:
        cp = self.cmd("exec-out", "run-as", PKG, "cat", remote_path, timeout=timeout)
        if cp.returncode == 0 and cp.stdout:
            return cp.stdout.decode("utf-8", "replace")
        return ""

    def pull_diag_files(self, outdir: Path, prefix: str = "failure") -> Dict[str, Path]:
        out: Dict[str, Path] = {}
        outdir.mkdir(parents=True, exist_ok=True)
        for name in ("native-crash.txt", "prev-session.log", "prev-ui.log", "session.log", "ui.log", "state.txt"):
            cp = self.cmd("exec-out", "run-as", PKG, "cat", f"files/diagnostics/{name}", timeout=25)
            if cp.returncode == 0 and cp.stdout:
                p = outdir / f"{prefix}_{name}"
                p.write_bytes(cp.stdout)
                out[name] = p
        return out

    def logcat_tail(self, lines: int = 400) -> str:
        cp = self.cmd("logcat", "-d", "-t", str(lines), timeout=20)
        return cp.stdout.decode("utf-8", "replace") if cp.returncode == 0 else ""


class ControlClient:
    """与 APK 内 bir_ctl 抽象 Unix socket 的长连接客户端。"""

    def __init__(self, adb: Adb, socket_name: str = AUTO_SOCKET, connect_timeout: float = 20.0):
        self.adb = adb
        self.socket_name = socket_name
        self.port: Optional[int] = None
        self.sock: Optional[socket.socket] = None
        self.rfile = None
        self.connect_timeout = connect_timeout

    def connect(self) -> None:
        if self.sock is not None:
            return
        self.adb.ensure_device()
        # 让 adb 自动分配空闲本地端口
        cp = self.adb.cmd("forward", "tcp:0", f"localabstract:{self.socket_name}", timeout=15)
        text = cp.stdout.decode("utf-8", "replace").strip()
        if cp.returncode != 0 or not text.isdigit():
            raise E2EError(f"adb forward failed: {text} {cp.stderr.decode('utf-8','replace')}")
        self.port = int(text)
        deadline = time.time() + self.connect_timeout
        last_exc: Optional[Exception] = None
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.port), timeout=2.0)
                s.settimeout(180.0)
                self.sock = s
                self.rfile = s.makefile("rb")
                pong = self.command("PING")
                if pong.get("ok"):
                    return
            except Exception as exc:  # noqa: BLE001
                last_exc = exc
                self._close_socket()
                time.sleep(0.15)
        raise E2EError(f"connect bir_ctl failed: {last_exc}")

    def _close_socket(self) -> None:
        try:
            if self.rfile:
                self.rfile.close()
        except Exception:
            pass
        try:
            if self.sock:
                self.sock.close()
        except Exception:
            pass
        self.rfile = None
        self.sock = None

    def close(self) -> None:
        self._close_socket()
        if self.port is not None:
            try:
                self.adb.cmd("forward", "--remove", f"tcp:{self.port}", timeout=10)
            except Exception:
                pass
            self.port = None

    def _recv_line(self) -> str:
        if not self.rfile:
            raise E2EError("control not connected")
        raw = self.rfile.readline()
        if not raw:
            raise E2EError("control socket closed")
        return raw.decode("utf-8", "replace").strip()

    def command(self, line: str) -> Dict[str, Any]:
        if self.sock is None:
            self.connect()
        assert self.sock is not None and self.rfile is not None
        self.sock.sendall((line + "\n").encode("utf-8"))
        resp = self._recv_line()
        try:
            return json.loads(resp)
        except json.JSONDecodeError as exc:
            raise E2EError(f"bad control response: {resp[:200]}") from exc

    def status(self) -> Dict[str, Any]:
        return self.command("STATUS")

    def ui_dump_raw(self) -> Dict[str, Any]:
        return self.command("UI_DUMP")

    def ui_nodes(self) -> Tuple[Dict[str, Any], List[UiNode]]:
        tree = self.ui_dump_raw()
        return tree, flatten_guest_tree(tree)

    def tap_xy(self, x: int, y: int) -> Dict[str, Any]:
        return self.command(f"TAP {int(x)} {int(y)}")

    def swipe(self, x1: int, y1: int, x2: int, y2: int, steps: int = 10, ms: int = 180) -> Dict[str, Any]:
        return self.command(f"SWIPE {int(x1)} {int(y1)} {int(x2)} {int(y2)} {steps} {ms}")

    def text(self, value: str) -> Dict[str, Any]:
        return self.command("TEXT " + value.replace("\n", " "))

    def tail(self, nbytes: int = 65536) -> str:
        resp = self.command(f"TAIL {int(nbytes)}")
        return str(resp.get("log", ""))

    def import_ipa(self, ipa_path: Path, space: str = "default") -> Dict[str, Any]:
        if self.sock is None:
            self.connect()
        assert self.sock is not None and self.rfile is not None
        size = ipa_path.stat().st_size
        # 64MB IPA 经 adb forward 到模拟器可能耗时 30s+，为传输/安装阶段放宽超时
        self.sock.settimeout(max(180.0, size / 1_000_000.0 * 6.0))
        self.sock.sendall(f"IMPORT {space} {size}\n".encode("utf-8"))
        ready = self._recv_line()
        if ready != "READY":
            raise E2EError(f"IMPORT not ready: {ready[:200]}")
        with ipa_path.open("rb") as f:
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    break
                self.sock.sendall(chunk)
        resp = self._recv_line()
        try:
            return json.loads(resp)
        except json.JSONDecodeError as exc:
            raise E2EError(f"bad import response: {resp[:300]}") from exc
        finally:
            try:
                if self.sock:
                    self.sock.settimeout(30.0)
            except Exception:
                pass

    def import_staged(self, space: str = "default") -> Dict[str, Any]:
        """复用 APK 私有目录中已上传的 e2e_import.ipa，避免重复传输大文件。"""
        return self.command(f"IMPORT_LOCAL {space}")

    def apps(self, space: str = "default") -> List[Dict[str, Any]]:
        resp = self.command(f"APPS {space}")
        return list(resp.get("apps", []))


class ArtifactRecorder:
    def __init__(self, root: Path):
        self.root = root
        self.root.mkdir(parents=True, exist_ok=True)
        self.events: List[Dict[str, Any]] = []
        self._seq = 0

    def event(self, kind: str, **data: Any) -> None:
        self._seq += 1
        rec = {"seq": self._seq, "ts": time.time(), "kind": kind, **data}
        self.events.append(rec)
        with (self.root / "events.jsonl").open("a", encoding="utf-8") as f:
            f.write(json.dumps(rec, ensure_ascii=False) + "\n")

    def save_json(self, name: str, obj: Any) -> Path:
        p = self.root / name
        p.write_text(json.dumps(obj, ensure_ascii=False, indent=2), encoding="utf-8")
        return p


class BirE2E:
    def __init__(
        self,
        *,
        adb: Optional[Adb] = None,
        artifacts_dir: Optional[Path] = None,
        apk: Optional[Path] = None,
    ):
        self.adb = adb or Adb()
        self.control = ControlClient(self.adb)
        self.artifacts = ArtifactRecorder(
            artifacts_dir or Path.cwd() / "artifacts" / time.strftime("e2e-%Y%m%d-%H%M%S")
        )
        self.apk = apk

    def ensure_shell(self, *, reinstall: bool = False) -> None:
        self.adb.ensure_device()
        if reinstall and self.apk:
            self.adb.install_apk(str(self.apk), reinstall=True)
        # 每次自动化会话从干净进程开始，避免上一个 AppSessionActivity 仍占用显示/控制通道
        self.adb.force_stop()
        self.adb.start_main()
        self.control.close()
        self.control = ControlClient(self.adb)
        self.control.connect()
        self.artifacts.event("shell_ready", version=self.control.command("PING").get("version"))

    def import_ipa(self, ipa_path: Path, space: str = "default", reuse_staged: bool = False) -> Dict[str, Any]:
        self.ensure_shell()
        if reuse_staged:
            resp = self.control.import_staged(space)
        else:
            resp = self.control.import_ipa(ipa_path, space=space)
        self.artifacts.event("import_ipa", ipa=str(ipa_path), resp=resp, reused=reuse_staged)
        if not resp.get("ok"):
            raise E2EError(f"IPA import failed: {resp}")
        return resp

    def launch_macho(self, meta: Dict[str, Any], space: str = "default", label: Optional[str] = None) -> None:
        macho = meta.get("macho_path") or meta.get("macho")
        if not macho:
            raise E2EError(f"missing macho_path in meta: {meta}")
        lbl = label or meta.get("label") or "App"
        self.adb.start_main([
            "--es", "bir_e2e_space", space,
            "--es", "bir_e2e_label", lbl,
            "--es", "bir_e2e_macho", str(macho),
        ])
        self.artifacts.event("launch_macho", label=lbl, space=space, macho=macho)

    def wait_session_state(self, want_running: bool, timeout: float = 30.0) -> Dict[str, Any]:
        deadline = time.time() + timeout
        last: Dict[str, Any] = {}
        while time.time() < deadline:
            try:
                last = self.control.status()
                if bool(last.get("session_running")) == want_running:
                    return last
                if not want_running and last.get("session_rc", -999) != -999 and not last.get("session_running"):
                    return last
            except E2EError:
                # 进程可能已崩溃，socket 断开
                break
            time.sleep(0.05)
        return last

    def wait_guest(
        self,
        predicate: Optional[Callable[[List[UiNode]], bool]] = None,
        *,
        timeout: float = 30.0,
        poll: float = 0.05,
        min_nodes: int = 1,
    ) -> Tuple[Dict[str, Any], List[UiNode]]:
        deadline = time.time() + timeout
        last_tree: Dict[str, Any] = {}
        last_nodes: List[UiNode] = []
        while time.time() < deadline:
            try:
                last_tree, last_nodes = self.control.ui_nodes()
                if len(last_nodes) >= min_nodes and (predicate is None or predicate(last_nodes)):
                    return last_tree, last_nodes
                st = self.control.status()
                if not st.get("session_running") and int(st.get("session_rc", -999)) != -999:
                    # 会话已退出，若没有 UI 树则提前结束
                    last_tree, last_nodes = self.control.ui_nodes()
                    if predicate is not None and predicate(last_nodes):
                        return last_tree, last_nodes
                    if int(st.get("session_rc", 0)) != 0:
                        raise E2EError(f"session exited rc={st.get('session_rc')} before UI ready")
                    break
            except E2EError as exc:
                self.artifacts.event("wait_guest_error", error=str(exc))
                raise E2EError(f"guest control lost while waiting for UI: {exc}") from exc
            time.sleep(poll)
        return last_tree, last_nodes

    def collect_diagnostics(self, name: str = "failure") -> Dict[str, Path]:
        out: Dict[str, Path] = {}
        try:
            self.artifacts.save_json(f"{name}_guest_tree.json", self.control.ui_dump_raw())
            out["guest_tree"] = self.artifacts.root / f"{name}_guest_tree.json"
        except Exception as exc:  # noqa: BLE001
            self.artifacts.event("diag_guest_tree_failed", error=str(exc))
        try:
            nodes = self.adb.dump_shell_nodes()
            p = self.artifacts.save_json(
                f"{name}_shell_tree.json",
                [n.to_dict() for n in nodes],
            )
            out["shell_tree"] = p
        except Exception as exc:  # noqa: BLE001
            self.artifacts.event("diag_shell_tree_failed", error=str(exc))
        try:
            out["screenshot"] = self.adb.screenshot(self.artifacts.root / f"{name}.png")
        except Exception as exc:  # noqa: BLE001
            self.artifacts.event("diag_screenshot_failed", error=str(exc))
        try:
            tail = self.control.tail(131072)
            p = self.artifacts.root / f"{name}_session_tail.txt"
            p.write_text(tail, encoding="utf-8")
            out["session_tail"] = p
        except Exception as exc:  # noqa: BLE001
            self.artifacts.event("diag_control_tail_failed", error=str(exc))
        try:
            pulled = self.adb.pull_diag_files(self.artifacts.root, name)
            for k, v in pulled.items():
                out[k.replace(".", "_").replace("-", "_")] = v
        except Exception as exc:  # noqa: BLE001
            self.artifacts.event("diag_pull_log_failed", error=str(exc))
        try:
            lc = self.adb.logcat_tail(600)
            if lc:
                p = self.artifacts.root / f"{name}_logcat.txt"
                p.write_text(lc, encoding="utf-8")
                out["logcat"] = p
        except Exception as exc:  # noqa: BLE001
            self.artifacts.event("diag_logcat_failed", error=str(exc))
        return out

    def tap_guest(self, node: UiNode) -> Dict[str, Any]:
        resp = self.control.tap_xy(node.cx, node.cy)
        self.artifacts.event("tap_guest", node=node.to_dict(), resp=resp)
        return resp

    def tap_shell(self, node: UiNode) -> None:
        self.adb.shell("input", "tap", str(node.cx), str(node.cy), timeout=20)
        self.artifacts.event("tap_shell", node=node.to_dict())

    def close(self) -> None:
        self.control.close()


def cmd_doctor(args: argparse.Namespace) -> int:
    info: Dict[str, Any] = {"python": sys.version.split()[0]}
    try:
        adb = Adb(args.serial)
        info["adb"] = adb.adb
        info["devices"] = adb.devices()
        if info["devices"]:
            info["serial"] = adb.ensure_device()
            info["boot_completed"] = adb.shell("getprop", "sys.boot_completed").strip()
            info["sdk"] = adb.shell("getprop", "ro.build.version.sdk").strip()
            info["abi"] = adb.shell("getprop", "ro.product.cpu.abi").strip()
    except Exception as exc:  # noqa: BLE001
        info["adb_error"] = str(exc)
    if args.apk:
        info["apk_exists"] = Path(args.apk).is_file()
    if args.ipa:
        info["ipa_exists"] = Path(args.ipa).is_file()
    print(json.dumps(info, ensure_ascii=False, indent=2))
    return 0


def cmd_smoke(args: argparse.Namespace) -> int:
    cp = Path(args.artifacts) if args.artifacts else None
    app = BirE2E(adb=Adb(args.serial), artifacts_dir=cp, apk=Path(args.apk) if args.apk else None)
    rc = 0
    try:
        if args.apk:
            app.adb.install_apk(args.apk, reinstall=True)
        app.ensure_shell()
        meta = app.import_ipa(Path(args.ipa), space=args.space, reuse_staged=args.reuse_import) if args.ipa else None
        if meta:
            app.launch_macho(meta, space=args.space, label=args.label)
        else:
            app.adb.start_main()
        tree, nodes = app.wait_guest(timeout=args.timeout, min_nodes=args.min_nodes)
        app.artifacts.save_json("guest_tree.json", tree)
        app.artifacts.save_json("guest_nodes.json", [n.to_dict() for n in nodes])
        if len(nodes) < args.min_nodes:
            diag = app.collect_diagnostics("smoke_failure")
            print(json.dumps({
                "ok": False,
                "error": f"guest UI not ready: nodes={len(nodes)} < {args.min_nodes}",
                "artifacts": str(app.artifacts.root),
                "diagnostics": {k: str(v) for k, v in diag.items()},
            }, ensure_ascii=False, indent=2))
            return 2
        try:
            app.adb.screenshot(app.artifacts.root / "final.png")
        except Exception as exc:  # noqa: BLE001
            app.artifacts.event("screenshot_failed", error=str(exc))
        status = app.control.status() if app.control.sock else {}
        app.artifacts.save_json("status.json", status)
        print(json.dumps({
            "ok": True,
            "node_count": len(nodes),
            "nodes_sample": [n.to_dict() for n in nodes[: args.sample]],
            "status": status,
            "artifacts": str(app.artifacts.root),
        }, ensure_ascii=False, indent=2))
    except Exception as exc:  # noqa: BLE001
        app.artifacts.event("smoke_error", error=str(exc))
        diag = app.collect_diagnostics("smoke_failure")
        print(json.dumps({
            "ok": False,
            "error": str(exc),
            "artifacts": str(app.artifacts.root),
            "diagnostics": {k: str(v) for k, v in diag.items()},
        }, ensure_ascii=False, indent=2))
        rc = 1
    finally:
        app.close()
    return rc


def _print_nodes(nodes: List[UiNode], limit: int = 80) -> None:
    for n in nodes[:limit]:
        flags = []
        if n.clickable: flags.append("click")
        if not n.visible: flags.append("hidden")
        print(f"#{n.id} p={n.parent} d={n.depth} [{n.x},{n.y} {n.w}x{n.h}] "
              f"{n.cls} text={n.text!r} desc={n.desc!r} id={n.resource_id!r} {' '.join(flags)}")


def cmd_dump_guest(args: argparse.Namespace) -> int:
    app = BirE2E(adb=Adb(args.serial), artifacts_dir=Path(args.artifacts) if args.artifacts else None)
    try:
        tree, nodes = app.control.ui_nodes()
        if args.json:
            print(json.dumps(tree, ensure_ascii=False, indent=2))
        else:
            print(f"guest nodes={len(nodes)} key_window={tree.get('key_window')}")
            _print_nodes(nodes, args.limit)
    finally:
        app.close()
    return 0


def cmd_dump_shell(args: argparse.Namespace) -> int:
    adb = Adb(args.serial)
    nodes = adb.dump_shell_nodes()
    if args.json:
        print(json.dumps([n.to_dict() for n in nodes], ensure_ascii=False, indent=2))
    else:
        print(f"shell nodes={len(nodes)}")
        _print_nodes(nodes, args.limit)
    return 0


def cmd_tap_guest(args: argparse.Namespace) -> int:
    app = BirE2E(adb=Adb(args.serial), artifacts_dir=Path(args.artifacts) if args.artifacts else None)
    try:
        tree, nodes = app.control.ui_nodes()
        matches = find_nodes(
            nodes, text=args.text, text_contains=args.contains,
            cls=args.cls, cls_contains=args.cls_contains,
            desc_contains=args.desc_contains, clickable=args.clickable if args.clickable else None,
            case_sensitive=not args.ignore_case,
        )
        if args.index >= len(matches):
            print(json.dumps({"ok": False, "error": "node not found", "node_count": len(nodes)}, ensure_ascii=False))
            return 2
        node = matches[args.index]
        resp = app.tap_guest(node)
        print(json.dumps({"ok": bool(resp.get("ok")), "node": node.to_dict(), "resp": resp}, ensure_ascii=False, indent=2))
        return 0 if resp.get("ok") else 1
    finally:
        app.close()


def cmd_tap_shell(args: argparse.Namespace) -> int:
    adb = Adb(args.serial)
    nodes = adb.dump_shell_nodes()
    matches = find_nodes(
        nodes, text=args.text, text_contains=args.contains,
        desc=args.desc, desc_contains=args.desc_contains,
        resource_id=args.resource_id, cls_contains=args.cls_contains,
        clickable=args.clickable if args.clickable else None,
        case_sensitive=not args.ignore_case,
    )
    if args.index >= len(matches):
        print(json.dumps({"ok": False, "error": "shell node not found", "node_count": len(nodes)}, ensure_ascii=False))
        return 2
    n = matches[args.index]
    out = adb.shell("input", "tap", str(n.cx), str(n.cy), timeout=20)
    print(json.dumps({"ok": True, "node": n.to_dict(), "output": out}, ensure_ascii=False, indent=2))
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Berry IPA Runtime E2E driver")
    ap.add_argument("--serial", default=None, help="adb device serial")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("doctor", help="检查 adb/设备/文件")
    p.add_argument("--apk")
    p.add_argument("--ipa")
    p.set_defaults(func=cmd_doctor)

    p = sub.add_parser("smoke", help="安装/启动 APK，导入 IPA 并等待客人 UI 树")
    p.add_argument("--apk", default=None)
    p.add_argument("--ipa", required=True)
    p.add_argument("--label", default=None)
    p.add_argument("--space", default="default")
    p.add_argument("--timeout", type=float, default=40.0)
    p.add_argument("--reuse-import", action="store_true", help="复用设备上已上传的 e2e_import.ipa")
    p.add_argument("--min-nodes", type=int, default=1)
    p.add_argument("--sample", type=int, default=20)
    p.add_argument("--artifacts", default=None)
    p.set_defaults(func=cmd_smoke)

    p = sub.add_parser("dump-guest", help="输出客人 App 的结构化 UI 树")
    p.add_argument("--json", action="store_true")
    p.add_argument("--limit", type=int, default=80)
    p.add_argument("--artifacts", default=None)
    p.set_defaults(func=cmd_dump_guest)

    p = sub.add_parser("dump-shell", help="输出 Android 壳层 uiautomator 节点")
    p.add_argument("--json", action="store_true")
    p.add_argument("--limit", type=int, default=80)
    p.set_defaults(func=cmd_dump_shell)

    p = sub.add_parser("tap-guest", help="按条件定位客人节点并注入点击")
    p.add_argument("--text")
    p.add_argument("--contains")
    p.add_argument("--cls")
    p.add_argument("--cls-contains")
    p.add_argument("--desc-contains")
    p.add_argument("--clickable", action="store_true")
    p.add_argument("--ignore-case", action="store_true")
    p.add_argument("--index", type=int, default=0)
    p.add_argument("--artifacts", default=None)
    p.set_defaults(func=cmd_tap_guest)

    p = sub.add_parser("tap-shell", help="定位 Android 壳层节点并通过 adb input tap 点击")
    p.add_argument("--text")
    p.add_argument("--contains")
    p.add_argument("--desc")
    p.add_argument("--desc-contains")
    p.add_argument("--resource-id")
    p.add_argument("--cls-contains")
    p.add_argument("--clickable", action="store_true")
    p.add_argument("--ignore-case", action="store_true")
    p.add_argument("--index", type=int, default=0)
    p.set_defaults(func=cmd_tap_shell)

    args = ap.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
