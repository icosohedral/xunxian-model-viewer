#!/usr/bin/env python3
"""把游戏内地图面板装进客户端。

改动（都在 resource.dpk 的 gui/ 下）：
  - 新增 group/xxviewer/xxviewer.xml、xxviewer.cc：地图面板 group:xxviewer，默认隐藏；
  - section/user_entry/user_entry.xml 加一行把面板挂进登录界面（界面的 section 是 tty_gui.dll 里写死的，不能新增）；
  - client/script/ui.c 末尾加 XXV_Poll / XXV_Show / XXV_SetMap 三个函数，插件通过它们和面板通信。
另外写 release/xxviewer_maps.txt（地图名和初始坐标，顺序和面板一致），插件按编号查。

    .venv/bin/python native_ui.py build      # 只生成到 build/native_ui/，不碰客户端
    .venv/bin/python native_ui.py loose      # 以散文件写到客户端目录 gui/ 下（测试客户端是否优先读散文件）
    .venv/bin/python native_ui.py install    # 写进 resource.dpk（原版备份在 backup/resource.dpk.bak）
    .venv/bin/python native_ui.py restore    # 用 backup/resource.dpk.bak 还原 resource.dpk（备份保留）
"""

from __future__ import annotations
import re

import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(HERE))
from unpack import DpkReader  # noqa: E402
from xxviewer import DEFAULT_CLIENT, load_cha_pic, load_maps  # noqa: E402

CLIENT = Path(os.environ.get("XXVIEWER_CLIENT", DEFAULT_CLIENT))
RESOURCE = CLIENT / "resource.dpk"
BACKUP = CLIENT / "backup" / "resource.dpk.bak"  # 原版 resource.dpk，安装和还原都靠它
BUILD = HERE / "build" / "native_ui"
NROWS = 12
MARK = "XXV_Poll"

LOGIN = "gui/section/user_entry/user_entry.xml"
UI_C = "gui/client/script/ui.c"
SECT_XML = "gui/group/xxviewer/xxviewer.xml"
SECT_CC = "gui/group/xxviewer/xxviewer.cc"

LOGIN_LINE = '\r\n  <!-- 模型查看器的游戏内地图面板（gcchat.so 插件打开），见 /group/xxviewer -->\r\n  <panel config="/group/xxviewer/xxviewer.xml"/>\r\n'
UI_C_ADD = (
    "\r\n"
    "// ---- 模型查看器（gcchat.so 插件）的游戏内地图面板，见 group/xxviewer ----\r\n"
    "int XXV_Poll()\r\n"
    "{\r\n"
    "\tif( ui.find_control( L\"group:xxviewer\" ) == NULL ) return -1;\r\n"
    "\tvoid* r = ui.invoke_p( L\"ui_xxviewer\", L\"void* xxv_poll()\" );\r\n"
    "\treturn <int>(r);\r\n"
    "}\r\n"
    "\r\n"
    "void XXV_Show( int iMode )\r\n"
    "{\r\n"
    "\tui.invoke( L\"ui_xxviewer\", L\"void xxv_show(void*)\", <void*>(iMode) );\r\n"
    "}\r\n"
    "\r\n"
    "void XXV_Loading( int iIdx )\r\n"
    "{\r\n"
    "\tui.invoke( L\"ui_xxviewer\", L\"void xxv_loading(void*)\", <void*>(iIdx) );\r\n"
    "}\r\n"
    "\r\n"
    "void XXV_Progress( int n )\r\n"
    "{\r\n"
    "\tui.invoke( L\"ui_xxviewer\", L\"void xxv_progress(void*)\", <void*>(n) );\r\n"
    "}\r\n"
    "\r\n"
    "int XXV_PollChar()\r\n"
    "{\r\n"
    "\tif( ui.find_control( L\"group:xxviewer\" ) == NULL ) return -1;\r\n"
    "\tvoid* r = ui.invoke_p( L\"ui_xxviewer\", L\"void* xxc_poll()\" );\r\n"
    "\treturn <int>(r);\r\n"
    "}\r\n"
    "\r\n"
    "void XXV_CharDone( int iIdx )\r\n"
    "{\r\n"
    "\tui.invoke( L\"ui_xxviewer\", L\"void xxc_done(void*)\", <void*>(iIdx) );\r\n"
    "}\r\n"
    "\r\n"
    "int XXV_PollMenu()\r\n"
    "{\r\n"
    "\tif( ui.find_control( L\"group:xxviewer\" ) == NULL ) return -1;\r\n"
    "\tvoid* r = ui.invoke_p( L\"ui_xxviewer\", L\"void* xxm_poll()\" );\r\n"
    "\treturn <int>(r);\r\n"
    "}\r\n"
    "\r\n"
    "void XXV_Menu( int iV )\r\n"
    "{\r\n"
    "\tui.invoke( L\"ui_xxviewer\", L\"void xxm_show(void*)\", <void*>(iV) );\r\n"
    "}\r\n"
    "\r\n"
    "void XXV_Anim( int iV )\r\n"
    "{\r\n"
    "\tui.invoke( L\"ui_xxviewer\", L\"void xxa_put(void*)\", <void*>(iV) );\r\n"
    "}\r\n"
    "\r\n"
    "void XXV_Head( int iV )\r\n"
    "{\r\n"
    "\tui.invoke( L\"ui_xxviewer\", L\"void xxs_head(void*)\", <void*>(iV) );\r\n"
    "}\r\n"
    "\r\n"
    "void XXV_SetMap( int iIdx )\r\n"
    "{\r\n"
    "\tui.invoke( L\"ui_xxviewer\", L\"void xxv_set_map(void*)\", <void*>(iIdx) );\r\n"
    "}\r\n"
)


def ordered_maps() -> list[dict]:
    """和网页一样：有中文名的在前，再按地形块数从小到大。"""
    maps = load_maps(CLIENT)
    return sorted(maps, key=lambda m: (not m["cn"], m["units"], m["name"]))


def loading_images() -> dict[str, str]:
    """scn_info 第 37 列（下标 36，游戏里的 ScnInfo_Loading）：切换场景时随机选的载入图，用 * 分隔。"""
    with DpkReader(CLIENT / "mb.dpk") as reader:
        for e in reader.read_entries():
            if e.path == "scn/scn_info.txt":
                out = {}
                for line in reader.extract(e).decode("gb18030", "replace").splitlines():
                    cols = line.split("\t")
                    if len(cols) > 36 and cols[36].strip():
                        out.setdefault(cols[0].strip(), cols[36].strip())
                return out
    return {}


def label(m: dict, images: dict[str, str] | None = None) -> str:
    text = f"{m['cn']}  {m['name']}" if m["cn"] else m["name"]
    text = text.replace("|", "/").replace("~", "-").replace('"', "'").replace("\\", "/")
    img = (images or {}).get(m["name"], "")
    return f"{text}~{img}" if img else text


def original(paths: list[str], source: Path) -> dict[str, bytes]:
    with DpkReader(source) as reader:
        entries = {e.path: e for e in reader.read_entries()}
        missing = [p for p in paths if p not in entries]
        if missing:
            raise SystemExit(f"{source.name} 里没有 {missing}")
        return {p: reader.extract(entries[p]) for p in paths}


def short_name(r: dict, limit: int = 46) -> str:
    """面板一行显示的名字：只留中文名，去掉末尾的拼音目录名（如 _gw_hslaige_005），太长的截断加省略号。
    编号和目录名不显示，但仍在搜索关键字里。"""
    import re
    import unicodedata
    name = r["name"].strip()
    short = re.sub(r"[_\s]*[A-Za-z][A-Za-z0-9_]*$", "", name).rstrip("_ ")
    if short:
        name = short
    width = lambda t: sum(2 if unicodedata.east_asian_width(c) in "WF" else 1 for c in t)
    if width(name) > limit:
        while name and width(name + "…") > limit:
            name = name[:-1]
        name += "…"
    return name or f"#{r['id']}"


def anim_labels() -> str:
    """动作名的中文说明，做成面板 XML 里隐藏的 label：
    xxa_n_<完整动作名>（来自游戏的 spr_list：注释，加上“喜/怒/哀”这一列），
    xxa_h_<字母前缀>（来自 action-prefix-notes.json，完整名查不到时用）。"""
    import json
    from xml.sax.saxutils import quoteattr
    data = HERE / "native_ui/data"
    out, seen = [], set()
    for line in (data / "spr_list.txt").read_text("utf-8").splitlines()[1:]:
        cols = line.split("\t")
        if len(cols) < 5:
            continue
        name, note = cols[1].strip().lower(), cols[4].strip()
        mood = cols[5].strip() if len(cols) > 5 else ""
        if not name or not note or not re.fullmatch(r"[a-z0-9_]+", name) or name in seen:
            continue
        seen.add(name)
        if mood and mood != "正常":
            note += "·" + mood
        out.append(f'    <label name="xxa_n_{name}" text={quoteattr(note)}/>')
    prefixes = json.loads((data / "action-prefix-notes.json").read_text("utf-8"))["prefixes"]
    for k, v in prefixes.items():
        out.append(f'    <label name="xxa_h_{k}" text={quoteattr(v)}/>')
    return "\n".join(out)


def build(source: Path) -> dict[str, bytes]:
    raw = original([LOGIN, UI_C], source)
    if MARK.encode() in raw[UI_C]:
        raise SystemExit(f"{source.name} 里的 ui.c 已经装过地图面板；要重装请先 restore")

    login = raw[LOGIN]
    bom = login.startswith(b"\xef\xbb\xbf")
    t = login.decode("utf-8-sig")
    if t.count("<control>") != 1 or t.count("</control>") != 1:
        raise SystemExit("user_entry.xml 里找不到唯一的 <control>")
    # 原有内容包进 xxv_login（脚本里的 ui_control 没法遍历子控件，只能按名字藏），面板放在它前面
    t = t.replace("<control>", "<control>" + LOGIN_LINE +
                  '  <panel name="xxv_login" align="xy" isolate_align="true">\r\n', 1)
    t = t.replace("</control>", "  </panel>\r\n</control>", 1)
    new_login = (b"\xef\xbb\xbf" if bom else b"") + t.encode("utf-8")

    new_ui_c = raw[UI_C].rstrip(b"\r\n") + b"\r\n" + UI_C_ADD.encode("gb18030")

    maps = ordered_maps()
    rows = "\n".join(
        f'      <image_button name="xxv_row_{i}" text="" align="y1" size="0,28" margin="0,2,0,0" '
        f'visible="false" text_color="#FFFFFFFF" reference="cmn_btn_fill" on_click="xxviewer.on_row"/>'
        for i in range(NROWS))
    xml = (HERE / "native_ui/xxviewer.xml").read_text("utf-8").replace("@@ROWS@@", rows)
    cc = (HERE / "native_ui/xxviewer.cc").read_text("utf-8")
    # 地图名放进 XML 里隐藏的 label（脚本源码里的中文会被按非中文代码页读坏），每个 label 放 30 张
    from xml.sax.saxutils import quoteattr
    images = loading_images()
    names = [label(m, images) for m in maps]
    groups = ["|".join(names[i:i + 30]) + ("|" if i + 30 < len(names) else "") for i in range(0, len(names), 30)]
    data = "\n".join(f'    <label name="xxv_data_{i}" text={quoteattr(g)}/>' for i, g in enumerate(groups))
    xml = xml.replace("@@DATA@@", data)
    cc = cc.replace("@@NDATA@@", str(len(groups))).replace("@@NROWS@@", str(NROWS))

    # 角色表：显示名、搜索关键字、分类各自分段放进隐藏 label，每段 300 行
    chars = char_rows()
    disp = [clean(short_name(r)) for r in chars]
    keys = [clean(f"{r['name']} {r['base']} #{r['id']}#").lower() for r in chars]
    cats = [str(r["cat"]) for r in chars]
    n = (len(chars) + 299) // 300
    def chunks(items, prefix):
        out = []
        for i in range(n):
            part = "|".join(items[i * 300:(i + 1) * 300]) + ("|" if i < n - 1 else "")
            out.append(f'    <label name="{prefix}_{i}" text={quoteattr(part)}/>')
        return out
    xml = xml.replace("@@ANIMDATA@@", anim_labels())
    xml = xml.replace("@@CDATA@@", "\n".join(chunks(disp, "xxc_d") + chunks(keys, "xxc_k") + chunks(cats, "xxc_c")))
    crows = "\n".join(
        f'      <image_button name="xxc_row_{i}" text="" align="y1" size="0,28" margin="0,2,0,0" '
        f'visible="false" text_color="#FFFFFFFF" reference="cmn_btn_fill" on_click="xxviewer.on_char_row"/>'
        for i in range(NROWS))
    xml = xml.replace("@@CROWS@@", crows)
    cc = cc.replace("@@CNDATA@@", str(n))

    return {
        LOGIN: new_login,
        UI_C: new_ui_c,
        SECT_XML: xml.replace("\n", "\r\n").encode("utf-8"),
        SECT_CC: cc.replace("\n", "\r\n").encode("gb18030"),
    }


CHAR_CATS = {"zj": 1, "gw": 2, "dw": 3, "ys": 4, "jw": 5, "ts": 6, "dh": 7}


def char_rows() -> list[dict]:
    """cha_pic 表里有模型路径的行，顺序和 release/xxviewer_chars.txt 一致（插件按编号查）。"""
    import re
    rows = []
    for r in load_cha_pic(CLIENT):
        if not r["path"] or any(c in r["path"] + r["equip"] for c in "\t\n"):
            continue
        m = re.match(r"(?:special|share)\\([a-z]+)_", r["path"])
        cat = CHAR_CATS.get(m.group(1), 8) if m else 8
        base = r["path"].split("\\")[-1].rsplit(".", 1)[0]
        rows.append({**r, "cat": cat, "base": base})
    return rows


def clean(text: str) -> str:
    return text.replace("|", "/").replace('"', "'").replace("\\", "/")


def write_char_table() -> Path:
    path = CLIENT / "release" / "xxviewer_chars.txt"
    lines = [f"{r['path']}\t{float(r['scale'] or 1):g}\t{r['type']}\t{r['equip']}" for r in char_rows()]
    path.write_text("\n".join(lines) + "\n", "utf-8")
    return path


def write_map_table() -> Path:
    path = CLIENT / "release" / "xxviewer_maps.txt"
    lines = [f"{m['name']} {m['x']} {m['z']}" for m in ordered_maps()]
    path.write_text("\n".join(lines) + "\n", "ascii")
    return path


def game_running() -> bool:
    r = subprocess.run(["pgrep", "-f", r"^[A-Za-z]:\\.*tty3d\.exe"], capture_output=True, text=True)
    return bool(r.stdout.strip())


def dump(files: dict[str, bytes], root: Path) -> None:
    for name, data in files.items():
        p = root / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
        print("  ", p)


def install() -> None:
    from dpk_append import append_entries  # noqa: E402

    if game_running():
        raise SystemExit("先退出游戏再安装")
    source = BACKUP if BACKUP.exists() else RESOURCE
    files = build(source)
    if not BACKUP.exists():
        # APFS 上 cp -c 是写时复制，不占额外空间、瞬间完成
        BACKUP.parent.mkdir(exist_ok=True)
        subprocess.run(["cp", "-c", str(RESOURCE), str(BACKUP)], check=True)
        print("已备份", BACKUP)
    work = BUILD / "dpk"
    work.mkdir(parents=True, exist_ok=True)
    step1, step2, out = work / "step1.dpk", work / "step2.dpk", work / "resource.dpk"
    for p in (step1, step2, out):
        p.unlink(missing_ok=True)
    current = BACKUP
    for name, target in ((LOGIN, step1), (UI_C, step2)):
        rep = work / Path(name).name
        rep.write_bytes(files[name])
        subprocess.run([sys.executable, str(ROOT / "tools/repack.py"), str(current), name, str(rep),
                        "-o", str(target), "--allow-chain-growth", "--allow-chain-shrink",
                        "--overwrite-output"], check=True, stdout=subprocess.DEVNULL)
        if current != BACKUP:
            current.unlink()
        current = target
    append_entries(current, out, {SECT_XML: files[SECT_XML], SECT_CC: files[SECT_CC]})
    current.unlink()
    with DpkReader(out) as reader:
        entries = {e.path: e for e in reader.read_entries()}
        for name, data in files.items():
            if reader.extract(entries[name]) != data:
                raise SystemExit(f"回读校验失败：{name}")
    os.replace(out, RESOURCE)
    print("已写入", RESOURCE)


def main() -> None:
    cmd = sys.argv[1] if len(sys.argv) > 1 else "build"
    if cmd == "build":
        dump(build(BACKUP if BACKUP.exists() else RESOURCE), BUILD / "files")
        print("地图表", write_map_table())
        print("角色表", write_char_table())
    elif cmd == "loose":
        dump(build(BACKUP if BACKUP.exists() else RESOURCE), CLIENT)
        print("地图表", write_map_table())
        print("角色表", write_char_table())
    elif cmd == "install":
        install()
        print("地图表", write_map_table())
        print("角色表", write_char_table())
    elif cmd == "restore":
        if game_running():
            raise SystemExit("先退出游戏再还原")
        if not BACKUP.exists():
            raise SystemExit("没有备份，resource.dpk 没被改过")
        # 复制而不是移走，backup 里的原版一直留着
        tmp = RESOURCE.with_name("resource.dpk.restoring")
        subprocess.run(["cp", "-c", str(BACKUP), str(tmp)], check=True)
        os.replace(tmp, RESOURCE)
        print("已还原", RESOURCE)
    else:
        raise SystemExit(__doc__)


if __name__ == "__main__":
    main()
