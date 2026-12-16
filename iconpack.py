# -*- coding: utf-8 -*-
"""
iconpack.py —— 本机快捷方式图标替换 / 图标包（POC 核心模块）

配对设计（本机自用场景，2026-12-08 实测 256 个 lnk 后定稿）：
  主键 = lnk 完整路径   —— 本机软件固定，路径唯一且稳定，零模糊匹配、零误伤
  辅助 = exe 长路径      —— 只用于 UI 分组、应用前校验 target 是否被软件更新换掉
  必存 = old_icon/old_index —— 本机 114/256 个 lnk 已自定义过图标，还原必须逐条精确写回

被改的对象只有 lnk 的 IconLocation，不动 exe、不动 PE 资源、不动系统文件。
写入前后自动把原 lnk 复制到 _recovery/iconpack_backup/，可整包回滚。

依赖：pywin32 (pythoncom / win32com.shell) + Pillow + ctypes，均为 Studio 已有。
本模块不 import TaskbarSizeStudio，避免触发其自动注入；可安全独立运行。
"""
import os
import sys
import re
import json
import glob
import shutil
import ctypes
from ctypes import wintypes

# ---------------------------------------------------------------- 路径常量
BASE = (os.path.dirname(os.path.abspath(sys.executable))
        if getattr(sys, "frozen", False)
        else os.path.dirname(os.path.abspath(__file__)))
BACKUP_DIR = os.path.join(BASE, "_recovery", "iconpack_backup")
PACK_DIR = os.path.join(BASE, "_recovery", "iconpack_packs")
MANIFEST = os.path.join(BASE, "iconpack_manifest.json")

SCAN_DIRS = [
    ("桌面", os.path.join(os.environ.get("USERPROFILE", ""), "Desktop")),
    ("公共桌面", r"C:\Users\Public\Desktop"),
    ("开始菜单", os.path.join(os.environ.get("APPDATA", ""),
                  r"Microsoft\Windows\Start Menu\Programs")),
    ("开始菜单(公共)", r"C:\ProgramData\Microsoft\Windows\Start Menu\Programs"),
    ("任务栏固定", os.path.join(os.environ.get("APPDATA", ""),
                    r"Microsoft\Internet Explorer\Quick Launch\User Pinned\TaskBar")),
]

# ---------------------------------------------------------------- IShellLinkW
_IID_IPERSISTFILE = "{0000010B-0000-0000-C000-000000000046}"
_SLGP_UNCPRIORITY = 0x2  # GetPath(0) 返回长路径；实测 249 个里 197 个短名会失真


def _open_link(path):
    """返回 (IShellLinkW, IPersistFile)。COM 用 CoCreateInstance 直连 CLSID，
    不走 WScript.Shell ProgID（后者会被安全策略拦）。
    Load 的 grfMode=0(STGM_READ) 即可读可改内存对象，Save 时再落盘。"""
    import pywintypes
    from win32com.shell import shell
    import pythoncom
    iid_pf = pywintypes.IID(_IID_IPERSISTFILE)
    sl = pythoncom.CoCreateInstance(shell.CLSID_ShellLink, None,
                                    pythoncom.CLSCTX_INPROC_SERVER,
                                    shell.IID_IShellLinkW)
    pf = sl.QueryInterface(iid_pf)
    pf.Load(os.path.abspath(path), 0)
    return sl, pf


def read_lnk(path):
    """读一个 lnk 的全部配对信息。返回 dict，失败返回 None。"""
    try:
        sl, pf = _open_link(path)
        try:
            gp = sl.GetPath(0)
            target = gp[0] if isinstance(gp, (tuple, list)) else (gp or "")
        except Exception:
            target = ""
        try:
            gi = sl.GetIconLocation()
            icon = gi[0] if isinstance(gi, (tuple, list)) else (gi or "")
            index = gi[1] if isinstance(gi, (tuple, list)) and len(gi) > 1 else 0
        except Exception:
            icon, index = "", 0
        try:
            args = sl.GetArguments() or ""
        except Exception:
            args = ""
        try:
            desc = sl.GetDescription() or ""
        except Exception:
            desc = ""
        return dict(target=target, icon=icon, index=index,
                    args=args, desc=desc)
    except Exception:
        return None


def norm_icon_path(p):
    """IconLocation 可以是绝对路径，也可以是 %windir%\\explorer.exe 这类
    环境变量路径，或空串（= 系统自动从 target 取图标）。
    环境变量路径绝不能 abspath（会被当成相对路径拼到 cwd 后面毁掉）。"""
    if not p:
        return ""
    if "%" in p:
        return p
    return os.path.abspath(p)


def set_lnk_icon(path, icon_path, index=0, backup=True):
    """写一个 lnk 的 IconLocation。写入前自动备份原 lnk。"""
    path = os.path.abspath(path)
    if backup:
        backup_lnk(path)
    try:
        sl, pf = _open_link(path)
        sl.SetIconLocation(norm_icon_path(icon_path), int(index))
        pf.Save(path, 1)
        return True
    except Exception as e:
        return "写入失败: %s" % e


def backup_lnk(path):
    """把原 lnk 复制一份，保留相对目录结构，同名只备份一次（首次状态）。"""
    path = os.path.abspath(path)
    try:
        os.makedirs(BACKUP_DIR, exist_ok=True)
        rel = os.path.splitdrive(path)[1].lstrip("\\/")
        dst = os.path.join(BACKUP_DIR, rel)
        if not os.path.exists(dst):
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copy2(path, dst)
        return dst
    except Exception:
        return None


# ---------------------------------------------------------------- 图标缩略图
_u = ctypes.windll.user32
_g = ctypes.windll.gdi32
_s = ctypes.windll.shell32


class _SHFILEINFOW(ctypes.Structure):
    _fields_ = [("hIcon", wintypes.HICON), ("iIcon", ctypes.c_int),
                ("dwAttributes", wintypes.DWORD),
                ("szDisplayName", wintypes.WCHAR * 260),
                ("szTypeName", wintypes.WCHAR * 80)]


class _BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", wintypes.DWORD), ("biWidth", ctypes.c_long),
                ("biHeight", ctypes.c_long), ("biPlanes", wintypes.WORD),
                ("biBitCount", wintypes.WORD), ("biCompression", wintypes.DWORD),
                ("biSizeImage", wintypes.DWORD),
                ("biXPelsPerMeter", ctypes.c_long),
                ("biYPelsPerMeter", ctypes.c_long),
                ("biClrUsed", wintypes.DWORD), ("biClrImportant", wintypes.DWORD)]


class _BITMAPINFO(ctypes.Structure):
    _fields_ = [("bmiHeader", _BITMAPINFOHEADER),
                ("bmiColors", wintypes.DWORD * 3)]


SHGFI_ICON = 0x100
SHGFI_LARGEICON = 0x0
SHGFI_SMALLICON = 0x1
DI_NORMAL = 0x3


def _get_hicon(path, size=32):
    sfi = _SHFILEINFOW()
    ctypes.memset(ctypes.byref(sfi), 0, ctypes.sizeof(sfi))
    flags = SHGFI_ICON | (SHGFI_SMALLICON if size <= 16 else SHGFI_LARGEICON)
    r = _s.SHGetFileInfoW(os.path.abspath(path), 0, ctypes.byref(sfi),
                          ctypes.sizeof(sfi), flags)
    return sfi.hIcon if r else 0


def _hicon_to_pil(hicon, size=32):
    from PIL import Image
    hdc = _u.GetDC(0)
    memdc = _g.CreateCompatibleDC(hdc)
    bi = _BITMAPINFO()
    ctypes.memset(ctypes.byref(bi), 0, ctypes.sizeof(bi))
    bi.bmiHeader.biSize = ctypes.sizeof(_BITMAPINFOHEADER)
    bi.bmiHeader.biWidth = size
    bi.bmiHeader.biHeight = size
    bi.bmiHeader.biPlanes = 1
    bi.bmiHeader.biBitCount = 32
    bits = ctypes.c_void_p()
    hbmp = _g.CreateDIBSection(memdc, ctypes.byref(bi), 0,
                               ctypes.byref(bits), None, 0)
    old = _g.SelectObject(memdc, hbmp)
    _u.DrawIconEx(memdc, 0, 0, hicon, size, size, 0, 0, DI_NORMAL)
    _g.GdiFlush()
    buf = (ctypes.c_ubyte * (size * size * 4)).from_address(bits.value)
    im = Image.frombuffer("RGBA", (size, size), bytes(buf),
                          "raw", "BGRA", 0, 1)
    im = im.transpose(Image.FLIP_TOP_BOTTOM)
    _g.SelectObject(memdc, old)
    _g.DeleteObject(hbmp)
    _g.DeleteDC(memdc)
    _u.ReleaseDC(0, hdc)
    return im


def icon_preview(path, size=32):
    """取任意文件（lnk/ico/exe/dll）当前生效图标的 PIL RGBA 图。"""
    h = _get_hicon(path, size)
    if not h:
        return None
    try:
        return _hicon_to_pil(h, size)
    finally:
        _u.DestroyIcon(h)


# ---------------------------------------------------------------- 扫描 / 清单
def exe_name(target):
    """辅助分组用的显示名：exe 文件名，非 exe 目标用扩展名标签。"""
    if not target:
        return "(无 target)"
    b = os.path.basename(target)
    if b.lower().endswith(".exe"):
        return b
    ext = os.path.splitext(b)[1].lower()
    return b if ext else "(文件夹/特殊项)"


def scan(include_all=True):
    """扫描本机 lnk，返回条目 list。key = lnk 绝对路径（主键）。"""
    rows = []
    seen = set()
    for scope, d in SCAN_DIRS:
        if not os.path.isdir(d):
            continue
        for p in glob.glob(os.path.join(d, "**", "*.lnk"), recursive=True):
            ap = os.path.abspath(p)
            if ap.lower() in seen:
                continue
            seen.add(ap.lower())
            info = read_lnk(ap)
            if info is None:
                continue
            t = info["target"]
            is_exe = bool(t) and t.lower().endswith(".exe")
            if not include_all and not is_exe:
                continue
            rows.append({
                "key": ap,
                "name": os.path.splitext(os.path.basename(ap))[0],
                "scope": scope,
                "target": t,
                "exe": exe_name(t),
                "target_ok": is_exe and os.path.isfile(t),
                "icon": info["icon"],
                "index": info["index"],
                "args": info["args"],
                "old_icon": info["icon"],       # 首次扫描时的原值，用于还原
                "old_index": info["index"],
                "custom": bool(info["icon"]) and (
                    os.path.normcase(os.path.normpath(info["icon"])) !=
                    os.path.normcase(os.path.normpath(t)) if t else True),
            })
    rows.sort(key=lambda r: (r["exe"].lower(), r["scope"], r["name"]))
    return rows


def verify_target(entry):
    """应用前校验：lnk 的 target 是否还是当初记录的 exe。
    返回 (ok, msg)。软件更新/重装后 target 变了要提示，不静默套用。"""
    now = read_lnk(entry["key"])
    if now is None:
        return False, "lnk 已无法读取（可能被删除）"
    if not entry["target"]:
        return True, "无 exe target（特殊项），跳过校验"
    if os.path.normcase(now["target"]) != os.path.normcase(entry["target"]):
        return False, "target 已变：%s" % (now["target"] or "(空)")
    if not os.path.isfile(now["target"]):
        return False, "原 exe 已不存在：%s" % now["target"]
    return True, "ok"


# ---------------------------------------------------------------- 应用 / 还原
def apply_icon(entry, icon_path, index=0, verify=True):
    """把某个图标应用到一条 lnk。返回 (ok, msg)。"""
    if verify:
        ok, msg = verify_target(entry)
        if not ok:
            return False, "校验未通过，" + msg
    r = set_lnk_icon(entry["key"], icon_path, index)
    if r is True:
        entry["icon"] = norm_icon_path(icon_path)
        entry["index"] = int(index)
        entry["custom"] = True
        return True, "已应用"
    return False, str(r)


def revert_icon(entry):
    """精确还原一条 lnk 的原始 IconLocation（含空字符串 = 系统自动取图标）。"""
    old = entry.get("old_icon", "")
    idx = entry.get("old_index", 0)
    if not old:
        # 原值为空：SetIconLocation("", 0) 让系统回退到从 target 提图标
        r = set_lnk_icon(entry["key"], "", 0)
    else:
        r = set_lnk_icon(entry["key"], old, idx)
    if r is True:
        entry["icon"] = old
        entry["index"] = idx
        entry["custom"] = bool(old) and (
            os.path.normcase(os.path.normpath(old)) !=
            os.path.normcase(os.path.normpath(entry["target"]))
            if entry["target"] else True)
        return True, "已还原"
    return False, str(r)


def refresh_icons(paths=None):
    """通知 explorer 图标缓存失效，覆盖桌面 / 任务栏 / 开始菜单。

    - SHCNE_ASSOCCHANGED 触发全量图标缓存重算（Studio 同机制）；
    - 对每个改动的 lnk 发 SHCNE_UPDATEITEM（paths 参数）；
    - 对桌面 / 公共桌面 / 开始菜单(用户+公共) / 任务栏固定目录各发一次
      SHCNE_UPDATEDIR —— 开始菜单与公共桌面的图标缓存靠这一条才会失效，
      仅 ASSOCCHANGED 在部分 Win10 版本上不会刷新开始菜单文件夹图标。
    """
    SHCNE_ASSOCCHANGED = 0x08000000
    SHCNE_UPDATEDIR = 0x00001000
    SHCNE_UPDATEITEM = 0x00002000
    SHCNF_IDLIST = 0x0000
    SHCNF_PATHW = 0x0005
    HWND_BROADCAST = 0xFFFF
    WM_SETTINGCHANGE = 0x001A
    SMTO_ABORTIFHUNG = 0x0002
    try:
        res = wintypes.LPARAM(0)
        _u.SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                               "TraySettings", SMTO_ABORTIFHUNG, 2000,
                               ctypes.byref(res))
    except Exception:
        pass
    # 逐项刷新具体快捷方式
    for p in (paths or []):
        try:
            _s.SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW,
                              ctypes.c_wchar_p(os.path.abspath(p)), None)
        except Exception:
            pass
    # 目录级刷新：桌面 / 开始菜单 / 任务栏固定
    dirs = [d for _, d in SCAN_DIRS]
    for d in dirs:
        if d and os.path.isdir(d):
            try:
                _s.SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW,
                                  ctypes.c_wchar_p(os.path.abspath(d)), None)
            except Exception:
                pass
    try:
        _s.SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, None, None)
    except Exception:
        pass


def notify_lnk(path):
    """针对单个 lnk 发 UPDATEITEM，让桌面/任务栏这一枚图标立即刷新。"""
    SHCNE_UPDATEITEM = 0x00002000
    SHCNF_PATHW = 0x0005
    try:
        _s.SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW,
                          ctypes.c_wchar_p(os.path.abspath(path)), None)
    except Exception:
        pass


# ---------------------------------------------------------------- 快照（图标包）
def save_manifest(rows, name="default"):
    """保存一份图标包（本机快照）。

    包结构：  <PACK_DIR>/<name>/manifest.json + icons/*.ico
    - key 仍是 lnk 绝对路径（本机自用，稳定唯一）
    - old_icon 逐条保留，随时精确还原
    - icon 存包内相对名，换主题只需替换 icons/ 里的文件，配对表不动
    """
    safe = re.sub(r"[^\w\-]", "_", name) or "default"
    packdir = os.path.join(PACK_DIR, safe)
    iconsdir = os.path.join(packdir, "icons")
    os.makedirs(iconsdir, exist_ok=True)
    entries = []
    for r in rows:
        icon = r.get("icon") or ""
        if not icon or icon == r.get("old_icon"):
            continue                       # 只记录被替换过的条目
        e = {k: r.get(k) for k in ("key", "name", "scope", "target", "exe",
                                   "index", "old_icon", "old_index")}
        src = icon if os.path.isabs(icon) else None
        if src and os.path.isfile(src):
            fn = "%03d_%s" % (len(entries), os.path.basename(src))
            shutil.copy2(src, os.path.join(iconsdir, fn))
            e["icon"] = "icons/" + fn     # 相对名
            e["icon_abs"] = src           # 本机绝对路径，便于直接核对
        else:
            e["icon"] = icon              # 环境变量 / dll,index 形式原样保留
        entries.append(e)
    data = {
        "version": 1,
        "name": name,
        "key_by": "lnk_path",
        "note": "本机自用；exe 仅辅助分组与校验，不参与配对",
        "entries": entries,
    }
    path = os.path.join(packdir, "manifest.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump(data, f, ensure_ascii=False, indent=2)
    return path, len(entries)


def load_manifest(path):
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)


def apply_manifest(data, rows_by_key, icon_dir, verify=True):
    """把快照重新套用回本机。返回 (成功数, 跳过列表)。"""
    ok_n, skipped = 0, []
    for e in data.get("entries", []):
        row = rows_by_key.get(os.path.normcase(e["key"]))
        if row is None:
            skipped.append((e["name"], "lnk 已不存在")); continue
        icon = e.get("icon") or ""
        if not icon:
            skipped.append((e["name"], "快照未记录图标")); continue
        # 图标包里的图标解包到 icon_dir，manifest 里存相对名时在此拼回
        if not os.path.isabs(icon) and icon_dir:
            icon = os.path.join(icon_dir, icon)
        # 环境变量路径 / dll,index 形式不做 exists 检查（系统自己解析）
        if "%" not in icon and not os.path.exists(icon) and os.path.isabs(icon):
            skipped.append((e["name"], "图标文件缺失")); continue
        ok, msg = apply_icon(row, icon, e.get("index", 0), verify=verify)
        if ok:
            ok_n += 1
        else:
            skipped.append((e["name"], msg))
    return ok_n, skipped


if __name__ == "__main__":
    rows = scan()
    print("扫描到 %d 个 lnk" % len(rows))
    from collections import Counter
    print("分布:", dict(Counter(r["scope"] for r in rows)))
    print("有效 exe:", sum(1 for r in rows if r["target_ok"]))
    print("已自定义图标:", sum(1 for r in rows if r["custom"]))
    print("前 5 条:")
    for r in rows[:5]:
        print("  [%s] %-24s exe=%-22s icon=%s,%d" %
              (r["scope"], r["name"][:24], r["exe"][:22],
               (r["icon"] or "(空)")[:44], r["index"]))
