# -*- coding: utf-8 -*-
"""
任务栏尺寸调节工作室 v3.8 —— 生产五件套 + 开机后台注入
  taskbar_hook_v6.dll   MulDiv IAT-hook，连续调节任务栏图标尺寸（36~64px）
  taskbar_hook_v12r21.dll 托盘通知区域横向双排（ini [Taskbar] TrayRows 开关）
  taskbar_hook_v27patch2.dll  点击守卫 NOP 补丁
  taskbar_hook_v33fix2.dll    宽度冻结 + 幽灵 DOWN 吞噬
  taskbar_hook_start_v7.dll   开始按钮自定义图案（ini [StartBtn]）

双排原理（v12 系列，实测可逆）：
  绕过 explorer 托盘 normalizer，在托盘 toolbar 上直接调用 comctl 真实
  ToolbarWndProc：TB_SETPADDING(12,6) → TB_SETBUTTONSIZE(36, 行高)
  → TB_SETROWS(2, larger=1)。关闭时按注入前保存的原始值
  （padding 12x36、btnsize 36xTN高、rows=1）完整还原，可反复开关。

开始按钮原理（start 系列）：
  子类化 Shell_TrayWnd 的 Start 窗口，WM_PAINT 时用任务栏底色重绘按钮
  再 AlphaBlend 用户图案（普通/悬停/按下 三态 BMP，预乘 alpha）。
  Enabled=0 时透传原生绘制，完全可逆。

注入可逆：卸载 = TrayRows=0 + StartBtn Enabled=0 还原 + 重启 explorer。
Win10 19045 专用。
"""
import ctypes
from ctypes import wintypes
import os, sys, json, subprocess, time, struct
import winreg


def _enable_dpi_awareness():
    """高 DPI 缩放（如 150%）下让 Tk 按物理像素原生渲染。

    不声明时 Windows 会把整个窗口当位图拉伸 1.5 倍，文字发虚。
    必须在 tkinter 导入/建窗口之前调用；这里在模块顶部执行，满足时序。
    """
    try:  # Win10 1703+：PER_MONITOR_AWARE_V2
        ctypes.windll.shcore.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
        return
    except Exception:
        pass
    try:  # Win10 通用：PER_MONITOR_AWARE
        ctypes.windll.shcore.SetProcessDpiAwareness(2)
        return
    except Exception:
        pass
    try:  # Win7 兜底
        ctypes.windll.user32.SetProcessDPIAware()
    except Exception:
        pass


_enable_dpi_awareness()

# PyInstaller onefile 会把模块解压到临时 _MEIPASS；DLL/INI/状态必须放在
# EXE 同目录，才能跨启动持久化，并让 explorer 加载到稳定的 DLL 路径。
BASE = (os.path.dirname(os.path.abspath(sys.executable))
        if getattr(sys, "frozen", False)
        else os.path.dirname(os.path.abspath(__file__)))
DLL = os.path.join(BASE, "taskbar_hook_v6.dll")        # 图标尺寸 hook
DLL_TRAY = os.path.join(BASE, "taskbar_hook_v12r21.dll")  # 托盘双排 hook
DLL_PATCH = os.path.join(BASE, "taskbar_hook_v27patch2.dll")  # explorer 点击守卫 NOP
DLL_FIX = os.path.join(BASE, "taskbar_hook_v33fix2.dll")      # 宽度冻结 + 幽灵 DOWN 吞噬
DLL_START = os.path.join(BASE, "taskbar_hook_start_v7.dll")   # 开始按钮图案
ALL_DLLS = [DLL, DLL_TRAY, DLL_PATCH, DLL_FIX, DLL_START]  # 生产五件套
INI = os.path.join(BASE, "taskbar_size.ini")
STATE = os.path.join(BASE, "taskbar_studio_state.json")
BACKGROUND_LOG = os.path.join(BASE, "taskbar_studio_background.log")
STARTUP_KEY = r"Software\Microsoft\Windows\CurrentVersion\Run"
STARTUP_VALUE = "TaskbarSizeStudio"

# 有效区间：36~64px 连续生效；<=32 系统按默认 40px 高度处理
ICON_MIN, ICON_MAX = 36, 64

PROCESS_ALL_ACCESS = 0x1F0FFF
MEM_COMMIT = 0x1000
MEM_RESERVE = 0x2000
PAGE_READWRITE = 0x04

kernel32 = ctypes.windll.kernel32
user32 = ctypes.windll.user32

# ---- ctypes 签名（x64 下不声明 restype，64 位指针会被截成 int32）----
kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
kernel32.OpenProcess.restype = wintypes.HANDLE
kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
kernel32.CloseHandle.restype = wintypes.BOOL
kernel32.CreateMutexW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.LPCWSTR]
kernel32.CreateMutexW.restype = wintypes.HANDLE
kernel32.GetLastError.argtypes = []
kernel32.GetLastError.restype = wintypes.DWORD
kernel32.VirtualAllocEx.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_size_t,
                                    wintypes.DWORD, wintypes.DWORD]
kernel32.VirtualAllocEx.restype = ctypes.c_void_p
kernel32.VirtualFreeEx.argtypes = [wintypes.HANDLE, ctypes.c_void_p,
                                   ctypes.c_size_t, wintypes.DWORD]
kernel32.VirtualFreeEx.restype = wintypes.BOOL
kernel32.WriteProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p,
                                        ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
kernel32.WriteProcessMemory.restype = wintypes.BOOL
kernel32.LoadLibraryW.argtypes = [wintypes.LPCWSTR]
kernel32.LoadLibraryW.restype = ctypes.c_void_p
kernel32.CreateRemoteThread.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_size_t,
                                        ctypes.c_void_p, ctypes.c_void_p, wintypes.DWORD,
                                        ctypes.POINTER(wintypes.DWORD)]
kernel32.CreateRemoteThread.restype = wintypes.HANDLE
kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
kernel32.WaitForSingleObject.restype = wintypes.DWORD
kernel32.GetExitCodeThread.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
kernel32.GetExitCodeThread.restype = wintypes.BOOL
kernel32.GetLastError.restype = wintypes.DWORD
user32.FindWindowW.restype = wintypes.HWND
user32.FindWindowExW.restype = wintypes.HWND
user32.SendMessageW.restype = ctypes.c_ssize_t
user32.SendMessageTimeoutW.restype = ctypes.c_ssize_t

# 最近一次自动注入失败的原因（供界面提示；空 = 没有失败）
LAST_INJECT_ERRORS = []


def _write_text_atomic(path, text, encoding="mbcs"):
    """原子写：先写临时文件再 os.replace，避免 DLL 轮询读到半截内容。
    encoding 用 mbcs（GBK）是为了让中文目录的 BMP 路径不被丢弃。"""
    tmp = "%s.%d.tmp" % (path, os.getpid())
    with open(tmp, "w", encoding=encoding, errors="replace", newline="") as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def _read_ini_text():
    try:
        with open(INI, "r", encoding="mbcs", errors="ignore") as f:
            return f.read()
    except Exception:
        return ""


def _update_section_keys(section, updates):
    """段落感知地改 ini：只动指定段里的指定键，缺键则补在该段末尾。
    section 形如 "Diag"；updates 形如 [("Patch", "1")]。"""
    lines = _read_ini_text().splitlines()
    want = "[%s]" % section.lower()
    out, in_sec, seen, sec_end = [], False, set(), None
    keys = {k.lower() for k, _ in updates}
    for line in lines:
        s = line.strip()
        if s.startswith("["):
            if in_sec and sec_end is None:
                sec_end = len(out)
            in_sec = (s.lower() == want)
            out.append(line)
            continue
        if in_sec and "=" in s:
            k = s.split("=", 1)[0].strip().lower()
            if k in keys and k not in seen:
                val = dict((kk.lower(), vv) for kk, vv in updates)[k]
                out.append("%s=%s" % (s.split("=", 1)[0].strip(), val))
                seen.add(k)
                continue
        out.append(line)
    if sec_end is None:
        sec_end = len(out)
    add = ["%s=%s" % (k, v) for k, v in updates if k.lower() not in seen]
    if not any(l.strip().lower() == want for l in out):
        out.extend(["", "[%s]" % section] + add)
    else:
        out[sec_end:sec_end] = add
    _write_text_atomic(INI, "\n".join(out).rstrip() + "\n")


def find_explorer_pid():
    """通过 Shell_TrayWnd 找到 explorer.exe 的 PID。"""
    hwnd = user32.FindWindowW("Shell_TrayWnd", None)
    if not hwnd:
        return None
    pid = wintypes.DWORD()
    user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
    return pid.value or None


def dll_loaded_in_explorer(dll_path=None):
    """用 EnumProcessModules 检查 explorer 是否加载了 hook DLL。"""
    dll_path = dll_path or DLL
    pid = find_explorer_pid()
    if not pid:
        return False, None
    # 注：这里只用系统 psapi.EnumProcessModules，不依赖 psutil。
    # 早前用 `import psutil` 当探针，没装 psutil 的机器会返回 None，
    # 而 ensure_combo 把 None 当"已注入"跳过 → 自动注入静默失效。
    # EnumProcessModules 必须持有 PROCESS_VM_READ(0x0010)，否则枚举失败误报"未注入"
    hproc = kernel32.OpenProcess(0x1000 | 0x0400 | 0x0010, False, pid)  # QUERY_LIMITED_INFO | QUERY_INFO | VM_READ
    if not hproc:
        return None, pid
    try:
        needed = wintypes.DWORD()
        psapi = ctypes.windll.psapi
        # 必须声明 argtypes，否则 64 位 HMODULE 被当 32 位 int 传递导致溢出异常
        psapi.EnumProcessModules.argtypes = [wintypes.HANDLE, ctypes.c_void_p,
                                             wintypes.DWORD, ctypes.POINTER(wintypes.DWORD)]
        psapi.EnumProcessModules.restype = wintypes.BOOL
        psapi.GetModuleBaseNameW.argtypes = [wintypes.HANDLE, wintypes.HMODULE,
                                             wintypes.LPWSTR, wintypes.DWORD]
        psapi.GetModuleBaseNameW.restype = wintypes.DWORD
        psapi.EnumProcessModules(hproc, None, 0, ctypes.byref(needed))
        count = needed.value // ctypes.sizeof(ctypes.c_void_p)
        arr = (ctypes.c_void_p * count)()
        psapi.EnumProcessModules(hproc, arr, needed.value, ctypes.byref(needed))
        buf = ctypes.create_unicode_buffer(260)
        base = os.path.basename(dll_path).lower()
        stem = base.rsplit(".", 1)[0]  # 按基名前缀匹配（兼容 _118 等随机后缀编译产物）
        for i in range(count):
            psapi.GetModuleBaseNameW(hproc, ctypes.c_void_p(arr[i]), buf, 260)
            name = buf.value.lower()
            if name == base or name.startswith(stem + "_"):
                return True, pid
        return False, pid
    except Exception:
        return None, pid
    finally:
        kernel32.CloseHandle(hproc)


def inject_dll(pid, dll_path):
    """CreateRemoteThread + LoadLibraryW 注入 DLL，并用线程退出码校验结果。
    LoadLibraryW 的返回值就是模块基址：0 表示失败（位数不符/依赖缺失/被拦截）。"""
    hproc = kernel32.OpenProcess(PROCESS_ALL_ACCESS, False, pid)
    if not hproc:
        return False, "OpenProcess 失败（可能被安全软件拦截或权限不足）"

    path_buf = ctypes.create_unicode_buffer(dll_path)
    size = ctypes.sizeof(path_buf)
    remote = kernel32.VirtualAllocEx(hproc, None, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)
    if not remote:
        kernel32.CloseHandle(hproc)
        return False, "VirtualAllocEx 失败"

    written = ctypes.c_size_t(0)
    ok = kernel32.WriteProcessMemory(hproc, remote, ctypes.cast(path_buf, ctypes.c_void_p),
                                     size, ctypes.byref(written))
    if not ok:
        kernel32.VirtualFreeEx(hproc, remote, 0, 0x8000)
        kernel32.CloseHandle(hproc)
        return False, "WriteProcessMemory 失败"

    thread = kernel32.CreateRemoteThread(hproc, None, 0, kernel32.LoadLibraryW, remote, 0, None)
    if not thread:
        kernel32.VirtualFreeEx(hproc, remote, 0, 0x8000)
        kernel32.CloseHandle(hproc)
        return False, "CreateRemoteThread 失败"

    kernel32.WaitForSingleObject(thread, 5000)
    code = wintypes.DWORD(0)
    kernel32.GetExitCodeThread(thread, ctypes.byref(code))
    kernel32.CloseHandle(thread)
    kernel32.VirtualFreeEx(hproc, remote, 0, 0x8000)

    if not code.value:
        err = kernel32.GetLastError()
        kernel32.CloseHandle(hproc)
        return False, "LoadLibrary 返回 0（错误码 %d）" % err
    # 复查：真的在模块列表里才算成功（防止 LoadLibrary 成功但 DLL 立刻自卸载）
    loaded, _ = dll_loaded_in_explorer(dll_path)
    kernel32.CloseHandle(hproc)
    if loaded is False:
        return False, "注入后复查未找到该模块"
    return True, "注入成功"


def _read_start_section():
    """读 ini 的 [StartBtn] 段；没有返回 None。"""
    try:
        with open(INI, "r", encoding="mbcs", errors="ignore") as f:
            content = f.read()
    except Exception:
        return None
    out, inside = [], False
    for line in content.splitlines():
        s = line.strip()
        if s.startswith("["):
            inside = (s.lower() == "[startbtn]")
            continue
        if inside and s and "=" in s:
            out.append(s)
    return out or None


def _start_defaults():
    """默认 StartBtn 段：Disabled + 现有 BMP 路径（若存在）。"""
    sec = ["[StartBtn]", "Enabled=0", "Fit=1"]
    for i in range(3):
        p = os.path.join(BASE, "start_btn_%d.bmp" % i)
        sec.append("Bmp%d=%s" % (i, p if os.path.exists(p) else ""))
    return sec


def write_ini(icon_size, tray_rows=0):
    """写完整 ini；TrayRows 由 v12r 每 250ms 轮询生效。
    [StartBtn] 段原样保留（没有则写默认 Disabled 段）。"""
    start_sec = _read_start_section()
    if start_sec:
        start_sec = ["[StartBtn]"] + start_sec   # 解析结果不含段头，补回
    else:
        start_sec = _start_defaults()
    lines = ["[Taskbar]",
             f"IconSize={icon_size}",
             f"TrayRows={tray_rows}",
             "TrayBtnH=0",
             "",
             "[Diag]",
             "Log=0",
             "Repop=1",
             "Patch=1",
             "Freeze=1",
             "FixClick=1",
             "FixJump=1",
             ""]
    _write_text_atomic(INI, "\n".join(lines) + "\n" + "\n".join(start_sec) + "\n")


def set_start_btn(enabled=None, fit=None, size=None):
    """只改 [StartBtn] 的 Enabled/Fit/Size 键，其余键原样保留。
    Size=0 表示跟随 [Taskbar] IconSize（v3 DLL）；N = 固定逻辑像素。
    注意：重写时必须带上 [StartBtn] 段头（v3.6 修复：此前段头丢失，
    键值并入 [Diag]，DLL 读不到段按 Disabled 处理 → 导入后"不起效"）。"""
    sec = _read_start_section() or _start_defaults()[1:]
    new = ["[StartBtn]"]
    for kv in sec:
        k = kv.split("=", 1)[0].lower()
        if enabled is not None and k == "enabled":
            new.append("Enabled=%d" % (1 if enabled else 0))
        elif fit is not None and k == "fit":
            new.append("Fit=%d" % (1 if fit else 0))
        elif size is not None and k == "size":
            new.append("Size=%d" % size)
        else:
            new.append(kv)
    if size is not None and not any(l.lower().startswith("size=") for l in new):
        new.insert(1, "Size=%d" % size)
    # 重写整个 ini（保留其他段）
    try:
        with open(INI, "r", encoding="mbcs", errors="ignore") as f:
            content = f.read()
    except Exception:
        content = ""
    out, inside = [], False
    for line in content.splitlines():
        s = line.strip()
        if s.startswith("["):
            inside = (s.lower() == "[startbtn]")
            if inside:
                continue
        if inside and "=" in s:
            continue
        out.append(line)
    body = "\n".join(out).rstrip() + "\n\n" + "\n".join(new) + "\n"
    _write_text_atomic(INI, body)


def read_start_btn():
    """返回 (enabled, fit, size_follow)。size_follow=True 表示 Size=0（跟随图标）。"""
    sec = _read_start_section() or []
    d = {}
    for kv in sec:
        if "=" in kv:
            k, v = kv.split("=", 1)
            d[k.lower()] = v.strip()
    follow = int(d.get("size", "0") or 0) <= 0
    return (d.get("enabled", "0") == "1", d.get("fit", "1") == "1", follow)


# 开始按钮固定大小的物理像素目标区间。DLL 最终按 MulDiv(logical, dpi, 96)
# 换算，因此滑块必须按当前 DPI 反推逻辑值，不能写死 150% 下的 48~56。
START_PHYS_MIN, START_PHYS_MAX = 72, 84


def start_size_bounds(dpi):
    """按 DPI 把物理目标区间反推为滑块使用的逻辑像素区间。"""
    scale = max(1, int(dpi)) / 96.0
    lo = max(1, int(round(START_PHYS_MIN / scale)))
    hi = max(lo, int(round(START_PHYS_MAX / scale)))
    return lo, hi


def read_start_size():
    """返回 [StartBtn] Size 数值（逻辑像素）；<=0 表示跟随图标，返回 0。"""
    sec = _read_start_section() or []
    for kv in sec:
        if "=" in kv:
            k, v = kv.split("=", 1)
            if k.strip().lower() == "size":
                try:
                    return int(v.strip())
                except ValueError:
                    return 0
    return 0


# ---------------- 开始按钮图案转换 ----------------
def _write_bmp_pma(img, out):
    """32bpp BI_RGB BMP，底行在上，预乘 alpha 的 BGRA。"""
    from PIL import Image as _I  # noqa: F401
    w, h = img.size
    img = img.convert("RGBA")
    px = img.load()
    rows = []
    for y in range(h - 1, -1, -1):
        row = bytearray()
        for x in range(w):
            r, g, b, a = px[x, y]
            pa = a / 255.0
            row += bytes((int(b * pa + 0.5), int(g * pa + 0.5),
                          int(r * pa + 0.5), a))
        while len(row) % 4:
            row += b"\x00"
        rows.append(bytes(row))
    data = b"".join(rows)
    hdr = struct.pack("<2sIHHI", b"BM", 54 + len(data), 0, 0, 54)
    info = struct.pack("<IiiHHIIiiII", 40, w, h, 1, 32, 0, len(data),
                       0, 0, 0, 0)
    with open(out, "wb") as f:
        f.write(hdr + info + data)


def _split_strip(path):
    """三连图：竖排或横排 3 格，切成 [普通, 悬停, 按下]。"""
    from PIL import Image
    img = Image.open(path).convert("RGBA")
    w, h = img.size
    if h >= w and h % 3 == 0 and h // 3 >= w:
        cells = [(0, i * h // 3, w, (i + 1) * h // 3) for i in range(3)]
    elif w % 3 == 0 and w // 3 >= h:
        cells = [(i * w // 3, 0, (i + 1) * w // 3, h) for i in range(3)]
    else:
        raise ValueError("不是 3 格连续图（宽或高需能被 3 整除且每格不小于另一边）")
    return [img.crop(c) for c in cells]


def _trim_alpha_padding(imgs):
    """自动裁掉四周透明边距，让图案铺满画布（按钮显示更大）。

    三态共用同一个裁剪框——否则每态独立裁会导致切换时图案大小/位置跳变。
    裁剪框取三态 alpha 边界的并集，并按最长边补成正方形（居中），保证不变形；
    裁完等比放大回原画布尺寸（BMP 尺寸只影响清晰度，不影响显示大小）。
    返回 (图列表, 是否真的裁了)。
    """
    from PIL import Image
    if not imgs:
        return imgs, False
    W, H = imgs[0].size
    boxes = [im.getchannel("A").getbbox() for im in imgs]
    if any(b is None for b in boxes):   # 有全透明态，无法确定公共边界，跳过
        return imgs, False
    L = min(b[0] for b in boxes); T = min(b[1] for b in boxes)
    R = max(b[2] for b in boxes); B = max(b[3] for b in boxes)
    bw, bh = R - L, B - T
    if bw >= W * 0.98 and bh >= H * 0.98:   # 图案本来就铺满，不用裁
        return imgs, False
    side = min(max(bw, bh), W, H)            # 正方形边长，居中取景
    cx, cy = (L + R) / 2.0, (T + B) / 2.0
    sx = max(0, min(int(round(cx - side / 2.0)), W - side))
    sy = max(0, min(int(round(cy - side / 2.0)), H - side))
    box = (sx, sy, sx + side, sy + side)
    try:
        resample = Image.LANCZOS
    except AttributeError:
        resample = Image.ANTIALIAS
    out = [im.crop(box).resize((W, H), resample) for im in imgs]
    return out, True


def import_start_images(strip_path=None, multi_paths=None):
    """写入 start_btn_0/1/2.bmp 并启用。返回状态描述。"""
    if strip_path:
        imgs = _split_strip(strip_path)
    elif multi_paths and len(multi_paths) == 3:
        from PIL import Image
        imgs = [Image.open(p).convert("RGBA") for p in multi_paths]
    else:
        raise ValueError("需要 strip_path 或 3 张图")
    imgs, trimmed = _trim_alpha_padding(imgs)
    for i, im in enumerate(imgs):
        _write_bmp_pma(im, os.path.join(BASE, "start_btn_%d.bmp" % i))
    set_start_btn(enabled=1)
    return "已导入 3 态图案并启用" + ("（已自动去透明边，图案铺满）" if trimmed else "")


def notify_explorer():
    """触发任务栏完整布局重算，让 v6 的新图标尺寸生效。
    关键：SHCNE_ASSOCCHANGED 会让 explorer 重建任务栏按钮布局，
    从而重新调用 MulDiv(24,96)；单纯 WM_SETTINGCHANGE 不够。
    """
    HWND_BROADCAST = 0xFFFF
    WM_SETTINGCHANGE = 0x001A
    SMTO_ABORTIFHUNG = 0x0002
    SHCNE_ASSOCCHANGED = 0x08000000
    SHCNF_IDLIST = 0x0000
    res = wintypes.LPARAM(0)
    try:
        user32.SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                                   "TraySettings", SMTO_ABORTIFHUNG, 2000,
                                   ctypes.byref(res))
    except Exception:
        pass
    try:
        ctypes.windll.shell32.SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, None, None)
    except Exception:
        pass
    time.sleep(0.5)


def restart_explorer():
    """只结束任务栏所属 explorer，绝不按进程名结束其他 explorer 窗口。"""
    pid = find_explorer_pid()
    if not pid or pid == os.getpid():
        return False
    try:
        subprocess.run(["taskkill", "/f", "/pid", str(pid)],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       timeout=10, check=False)
    except (OSError, subprocess.SubprocessError):
        return False
    # explorer 由系统延迟重启，忙时可能超过 2 秒；先等待，避免重复启动。
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        if find_explorer_pid() is not None:
            return True
        time.sleep(0.25)
    subprocess.Popen(["explorer.exe"])
    return True


def save_state(state):
    with open(STATE, "w", encoding="utf-8") as f:
        json.dump(state, f)


def load_state():
    if os.path.exists(STATE):
        try:
            with open(STATE, "r", encoding="utf-8") as f:
                return json.load(f)
        except Exception:
            pass
    return {"injected": False, "icon_size": 36, "multirow": False}


# ---------------- 托盘双排（v12r ini 开关） ----------------
def _tray_toolbar():
    """Shell_TrayWnd -> TrayNotifyWnd -> SysPager -> ToolbarWindow32"""
    tray = user32.FindWindowW("Shell_TrayWnd", None)
    if not tray:
        return None
    tn = user32.FindWindowExW(tray, None, "TrayNotifyWnd", None)
    if not tn:
        return None
    pg = user32.FindWindowExW(tn, None, "SysPager", None)
    if not pg:
        return None
    return user32.FindWindowExW(pg, None, "ToolbarWindow32", None)


def apply_tray_rows(enable, icon_size):
    """写 ini（v12r 250ms 轮询生效），再用跨进程 TB_GETROWS 验证。
    返回 (是否成功, 实际行数)。"""
    write_ini(icon_size, 2 if enable else 0)
    rows = -1
    for _ in range(12):  # 最多等 3 秒
        time.sleep(0.25)
        tb = _tray_toolbar()
        if tb:
            rows = int(user32.SendMessageW(tb, 0x0428, 0, 0))  # TB_GETROWS
            if (enable and rows == 2) or (not enable and rows == 1):
                return True, rows
    return False, rows


# ---------------- 生产五件套自动就位 ----------------
def read_ini_icon_size():
    """读当前 ini 的 IconSize；读不到返回 None。"""
    try:
        with open(INI, "r", encoding="mbcs", errors="ignore") as f:
            for line in f:
                s = line.strip()
                if s.lower().startswith("iconsize="):
                    return int(s.split("=", 1)[1])
    except Exception:
        pass
    return None


def read_ini_tray_rows():
    """读当前 ini 的 TrayRows；读不到返回 None。"""
    try:
        with open(INI, "r", encoding="mbcs", errors="ignore") as f:
            for line in f:
                s = line.strip()
                if s.lower().startswith("trayrows="):
                    return int(s.split("=", 1)[1])
    except Exception:
        pass
    return None


def ensure_ini_fix_keys():
    """补齐 [Diag] 修复开关（保留现有 IconSize 等值不动）。
    注意：必须写进 [Diag] 段内。早前用 open(INI,"a") 追加到文件尾，
    实际落到 [StartBtn] 段里，v33fix/v27patch 从 [Diag] 读不到 →
    Patch 取默认 0，点击守卫补丁静默不生效。"""
    content = _read_ini_text()
    if not content.strip():
        write_ini(read_ini_icon_size() or 55, 2)
        return
    # 只看 [Diag] 段里有没有这些键
    have, in_diag = set(), False
    for line in content.splitlines():
        s = line.strip()
        if s.startswith("["):
            in_diag = (s.lower() == "[diag]")
            continue
        if in_diag and "=" in s:
            have.add(s.split("=", 1)[0].strip().lower())
    missing = [(k, "1") for k in ("Patch", "Freeze", "FixClick") if k.lower() not in have]
    if missing:
        _update_section_keys("Diag", missing)


def ensure_combo():
    """打开 Studio 即生效：自动注入 explorer 缺失的生产 DLL，返回注入清单。
    全部已加载时不做任何事（不触发无谓的桌面刷新广播）。"""
    pid = find_explorer_pid()
    if not pid:
        return [], None
    injected, failures = [], []
    for dll in ALL_DLLS:
        if not os.path.exists(dll):
            continue
        loaded, _ = dll_loaded_in_explorer(dll)
        if loaded is True:
            continue  # 已加载
        # loaded=False 明确没注入；None 表示查不到模块列表（权限不足），也尝试注入
        ok, msg = inject_dll(pid, dll)
        if ok:
            injected.append(os.path.basename(dll))
        else:
            failures.append("%s：%s" % (os.path.basename(dll), msg))
        time.sleep(0.3)
    del LAST_INJECT_ERRORS[:]
    LAST_INJECT_ERRORS.extend(failures)
    if injected:
        ensure_ini_fix_keys()
        notify_explorer()
    return injected, pid


# ---------------- 开机自启动 / 后台注入 ----------------
def _startup_command():
    """返回无窗口解释器 + 合并主程序（若存在）+ 后台参数的注册表命令。"""
    if getattr(sys, "frozen", False):
        return subprocess.list2cmdline([os.path.abspath(sys.executable), "--background"])
    pythonw = os.path.join(os.path.dirname(sys.executable), "pythonw.exe")
    interpreter = pythonw if os.path.isfile(pythonw) else sys.executable
    merged = os.path.join(BASE, "TaskbarStudio.py")
    entry = merged if os.path.isfile(merged) else os.path.abspath(__file__)
    return subprocess.list2cmdline([interpreter, entry, "--background"])


def set_startup(enabled):
    """仅修改当前用户的 HKCU Run 项，不触碰系统级启动。"""
    if enabled:
        command = _startup_command()
        with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, STARTUP_KEY,
                                0, winreg.KEY_SET_VALUE) as key:
            winreg.SetValueEx(key, STARTUP_VALUE, 0, winreg.REG_SZ, command)
        return command
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, STARTUP_KEY,
                            0, winreg.KEY_SET_VALUE) as key:
            winreg.DeleteValue(key, STARTUP_VALUE)
    except FileNotFoundError:
        pass
    return None


def is_startup_enabled():
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, STARTUP_KEY,
                            0, winreg.KEY_QUERY_VALUE) as key:
            value, _ = winreg.QueryValueEx(key, STARTUP_VALUE)
        return bool(value)
    except OSError:
        return False


def _background_log(message):
    stamp = time.strftime("%Y-%m-%d %H:%M:%S")
    line = "[%s] %s\n" % (stamp, message)
    try:
        if os.path.isfile(BACKGROUND_LOG) and os.path.getsize(BACKGROUND_LOG) > 65536:
            os.replace(BACKGROUND_LOG, BACKGROUND_LOG + ".old")
        with open(BACKGROUND_LOG, "a", encoding="utf-8") as f:
            f.write(line)
    except Exception:
        pass


def run_background():
    """登录后等待 explorer 就绪，静默注入一次然后退出。"""
    mutex_name = "Local\\TaskbarSizeStudio.Background.v1"
    mutex = kernel32.CreateMutexW(None, False, mutex_name)
    if not mutex:
        _background_log("CreateMutex failed; background injection skipped")
        return 1
    if kernel32.GetLastError() == 183:  # ERROR_ALREADY_EXISTS
        kernel32.CloseHandle(mutex)
        return 0
    try:
        _background_log("background injection started")
        deadline = time.monotonic() + 20.0
        pid = None
        while time.monotonic() < deadline:
            pid = find_explorer_pid()
            if pid:
                break
            time.sleep(0.25)
        if not pid:
            _background_log("explorer not ready after 20 seconds")
            return 1
        injected, pid = ensure_combo()
        if LAST_INJECT_ERRORS:
            _background_log("explorer PID=%s; injected=%s; errors=%s" %
                            (pid, injected, "; ".join(LAST_INJECT_ERRORS)))
            return 1
        _background_log("explorer PID=%s; injected=%s; all hooks ready" %
                        (pid, injected or "none (already loaded)"))
        return 0
    except Exception as exc:
        _background_log("background injection exception: %s" % exc)
        return 1
    finally:
        kernel32.CloseHandle(mutex)


# ---------------- GUI ----------------
def build_gui(parent=None):
    """构建任务栏调节界面。

    parent=None：独立运行（兼容原入口，自建 root 并进入 mainloop）。
    parent=Frame：嵌入合并主程序的 Notebook 标签页，不创建新窗口。
    """
    import tkinter as tk
    from tkinter import ttk, messagebox

    state = load_state()

    # 打开即生效：自动注入缺失的生产四件套（新 explorer / 重启后无需手动操作）
    auto_injected, auto_pid = [], None
    try:
        auto_injected, auto_pid = ensure_combo()
    except Exception:
        pass
    if auto_injected:
        state["injected"] = True
        save_state(state)

    # 滑块初始值跟随 ini 现状（用户可能直接改过 ini）
    ini_icon = read_ini_icon_size()
    if ini_icon:
        state["icon_size"] = ini_icon
    # v3.4 修复：双排开关必须以 ini TrayRows 为准（state.json 可能过时，
    # 否则用户点"应用尺寸"会把 TrayRows=2 悄悄写回 0，双排无声失效）
    ini_rows = read_ini_tray_rows()
    if ini_rows is not None:
        state["multirow"] = (ini_rows >= 2)
        save_state(state)

    embedded = parent is not None
    root = parent if embedded else tk.Tk()
    # v3.7: 物理像素缩放。字体用「点」无需改（感知后 Tk 按物理 DPI 渲染），
    # 但几何/间距是像素单位，需按 DPI 放大，否则窗口和控件视觉上缩小 1/3。
    _dpi = root.winfo_fpixels('1i')
    _scale = _dpi / 96.0
    start_size_min, start_size_max = start_size_bounds(_dpi)
    def px(v):
        return max(1, int(round(v * _scale)))
    def phys(v):
        return px(v)
    if not embedded:
        root.title("任务栏尺寸调节工作室 v3.8")
        root.geometry(f"{px(470)}x{px(680)}")
        root.minsize(px(430), px(320))

    # 内容放在可滚动 Canvas 中：窗口可自由缩放，缩小高度也不会截断底部按钮。
    host = ttk.Frame(root)
    host.pack(fill="both", expand=True)
    canvas = tk.Canvas(host, highlightthickness=0, borderwidth=0)
    scrollbar = ttk.Scrollbar(host, orient="vertical", command=canvas.yview)
    canvas.configure(yscrollcommand=scrollbar.set)
    scrollbar.pack(side="right", fill="y")
    canvas.pack(side="left", fill="both", expand=True)
    frm = ttk.Frame(canvas, padding=px(16))
    content_window = canvas.create_window((0, 0), window=frm, anchor="nw")
    wrap_labels = []

    def _update_content_width(event):
        width = max(1, event.width)
        canvas.itemconfigure(content_window, width=width)
        wrap = max(px(120), width - px(32))
        for label in wrap_labels:
            label.configure(wraplength=wrap)
        icon_scale.configure(length=max(px(120), width - px(40)))

    def _update_scrollregion(event):
        canvas.configure(scrollregion=canvas.bbox("all"))

    canvas.bind("<Configure>", _update_content_width)
    frm.bind("<Configure>", _update_scrollregion)

    ttk.Label(frm, text="Win10 任务栏图标连续调节", font=("Microsoft YaHei", 15, "bold")).pack(anchor="w")
    module_lbl = ttk.Label(frm, text="图标 hook v6 · 双排 hook v12r · 点击修复 v27patch2+v33fix2 · 开始按钮 start_v7（生产五件套）",
                           font=("Microsoft YaHei", 9), foreground="#666")
    module_lbl.pack(anchor="w", pady=(px(2), px(4)))
    wrap_labels.append(module_lbl)
    ttk.Label(frm, text="图标 36~64px 连续生效（单排高度 = 图标 + 8px）",
              font=("Microsoft YaHei", 9), foreground="#666").pack(anchor="w", pady=(px(0), px(12)))

    if auto_injected:
        _names = "、".join(n.replace("taskbar_hook_", "").replace(".dll", "")
                           for n in auto_injected)
        status_var = tk.StringVar(
            value="状态：已自动注入 %s（explorer PID=%s）" % (_names, auto_pid))
    else:
        status_var = tk.StringVar(value="状态：检测中…")
    status_lbl = ttk.Label(frm, textvariable=status_var, font=("Microsoft YaHei", 10), anchor="w", justify="left")
    status_lbl.pack(fill="x", pady=(px(0), px(10)))
    wrap_labels.append(status_lbl)

    # 图标大小
    icon_var = tk.IntVar(value=state.get("icon_size", 36))
    row1 = ttk.Frame(frm); row1.pack(fill="x", pady=px(6))
    ttk.Label(row1, text="任务栏图标大小", font=("Microsoft YaHei", 10)).pack(anchor="w")
    icon_scale = ttk.Scale(row1, from_=ICON_MIN, to=ICON_MAX, orient="horizontal",
                           variable=icon_var, length=px(410))
    icon_scale.pack(pady=px(2))
    icon_lbl = ttk.Label(row1, text=f"{icon_var.get()} px", font=("Microsoft YaHei", 10, "bold"))
    icon_lbl.pack(anchor="e")

    def sync_labels():
        icon_lbl.config(text=f"{int(icon_var.get())} px")
        root.after(80, sync_labels)
    sync_labels()

    # 双排任务栏开关（v12r）
    multi_var = tk.BooleanVar(value=bool(state.get("multirow", False)))
    multi_chk = ttk.Checkbutton(
        frm, text="通知区域图标双排（托盘图标横向两行）", variable=multi_var,
        command=lambda: toggle_multirow(multi_var.get()))

    def toggle_multirow(enable):
        if not messagebox.askyesno(
                "确认",
                ("开启后通知区域/托盘图标横向排成两行，任务栏程序按钮仍保持一行。\n"
                 "关闭开关可完整还原（padding/按钮尺寸/行数全部恢复原状）。\n\n继续？")
                if enable else
                ("关闭后通知区域/托盘图标恢复单排，并保留当前图标尺寸。\n\n继续？")):
            multi_var.set(not enable)
            return
        multi_chk.config(state="disabled")
        status_var.set("状态：正在切换托盘双排…")
        root.update_idletasks()
        ok, rows = apply_tray_rows(enable, int(round(icon_var.get())))
        state["icon_size"] = int(round(icon_var.get()))
        state["multirow"] = enable
        save_state(state)
        multi_chk.config(state="normal")
        if ok:
            status_var.set(f"状态：{'已开启' if enable else '已关闭'}托盘双排（行数={rows}）")
        else:
            multi_var.set(not enable)
            messagebox.showerror("双排切换失败", f"托盘行数未变为预期值（实测 {rows}）")
            status_var.set(f"状态：切换失败（实测行数={rows}）")
    multi_chk.pack(anchor="w", pady=(px(6), px(0)))

    # ---------------- 开始按钮替换（start 系列） ----------------
    ttk.Separator(frm).pack(fill="x", pady=(px(10), px(4)))
    ttk.Label(frm, text="开始按钮替换", font=("Microsoft YaHei", 12, "bold")).pack(anchor="w")
    start_desc_lbl = ttk.Label(frm, text="三态：普通 / 悬停 / 按下。任一导入方式完成后自动启用。",
                               font=("Microsoft YaHei", 9), foreground="#666", anchor="w", justify="left")
    start_desc_lbl.pack(fill="x", pady=(px(0), px(4)))
    wrap_labels.append(start_desc_lbl)

    ini_start_en, ini_start_fit, ini_start_follow = read_start_btn()
    _ini_size = read_start_size()
    start_var = tk.BooleanVar(value=ini_start_en)
    startfit_var = tk.BooleanVar(value=ini_start_fit)
    startsize_var = tk.BooleanVar(value=ini_start_follow)
    # 滑块初值：固定大小用它本身；跟随模式用中间值占位（勾选时不生效）
    start_size_var = tk.IntVar(
        value=_ini_size if start_size_min <= _ini_size <= start_size_max
        else (start_size_min + start_size_max) // 2)

    # 方式一：三连图
    striprow = ttk.Frame(frm); striprow.pack(fill="x", pady=(px(2), px(0)))
    ttk.Label(striprow, text="方式一", font=("Microsoft YaHei", 9, "bold"),
              foreground="#888").pack(side="left", padx=(px(0), px(6)))
    ttk.Button(striprow, text="导入三连图（1张含3态连续图案）",
               command=lambda: ui_import_strip()).pack(side="left")
    strip_lbl = ttk.Label(striprow, text="", font=("Microsoft YaHei", 8),
                          foreground="#888", anchor="w", justify="left", wraplength=px(180))
    strip_lbl.pack(side="left", fill="x", expand=True, padx=px(6))

    # 方式二：3 张图（每态独立选择）
    ttk.Label(frm, text="方式二", font=("Microsoft YaHei", 9, "bold"),
              foreground="#888").pack(anchor="w", pady=(px(8), px(0)))
    picked = [None, None, None]
    picked_lbls = []
    names3 = ["普通", "悬停", "按下"]
    pickfrm = ttk.Frame(frm); pickfrm.pack(fill="x", pady=(px(2), px(0)))
    pickfrm.columnconfigure((0, 1, 2), weight=1, uniform="states")
    for i in range(3):
        col = ttk.Frame(pickfrm)
        col.grid(row=0, column=i, sticky="ew", padx=(0, px(6)))
        ttk.Label(col, text=names3[i], font=("Microsoft YaHei", 9)).pack(anchor="w")
        ttk.Button(col, text="选择图片…", width=10,
                   command=lambda i=i: ui_pick_one(i)).pack(anchor="w", pady=px(2))
        lbl = ttk.Label(col, text="未选择", font=("Microsoft YaHei", 8),
                        foreground="#999", width=14, anchor="w")
        lbl.pack(anchor="w", fill="x")
        picked_lbls.append(lbl)

    startrow2 = ttk.Frame(frm); startrow2.pack(fill="x", pady=(px(8), px(0)))
    start_chk = ttk.Checkbutton(
        startrow2, text="启用开始按钮替换", variable=start_var,
        command=lambda: ui_start_toggle())
    start_chk.pack(side="left", padx=px(3))
    fit_chk = ttk.Checkbutton(
        startrow2, text="等比居中（取消=拉伸铺满）", variable=startfit_var,
        command=lambda: ui_start_fit())
    fit_chk.pack(side="left", padx=px(12))
    # 窄窗口时自动把两个选项分成两行，避免固定横排挤压文字。
    def _arrange_start_options(event):
        if startrow2.winfo_width() >= start_chk.winfo_reqwidth() + fit_chk.winfo_reqwidth() + px(24):
            start_chk.pack_configure(side="left")
            fit_chk.pack_configure(side="left")
        else:
            start_chk.pack_configure(side="top", anchor="w")
            fit_chk.pack_configure(side="top", anchor="w")
    startrow2.bind("<Configure>", _arrange_start_options)

    startrow3 = ttk.Frame(frm); startrow3.pack(fill="x", pady=(px(4), px(0)))
    ttk.Checkbutton(
        startrow3, text="大小跟随任务栏图标（勾选后下方滑块无效）",
        variable=startsize_var,
        command=lambda: ui_start_size()).pack(side="left", padx=px(3))

    size_row = ttk.Frame(frm); size_row.pack(fill="x", pady=(px(4), px(0)))
    ttk.Label(size_row, text="按钮大小", font=("Microsoft YaHei", 9)).pack(
        side="left", padx=(px(3), px(4)))
    size_scale = ttk.Scale(
        size_row, from_=start_size_min, to=start_size_max, orient="horizontal",
        variable=start_size_var, length=px(200),
        command=lambda v: ui_start_size_scale())
    size_scale.pack(side="left")
    size_val_lbl = ttk.Label(
        size_row, text="", font=("Microsoft YaHei", 9, "bold"), foreground="#2a7")
    size_val_lbl.pack(side="left", padx=px(6))

    def _update_size_lbl():
        """刷新数值标签：显示逻辑像素、真实物理像素和当前 DPI。"""
        v = int(round(start_size_var.get()))
        physical = phys(v)
        note = "  =原图1:1" if physical == 80 else ""
        size_val_lbl.config(text="%d → %dpx（DPI %d）%s" %
                            (v, physical, _dpi, note))

    def _refresh_start_chk():
        """以 ini 为准同步勾选框和滑块，避免「点了反而关掉」的陷阱。"""
        en, _fit, _follow = read_start_btn()
        start_var.set(en)
        sz = read_start_size()
        if start_size_min <= sz <= start_size_max:
            start_size_var.set(sz)
        elif sz > 0:
            start_size_var.set(max(start_size_min,
                                   min(start_size_max, sz)))
        startsize_var.set(_follow)
        if _follow:
            size_scale.config(state="disabled")
        else:
            size_scale.config(state="normal")
        _update_size_lbl()

    def ui_import_strip():
        from tkinter import filedialog
        try:
            p = filedialog.askopenfilename(
                title="选择三连图（3格连续的图片，如 80x240）",
                filetypes=[("图片", "*.png;*.bmp;*.jpg;*.jpeg"), ("所有文件", "*.*")])
            if not p:
                return
            msg = import_start_images(strip_path=p)
            _refresh_start_chk()
            strip_lbl.config(text=os.path.basename(p), foreground="#2a7")
            # 清掉方式二的旧选择提示
            for i in range(3):
                picked[i] = None
                picked_lbls[i].config(text="未选择", foreground="#999")
            status_var.set("状态：" + msg)
            messagebox.showinfo("开始按钮", msg + "\n\n1 秒内自动生效；未出现则把鼠标移过开始按钮刷新。")
        except Exception as e:
            messagebox.showerror("导入失败", str(e))

    def ui_pick_one(i):
        from tkinter import filedialog
        try:
            p = filedialog.askopenfilename(
                title="选择「%s」态图片（第 %d/3 张）" % (names3[i], i + 1),
                filetypes=[("图片", "*.png;*.bmp;*.jpg;*.jpeg"), ("所有文件", "*.*")])
            if not p:
                return
            picked[i] = p
            picked_lbls[i].config(text=os.path.basename(p)[:18], foreground="#2a7")
            if all(picked):
                msg = import_start_images(multi_paths=list(picked))
                _refresh_start_chk()
                status_var.set("状态：" + msg)
                messagebox.showinfo("开始按钮", msg + "\n\n1 秒内自动生效；未出现则把鼠标移过开始按钮刷新。")
            else:
                status_var.set("状态：已选%s，还差 %s" %
                               (names3[i], "、".join(names3[j] for j in range(3) if not picked[j])))
        except Exception as e:
            messagebox.showerror("导入失败", str(e))

    def ui_start_toggle():
        set_start_btn(enabled=start_var.get())
        status_var.set("状态：开始按钮替换已%s" % ("启用" if start_var.get() else "关闭（恢复原版）"))

    def ui_start_fit():
        set_start_btn(fit=startfit_var.get())
        status_var.set("状态：图案%s" % ("等比居中" if startfit_var.get() else "拉伸铺满"))

    def ui_start_size():
        follow = startsize_var.get()
        if follow:
            set_start_btn(size=0)
            size_scale.config(state="disabled")
            status_var.set("状态：按钮大小跟随任务栏图标（%s px）" %
                           read_ini_icon_size())
        else:
            v = int(round(start_size_var.get()))
            set_start_btn(size=v)
            size_scale.config(state="normal")
            status_var.set("状态：按钮固定大小 %d 逻辑px（%d 物理px，DPI %d），1 秒内生效" %
                           (v, phys(v), _dpi))
        _update_size_lbl()

    def ui_start_size_scale():
        """拖动滑块：自动取消「跟随」勾选并写入固定 Size。"""
        if startsize_var.get():
            startsize_var.set(False)
            size_scale.config(state="normal")
        v = max(start_size_min,
                min(start_size_max, int(round(start_size_var.get()))))
        start_size_var.set(v)
        set_start_btn(size=v)
        _update_size_lbl()
        status_var.set("状态：按钮大小 %d 逻辑px（%d 物理px，DPI %d），1 秒内生效" %
                       (v, phys(v), _dpi))
    # DLL 每 1s 轮询 ini，改键后 1s 内生效，无需手动刷新

    def do_inject():
        pid = find_explorer_pid()
        if not pid:
            messagebox.showerror("错误", "找不到 explorer.exe 进程")
            return
        missing = []
        for dll in ALL_DLLS:
            loaded, _ = dll_loaded_in_explorer(dll)
            if loaded is False:
                missing.append(dll)
            elif loaded is None:
                missing.append(dll)  # 检测不到也尝试注入
        if not missing:
            messagebox.showinfo("提示", "生产五件套均已注入，无需重复注入")
            return
        for dll in missing:
            if not os.path.exists(dll):
                messagebox.showerror("错误", f"找不到 {dll}\n请先编译 DLL")
                return
        errs = []
        for dll in missing:
            ok, msg = inject_dll(pid, dll)
            if not ok:
                errs.append(f"{os.path.basename(dll)}: {msg}")
        if errs:
            messagebox.showerror("注入失败", "\n".join(errs))
        else:
            state["injected"] = True
            save_state(state)
            status_var.set(f"状态：已注入（explorer PID={pid}）")
            messagebox.showinfo("成功", "Hook 已注入 explorer.exe\n现在可以拖动滑块/切换双排了")

    def do_apply():
        icon = int(round(icon_var.get()))
        for dll in ALL_DLLS:
            loaded, _ = dll_loaded_in_explorer(dll)
            if not loaded:
                if not messagebox.askyesno("未注入", "Hook 尚未注入，是否先注入？"):
                    return
                do_inject()
                break
        write_ini(icon, 2 if multi_var.get() else 0)
        notify_explorer()
        state["icon_size"] = icon
        save_state(state)
        status_var.set(f"状态：已应用 图标{icon}px")

    def do_restore():
        if multi_var.get():
            toggle_multirow(False)
            if multi_var.get():
                return
        write_ini(0, 0)  # 0 = v6 hook 放行原值
        notify_explorer()
        state["icon_size"] = ICON_MIN
        state["multirow"] = False
        save_state(state)
        icon_var.set(ICON_MIN)
        status_var.set("状态：已还原为系统默认（单排）")

    def do_uninstall():
        if not messagebox.askyesno("确认", "卸载将还原默认、关闭开机自启动并重启资源管理器（任务栏会闪一下）。继续？"):
            return
        try:
            set_startup(False)
            startup_var.set(False)
        except OSError as exc:
            messagebox.showerror("关闭自启动失败", str(exc))
            return
        write_ini(0, 0)
        restart_explorer()
        state["injected"] = False
        state["multirow"] = False
        save_state(state)
        multi_var.set(False)
        icon_var.set(ICON_MIN)
        status_var.set("状态：已卸载，开机自启动已关闭，explorer 已重启")

    startup_var = tk.BooleanVar(value=is_startup_enabled())

    def toggle_startup():
        try:
            set_startup(startup_var.get())
        except OSError as exc:
            startup_var.set(not startup_var.get())
            messagebox.showerror("开机自启动设置失败", str(exc))
            return
        status_var.set("状态：开机自启动已%s" %
                       ("开启（登录后后台注入）" if startup_var.get() else "关闭"))

    ttk.Checkbutton(frm, text="开机自动启动（登录后后台静默注入）",
                    variable=startup_var, command=toggle_startup).pack(
                        anchor="w", pady=(px(8), px(0)))

    btnfrm = ttk.Frame(frm); btnfrm.pack(fill="x", pady=(px(14), px(6)))
    ttk.Button(btnfrm, text="① 注入 Hook", command=do_inject).pack(side="left", padx=px(3))
    ttk.Button(btnfrm, text="② 应用尺寸", command=do_apply).pack(side="left", padx=px(3))

    btnfrm2 = ttk.Frame(frm); btnfrm2.pack(fill="x", pady=px(6))
    ttk.Button(btnfrm2, text="还原默认", command=do_restore).pack(side="left", padx=px(3))
    ttk.Button(btnfrm2, text="卸载 Hook", command=do_uninstall).pack(side="left", padx=px(3))

    hint_lbl = ttk.Label(frm, text=("提示：>32px 为放大渲染，可能略模糊。托盘双排基于 explorer 竖放布局引擎，"
                                   "开关即时生效且完全可逆；关闭 Studio 后 ini 仍由 v12r 轮询维持。"),
                         font=("Microsoft YaHei", 8), foreground="#999", anchor="w", justify="left")
    hint_lbl.pack(fill="x", pady=(px(12), px(0)))
    wrap_labels.append(hint_lbl)

    def _scroll_mousewheel(event):
        if event.delta:
            canvas.yview_scroll(-1 if event.delta > 0 else 1, "units")
        return "break"

    def _bind_wheel(widget):
        widget.bind("<MouseWheel>", _scroll_mousewheel, add="+")
        for child in widget.winfo_children():
            _bind_wheel(child)

    _bind_wheel(host)

    def refresh_status():
        flags = [dll_loaded_in_explorer(d)[0] for d in ALL_DLLS]
        pid = find_explorer_pid()
        if all(f is True for f in flags):
            status_var.set("状态：五件套已注入（explorer PID=%s）" % pid)
        elif any(f is False for f in flags):
            miss = [os.path.basename(d).replace("taskbar_hook_", "").replace(".dll", "")
                    for d, f in zip(ALL_DLLS, flags) if f is False]
            status_var.set("状态：缺 %s（PID=%s）" % ("、".join(miss), pid))
        else:
            status_var.set("状态：未知（模块列表查询失败，注入按钮仍可用）")
        if LAST_INJECT_ERRORS:
            status_var.set(status_var.get() + " ｜ 注入失败：" + "；".join(LAST_INJECT_ERRORS[:2]))
        root.after(2000, refresh_status)
    refresh_status()
    _refresh_start_chk()  # 初始化同步开始按钮勾选框+大小滑块（以 ini 为准）

    if not embedded:
        root.mainloop()


if __name__ == "__main__":
    if "--install-startup" in sys.argv:
        print("开机自启动已设置：", set_startup(True))
        sys.exit(0)
    if "--uninstall-startup" in sys.argv:
        set_startup(False)
        print("开机自启动已关闭")
        sys.exit(0)
    if "--background" in sys.argv:
        sys.exit(run_background())
    if "--check" in sys.argv:
        pid = find_explorer_pid()
        print("explorer PID:", pid)
        print("v6 已加载:", dll_loaded_in_explorer(DLL)[0])
        print("v12r 已加载:", dll_loaded_in_explorer(DLL_TRAY)[0])
        tb = _tray_toolbar()
        if tb:
            print("托盘行数:", user32.SendMessageW(tb, 0x0428, 0, 0))
        print("DLL 存在:", os.path.exists(DLL), os.path.exists(DLL_TRAY))
        sys.exit(0)
    build_gui()
