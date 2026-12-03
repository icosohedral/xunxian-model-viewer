#!/usr/bin/env python3
"""寻仙原生模型查看器的网页操作界面。

在 127.0.0.1:47811 上开一个本地网页，网页上可以一键启动游戏（停在登录界面，不登录），
选一张地图当背景，搜索 cha_pic 表、点一下就把模型放进游戏，再点按钮播动作、拖滑块转身缩放。
命令通过 47810 端口转给游戏里的 gcchat.so 插件执行。

    .venv/bin/python server.py          # 或者双击「寻仙模型查看器.command」
"""

from __future__ import annotations

import json
import os
import re
import socket
import subprocess
import sys
import threading
import time
import urllib.request
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from xxviewer import DEFAULT_CLIENT, load_cha_pic, load_maps  # noqa: E402

WEB_PORT = int(os.environ.get("XXVIEWER_WEB_PORT", 47811))
# 设 XXVIEWER_LAN=1 或加 --lan：对局域网开放（手机能访问）。网页没有登录，只在可信网络里用
LAN = os.environ.get("XXVIEWER_LAN") == "1" or "--lan" in sys.argv
PLUGIN_PORT = int(os.environ.get("XXVIEWER_PORT", 47810))
CLIENT = Path(os.environ.get("XXVIEWER_CLIENT", DEFAULT_CLIENT))
WINE = "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wine"
BOTTLE = "Xunxian64"
FILM_DIR = CLIENT / "film"

CATEGORIES = {
    "zj": "主角 / NPC",
    "gw": "怪物",
    "dw": "动物",
    "ys": "野兽",
    "jw": "静物",
    "ts": "特殊 / 粒子",
    "dh": "动画",
}


def build_rows() -> list[dict]:
    rows = []
    for r in load_cha_pic(CLIENT):
        if not r["path"]:
            continue
        m = re.match(r"(?:special|share)\\([a-z]+)_", r["path"])
        cat = m.group(1) if m and m.group(1) in CATEGORIES else "other"
        rows.append({**r, "cat": cat})
    return rows


ROWS = build_rows()
ROW_BY_ID = {r["id"]: r for r in ROWS}
MAPS = load_maps(CLIENT)
MAP_BY_NAME = {m["name"]: m for m in MAPS}


class Plugin:
    """到游戏插件的长连接；断了就在下一条命令时重连。插件一次只服务一个客户端。"""

    def __init__(self):
        self.lock = threading.Lock()
        self.sock = None
        self.file = None

    def _connect(self):
        self.sock = socket.create_connection(("127.0.0.1", PLUGIN_PORT), timeout=1.5)
        self.sock.settimeout(15)
        self.file = self.sock.makefile("rb")
        self.file.readline()  # READY

    def _close(self):
        try:
            if self.sock:
                self.sock.close()
        finally:
            self.sock = None
            self.file = None

    def send(self, line: str, timeout: float = 15) -> str:
        with self.lock:
            for attempt in range(2):
                try:
                    if not self.sock:
                        self._connect()
                    self.sock.settimeout(timeout)
                    self.sock.sendall(line.encode("gbk", "replace") + b"\n")
                    out = []
                    while True:
                        raw = self.file.readline()
                        if not raw:
                            raise ConnectionError("插件断开")
                        text = raw.decode("utf-8", "replace").rstrip("\n")
                        if text == ".":
                            return "\n".join(out)
                        out.append(text)
                except (OSError, ConnectionError):
                    self._close()
                    if attempt == 1:
                        raise ConnectionError("连不上游戏插件（游戏没开，或者还没加载完）")
        raise ConnectionError("连不上游戏插件")


PLUGIN = Plugin()


def game_pid() -> int | None:
    # 只认 wine 里的进程（命令行以 Windows 盘符开头），免得匹配到命令行里恰好带这个词的 shell
    r = subprocess.run(["pgrep", "-f", r"^[A-Za-z]:\\.*tty3d\.exe"], capture_output=True, text=True)
    pids = r.stdout.split()
    return int(pids[0]) if pids else None


def game_running() -> bool:
    return game_pid() is not None


def bring_game_front() -> bool:
    """macOS 会让被完全挡住的窗口几乎停止刷新，游戏主循环跟着卡住，所以要让游戏窗口露出来。"""
    pid = game_pid()
    if not pid:
        return False
    script = f'tell application "System Events" to set frontmost of (first process whose unix id is {pid}) to true'
    return subprocess.run(["osascript", "-e", script], capture_output=True).returncode == 0


def front_when_started():
    for _ in range(40):
        if game_pid():
            time.sleep(4)
            bring_game_front()
            return
        time.sleep(1)


def launch_game(film: str) -> str:
    """film 为空：停在登录界面（服务器地址指向本机一个不存在的端口，不会连外网），之后用 loadmap 载入地图；
    否则用录像模式进入游戏画面。"""
    if game_running():
        return "游戏已经在运行"
    if film:
        if not re.fullmatch(r"[\w.\-]+\.tf", film):
            raise ValueError("录像文件名只能含字母、数字、点、横线")
        if not (FILM_DIR / film).is_file():
            raise ValueError(f"找不到录像 film/{film}")
        args = b"-film " + film.encode("ascii")
    else:
        args = b'-g "127.0.0.1:1,local"'
    bat = CLIENT / "launcher" / "view_models.bat"
    bat.write_bytes(b'@echo off\r\ncd /d "%~dp0.."\r\nstart "" "release\\tty3d.exe" ' + args + b"\r\n")
    subprocess.Popen(
        [WINE, "--bottle", BOTTLE, "--workdir", str(CLIENT), "cmd", "/c", r"launcher\view_models.bat"],
        cwd=CLIENT, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True,
    )
    threading.Thread(target=front_when_started, daemon=True).start()
    return "正在启动游戏，大约 10～20 秒" + ("进入录像画面" if film else "后停在登录界面，然后选地图")


def parse_models(text: str) -> list[dict]:
    models = []
    for line in text.splitlines()[1:]:
        m = re.match(r"([* ]) (xxv_\d+)\s+(\S+)\s+\(([-\d.]+) ([-\d.]+) ([-\d.]+)\)", line)
        if m:
            models.append({"current": m.group(1) == "*", "name": m.group(2), "path": m.group(3),
                           "pos": [float(m.group(i)) for i in (4, 5, 6)]})
    return models


# 动画“重复”表（xx01、sw01 其实就是 gjxx01 这种）来自动画演示页的模型目录，
# 演示页没开就读不到，界面上就只显示动画总数、不提供“隐藏重复”
CATALOG_URL = os.environ.get("XXV_CATALOG_URL", "http://localhost:5173/model-catalog.json")
_catalog: dict = {"at": 0.0, "aliases": None}


def anim_aliases(model_id: str) -> dict | None:
    now = time.time()
    if now - _catalog["at"] > 60 or (_catalog["aliases"] is None and now - _catalog["at"] > 5):
        _catalog["at"] = now
        try:
            with urllib.request.urlopen(CATALOG_URL, timeout=2) as r:
                models = json.load(r).get("models", [])
            _catalog["aliases"] = {m["id"]: m.get("animationAliases") or {} for m in models if "id" in m}
        except Exception:
            _catalog["aliases"] = None
    table = _catalog["aliases"]
    return None if table is None or model_id not in table else table[model_id]


def api(path: str, body: dict) -> dict:
    if path == "/api/status":
        running = game_running()
        ready, scene, info, cur_map = False, False, "", ""
        if running:
            try:
                info = PLUGIN.send("info")
                ready = not info.startswith("ERR 主线程")   # 插件连得上、主循环在跑
                scene = info.startswith("OK")
                m = re.search(r"地图 (\S+)", info)
                cur_map = m.group(1) if m and m.group(1) in MAP_BY_NAME else ""
            except ConnectionError as exc:
                info = str(exc)
        films = sorted(p.name for p in FILM_DIR.glob("*.tf")) if FILM_DIR.is_dir() else []
        return {"running": running, "ready": ready, "scene": scene, "map": cur_map, "info": info, "films": films}
    if path == "/api/maps":
        return {"maps": MAPS}
    if path == "/api/loadmap":
        m = MAP_BY_NAME.get(str(body.get("name", "")))
        if not m:
            raise ValueError("没有这张地图")
        # 大地图要载入很久（中原 233 块约 3 分钟），这里多等一会儿
        text = PLUGIN.send(f"loadmap {m['name']} {m['x']} {m['z']}", timeout=600)
        if text.startswith("OK") and "游戏内面板" not in text:   # 有游戏内地图面板时界面保持显示
            PLUGIN.send("ui 0")
        return {"text": text}
    if path == "/api/rows":
        return {"rows": ROWS, "categories": CATEGORIES}
    if path == "/api/launch":
        return {"text": launch_game(body.get("film", ""))}
    if path == "/api/front":
        if not bring_game_front():
            raise ValueError("游戏没在运行，或者没有权限切换窗口")
        return {"text": "已把游戏窗口切到前面"}
    if path == "/api/spawn":
        row = ROW_BY_ID.get(int(body["id"]))
        if not row:
            raise ValueError("没有这个编号")
        scale = body.get("scale") or row["scale"]
        cmd = f"spawn {row['path']} {float(scale):g} {row['type']}"
        if row["equip"] and body.get("equip", True):
            cmd += f" {row['equip']}"
        return {"text": PLUGIN.send(cmd)}
    if path == "/api/models":
        return {"models": parse_models(PLUGIN.send("list"))}
    if path == "/api/anims":
        text = PLUGIN.send("anims")
        lines = text.splitlines()
        if not lines or not lines[0].startswith("OK"):
            raise ValueError(text)
        return {"anims": [x.strip() for x in lines[1:] if x.strip()]}
    if path == "/api/aliases":
        return {"aliases": anim_aliases(str(body.get("id", "")))}
    if path == "/api/cmd":
        cmd = str(body.get("cmd", "")).strip()
        if not cmd or "\n" in cmd:
            raise ValueError("命令不能为空")
        return {"text": PLUGIN.send(cmd)}
    raise KeyError(path)


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):  # 不刷屏
        pass

    def _send(self, code: int, data: bytes, ctype: str):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if self.path in ("/", "/index.html"):
            self._send(200, (HERE / "ui.html").read_bytes(), "text/html; charset=utf-8")
        elif self.path.startswith("/api/"):
            self._api({})
        else:
            self._send(404, b"not found", "text/plain")

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        try:
            body = json.loads(self.rfile.read(n) or b"{}")
        except json.JSONDecodeError:
            body = {}
        self._api(body)

    def _api(self, body: dict):
        # 只接受本机页面发来的请求，防止别的网站借浏览器操作游戏
        origin = self.headers.get("Origin")
        allowed = (f"http://127.0.0.1:{WEB_PORT}", f"http://localhost:{WEB_PORT}")
        if LAN:   # 对局域网开放时，页面是从哪个地址打开的，就认哪个地址
            allowed += (f"http://{self.headers.get('Host', '')}",)
        if origin and origin not in allowed:
            self._send(403, b"{}", "application/json")
            return
        try:
            result = {"ok": True, **api(self.path.split("?")[0], body)}
            code = 200
        except KeyError:
            result, code = {"ok": False, "error": "没有这个接口"}, 404
        except (ConnectionError, ValueError) as exc:
            result, code = {"ok": False, "error": str(exc)}, 200
        self._send(code, json.dumps(result, ensure_ascii=False).encode(), "application/json; charset=utf-8")


def main():
    server = ThreadingHTTPServer(("0.0.0.0" if LAN else "127.0.0.1", WEB_PORT), Handler)
    url = f"http://127.0.0.1:{WEB_PORT}/"
    print(f"模型查看器界面：{url}（关掉这个窗口就停止）")
    if LAN:
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as t:
                t.connect(("10.255.255.255", 1))
                print(f"局域网（手机）打开：http://{t.getsockname()[0]}:{WEB_PORT}/  （同一网络的人都能控制，只在可信网络用）")
        except OSError:
            pass
    if "--no-browser" not in sys.argv:
        threading.Timer(0.5, lambda: webbrowser.open(url)).start()
    server.serve_forever()


if __name__ == "__main__":
    main()
