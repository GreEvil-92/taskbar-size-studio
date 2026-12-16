# -*- coding: utf-8 -*-
"""
IconPackPOC.py —— 本机快捷方式图标替换 / 图标包（独立 POC 界面）

独立于 TaskbarSizeStudio.py 运行：不 import 生产 Studio，不触碰任务栏 hook。
配对键 = lnk 完整路径；exe 只用于分组显示 + 应用前校验。

操作：扫描 → 勾选条目 → 选图标 / 直接拖入图标文件 → 应用 → 刷新。
      可单条还原 / 全部还原 / 保存图标包 / 载入图标包。
      新图标框支持把 .ico/.png/.exe/.dll/.lnk 从资源管理器直接拖进来。
每次写入前自动把原 lnk 备份到 _recovery/iconpack_backup/。
"""
import os
import sys
import re
import json
import time
import ctypes
import glob
import hashlib
import shutil
import subprocess
import traceback


def _enable_dpi_awareness():
    try:
        ctypes.windll.shcore.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
        return
    except Exception:
        pass
    try:
        ctypes.windll.shcore.SetProcessDpiAwareness(2)
        return
    except Exception:
        pass
    try:
        ctypes.windll.user32.SetProcessDPIAware()
    except Exception:
        pass


_enable_dpi_awareness()   # 必须在 tkinter 导入前

import tkinter as tk
from tkinter import ttk, filedialog, messagebox
from PIL import Image, ImageTk
import iconpack as ip

BASE = (os.path.dirname(os.path.abspath(sys.executable))
        if getattr(sys, "frozen", False)
        else os.path.dirname(os.path.abspath(__file__)))
ICON_CACHE = os.path.join(BASE, "_recovery", "iconpack_icons")
PENDING = os.path.join(BASE, "_recovery", "iconpack_pending.json")  # 提权重启待办


def _is_admin():
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False

# ---------------------------------------------------------------- 文件拖放
# Tk 子控件在 Windows 上没有独立 HWND，因此把顶层窗口注册为投放目标，
# 再用 DragQueryPoint 换算落点：落在新图标框内给高亮反馈，落在窗口其它
# 位置同样生效（更好拖）。全程 ctypes，不引入 tkdnd / tkinterdnd2 依赖。
from ctypes import wintypes

_WM_DROPFILES = 0x0233
_WM_COPYDATA = 0x004A
_WM_COPYGLOBALDATA = 0x0049      # UIPI 下 WM_DROPFILES 依赖它
_GWLP_WNDPROC = -4
_MSGFLT_ALLOW = 1

_u32 = ctypes.windll.user32
_s32 = ctypes.windll.shell32


class _POINT(ctypes.Structure):
    _fields_ = [("x", ctypes.c_long), ("y", ctypes.c_long)]


_LRESULT = wintypes.LPARAM
_WNDPROC = ctypes.WINFUNCTYPE(_LRESULT, wintypes.HWND, wintypes.UINT,
                              wintypes.WPARAM, wintypes.LPARAM)

_s32.DragAcceptFiles.argtypes = [wintypes.HWND, wintypes.BOOL]
_s32.DragAcceptFiles.restype = None


class _SHELLEXECUTEINFOW(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.DWORD),
        ("fMask", ctypes.c_ulong),
        ("hwnd", wintypes.HWND),
        ("lpVerb", wintypes.LPCWSTR),
        ("lpFile", wintypes.LPCWSTR),
        ("lpParameters", wintypes.LPCWSTR),
        ("lpDirectory", wintypes.LPCWSTR),
        ("nShow", ctypes.c_int),
        ("hInstApp", wintypes.HINSTANCE),
        ("lpIDList", ctypes.c_void_p),
        ("lpClass", wintypes.LPCWSTR),
        ("hkeyClass", wintypes.HKEY),
        ("dwHotKey", wintypes.DWORD),
        ("hIcon", wintypes.HANDLE),
        ("hProcess", wintypes.HANDLE),
    ]


_SEE_MASK_NOCLOSEPROCESS = 0x00000040
# 用 use_last_error=True 单独加载 shell32，才能可靠拿到 ShellExecuteExW 的错误码
_s32_le = ctypes.WinDLL("shell32", use_last_error=True)
_s32_le.ShellExecuteExW.argtypes = [ctypes.POINTER(_SHELLEXECUTEINFOW)]
_s32_le.ShellExecuteExW.restype = wintypes.BOOL
_s32.ShellExecuteExW.argtypes = [ctypes.POINTER(_SHELLEXECUTEINFOW)]
_s32.ShellExecuteExW.restype = wintypes.BOOL
_s32.DragQueryFileW.argtypes = [ctypes.c_void_p, wintypes.UINT,
                                wintypes.LPWSTR, wintypes.UINT]
_s32.DragQueryFileW.restype = wintypes.UINT
_s32.DragQueryPoint.argtypes = [ctypes.c_void_p, ctypes.POINTER(_POINT)]
_s32.DragQueryPoint.restype = wintypes.BOOL
_s32.DragFinish.argtypes = [ctypes.c_void_p]
_s32.DragFinish.restype = None
_u32.ClientToScreen.argtypes = [wintypes.HWND, ctypes.POINTER(_POINT)]
_u32.ClientToScreen.restype = wintypes.BOOL

try:
    _SetWLP = _u32.SetWindowLongPtrW
    _GetWLP = _u32.GetWindowLongPtrW
except AttributeError:            # 32 位 Python 的 user32 没有 Ptr 版本
    _SetWLP = _u32.SetWindowLongW
    _GetWLP = _u32.GetWindowLongW
_SetWLP.argtypes = [wintypes.HWND, ctypes.c_int, ctypes.c_void_p]
_SetWLP.restype = ctypes.c_void_p
_GetWLP.argtypes = [wintypes.HWND, ctypes.c_int]
_GetWLP.restype = ctypes.c_void_p

_CWP = _u32.CallWindowProcW
_CWP.argtypes = [ctypes.c_void_p, wintypes.HWND, wintypes.UINT,
                 wintypes.WPARAM, wintypes.LPARAM]
_CWP.restype = _LRESULT

try:
    # 以管理员运行时，UIPI 会拦掉资源管理器发来的 WM_DROPFILES，需显式放行
    _AllowMsg = _u32.ChangeWindowMessageFilterEx
    _AllowMsg.argtypes = [wintypes.HWND, wintypes.UINT,
                          wintypes.DWORD, ctypes.c_void_p]
    _AllowMsg.restype = wintypes.BOOL
except AttributeError:
    _AllowMsg = None


_ICO_SIZES = [(16, 16), (24, 24), (32, 32), (48, 48),
              (64, 64), (128, 128), (256, 256)]
try:
    _LANCZOS = Image.Resampling.LANCZOS
except AttributeError:                      # 旧 Pillow
    _LANCZOS = Image.LANCZOS


def _cached_ico_path(path, suffix="multi"):
    """按源文件路径/时间/大小生成稳定缓存名，避免同名图片互相覆盖。"""
    try:
        st = os.stat(path)
        seed = "%s|%d|%d|%s" % (os.path.abspath(path), st.st_size,
                               int(st.st_mtime), suffix)
    except Exception:
        seed = os.path.abspath(path) + "|" + suffix
    digest = hashlib.sha256(seed.encode("utf-8")).hexdigest()[:12]
    base = os.path.splitext(os.path.basename(path))[0]
    return os.path.join(ICON_CACHE, "%s_%s.ico" % (base[:40], digest))


def _make_multisize_ico(source_image, out):
    """把任意来源图像补齐为任务栏/桌面需要的多尺寸 ICO。

    关键点：必须包含 256px。任务栏放大后 shell 会优先选大尺寸图标，
    如果 ICO 最大只有 48px，图标会明显小于其他系统图标。
    """
    from PIL import Image as _Image
    im = source_image.convert("RGBA")
    bbox = im.getchannel("A").getbbox()
    if bbox:
        # 去掉四周透明边并按最长边补正方形，避免图案在图标框里显得偏小。
        l, t, r, b = bbox
        crop = im.crop((l, t, r, b))
        side = max(crop.size)
        square = _Image.new("RGBA", (side, side), (0, 0, 0, 0))
        square.paste(crop, ((side - crop.width) // 2,
                            (side - crop.height) // 2))
        im = square
    largest = max(im.size)
    if largest < 256:
        im = im.resize((256, 256), _LANCZOS)
    os.makedirs(ICON_CACHE, exist_ok=True)
    # Pillow 会按 sizes 自动生成各尺寸；append_images 在本机 Pillow 版本
    # 只会写出第一帧，不能用于生成多尺寸 ICO。
    im.save(out, format="ICO", sizes=_ICO_SIZES)
    return out


def ensure_ico(path):
    """把 PNG/JPG/BMP/ICO 转成含 256px 的多尺寸 ICO。

    exe/dll/icl 是图标库，索引由界面单独指定，原样返回。
    """
    if not path:
        return None
    low = path.lower()
    if low.endswith((".exe", ".dll", ".icl")):
        return path
    try:
        if low.endswith(".ico"):
            im = Image.open(path)
            sizes = set(im.ico.sizes()) if hasattr(im, "ico") else set()
            if (256, 256) in sizes and {(16, 16), (32, 32), (48, 48)} <= sizes:
                return path
            largest = max(sizes) if sizes else im.size
            src = im.ico.getimage(largest) if hasattr(im, "ico") else im
            out = _cached_ico_path(path, "multi")
            return _make_multisize_ico(src, out)
        if low.endswith((".png", ".jpg", ".jpeg", ".bmp", ".webp")):
            im = Image.open(path)
            out = _cached_ico_path(path, "image")
            return _make_multisize_ico(im, out)
    except Exception as e:
        messagebox.showerror("图标转换失败", str(e))
        return None
    messagebox.showwarning("不支持的格式", "请选择 .ico / .png / .exe / .dll 文件")
    return None


def can_write_lnk(path):
    """真实尝试以写方式打开 lnk；os.access 在 Windows 上不可靠。"""
    try:
        with open(path, "rb+"):
            return True
    except Exception:
        return False


# ---------------------------------------------------------------- 任务栏小图标修复
# 背景：TaskbarSizeStudio 把任务栏按钮放大后，部分程序（典型：WizTree）仍按
# 运行中窗口的小图标绘制，按钮大但图标小。实测把带 256px 图标的快捷方式固定到
# 任务栏后，explorer 会改走快捷方式图标路径，图标恢复正常大小。
# 这里只对“当前正在运行”的目标程序动手，避免批量应用图标时给所有软件都加固定项。

class _PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [
        ("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD),
        ("th32ProcessID", wintypes.DWORD),
        ("th32DefaultHeapID", ctypes.c_void_p),
        ("th32ModuleID", wintypes.DWORD), ("cntThreads", wintypes.DWORD),
        ("th32ParentProcessID", wintypes.DWORD),
        ("pcPriClassBase", wintypes.LONG), ("dwFlags", wintypes.DWORD),
        ("szExeFile", wintypes.WCHAR * 260),
    ]


def running_exe_identities():
    """返回 (完整路径集合, 文件名集合)，均为 normcase 后的形式。

    PROCESS_QUERY_LIMITED_INFORMATION 可以读取管理员进程的完整路径，
    不需要提权；比 tasklist 解析本地化表头可靠。
    """
    paths, names = set(), set()
    k = ctypes.windll.kernel32
    k.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
    k.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    k.Process32FirstW.argtypes = [wintypes.HANDLE,
                                  ctypes.POINTER(_PROCESSENTRY32W)]
    k.Process32FirstW.restype = wintypes.BOOL
    k.Process32NextW.argtypes = [wintypes.HANDLE,
                                 ctypes.POINTER(_PROCESSENTRY32W)]
    k.Process32NextW.restype = wintypes.BOOL
    k.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    k.OpenProcess.restype = wintypes.HANDLE
    k.QueryFullProcessImageNameW.argtypes = [
        wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR,
        ctypes.POINTER(wintypes.DWORD)]
    snap = k.CreateToolhelp32Snapshot(0x2, 0)  # TH32CS_SNAPPROCESS
    if snap == wintypes.HANDLE(-1).value:
        return paths, names
    try:
        pe = _PROCESSENTRY32W()
        pe.dwSize = ctypes.sizeof(pe)
        ok = k.Process32FirstW(snap, ctypes.byref(pe))
        while ok:
            if pe.szExeFile:
                names.add(os.path.normcase(pe.szExeFile))
                h = k.OpenProcess(0x1000, False, pe.th32ProcessID)
                if h:
                    buf = ctypes.create_unicode_buffer(2048)
                    size = wintypes.DWORD(len(buf))
                    if k.QueryFullProcessImageNameW(h, 0, buf,
                                                    ctypes.byref(size)):
                        paths.add(os.path.normcase(buf.value))
                    k.CloseHandle(h)
            ok = k.Process32NextW(snap, ctypes.byref(pe))
    finally:
        k.CloseHandle(snap)
    return paths, names


def _safe_link_name(name):
    s = re.sub(r'[\\/:*?"<>|]', "_", name or "").strip()
    return s or "快捷方式"


def _create_lnk(path, target, args="", workdir="", icon="", index=0, desc=""):
    """从零创建一个 lnk。用 IShellLinkW，不走 WScript.Shell ProgID。"""
    import pythoncom
    from win32com.shell import shell
    pythoncom.CoInitialize()
    sl = pythoncom.CoCreateInstance(shell.CLSID_ShellLink, None,
                                    pythoncom.CLSCTX_INPROC_SERVER,
                                    shell.IID_IShellLinkW)
    sl.SetPath(os.path.abspath(target))
    sl.SetArguments(args or "")
    sl.SetWorkingDirectory(workdir or os.path.dirname(os.path.abspath(target)))
    sl.SetIconLocation(icon or "", int(index or 0))
    sl.SetDescription(desc or "")
    pf = sl.QueryInterface(pythoncom.IID_IPersistFile)
    pf.Save(os.path.abspath(path), 1)
    return path


class App:
    def __init__(self, root, container=None, embedded=False):
        # root 始终是真正的顶层 Tk 窗口，负责 Win32 拖放 / 关闭协议；
        # container 是实际承载控件的 Frame，合并主程序中就是 Notebook 标签页。
        self.root = root
        self.container = container if container is not None else root
        self.embedded = embedded
        self.rows = []
        self.by_iid = {}
        self.new_icon = None
        self._photo = None
        self._cur_photo = None
        self._thumbs = {}
        self.hwnd = None
        self._old_proc = None
        self._drop_cb = None          # 必须持有引用，否则被 GC 后回调会崩
        self._drop_ok = False
        self._drop_queue = []         # wndproc 只入队，Tk 定时器出队，避免重入 Tcl
        self._closing = False
        self.var_fix_taskbar = tk.BooleanVar(value=True)

        dpi = root.winfo_fpixels("1i")
        self.sc = dpi / 96.0

        def px(v):
            return max(1, int(round(v * self.sc)))
        self.px = px

        if not embedded:
            root.title("图标包 POC · 本机快捷方式图标替换")
            root.geometry("%dx%d" % (px(1080), px(720)))
            root.minsize(px(900), px(600))

        style = ttk.Style()
        try:
            style.theme_use("clam")
        except Exception:
            pass
        style.configure("Treeview", rowheight=px(24))
        style.configure("TButton", padding=(px(8), px(4)))

        outer = ttk.Frame(self.container, padding=px(10))
        outer.pack(fill="both", expand=True)

        hdr = ttk.Frame(outer)
        hdr.pack(fill="x")
        ttk.Label(hdr, text="本机快捷方式图标替换 / 图标包",
                  font=("Microsoft YaHei", 14, "bold")).pack(anchor="w")
        ttk.Label(hdr, text="配对键 = lnk 完整路径（唯一稳定） · exe 仅用于分组与校验 · "
                  "新图标可直接拖入文件 · 写入前自动备份",
                  font=("Microsoft YaHei", 9), foreground="#666").pack(anchor="w")

        # ---------- 顶部工具条 ----------
        bar = ttk.Frame(outer)
        bar.pack(fill="x", pady=(px(8), px(6)))
        ttk.Button(bar, text="重新扫描", command=self.rescan).pack(side="left")
        ttk.Button(bar, text="刷新任务栏图标", command=self.refresh).pack(side="left", padx=(px(6), 0))
        ttk.Button(bar, text="重启 explorer", command=self.restart_explorer).pack(side="left", padx=(px(6), 0))
        admin_txt = "管理员权限 ✓" if _is_admin() else "普通权限（系统目录需提权）"
        self.lbl_admin = ttk.Label(bar, text=admin_txt,
                                   foreground="#0a7" if _is_admin() else "#c60")
        self.lbl_admin.pack(side="left", padx=(px(10), 0))
        self.var_search = tk.StringVar()
        self.var_search.trace_add("write", lambda *_: self.populate())
        ent = ttk.Entry(bar, textvariable=self.var_search, width=26)
        ent.pack(side="left", padx=(px(12), px(4)))
        ttk.Label(bar, text="搜索名称/exe").pack(side="left")
        self.var_only_exe = tk.BooleanVar(value=False)
        ttk.Checkbutton(bar, text="仅有效 exe", variable=self.var_only_exe,
                        command=self.populate).pack(side="left", padx=(px(12), 0))
        self.var_only_changed = tk.BooleanVar(value=False)
        ttk.Checkbutton(bar, text="仅已替换", variable=self.var_only_changed,
                        command=self.populate).pack(side="left", padx=(px(8), 0))
        self.lbl_count = ttk.Label(bar, text="")
        self.lbl_count.pack(side="right")

        # ---------- 主体：左清单 / 右详情 ----------
        body = ttk.Frame(outer)
        body.pack(fill="both", expand=True)

        left = ttk.Frame(body)
        left.pack(side="left", fill="both", expand=True)
        # 图标显示在 #0 树列（image= 参数对应它），故用 tree headings
        cols = ("name", "exe", "scope", "state")
        self.tree = ttk.Treeview(left, columns=cols, show="tree headings",
                                 selectmode="extended")
        self.tree.heading("#0", text="图标")
        self.tree.column("#0", width=px(56), anchor="center", stretch=False)
        heads = [("name", "快捷方式", 200),
                 ("exe", "所属 exe（辅助分组）", 190),
                 ("scope", "位置", 100), ("state", "状态", 100)]
        for c, t, w in heads:
            self.tree.heading(c, text=t)
            self.tree.column(c, width=px(w), anchor="w",
                             stretch=(c in ("name", "exe")))
        vs = ttk.Scrollbar(left, orient="vertical", command=self.tree.yview)
        self.tree.configure(yscrollcommand=vs.set)
        self.tree.pack(side="left", fill="both", expand=True)
        vs.pack(side="right", fill="y")
        self.tree.bind("<<TreeviewSelect>>", self.on_select)
        self.tree.tag_configure("changed", background="#e8f4ea")
        self.tree.tag_configure("bad", foreground="#a00")

        right = ttk.Frame(body, padding=(px(12), 0))
        right.pack(side="right", fill="y")
        ttk.Label(right, text="选中项", font=("Microsoft YaHei", 11, "bold")).pack(anchor="w")
        self.detail = tk.Text(right, width=42, height=12, wrap="word",
                              font=("Consolas", 9), relief="flat",
                              background="#f5f5f5")
        self.detail.pack(fill="x", pady=(px(4), px(8)))
        self.detail.configure(state="disabled")

        prev = ttk.Frame(right)
        prev.pack(fill="x")
        self.lbl_cur = ttk.Label(prev, text="当前图标")
        self.lbl_cur.grid(row=0, column=0, padx=(0, px(16)), sticky="w")
        # tk.Label 的 width/height 是字符单位，必须用 image 固定为像素尺寸
        self._blank = ImageTk.PhotoImage(
            Image.new("RGBA", (px(64), px(64)), (0, 0, 0, 0)))
        self.can_cur = tk.Label(prev, image=self._blank, relief="groove")
        self.can_cur.grid(row=1, column=0, padx=(0, px(16)), pady=(px(4), px(8)))

        # 投放区：加边框明示"可以把文件丢进来"，也用作落点判定矩形
        self.drop_zone = tk.Frame(prev, highlightthickness=1,
                                  highlightbackground="#b8b8b8",
                                  highlightcolor="#2a7bd4",
                                  padx=px(6), pady=px(4))
        self.drop_zone.grid(row=0, column=1, rowspan=2, sticky="nw",
                            pady=(0, px(8)))
        self.lbl_new = ttk.Label(self.drop_zone, text="新图标（拖入文件）")
        self.lbl_new.pack(anchor="w")
        self.can_new = tk.Label(self.drop_zone, image=self._blank,
                                relief="groove", background="#fafafa")
        self.can_new.pack(pady=(px(4), 0))
        ttk.Label(self.drop_zone, text="拖入 .ico / .png / .exe / .dll / .lnk",
                  font=("Microsoft YaHei", 8), foreground="#888").pack(anchor="w")

        ttk.Button(right, text="选择图标文件…", command=self.pick_icon).pack(fill="x")
        frm_idx = ttk.Frame(right)
        frm_idx.pack(fill="x", pady=(px(4), px(8)))
        ttk.Label(frm_idx, text="图标索引").pack(side="left")
        self.var_idx = tk.StringVar(value="0")
        ttk.Entry(frm_idx, textvariable=self.var_idx, width=8).pack(side="left", padx=(px(6), 0))
        ttk.Label(frm_idx, text="（dll/exe 图标库用，可为负）",
                  foreground="#888").pack(side="left", padx=(px(6), 0))

        ttk.Checkbutton(
            right, text="应用后修复任务栏小图标（自动固定）",
            variable=self.var_fix_taskbar).pack(fill="x", pady=(0, px(4)))
        ttk.Button(right, text="应用到选中项", command=self.apply_sel).pack(fill="x", pady=(0, px(4)))
        self.btn_admin = ttk.Button(
            right, text="以管理员身份重启并应用", command=self.apply_as_admin)
        self.btn_admin.pack(fill="x", pady=(0, px(4)))
        if _is_admin():
            self.btn_admin.configure(state="disabled",
                                     text="已是管理员权限")
        ttk.Button(right, text="还原选中项", command=self.revert_sel).pack(fill="x", pady=(0, px(4)))
        ttk.Button(right, text="全部还原", command=self.revert_all).pack(fill="x")

        # ---------- 底部：图标包 ----------
        foot = ttk.LabelFrame(outer, text="图标包（本机快照）", padding=px(8))
        foot.pack(fill="x", pady=(px(8), 0))
        ttk.Button(foot, text="保存为图标包…", command=self.save_pack).pack(side="left")
        ttk.Button(foot, text="载入图标包…", command=self.load_pack).pack(side="left", padx=(px(8), 0))
        ttk.Button(foot, text="打开备份目录", command=self.open_backup).pack(side="left", padx=(px(8), 0))
        self.status = ttk.Label(foot, text="就绪")
        self.status.pack(side="right")

        root.protocol("WM_DELETE_WINDOW", self._on_close)
        root.after(150, self._install_drop)   # 等顶层 HWND 真正创建出来
        self.rescan()
        if "--apply-pending" in sys.argv:
            root.after(300, self.resume_pending)   # 提权重启后自动恢复应用

    # ------------------------------------------------------------ 拖放
    def _install_drop(self):
        """把顶层窗口注册为 WM_DROPFILES 投放目标（只装一次）。"""
        if self._drop_ok:            # 防重入：after 与手动调用可能撞车
            return
        try:
            hwnd = int(self.root.winfo_id())
            if not hwnd:
                self.root.after(200, self._install_drop)
                return
            self.hwnd = hwnd
            if _AllowMsg:
                for m in (_WM_DROPFILES, _WM_COPYDATA, _WM_COPYGLOBALDATA):
                    _AllowMsg(hwnd, m, _MSGFLT_ALLOW, None)
            _s32.DragAcceptFiles(hwnd, True)
            self._old_proc = _GetWLP(hwnd, _GWLP_WNDPROC)
            self._drop_cb = _WNDPROC(self._wndproc)
            _SetWLP(hwnd, _GWLP_WNDPROC,
                    ctypes.cast(self._drop_cb, ctypes.c_void_p))
            self._drop_ok = bool(self._old_proc)
            if self._drop_ok:
                self.root.after(50, self._poll_drop)
            s = self.status.cget("text")
            if "拖放" not in s:
                self.status.configure(
                    text=s + (" · 拖放已启用" if self._drop_ok
                              else " · 拖放未启用，请用选择按钮"))
        except Exception:
            self._drop_ok = False
            s = self.status.cget("text")
            if "拖放" not in s:
                self.status.configure(text=s + " · 拖放未启用，请用选择按钮")

    def _wndproc(self, hwnd, msg, wparam, lparam):
        """窗口过程替换：只截 WM_DROPFILES，其余原样转发给 Tk。"""
        try:
            if msg == _WM_DROPFILES:
                hdrop = ctypes.c_void_p(wparam)
                try:
                    cnt = _s32.DragQueryFileW(hdrop, 0xFFFFFFFF, None, 0)
                    paths = []
                    for i in range(cnt):
                        n = _s32.DragQueryFileW(hdrop, i, None, 0)
                        buf = ctypes.create_unicode_buffer(n + 1)
                        _s32.DragQueryFileW(hdrop, i, buf, n + 1)
                        if buf.value:
                            paths.append(buf.value)
                    pt = _POINT()
                    _s32.DragQueryPoint(hdrop, ctypes.byref(pt))
                    _u32.ClientToScreen(hwnd, ctypes.byref(pt))
                finally:
                    _s32.DragFinish(hdrop)
                if paths:
                    # 只碰 Win32 / Python 数据结构，绝不在窗口过程里调用 Tk API：
                    # 真实拖入时 WM_DROPFILES 从 Tk 消息泵到达，直接 root.after
                    # 会重入 Tcl 事件系统，可能原生崩溃。交给 _poll_drop 统一处理。
                    self._drop_queue.append((paths, pt.x, pt.y))
                return 0
        except Exception:
            return 0
        try:
            return _CWP(self._old_proc, hwnd, msg, wparam, lparam)
        except Exception:
            return 0

    def _poll_drop(self):
        """在正常 Tk 事件循环里消费拖放队列；窗口过程绝不直接调 Tk。"""
        if self._closing:
            return
        try:
            while self._drop_queue:
                paths, x, y = self._drop_queue.pop(0)
                try:
                    self._on_drop(paths, x, y)
                except Exception:
                    traceback.print_exc()
        except Exception:
            traceback.print_exc()
        self.root.after(50, self._poll_drop)

    def _in_drop_zone(self, x, y):
        try:
            w = self.drop_zone
            return (w.winfo_rootx() <= x <= w.winfo_rootx() + w.winfo_width() and
                    w.winfo_rooty() <= y <= w.winfo_rooty() + w.winfo_height())
        except Exception:
            return False

    def _flash_zone(self):
        """投放成功闪一下蓝边，给出落点反馈。"""
        try:
            self.drop_zone.configure(highlightthickness=2,
                                     highlightbackground="#2a7bd4",
                                     highlightcolor="#2a7bd4")
            self.root.after(400, self._unflash_zone)
        except Exception:
            pass

    def _unflash_zone(self):
        try:
            self.drop_zone.configure(highlightthickness=1,
                                     highlightbackground="#b8b8b8",
                                     highlightcolor="#2a7bd4")
        except Exception:
            pass

    def _on_drop(self, paths, x, y):
        exts = (".ico", ".png", ".jpg", ".jpeg", ".bmp", ".webp",
                ".exe", ".dll", ".icl", ".lnk")
        cand = [p for p in paths
                if p.lower().endswith(exts) and os.path.isfile(p)]
        if not cand:
            self.status.configure(text="拖入的文件不支持（需 ico/png/exe/dll/lnk）")
            return
        hit = self._in_drop_zone(x, y)
        self._flash_zone()
        self._use_icon(cand[0])
        if self.new_icon:
            tail = "（多个文件仅取第一个）" if len(paths) > 1 else ""
            tail += "" if hit else "（落在窗口空白处，同样已生效）"
            self.status.configure(text="已拖入 %s%s" %
                                  (os.path.basename(cand[0]), tail))

    def _on_close(self):
        self._closing = True
        try:
            if self._drop_ok and self.hwnd and self._old_proc:
                _SetWLP(self.hwnd, _GWLP_WNDPROC, self._old_proc)
                self._drop_ok = False
                _s32.DragAcceptFiles(self.hwnd, False)
        except Exception:
            pass
        self.root.destroy()

    # ------------------------------------------------------------ 清单
    def rescan(self):
        self.status.configure(text="扫描中…")
        self.root.update_idletasks()
        try:
            self.rows = ip.scan()
            self.populate()
            self.status.configure(text="扫描完成：%d 个 lnk" % len(self.rows))
        except Exception as e:
            messagebox.showerror("扫描失败", traceback.format_exc())
            self.status.configure(text="扫描失败")

    def populate(self):
        self.tree.delete(*self.tree.get_children())
        self.by_iid.clear()
        q = self.var_search.get().strip().lower()
        only_exe = self.var_only_exe.get()
        only_changed = self.var_only_changed.get()
        shown = 0
        for i, r in enumerate(self.rows):
            if only_exe and not r["target_ok"]:
                continue
            changed = (r["icon"] or "") != (r["old_icon"] or "")
            if only_changed and not changed:
                continue
            if q and q not in (r["name"] + " " + r["exe"] + " " +
                               (r["icon"] or "")).lower():
                continue
            state = "已替换" if changed else ("已自定义" if r["custom"] else "系统默认")
            if not r["target_ok"] and r["target"]:
                state = "target失效"
            iid = str(i)
            thumb = self._thumb(r["key"])
            self.tree.insert("", "end", iid=iid,
                             image=thumb if thumb else "",
                             values=(r["name"], r["exe"], r["scope"], state),
                             tags=("changed",) if changed else ())
            self.by_iid[iid] = r
            shown += 1
        self.lbl_count.configure(text="显示 %d / %d" % (shown, len(self.rows)))

    def _thumb(self, lnk):
        if lnk in self._thumbs:
            return self._thumbs[lnk]
        try:
            im = ip.icon_preview(lnk, 16)
            if im:
                ph = ImageTk.PhotoImage(im)
                self._thumbs[lnk] = ph
                return ph
        except Exception:
            pass
        return None

    # ------------------------------------------------------------ 详情
    def selected_rows(self):
        return [self.by_iid[i] for i in self.tree.selection()
                if i in self.by_iid]

    def on_select(self, _=None):
        rows = self.selected_rows()
        self._cur_photo = None
        self.can_cur.configure(image="")
        if not rows:
            self._set_detail("（未选中）")
            return
        r = rows[0]
        ok, msg = ip.verify_target(r)
        txt = ("主键(lnk)：\n  %s\n\n"
               "名称：%s   位置：%s\n"
               "target：\n  %s\n"
               "exe 分组：%s\n\n"
               "当前 IconLocation：\n  %s , %d\n"
               "原始 IconLocation：\n  %s , %d\n\n"
               "target 校验：%s\n"
               "选中数量：%d") % (
                   r["key"], r["name"], r["scope"],
                   r["target"] or "(空)", r["exe"],
                   r["icon"] or "(空 → 系统自动取图标)", r["index"],
                   r["old_icon"] or "(空)", r["old_index"],
                   "通过 · " + msg if ok else "⚠ " + msg,
                   len(rows))
        self._set_detail(txt)
        try:
            im = ip.icon_preview(r["key"], 48)
            if im:
                self._cur_photo = ImageTk.PhotoImage(im)
                self.can_cur.configure(image=self._cur_photo)
        except Exception:
            pass

    def _set_detail(self, s):
        self.detail.configure(state="normal")
        self.detail.delete("1.0", "end")
        self.detail.insert("1.0", s)
        self.detail.configure(state="disabled")

    # ------------------------------------------------------------ 图标选择
    def pick_icon(self):
        p = filedialog.askopenfilename(
            title="选择图标文件",
            filetypes=[("图标/图片", "*.ico;*.png;*.jpg;*.bmp;*.webp"),
                       ("图标库", "*.exe;*.dll;*.icl"),
                       ("快捷方式", "*.lnk"), ("所有文件", "*.*")])
        if p:
            self._use_icon(p)

    def _use_icon(self, path):
        """「选择」按钮与拖放共用的入口：解析 → 转换 → 刷新新图标框。"""
        p = os.path.abspath(path)
        idx_override = None
        # 拖入/选中 .lnk 时，把它当前生效的 IconLocation 当作图标来源，
        # 并顺带把图标索引带过来（dll/exe 图标库场景很有用）。
        if p.lower().endswith(".lnk"):
            info = ip.read_lnk(p) or {}
            src = info.get("icon") or info.get("target") or ""
            if "%" in src:
                src = os.path.expandvars(src)
            if not (src and os.path.isfile(src)):
                messagebox.showwarning(
                    "无法取图标", "这个快捷方式没有可读取的图标来源：\n%s" % p)
                return
            idx_override = info.get("index", 0)
            p = src
        conv = ensure_ico(p)
        if not conv:
            return
        self.new_icon = conv
        self.lbl_new.configure(text=os.path.basename(conv)[:22])
        if idx_override is not None:
            self.var_idx.set(str(idx_override))
        try:
            if conv.lower().endswith((".png", ".jpg", ".bmp", ".webp")):
                im = Image.open(conv).convert("RGBA")
            else:
                im = ip.icon_preview(conv, 48)
            if im:
                self._photo = ImageTk.PhotoImage(im.resize((56, 56)))
                self.can_new.configure(image=self._photo)
        except Exception:
            self.can_new.configure(image="")
        self.status.configure(text="已选图标：%s" % os.path.basename(conv))

    def _index(self):
        try:
            return int(self.var_idx.get().strip() or "0")
        except ValueError:
            messagebox.showwarning("索引无效", "图标索引需为整数（可为负）")
            return None

    # ------------------------------------------------------------ 应用 / 还原
    def _apply_rows(self, rows, icon, idx, verify=True):
        """真正执行写入，返回 (成功数, 权限失败数, 跳过列表, 成功条目)。"""
        # 兜底：无论入口是谁（GUI / 脚本 / 测试），写入快捷方式的永远是
        # 多尺寸 ICO。PNG/JPG 直接写进 IconLocation 会让 explorer 渲染成
        # 白色文档图标，这里统一转换，避免污染快捷方式。
        use_idx = idx
        if icon:
            conv = ensure_ico(icon)
            if conv:
                if os.path.normcase(conv) != os.path.normcase(icon):
                    use_idx = 0   # 转成多尺寸 ICO 后新文件只有索引 0
                icon = conv
        ok_n = 0
        perm_n = 0
        skipped = []
        refreshed = []
        ok_rows = []
        for r in rows:
            if not can_write_lnk(r["key"]):
                skipped.append("%s(需管理员权限)" % r["name"])
                continue
            v, _ = ip.verify_target(r)
            if verify and not v:
                skipped.append(r["name"]); continue
            ok, msg = ip.apply_icon(r, icon, use_idx, verify=verify)
            if ok:
                ok_n += 1
                ok_rows.append(r)
                refreshed.append(r["key"])
                ip.notify_lnk(r["key"])
            else:
                # 权限不足是系统目录（Public Desktop / ProgramData）写入被拒
                if "拒绝访问" in str(msg) or "权限" in str(msg):
                    perm_n += 1
                else:
                    skipped.append("%s(%s)" % (r["name"], msg))
        ip.refresh_icons(refreshed)
        self.populate()
        return ok_n, perm_n, skipped, ok_rows

    def fix_taskbar_icons(self, rows, icon, idx):
        """给当前正在运行的程序补一个带多尺寸图标的任务栏固定快捷方式。

        返回 (修复数, 名称列表)。只处理：
        - 本次写入成功的条目；
        - target 是 exe 且当前正在运行；
        - 任务栏里已有同 target 的固定项 -> 更新它的图标；
        - 否则新建一个固定项。
        新建后 explorer 通常需要重启才会加载任务栏固定目录。
        """
        if not rows or not icon:
            return 0, []
        fixed_icon = ensure_ico(icon)
        if not fixed_icon:
            return 0, []
        fixed_idx = 0 if os.path.normcase(fixed_icon) != os.path.normcase(icon) else idx

        pin_dir = ""
        start_dir = os.path.join(os.environ.get("APPDATA", ""),
                                 r"Microsoft\Windows\Start Menu\Programs")
        for scope, d in ip.SCAN_DIRS:
            if scope == "任务栏固定":
                pin_dir = d
                break
        if not pin_dir or not os.path.isdir(pin_dir):
            return 0, []

        run_paths, run_names = running_exe_identities()
        done = []
        for r in rows:
            target = r.get("target") or ""
            if not target or not os.path.isfile(target):
                continue
            tp = os.path.normcase(os.path.abspath(target))
            base = os.path.normcase(os.path.basename(target))
            if tp not in run_paths and base not in run_names:
                continue

            # 已在任务栏固定：直接把它的图标更新成同一个多尺寸 ICO。
            updated = False
            for p in glob.glob(os.path.join(pin_dir, "*.lnk")):
                info = ip.read_lnk(p)
                if not info:
                    continue
                old_target = info.get("target") or ""
                op = os.path.normcase(os.path.abspath(old_target)) if old_target else ""
                ob = os.path.normcase(os.path.basename(old_target)) if old_target else ""
                if op != tp and ob != base:
                    continue
                if not can_write_lnk(p):
                    continue
                ok = ip.set_lnk_icon(p, fixed_icon, fixed_idx, backup=True)
                if ok is True:
                    updated = True
                    done.append("%s(更新固定项)" % r["name"])
                    break

            if updated:
                continue

            # 未固定：在开始菜单建快捷方式，再复制进任务栏固定目录。
            link_name = _safe_link_name(r["name"]) + " 任务栏大图标.lnk"
            start_link = os.path.join(start_dir, link_name)
            pin_link = os.path.join(pin_dir, link_name)
            try:
                _create_lnk(start_link, target, r.get("args") or "",
                            os.path.dirname(target), fixed_icon, fixed_idx,
                            r.get("name") or "")
                shutil.copy2(start_link, pin_link)
                done.append("%s(新建固定项)" % r["name"])
            except Exception:
                continue
        if done:
            ip.refresh_icons()
        return len(done), done

    def apply_sel(self, quiet=False):
        rows = self.selected_rows()
        if not rows:
            if not quiet:
                messagebox.showinfo("提示", "先在左侧勾选快捷方式")
            return
        if not self.new_icon:
            if not quiet:
                messagebox.showinfo("提示", "先选择一个图标文件")
            return
        idx = self._index()
        if idx is None:
            return
        # 系统目录快捷方式必须提前提权，避免只成功用户目录条目后才发现失败。
        protected = [r for r in rows if not can_write_lnk(r["key"])]
        if protected and not _is_admin():
            sample = "\n".join("%s（%s）" % (r["name"], r["scope"])
                               for r in protected[:8])
            if messagebox.askyesno(
                    "需要管理员权限",
                    "有 %d 项位于系统目录，当前权限无法写入：\n\n%s%s\n\n"
                    "现在以管理员身份重启并应用全部选中项？" %
                    (len(protected), sample,
                     "\n…" if len(protected) > 8 else "")):
                self.apply_as_admin()
            return
        bad = []
        for r in rows:
            ok, msg = ip.verify_target(r)
            if not ok:
                bad.append("%s：%s" % (r["name"], msg))
        if bad and not quiet:
            if not messagebox.askyesno("校验未通过",
                    "以下条目的 target 与记录不一致，可能软件已更新/重装：\n\n" +
                    "\n".join(bad[:8]) + "\n\n仍要应用到其余条目吗？"):
                return
        ok_n, perm_n, skipped, ok_rows = self._apply_rows(
            rows, self.new_icon, idx)
        fix_n = 0
        fix_names = []
        if self.var_fix_taskbar.get() and ok_rows:
            fix_n, fix_names = self.fix_taskbar_icons(
                ok_rows, self.new_icon, idx)
        tail = ""
        if skipped:
            tail += "，跳过 " + ", ".join(skipped[:3])
        if perm_n:
            tail += "，%d 项权限不足" % perm_n
        if fix_n:
            tail += "，修复任务栏 %d 项" % fix_n
        self.status.configure(text="已应用 %d 项%s" % (ok_n, tail))
        if quiet:
            return
        if perm_n:
            if messagebox.askyesno(
                    "部分写入被拒绝",
                    "已应用 %d 项；另有 %d 项写入失败——它们在系统目录"
                    "（公共桌面 / ProgramData），需要管理员权限。\n\n"
                    "可以点「以管理员身份重启并应用」，程序会以管理员重启"
                    "并自动恢复当前的图标和勾选、重新应用。\n\n现在提权重试？" %
                    (ok_n, perm_n)):
                self.apply_as_admin()
            return
        hint = ""
        if fix_n:
            hint = ("\n\n已为 %d 个运行中程序修补任务栏图标快捷方式：%s\n"
                    "任务栏固定项需重启 explorer 才会加载；"
                    "如由 TaskbarSizeStudio 管理，请重启后重新注入 Hook。" %
                    (fix_n, "、".join(fix_names[:3])))
        messagebox.showinfo("完成", "已应用 %d 项%s。%s\n\n"
                            "如桌面/任务栏图标未立即变化，点「重启 explorer」刷新。\n"
                            "原 lnk 已备份到 _recovery/iconpack_backup/。" %
                            (ok_n, tail, hint))

    # ------------------------------------------------------------ 提权 / explorer
    def apply_as_admin(self):
        """保存当前图标+勾选到待办文件，以管理员身份重启本程序后自动应用。"""
        rows = self.selected_rows()
        if not rows:
            messagebox.showinfo("提示", "先勾选要应用的快捷方式")
            return
        if not self.new_icon:
            messagebox.showinfo("提示", "先选择或拖入图标文件")
            return
        idx = self._index()
        if idx is None:
            return
        if _is_admin():
            messagebox.showinfo("提示", "当前已是管理员权限，直接用「应用到选中项」即可")
            return
        pending = {
            "icon": self.new_icon,
            "index": idx,
            "keys": [r["key"] for r in rows],
        }
        try:
            with open(PENDING, "w", encoding="utf-8") as f:
                json.dump(pending, f, ensure_ascii=False, indent=2)
        except Exception as e:
            messagebox.showerror("保存待办失败", str(e))
            return
        # 用 ShellExecuteExW：返回 BOOL，失败用 GetLastError 拿准确错误码
        # （ShellExecuteW 的返回值无法区分成功和 1223 这类 >32 的错误码）
        sei = _SHELLEXECUTEINFOW()
        sei.cbSize = ctypes.sizeof(_SHELLEXECUTEINFOW)
        sei.fMask = _SEE_MASK_NOCLOSEPROCESS
        sei.lpVerb = "runas"
        if getattr(sys, "frozen", False):
            sei.lpFile = os.path.abspath(sys.executable)
            sei.lpParameters = "--apply-pending"
        else:
            sei.lpFile = sys.executable
            sei.lpParameters = '"%s" --apply-pending' % os.path.abspath(__file__)
        sei.lpDirectory = BASE
        sei.nShow = 1
        try:
            ok = _s32_le.ShellExecuteExW(ctypes.byref(sei))
            err = ctypes.get_last_error() if not ok else 0
        except Exception as e:
            messagebox.showerror("提权失败", "无法启动管理员进程：\n%s" % e)
            return
        if not ok:
            reason = {
                5: "被拒绝（安全软件拦截或权限策略限制）",
                1223: "UAC 提示被取消 / 超时",
                2: "找不到 Python 解释器",
                31: "无法打开 Python 解释器",
                740: "需要提权（当前受限）",
            }.get(err, "错误码 %d" % err)
            messagebox.showerror(
                "提权重启失败",
                "以管理员身份重启没有成功：%s\n\n"
                "程序窗口保持打开，你的图标和勾选都还在。\n"
                "可以改用：右键本程序 →「以管理员身份运行」，再重新应用。"
                % reason)
            try:
                os.remove(PENDING)
            except Exception:
                pass
            return
        # 成功拉起：关掉 hProcess 句柄，关闭当前窗口交给新进程接手
        try:
            if sei.hProcess:
                ctypes.windll.kernel32.CloseHandle(sei.hProcess)
        except Exception:
            pass
        self._closing = True
        self.root.destroy()

    def resume_pending(self):
        """提权后的新进程调用：恢复图标+勾选并自动应用，然后删除待办。"""
        if not os.path.isfile(PENDING):
            return
        try:
            with open(PENDING, "r", encoding="utf-8") as f:
                pending = json.load(f)
            os.remove(PENDING)
        except Exception as e:
            self.status.configure(text="读取提权待办失败：%s" % e)
            return
        icon = pending.get("icon")
        idx = pending.get("index", 0)
        keys = pending.get("keys", [])
        if not icon or not os.path.isfile(icon):
            self.status.configure(text="提权待办的图标文件不存在")
            return
        # 恢复新图标框
        self.new_icon = icon
        self.var_idx.set(str(idx))
        self.lbl_new.configure(text=os.path.basename(icon)[:22])
        try:
            im = Image.open(icon).convert("RGBA") if icon.lower().endswith(
                (".png", ".jpg", ".bmp", ".webp")) else ip.icon_preview(icon, 48)
            if im:
                self._photo = ImageTk.PhotoImage(im.resize((56, 56)))
                self.can_new.configure(image=self._photo)
        except Exception:
            pass
        # 恢复勾选
        by_key = {os.path.normcase(r["key"]): iid
                  for iid, r in self.by_iid.items()}
        targets = [by_key[os.path.normcase(k)] for k in keys
                   if os.path.normcase(k) in by_key]
        self.tree.selection_set(targets)
        rows = [self.by_iid[i] for i in targets if i in self.by_iid]
        ok_n, perm_n, skipped, ok_rows = self._apply_rows(rows, icon, idx)
        fix_n = 0
        if self.var_fix_taskbar.get() and ok_rows:
            fix_n, _ = self.fix_taskbar_icons(ok_rows, icon, idx)
        msg = "提权后已应用 %d 项" % ok_n
        if perm_n:
            msg += "，仍有 %d 项权限不足" % perm_n
        if skipped:
            msg += "，跳过 %d 项" % len(skipped)
        if fix_n:
            msg += "，修复任务栏 %d 项" % fix_n
        self.status.configure(text=msg)
        messagebox.showinfo("提权应用完成", msg + "。\n\n如任务栏/桌面图标未刷新，"
                            "点「重启 explorer」.")

    def restart_explorer(self):
        """重启 explorer，强制刷新任务栏与桌面图标缓存。"""
        if not messagebox.askyesno(
                "重启 explorer",
                "将结束并重新启动 explorer.exe，任务栏和桌面会短暂消失再恢复。\n"
                "这会强制刷新图标缓存，让新图标立即显示。\n\n继续？"):
            return
        try:
            subprocess.call(["taskkill", "/f", "/im", "explorer.exe"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(1.5)
            subprocess.Popen(["explorer.exe"], close_fds=True)
            self.status.configure(text="已重启 explorer，图标缓存已刷新")
        except Exception as e:
            messagebox.showerror("重启失败", str(e))

    def revert_sel(self):
        rows = self.selected_rows()
        if not rows:
            messagebox.showinfo("提示", "先勾选要还原的快捷方式")
            return
        n = 0
        for r in rows:
            ok, _ = ip.revert_icon(r)
            if ok:
                n += 1
                ip.notify_lnk(r["key"])
        ip.refresh_icons()
        self.populate()
        self.status.configure(text="已还原 %d 项" % n)

    def revert_all(self):
        changed = [r for r in self.rows
                   if (r["icon"] or "") != (r["old_icon"] or "")]
        if not changed:
            messagebox.showinfo("提示", "当前没有已替换的条目")
            return
        if not messagebox.askyesno("确认", "将 %d 个已替换的快捷方式全部还原到原始图标？"
                                   % len(changed)):
            return
        n = 0
        for r in changed:
            ok, _ = ip.revert_icon(r)
            if ok:
                n += 1
        ip.refresh_icons()
        self.populate()
        self.status.configure(text="已全部还原 %d 项" % n)

    def refresh(self):
        ip.refresh_icons()
        self.status.configure(text="已发送图标刷新通知")

    # ------------------------------------------------------------ 图标包
    def save_pack(self):
        from tkinter import simpledialog
        name = simpledialog.askstring("保存图标包", "给这套图标起个名字：",
                                      initialvalue="mytheme", parent=self.root)
        if not name:
            return
        try:
            path, n = ip.save_manifest(self.rows, name)
            self.status.configure(text="已保存图标包：%d 条" % n)
            messagebox.showinfo("完成", "图标包已保存：\n%s\n\n共 %d 条替换记录，"
                                "图标文件已复制进包内 icons/。" % (path, n))
        except Exception as e:
            messagebox.showerror("保存失败", traceback.format_exc())

    def load_pack(self):
        p = filedialog.askopenfilename(title="选择 manifest.json",
                                       filetypes=[("图标包", "manifest.json;*.json")],
                                       initialdir=ip.PACK_DIR)
        if not p:
            return
        try:
            data = ip.load_manifest(p)
            by_key = {os.path.normcase(r["key"]): r for r in self.rows}
            ok_n, skipped = ip.apply_manifest(
                data, by_key, os.path.dirname(p), verify=True)
            for e in data.get("entries", []):
                r = by_key.get(os.path.normcase(e.get("key", "")))
                if r:
                    icon = e.get("icon") or ""
                    if icon and not os.path.isabs(icon):
                        icon = os.path.join(os.path.dirname(p), icon)
                    r["icon"] = icon
                    r["index"] = e.get("index", 0)
            ip.refresh_icons()
            self.populate()
            msg = "已套用 %d 条" % ok_n
            if skipped:
                msg += "，跳过 %d 条：\n" % len(skipped) + "\n".join(
                    "  %s — %s" % s for s in skipped[:6])
            self.status.configure(text="图标包套用完成")
            messagebox.showinfo("完成", msg)
        except Exception as e:
            messagebox.showerror("载入失败", traceback.format_exc())

    def open_backup(self):
        try:
            os.makedirs(ip.BACKUP_DIR, exist_ok=True)
            os.startfile(ip.BACKUP_DIR)
        except Exception:
            messagebox.showinfo("备份目录", ip.BACKUP_DIR)


if __name__ == "__main__":
    root = tk.Tk()
    app = App(root)          # 显式持有引用，确保 ctypes 窗口过程回调不被 GC
    root.mainloop()
