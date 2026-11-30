#!/usr/bin/env python3
"""寻仙原生模型查看器的命令行客户端。

连到游戏里 gcchat.so 插件开的 127.0.0.1:47810，把命令一行一行发过去。
除了插件自己的命令（输入 help 查看），还支持：

    find <关键字>        在 cha_pic 表里按名字、路径搜索
    pic <编号> [缩放]     按 cha_pic 编号建模型（自动带上表里的缩放和装备）

cha_pic 表第一次用时从 mb.dpk 解出来，缓存在本目录的 cha_pic.txt。
需要用项目的 .venv 运行（解包依赖 pycryptodome）：

    .venv/bin/python xxviewer.py
    .venv/bin/python xxviewer.py pic 5      # 只执行一条命令
"""

from __future__ import annotations

import argparse
import os
import socket
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "tools"))

DEFAULT_CLIENT = HERE.parent / "xunxian_standalone/client/MhXunxian"
CACHE = HERE / "cha_pic.txt"


def load_cha_pic(client_dir: Path) -> list[dict]:
    if not CACHE.exists():
        from unpack import DpkReader  # noqa: E402  只在需要时导入

        with DpkReader(client_dir / "mb.dpk") as reader:
            for entry in reader.read_entries():
                if entry.path == "object/cha_pic.txt":
                    CACHE.write_bytes(reader.extract(entry))
                    break
            else:
                raise SystemExit("mb.dpk 里没有 object/cha_pic.txt")
    rows = []
    for line in CACHE.read_bytes().decode("gbk", "replace").splitlines():
        cols = line.split("\t")
        if len(cols) < 5 or not cols[1].strip().isdigit():
            continue
        rows.append({
            "name": cols[0].strip(),
            "id": int(cols[1]),
            "path": cols[2].strip(),
            "equip": cols[3].strip(),
            "scale": cols[4].strip() or "1",
            "type": cols[11].strip() if len(cols) > 11 and cols[11].strip().isdigit() else "1",
        })
    fill_default_outfits(rows)
    return rows


def fill_default_outfits(rows: list[dict]) -> None:
    """主角类模型（类型 3）身体全靠装备拼，表里没写装备的行放进去看不见。
    给这些行补上同一个身体（同一个 cct）编号最小的、有装备的那一行的装备，并标上 default_equip。"""
    outfit: dict[str, str] = {}
    for r in sorted(rows, key=lambda r: r["id"]):
        if r["type"] == "3" and r["equip"]:
            outfit.setdefault(r["path"].lower(), r["equip"])
    for r in rows:
        if r["type"] == "3" and not r["equip"] and r["path"].lower() in outfit:
            r["equip"] = outfit[r["path"].lower()]
            r["default_equip"] = True


MAPS_CACHE = HERE / "maps.json"
UNIT = 1024.0  # 地形块边长：只有一块的地图 playerbegin 也能到 976，scn_info 第 10、11 列是每边块数


def _utf16_or_utf8(raw: bytes) -> str:
    if raw[:2] in (b"\xff\xfe", b"\xfe\xff"):
        return raw.decode("utf-16", "replace")
    return raw.decode("utf-8", "replace")


def load_maps(client_dir: Path) -> list[dict]:
    """可载入的地图：scn 下有 unitlist.xml 的目录。中文名取 mb.dpk 的 scn/scn_info.txt 第 19 列，
    初始位置取 mark.xml 里的 playerbegin，没有就取地形块的中心。结果缓存在 maps.json。"""
    import json
    import re

    if MAPS_CACHE.exists():
        return json.loads(MAPS_CACHE.read_text("utf-8"))
    from unpack import DpkReader  # noqa: E402

    names: dict[str, str] = {}
    with DpkReader(client_dir / "mb.dpk") as reader:
        for entry in reader.read_entries():
            if entry.path == "scn/scn_info.txt":
                for line in reader.extract(entry).decode("gbk", "replace").splitlines():
                    cols = line.split("\t")
                    if len(cols) > 18 and cols[18].strip():
                        names.setdefault(cols[0].strip(), cols[18].strip())
                break

    files: dict[str, dict[str, bytes]] = {}
    # update.dpk 里的文件优先于 resource.dpk（游戏也是这样覆盖的）
    for dpk in ("resource.dpk", "update.dpk"):
        if not (client_dir / dpk).exists():
            continue
        with DpkReader(client_dir / dpk) as reader:
            for entry in reader.read_entries():
                m = re.fullmatch(r"scn/([a-z0-9_]+)/(unitlist|mark)\.xml", entry.path)
                if m:
                    files.setdefault(m.group(1), {})[m.group(2)] = reader.extract(entry)

    maps = []
    for name, f in sorted(files.items()):
        if "unitlist" not in f:
            continue
        units = re.findall(r"<XIndex>(-?\d+)</XIndex>\s*<ZIndex>(-?\d+)</ZIndex>", _utf16_or_utf8(f["unitlist"]))
        if not units:
            continue
        xs = [int(u[0]) for u in units]
        zs = [int(u[1]) for u in units]
        x = (min(xs) + max(xs) + 1) / 2 * UNIT
        z = (min(zs) + max(zs) + 1) / 2 * UNIT
        if "mark" in f:
            m = re.search(r"<Alias>playerbegin</Alias>.*?<Pos>\{([-\d.]+),[-\d.]+,([-\d.]+)\}</Pos>",
                          _utf16_or_utf8(f["mark"]), re.S)
            if m:
                x, z = float(m.group(1)), float(m.group(2))
        maps.append({"name": name, "cn": names.get(name, ""), "x": round(x, 1), "z": round(z, 1),
                     "units": len(units)})
    MAPS_CACHE.write_text(json.dumps(maps, ensure_ascii=False, indent=0), "utf-8")
    return maps


class Conn:
    def __init__(self, host: str, port: int):
        self.sock = socket.create_connection((host, port), timeout=30)
        self.file = self.sock.makefile("rb")
        self.file.readline()  # READY

    def send(self, line: str) -> str:
        self.sock.sendall(line.encode("gbk", "replace") + b"\n")
        out = []
        while True:
            raw = self.file.readline()
            if not raw:
                raise ConnectionError("插件断开了")
            text = raw.decode("utf-8", "replace").rstrip("\n")
            if text == ".":
                return "\n".join(out)
            out.append(text)


def handle(conn: Conn, rows: list[dict], line: str) -> str:
    parts = line.split()
    if not parts:
        return ""
    if parts[0] == "find":
        key = " ".join(parts[1:]).lower()
        hits = [r for r in rows if key in r["name"].lower() or key in r["path"].lower()]
        lines = [f"{r['id']:>6}  {r['name']}  {r['path']}" for r in hits[:50]]
        if len(hits) > 50:
            lines.append(f"……共 {len(hits)} 条，只显示前 50 条")
        return "\n".join(lines) or "没找到"
    if parts[0] == "pic":
        if len(parts) < 2 or not parts[1].isdigit():
            return "用法：pic <编号> [缩放]"
        row = next((r for r in rows if r["id"] == int(parts[1])), None)
        if not row:
            return f"cha_pic 里没有编号 {parts[1]}"
        scale = parts[2] if len(parts) > 2 else row["scale"]
        cmd = f"spawn {row['path']} {scale} {row['type']}"
        if row["equip"]:
            cmd += f" {row['equip']}"
        return f"{row['name']}\n" + conn.send(cmd)
    return conn.send(line)


def main() -> None:
    ap = argparse.ArgumentParser(description="寻仙原生模型查看器客户端")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=int(os.environ.get("XXVIEWER_PORT", 47810)))
    ap.add_argument("--client", type=Path, default=DEFAULT_CLIENT, help="客户端目录（含 mb.dpk）")
    ap.add_argument("command", nargs="*", help="只执行这一条命令就退出")
    args = ap.parse_args()

    rows = load_cha_pic(args.client)
    conn = Conn(args.host, args.port)
    if args.command:
        print(handle(conn, rows, " ".join(args.command)))
        return
    try:
        import readline  # noqa: F401  让输入支持方向键和历史
    except ImportError:
        pass
    print(f"已连上，cha_pic 共 {len(rows)} 条。输入 help 查看命令，find/pic 查表建模型，Ctrl-D 退出。")
    while True:
        try:
            line = input("xxviewer> ")
        except EOFError:
            print()
            return
        try:
            out = handle(conn, rows, line)
        except ConnectionError as exc:
            print(exc)
            return
        if out:
            print(out)


if __name__ == "__main__":
    main()
