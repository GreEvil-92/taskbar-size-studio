/* taskbar_hook_start_v7.c - custom Start button renderer + resizable.
 *
 * v7: kills the last race.  Explorer re-subclasses Start and resizes it
 * back to 72 px when the start menu opens (e.g. after switching windows
 * and clicking Start).  While the subclass is stolen, our 0x46 rewrite
 * inside StartProc is bypassed and the 15 ms FastGuard leaves a visible
 * one-frame narrowing.
 *
 * Fix: install a THREAD-scoped WH_CALLWNDPROC hook on the tray UI
 * thread.  Our DLL is already mapped into explorer, so the hook lives
 * in-process and runs BEFORE the message reaches any window procedure
 * (stolen or not).  Any WM_WINDOWPOSCHANGING aimed at Start gets its
 * cx rewritten to the enlarged width -> no visible gap at all.
 * FastGuard stays as a safety net, tightened 15 ms -> 5 ms.
 *
 * ini (same dir as DLL):
 *   [StartBtn]
 *   Enabled=1
 *   Fit=1            ; 1 = center, keep aspect   0 = stretch full button
 *   Size=0           ; 0 = follow [Taskbar] IconSize; N = logical px
 *   Bmp0=start_btn_0.bmp   (normal)
 *   Bmp1=start_btn_1.bmp   (hover)
 *   Bmp2=start_btn_2.bmp   (pressed)
 *
 * BMPs must be 32bpp with alpha, premultiplied (Studio converts).
 */
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
DWORD WINAPI timeBeginPeriod(UINT);
DWORD WINAPI timeEndPeriod(UINT);

typedef BOOL (WINAPI *ALPHABLEND)(HDC, int, int, int, int, HDC,
                                  int, int, int, int, BLENDFUNCTION);

static HMODULE g_hMod = NULL;
static char g_ini[MAX_PATH];
static int g_log = 0;

static void Logf(const char *fmt, ...)
{
    char path[MAX_PATH], ts[24];
    FILE *f;
    va_list ap;
    DWORD tick;
    if (!g_log) return;
    lstrcpyA(path, g_ini);
    {
        char *t = strrchr(path, '\\');
        if (t) lstrcpyA(t + 1, "taskbar_hook_start.log");
    }
    f = fopen(path, "a");
    if (!f) return;
    tick = GetTickCount();
    wsprintfA(ts, "[%u.%03u] ", tick / 1000, tick % 1000);
    fputs(ts, f);
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}
static HWND g_hStart = NULL;
static WNDPROC g_old = NULL;
static HBITMAP g_bmp[3];
static int g_bw[3], g_bh[3];
static FILETIME g_ft[3];
static COLORREF g_bg = RGB(32, 51, 64);
static int g_enabled = 0, g_fit = 1, g_lastEnabled = -1;
static int g_tracking = 0;
static ALPHABLEND pAlpha = NULL;
static int g_timerStarted = 0;
static int g_size = 0;
/* v7h: 底色填充比例 (0-256)。实测规律：屏幕色 = FillRect色 + 任务栏原生色。
 * explorer 原生按钮底色层会透上来与我们填的底色相加，故要匹配任务栏色
 * 必须填纯黑（0）——最终屏幕色恰好等于任务栏原生色。
 * 默认 0（正确值）；可用 ini [StartBtn] BgFix 微调；256 = 旧行为（会偏亮2倍）。 */
static int g_bgfix = 0;
static int g_glyph = 0, g_width = 0;
static int g_nativeW = 0;
/* screen x of the ReBar client origin, cached by AssertSize; used to
 * convert g_width (screen px) into child-window client coords */
static int g_rebarX = 0;

/* v7: thread-scoped message hook on the tray UI thread */
static HHOOK g_hCwp = NULL;
static DWORD g_trayTid = 0;

typedef UINT (WINAPI *GETDPIFW)(HWND);
static GETDPIFW pDpi = NULL;

static UINT DpiOf(void)
{
    /* Start's child window can report 96 (DPI-unaware context, esp.
     * right after explorer restarts) while the tray really runs at
     * 144 (150%).  Take the max of every source: never under-scale. */
    UINT d = 96, d2;
    HWND tray = FindWindowA("Shell_TrayWnd", NULL);
    HDC dc;
    if (pDpi) {
        if (g_hStart) {
            d2 = (UINT)pDpi(g_hStart);
            if (d2 > d) d = d2;
        }
        if (tray) {
            d2 = (UINT)pDpi(tray);
            if (d2 > d) d = d2;
        }
    }
    dc = GetDC(NULL);
    if (dc) {
        d2 = (UINT)GetDeviceCaps(dc, 88);   /* LOGPIXELSX */
        ReleaseDC(NULL, dc);
        if (d2 > d) d = d2;
    }
    return d;
}

static BOOL BmpChanged(int i)
{
    char path[MAX_PATH], key[8];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    BOOL diff = FALSE;
    wsprintfA(key, "Bmp%d", i);
    GetPrivateProfileStringA("StartBtn", key, "", path, MAX_PATH, g_ini);
    if (!path[0]) return FALSE;
    h = FindFirstFileA(path, &fd);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    FindClose(h);
    if (fd.ftLastWriteTime.dwLowDateTime != g_ft[i].dwLowDateTime ||
        fd.ftLastWriteTime.dwHighDateTime != g_ft[i].dwHighDateTime) {
        diff = TRUE;
        g_ft[i] = fd.ftLastWriteTime;
    }
    return diff;
}

static void LoadBmp(int i)
{
    char path[MAX_PATH], key[8];
    BITMAP bm;
    HBITMAP hb;
    wsprintfA(key, "Bmp%d", i);
    GetPrivateProfileStringA("StartBtn", key, "", path, MAX_PATH, g_ini);
    if (!path[0]) return;
    hb = (HBITMAP)LoadImageA(NULL, path, IMAGE_BITMAP, 0, 0,
                             LR_CREATEDIBSECTION | LR_LOADFROMFILE);
    if (!hb) return;
    if (GetObjectA(hb, sizeof(bm), &bm) &&
        bm.bmBitsPixel == 32 && bm.bmBits) {
        if (g_bmp[i]) DeleteObject(g_bmp[i]);
        g_bmp[i] = hb;
        g_bw[i] = bm.bmWidth;
        g_bh[i] = bm.bmHeight;
    } else {
        DeleteObject(hb);
    }
}

static void SampleBg(void)
{
    /* v7g: 底色必须从按钮【外部】的任务栏空白处采，不能采按钮自身四角。
     * 图案自动裁边铺满后，按钮四角正好是四色图案的黄/绿块，从内部采样
     * 会把图案色当底色（黄色发绿）。按钮右缘 +3px 是任务栏深色空隙，
     * 稳定为 R32 G51 B64。用屏幕 DC 采真实像素（窗口 DC 读不到分层内容）。*/
    HDC dc;
    POINT org;
    RECT rc;
    COLORREF c;
    if (!g_hStart || !GetWindowRect(g_hStart, &rc)) return;
    org.x = 0; org.y = 0;
    ClientToScreen(g_hStart, &org);
    dc = GetDC(NULL);
    if (!dc) return;
    /* 优先按钮右侧空隙（右缘+3, 垂直居中）；退回：按钮上方任务栏 */
    c = GetPixel(dc, rc.right + 3, (rc.top + rc.bottom) / 2);
    if (c == CLR_INVALID || (GetRValue(c) > 150 && GetGValue(c) > 150))
        c = GetPixel(dc, rc.right + 3, rc.top + 4);
    ReleaseDC(NULL, dc);
    if (c != CLR_INVALID)
        g_bg = RGB(GetRValue(c), GetGValue(c), GetBValue(c));
}

static int CurState(HWND h, RECT *rc)
{
    POINT cur;
    BOOL hover, pressed;
    GetClientRect(h, rc);
    GetCursorPos(&cur);
    ScreenToClient(h, &cur);
    hover = PtInRect(rc, cur);
    pressed = hover && (GetKeyState(VK_LBUTTON) & 0x8000);
    return pressed ? 2 : (hover ? 1 : 0);
}

/* v7: runs inside the tray UI thread, before any window proc sees the
 * message.  Even when explorer has stolen the subclass, WM_WINDOWPOS-
 * CHANGING aimed at Start is rewritten here -> zero-frame race.
 * v7b: fall back to class-name check (recreated windows).
 * v7c: ALSO rewrite MSTaskSwWClass resizes that shove the task-switch
 * band left over the Start button -- explorer does this on every
 * relayout and it visually narrows Start by ~15 px (the band covers
 * the button's right side).  Rewrite x at message time, keep the
 * band's right edge. */
static LRESULT CALLBACK TrayCallWndProc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION && lp) {
        CWPSTRUCT *c = (CWPSTRUCT *)lp;
        if (c->message == 0x46 && g_enabled && g_width > 0) {
            HWND hw = c->hwnd;
            BOOL isStart = (hw == g_hStart);
            BOOL isTsw = FALSE;
            char cn[24];
            if (!isStart && hw && GetClassNameA(hw, cn, sizeof(cn)) > 0) {
                if (lstrcmpA(cn, "Start") == 0) isStart = TRUE;
                else if (lstrcmpA(cn, "MSTaskSwWClass") == 0) isTsw = TRUE;
            }
            if (isStart) {
                WINDOWPOS *p = (WINDOWPOS *)c->lParam;
                if (p && !(p->flags & 0x2 /*SWP_NOSIZE*/) &&
                    p->cx != g_width) {
                    Logf("cwp start cx %d -> %d", (int)p->cx, g_width);
                    p->cx = g_width;
                }
            } else if (isTsw) {
                WINDOWPOS *p = (WINDOWPOS *)c->lParam;
                int wantx;
                if (p && !(p->flags & 0x1 /*SWP_NOMOVE*/)) {
                    wantx = g_width - g_rebarX;
                    if (p->x < wantx - 2) {
                        Logf("cwp tsw x %d -> %d", (int)p->x, wantx);
                        p->cx += p->x - wantx;   /* keep right edge */
                        p->x = wantx;
                    }
                }
            }
        }
    }
    return CallNextHookEx(g_hCwp, code, wp, lp);
}

static BOOL InstallCwpHook(void)
{
    HWND tray = FindWindowA("Shell_TrayWnd", NULL);
    DWORD pid;
    if (!tray) return FALSE;
    g_trayTid = GetWindowThreadProcessId(tray, &pid);
    if (!g_trayTid) return FALSE;
    if (g_hCwp) return TRUE;
    g_hCwp = SetWindowsHookExW(WH_CALLWNDPROC, TrayCallWndProc,
                               g_hMod, g_trayTid);
    Logf("cwp hook tid %u -> %p", g_trayTid, (void *)g_hCwp);
    return g_hCwp != NULL;
}

static LRESULT CALLBACK StartProc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == 0x46 /*WM_WINDOWPOSCHANGING*/ && g_enabled &&
        g_width > 0 && lp) {
        WINDOWPOS *p = (WINDOWPOS *)lp;
        if (!(p->flags & 0x2 /*SWP_NOSIZE*/) && p->cx != g_width) {
            Logf("0x46 start cx %d -> %d", p->cx, g_width);
            p->cx = g_width;
        }
    }
    if (m == WM_PAINT && g_enabled && g_bmp[0]) {
        PAINTSTRUCT ps;
        HDC dc, mdc;
        RECT rc;
        int idx, iw, ih, dw, dh, dx, dy;
        BLENDFUNCTION bf;
        HGDIOBJ oldObj;
        HBRUSH b;

        idx = CurState(h, &rc);
        if (!g_bmp[idx]) idx = 0;
        iw = g_bw[idx];
        ih = g_bh[idx];
        if (!iw || !ih) goto passthrough;

        dc = BeginPaint(h, &ps);
        /* v7h: explorer 原生按钮底色层与我们 FillRect 的底色在屏幕合成时
         * 被叠加两次（实测屏幕色 = 窗口色 x2，精确）。按 BgFix/256 缩放
         * 填充色抵消这一次多余叠加，默认减半后屏幕色 = 任务栏底色。
         * 图案由 AlphaBlend 单独绘制，不经过此底色，不受影响。 */
        b = CreateSolidBrush(RGB(MulDiv(GetRValue(g_bg), g_bgfix, 256),
                                 MulDiv(GetGValue(g_bg), g_bgfix, 256),
                                 MulDiv(GetBValue(g_bg), g_bgfix, 256)));
        FillRect(dc, &rc, b);
        DeleteObject(b);
        if (g_fit) {
            if (g_glyph > 0) {
                dw = g_glyph;
                dh = g_glyph;
                if (dw > rc.right - rc.left) dw = rc.right - rc.left;
                if (dh > rc.bottom - rc.top) dh = rc.bottom - rc.top;
            } else {
                dw = iw * (rc.bottom - rc.top) / ih;
                dh = rc.bottom - rc.top;
                if (dw > rc.right - rc.left) {
                    dw = rc.right - rc.left;
                    dh = ih * dw / iw;
                }
            }
        } else {
            dw = rc.right - rc.left;
            dh = rc.bottom - rc.top;
        }
        dx = (rc.left + rc.right - dw) / 2;
        dy = (rc.top + rc.bottom - dh) / 2;
        mdc = CreateCompatibleDC(dc);
        oldObj = SelectObject(mdc, g_bmp[idx]);
        bf.BlendOp = AC_SRC_OVER;
        bf.BlendFlags = 0;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;
        pAlpha(dc, dx, dy, dw, dh, mdc, 0, 0, iw, ih, bf);
        SelectObject(mdc, oldObj);
        DeleteDC(mdc);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_ERASEBKGND && g_enabled && g_bmp[0]) return 1;
    if (m == WM_MOUSEMOVE && g_enabled) {
        if (!g_tracking) {
            TRACKMOUSEEVENT tme;
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = h;
            tme.dwHoverTime = 0;
            if (TrackMouseEvent(&tme)) g_tracking = 1;
        }
        InvalidateRect(h, NULL, FALSE);
    }
    if (m == WM_MOUSELEAVE && g_enabled) {
        g_tracking = 0;
        InvalidateRect(h, NULL, FALSE);
    }
    if ((m == WM_LBUTTONDOWN || m == WM_LBUTTONUP ||
         m == WM_CAPTURECHANGED) && g_enabled)
        InvalidateRect(h, NULL, FALSE);

passthrough:
    return CallWindowProcW(g_old, h, m, wp, lp);
}

static void EnsureHook(void)
{
    HWND tray = FindWindowA("Shell_TrayWnd", NULL);
    HWND s;
    if (!tray) return;
    s = FindWindowExA(tray, NULL, "Start", NULL);
    if (!s) return;
    if (s != g_hStart) {
        RECT r;
        g_hStart = s;
        g_nativeW = 0;
        if (GetWindowRect(s, &r)) g_nativeW = r.right - r.left;
        g_old = (WNDPROC)(void *)SetWindowLongPtrW(
            s, GWLP_WNDPROC, (LONG_PTR)StartProc);
        /* v7b: window was (re)created; if explorer already made it the
         * native width, widen it right now instead of waiting for the
         * next guard tick */
        if (g_enabled && g_width > 0 && g_nativeW != g_width) {
            Logf("new start w %d -> %d", (int)g_nativeW, g_width);
            SetWindowPos(s, NULL, 0, 0, g_width, r.bottom - r.top,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            InvalidateRect(s, NULL, TRUE);
        }
    } else {
        WNDPROC cur = (WNDPROC)(void *)GetWindowLongPtrW(s, GWLP_WNDPROC);
        if (cur != StartProc) {
            Logf("resubclass: stolen %p -> reclaim", (void *)cur);
            g_old = (WNDPROC)(void *)SetWindowLongPtrW(
                s, GWLP_WNDPROC, (LONG_PTR)StartProc);
        }
    }
}



/* ---------------- v7e: IAT hooks on explorer.exe ----------------
 * Explorer narrows Start via internal paths that bypass every message
 * layer (no WM_WINDOWPOSCHANGING through our proc or the hook while
 * the subclass is stolen).  So intercept the CALL ITSELF: rewrite the
 * IAT of the host module so every SetWindowPosW/A and DeferWindowPosW
 * aimed at Start gets cx forced to g_width before anything runs. */
static BOOL (WINAPI *g_realSWP)(HWND, HWND, int, int, int, int, UINT);
static HDWP (WINAPI *g_realDWP)(HDWP, HWND, HWND, int, int, int, int,
                                UINT);
static BOOL (WINAPI *g_realMove)(HWND, int, int, int, int, BOOL);

static BOOL WINAPI HookSWP(HWND h, HWND after, int x, int y, int cx,
                           int cy, UINT fl)
{
    if (g_enabled && g_width > 0 && h == g_hStart &&
        !(fl & 0x2) && cx != g_width) {
        Logf("iat swp start cx %d -> %d", cx, g_width);
        cx = g_width;
    }
    return g_realSWP(h, after, x, y, cx, cy, fl);
}

static HDWP WINAPI HookDWP(HDWP hdwp, HWND h, HWND after, int x, int y,
                           int cx, int cy, UINT fl)
{
    if (g_enabled && g_width > 0 && h == g_hStart &&
        !(fl & 0x2) && cx != g_width) {
        Logf("iat dwp start cx %d -> %d", cx, g_width);
        cx = g_width;
    }
    return g_realDWP(hdwp, h, after, x, y, cx, cy, fl);
}

static BOOL WINAPI HookMove(HWND h, int x, int y, int w, int hh,
                            BOOL repaint)
{
    if (g_enabled && g_width > 0 && h == g_hStart && w != g_width) {
        Logf("iat move start w %d -> %d", w, g_width);
        w = g_width;
    }
    return g_realMove(h, x, y, w, hh, repaint);
}

/* ---- v8: patch guard (纯校验，替代 tcc 编不了的 __try/__except) ----
 * 目标：任何写内存的补丁动作之前，先确认
 *   1) 地址区间落在目标模块的 SizeOfImage 之内（上界校验，防 RVA 写错）
 *   2) 目标页已提交(MEM_COMMIT)、可读、非 PAGE_GUARD/NOACCESS
 *   3) 原目标指针指向可执行页（确认槽位里装的确实是函数地址）
 * 任一条不满足就放弃补丁并写日志 —— 表现为"钩子没装上"，
 * 而不是把 explorer 打崩。VirtualQuery 本身不会抛异常，可安全用于坏地址。 */
typedef struct {
    ULONG_PTR base;
    ULONG_PTR end;
} IMGRANGE;

static int ImgRangeOf(HMODULE mod, IMGRANGE *out)
{
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    ULONG_PTR size;
    if (!mod || !out) return 0;
    dos = (IMAGE_DOS_HEADER *)mod;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    nt = (IMAGE_NT_HEADERS *)((char *)mod + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    size = nt->OptionalHeader.SizeOfImage;
    if (!size) return 0;
    out->base = (ULONG_PTR)mod;
    out->end = out->base + size;
    return 1;
}

static int InImg(const IMGRANGE *r, const void *addr, size_t len)
{
    ULONG_PTR a = (ULONG_PTR)addr;
    if (!r || !r->end) return 0;
    if (a < r->base || a >= r->end) return 0;
    if (len > (size_t)(r->end - a)) return 0;
    return 1;
}

static int MemReadable(const void *addr, size_t len)
{
    MEMORY_BASIC_INFORMATION mbi;
    ULONG_PTR a, q, stop;
    if (!addr || !len) return 0;
    a = (ULONG_PTR)addr;
    stop = a + len;
    if (stop < a) return 0;
    q = a;
    while (q < stop) {
        DWORD p;
        if (!VirtualQuery((LPCVOID)q, &mbi, sizeof(mbi))) return 0;
        if (mbi.State != MEM_COMMIT) return 0;
        if (mbi.Protect & PAGE_GUARD) return 0;
        p = mbi.Protect & 0xFF;
        if (p != PAGE_READONLY && p != PAGE_READWRITE &&
            p != PAGE_WRITECOPY && p != PAGE_EXECUTE_READ &&
            p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY)
            return 0;
        q = (ULONG_PTR)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

static int MemExecutable(const void *addr)
{
    MEMORY_BASIC_INFORMATION mbi;
    DWORD p;
    if (!addr) return 0;
    if (!VirtualQuery(addr, &mbi, sizeof(mbi))) return 0;
    if (mbi.State != MEM_COMMIT) return 0;
    if (mbi.Protect & PAGE_GUARD) return 0;
    p = mbi.Protect & 0xFF;
    return (p == PAGE_EXECUTE || p == PAGE_EXECUTE_READ ||
            p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY);
}

static BOOL HookIatEntry(HMODULE mod, const char *funcName, void *newFn,
                         void **oldFn)
{
    /* Match by function name only: Win10 shell modules import user32
     * through API-set names, so scan every import descriptor. */
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)mod;
    IMAGE_NT_HEADERS *nt;
    IMAGE_DATA_DIRECTORY *imp;
    IMAGE_IMPORT_DESCRIPTOR *desc;
    IMGRANGE img;
    if (!mod || !funcName || !newFn || !oldFn) return FALSE;
    if (!ImgRangeOf(mod, &img)) return FALSE;
    dos = (IMAGE_DOS_HEADER *)mod;
    nt = (IMAGE_NT_HEADERS *)((char *)mod + dos->e_lfanew);
    imp = &nt->OptionalHeader.DataDirectory[1];
    if (!imp->VirtualAddress) return FALSE;
    desc = (IMAGE_IMPORT_DESCRIPTOR *)((char *)mod + imp->VirtualAddress);
    for (; desc->Name; desc++) {
        IMAGE_THUNK_DATA *oft, *ft;
        if (!InImg(&img, desc, sizeof(*desc))) break;
        if (!InImg(&img, (char *)mod + desc->Name, 1)) break;
        oft = desc->OriginalFirstThunk
                  ? (IMAGE_THUNK_DATA *)((char *)mod +
                                         desc->OriginalFirstThunk)
                  : (IMAGE_THUNK_DATA *)((char *)mod + desc->FirstThunk);
        ft = (IMAGE_THUNK_DATA *)((char *)mod + desc->FirstThunk);
        for (; oft && oft->u1.Ordinal; oft++, ft++) {
            IMAGE_IMPORT_BY_NAME *ibn;
            void **slot;
            DWORD oldprot;
            if (!InImg(&img, oft, sizeof(*oft)) ||
                !InImg(&img, ft, sizeof(*ft)))
                break;
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
            ibn = (IMAGE_IMPORT_BY_NAME *)((char *)mod +
                                           oft->u1.AddressOfData);
            if (!InImg(&img, ibn, sizeof(*ibn))) continue;
            if (lstrcmpA((char *)ibn->Name, funcName) != 0) continue;
            slot = (void **)&ft->u1.Function;
            /* v8: IAT 槽位必须在镜像内，且页可读，否则跳过（防畸形导入表越界写） */
            if (!InImg(&img, slot, sizeof(void *))) continue;
            if (!MemReadable(slot, sizeof(void *))) continue;
            if (!VirtualProtect(slot, sizeof(void *),
                                PAGE_EXECUTE_READWRITE, &oldprot))
                continue;
            if (!*oldFn) *oldFn = *slot;
            *slot = newFn;
            if (!VirtualProtect(slot, sizeof(void *), oldprot, &oldprot))
                Logf("WARN restore prot on IAT %s failed err=%d",
                     funcName, (int)GetLastError());
            return TRUE;
        }
    }
    return FALSE;
}

typedef struct {
    DWORD dwSize;
    DWORD th32ModuleID;
    DWORD th32ProcessID;
    DWORD GlblcntUsage;
    DWORD ProccntUsage;
    BYTE *modBaseAddr;
    DWORD modBaseSize;
    HMODULE hModule;
    WCHAR szModule[256];
    WCHAR szExePath[260];
} MYMODULEENTRY32W;

typedef BOOL (WINAPI *MODULEWALK)(HANDLE, MYMODULEENTRY32W *);
typedef HANDLE (WINAPI *CREATESNAP)(DWORD, DWORD);

static int g_iatSlots = 0;
/* v8: 转发器补丁结果位标记 —— 1=SetWindowPos 成功 2=MoveWindow 成功。
 * 安装发生在 FastGuard 线程启动瞬间，那时 [StartBtn] Log 还没读到，
 * 安装日志必然丢失；所以把结果存下来，由 Monitor 的 Probe 输出。 */
static volatile int g_fwd = 0;

/* Retarget the destination pointer inside a jmp [rip+disp32] forwarder.
 * *real receives the original destination so proxies keep working after
 * the entry itself starts jumping into the hook.
 *
 * v8: entry/slot 全部先过 InImg/MemReadable 校验。原实现直接用
 *      p+6+*(int*)(p+2) 当槽位地址就写，只要 entry 不是标准转发器
 *      （或算出来的 disp 是垃圾）就会写到任意地址，把 explorer 打崩。 */
static int PatchForwarderEntry(HMODULE mod, void *entry, void *hook, void **real)
{
    unsigned char *p = (unsigned char *)entry;
    IMGRANGE img;
    void **slot;
    void *dest;
    DWORD prot, back;
    if (!entry || !hook || !real) return FALSE;
    if (!ImgRangeOf(mod, &img)) return FALSE;
    if (!InImg(&img, entry, 6)) return FALSE;
    if (p[0] != 0xFF || p[1] != 0x25) return FALSE;
    if (!InImg(&img, p + 2, sizeof(int))) return FALSE;
    slot = (void **)(p + 6 + *(const int *)(p + 2));
    if (!InImg(&img, slot, sizeof(void *))) {
        /* 个别版本的转发槽落在别的模块（apiset 跳板），此时退化为页校验，
         * 但必须留日志，方便以后核对 RVA/版本变化。 */
        Logf("WARN forwarder slot %p outside image [%p..%p)",
             slot, (void *)img.base, (void *)img.end);
    }
    if (!MemReadable(slot, sizeof(void *))) {
        Logf("FAIL forwarder slot %p not readable", slot);
        return FALSE;
    }
    memcpy(&dest, slot, sizeof(dest));
    if (!dest || dest == hook) return FALSE;
    if (!MemExecutable(dest)) {
        Logf("FAIL forwarder dest %p not executable", dest);
        return FALSE;
    }
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &prot)) {
        Logf("FAIL VirtualProtect(forwarder slot) err=%d", (int)GetLastError());
        return FALSE;
    }
    *real = dest;
    memcpy(slot, &hook, sizeof(hook));
    if (!VirtualProtect(slot, sizeof(void *), prot, &back))
        Logf("WARN restore prot on forwarder slot %p err=%d",
             slot, (int)GetLastError());
    return TRUE;
}

/* v7e: the layout code lives in shell32/twinui/comctl32 etc, not the
 * explorer exe, so hook the IAT of EVERY loaded module that imports
 * the window-position APIs.  Our own dll is skipped. */
static void InstallIatHooks(void)
{
    CREATESNAP pSnap;
    MODULEWALK pFirst, pNext;
    HANDLE snap;
    MYMODULEENTRY32W me;
    int slots = 0;
    char selfName[MAX_PATH];
    if (g_iatSlots) return;
    pSnap = (CREATESNAP)(void *)GetProcAddress(
        GetModuleHandleA("kernel32.dll"), "CreateToolhelp32Snapshot");
    pFirst = (MODULEWALK)(void *)GetProcAddress(
        GetModuleHandleA("kernel32.dll"), "Module32FirstW");
    pNext = (MODULEWALK)(void *)GetProcAddress(
        GetModuleHandleA("kernel32.dll"), "Module32NextW");
    if (!pSnap || !pFirst || !pNext) return;
    GetModuleFileNameA(g_hMod, selfName, MAX_PATH);
    {
        char *t = strrchr(selfName, '\\');
        if (t) lstrcpyA(selfName, t + 1);
    }
    snap = pSnap(0x8 /*TH32CS_SNAPMODULE*/, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;
    me.dwSize = sizeof(me);
    if (pFirst(snap, &me)) {
        do {
            char modA[80];
            int i;
            if (!me.hModule) continue;
            for (i = 0; i < 79 && me.szModule[i]; i++)
                modA[i] = (me.szModule[i] < 128)
                              ? (char)me.szModule[i] : '?';
            modA[i] = 0;
            if (lstrcmpiA(modA, selfName) == 0) continue;
            /* shell modules import the extension API set
             * ext-ms-win-ntuser-window-* whose export names have NO
             * W/A suffix; classic modules use the W/A names */
            if (HookIatEntry(me.hModule, "SetWindowPos",
                             (void *)HookSWP, (void **)&g_realSWP))
                slots++;
            if (HookIatEntry(me.hModule, "SetWindowPosW",
                             (void *)HookSWP, (void **)&g_realSWP))
                slots++;
            if (HookIatEntry(me.hModule, "SetWindowPosA",
                             (void *)HookSWP, (void **)&g_realSWP))
                slots++;
            if (HookIatEntry(me.hModule, "DeferWindowPos",
                             (void *)HookDWP, (void **)&g_realDWP))
                slots++;
            if (HookIatEntry(me.hModule, "DeferWindowPosW",
                             (void *)HookDWP, (void **)&g_realDWP))
                slots++;
            if (HookIatEntry(me.hModule, "MoveWindow",
                             (void *)HookMove, (void **)&g_realMove))
                slots++;
        } while (pNext(snap, &me));
    }
    CloseHandle(snap);
    g_iatSlots = slots;
    Logf("iat hooks installed: %d slots", slots);

    /* v7f: dynamic GetProcAddress callers bypass IAT slots entirely and
     * land straight on the user32 entry point.  Win10 user32!SetWindowPos
     * and MoveWindow are 6-byte "jmp [rip+disp32]" forwarders followed by
     * int3 padding, so instead of copying instructions we retarget the
     * stored destination pointer -- the safest possible inline hook. */
    {
        HMODULE u32 = GetModuleHandleA("user32.dll");
        void *e = (void *)GetProcAddress(u32, "SetWindowPos");
        if (PatchForwarderEntry(u32, e, (void *)HookSWP, (void **)&g_realSWP)) {
            g_fwd |= 1;
            Logf("forwarder SetWindowPos @%p -> hook (real=%p)",
                 e, (void *)g_realSWP);
        }
        e = (void *)GetProcAddress(u32, "MoveWindow");
        if (PatchForwarderEntry(u32, e, (void *)HookMove, (void **)&g_realMove)) {
            g_fwd |= 2;
            Logf("forwarder MoveWindow @%p -> hook (real=%p)",
                 e, (void *)g_realMove);
        }
    }
}

static void AssertSize(void)
{
    RECT rc;
    HWND tray, reb, tsw;
    int w, h;
    if (!g_hStart || !GetWindowRect(g_hStart, &rc)) return;
    w = rc.right - rc.left;
    h = rc.bottom - rc.top;
    if (g_enabled && g_width > 0) {
        if (!g_nativeW) g_nativeW = w;
        if (w != g_width) {
            Logf("assert start w %d -> %d", w, g_width);
            SetWindowPos(g_hStart, NULL, 0, 0, g_width, h,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE |
                         SWP_FRAMECHANGED);
            InvalidateRect(g_hStart, NULL, TRUE);
        }
        tray = FindWindowA("Shell_TrayWnd", NULL);
        reb = tray ? FindWindowExA(tray, NULL, "ReBarWindow32", NULL) : NULL;
        tsw = reb ? FindWindowExA(reb, NULL, "MSTaskSwWClass", NULL) : NULL;
        if (tsw && GetWindowRect(tsw, &rc) && rc.left < g_width - 2) {
            POINT org2;
            org2.x = 0; org2.y = 0;
            ClientToScreen(reb, &org2);
            g_rebarX = (int)org2.x;
            Logf("assert tsw x %d -> %d", (int)rc.left, g_width);
            SetWindowPos(tsw, NULL, g_width - org2.x, rc.top - org2.y,
                         rc.right - g_width, rc.bottom - rc.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
    } else if (g_nativeW && w != g_nativeW) {
        Logf("restore start w %d -> %d", w, g_nativeW);
        SetWindowPos(g_hStart, NULL, 0, 0, g_nativeW, h,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(g_hStart, NULL, TRUE);
    }
}

static DWORD WINAPI FastGuard(LPVOID lp)
{
    (void)lp;
    if (timeBeginPeriod(1) == 0) g_timerStarted = 1;  /* make Sleep(1) real 1 ms */
    /* v7: try to arm the in-thread message hook first (no race), the
     * polling loop below is only a safety net now */
    InstallCwpHook();
    InstallIatHooks();   /* v7e: intercept the call itself */
    for (;;) {
        RECT rc;
        int w, h;
        if (!g_hCwp) InstallCwpHook();
        EnsureHook();
        if (g_hStart && GetWindowRect(g_hStart, &rc)) {
            w = rc.right - rc.left;
            h = rc.bottom - rc.top;
            if (g_enabled && g_width > 0 && w != g_width) {
                WNDPROC cur = (WNDPROC)(void *)GetWindowLongPtrW(
                    g_hStart, GWLP_WNDPROC);
                Logf("fast start %d,%d %dx%d -> %d | proc %p mine %d",
                     (int)rc.left, (int)rc.top, w, h, g_width,
                     (void *)cur, cur == StartProc);
                SetWindowPos(g_hStart, NULL, 0, 0, g_width, h,
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                InvalidateRect(g_hStart, NULL, FALSE);
            } else if (!g_enabled && g_nativeW && w != g_nativeW) {
                SetWindowPos(g_hStart, NULL, 0, 0, g_nativeW, h,
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                InvalidateRect(g_hStart, NULL, FALSE);
            }
        }
        /* v7c: 5 ms fallback for the task-switch band creeping left
         * over the Start button (Monitor's 1 s check is too slow and
         * the band visibly narrows the button while it lasts) */
        if (g_enabled && g_width > 0) {
            HWND tray2, reb2, tsw2;
            RECT rc2;
            tray2 = FindWindowA("Shell_TrayWnd", NULL);
            reb2 = tray2 ? FindWindowExA(tray2, NULL, "ReBarWindow32",
                                         NULL) : NULL;
            tsw2 = reb2 ? FindWindowExA(reb2, NULL, "MSTaskSwWClass",
                                        NULL) : NULL;
            if (tsw2 && GetWindowRect(tsw2, &rc2) &&
                rc2.left < g_width - 2) {
                POINT org2;
                org2.x = 0; org2.y = 0;
                ClientToScreen(reb2, &org2);
                g_rebarX = (int)org2.x;
                Logf("fast tsw x %d -> %d", (int)rc2.left, g_width);
                SetWindowPos(tsw2, NULL, g_width - org2.x,
                             rc2.top - org2.y,
                             rc2.right - g_width, rc2.bottom - rc2.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                InvalidateRect(tsw2, NULL, TRUE);
            }
        }
        Sleep(1);   /* v7d: 1 ms guard, minimize any visible frame */
    }
    return 0;
}

static DWORD WINAPI Monitor(LPVOID lp)
{
    int i, logical;
    COLORREF bgPrev = g_bg;
    for (;;) {
        int wantGlyph;
        g_log = GetPrivateProfileIntA("StartBtn", "Log", 0, g_ini);
        /* probe: write hook status to log once when Probe=1 */
        if (GetPrivateProfileIntA("StartBtn", "Probe", 0, g_ini)) {
            IMAGE_DOS_HEADER *dos;
            IMAGE_NT_HEADERS *nt;
            HMODULE hm = GetModuleHandleA(NULL);
            WritePrivateProfileStringA("StartBtn", "Probe", "0", g_ini);
            dos = (IMAGE_DOS_HEADER *)hm;
            nt = (IMAGE_NT_HEADERS *)((char *)hm + dos->e_lfanew);
            Logf("iat status: slots=%d swp=%p dwp=%p move=%p fwd=%d",
                 g_iatSlots, (void *)g_realSWP, (void *)g_realDWP,
                 (void *)g_realMove, g_fwd);
        }
        g_enabled = GetPrivateProfileIntA("StartBtn", "Enabled", 0, g_ini);
        g_fit = GetPrivateProfileIntA("StartBtn", "Fit", 1, g_ini);
        g_size = GetPrivateProfileIntA("StartBtn", "Size", 0, g_ini);
        {
            int bf = GetPrivateProfileIntA("StartBtn", "BgFix", 0, g_ini);
            if (bf < 0) bf = 0;
            if (bf > 256) bf = 256;
            g_bgfix = bf;
        }
        if (g_size <= 0)
            logical = GetPrivateProfileIntA("Taskbar", "IconSize", 58,
                                            g_ini);
        else
            logical = g_size;
        wantGlyph = 0;
        /* Fixed Size is already converted from a physical-pixel target by
         * Studio using the current DPI, so it may legitimately be < 36 at
         * 240%+.  Keep the old 36 logical-pixel guard only for follow mode. */
        if (g_enabled && (g_size > 0 || logical >= 36) && g_hStart) {
            wantGlyph = MulDiv(logical, (int)DpiOf(), 96);
            if (wantGlyph < 72) wantGlyph = 72;
        }
        if (wantGlyph != g_glyph) {
            g_glyph = wantGlyph;
            g_width = wantGlyph;
            g_lastEnabled = -1;
        }
        if (g_enabled) {
            for (i = 0; i < 3; i++)
                if (BmpChanged(i)) LoadBmp(i);
        }
        EnsureHook();
        SampleBg();
        AssertSize();
        if (g_bg != bgPrev) {
            bgPrev = g_bg;
            if (g_hStart) InvalidateRect(g_hStart, NULL, TRUE);
        }
        if (g_enabled != g_lastEnabled) {
            if (g_hStart) InvalidateRect(g_hStart, NULL, TRUE);
            g_lastEnabled = g_enabled;
        }
        Sleep(1000);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID r)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hMod);
        g_hMod = hMod;
        GetModuleFileNameA(hMod, g_ini, MAX_PATH);
        {
            char *t = strrchr(g_ini, '\\');
            if (t) lstrcpyA(t + 1, "taskbar_size.ini");
        }
        pAlpha = (ALPHABLEND)GetProcAddress(GetModuleHandleA("msimg32.dll"),
                                            "AlphaBlend");
        if (!pAlpha) pAlpha = (ALPHABLEND)LoadLibraryA("msimg32.dll") ?
                             (ALPHABLEND)GetProcAddress(
                                 GetModuleHandleA("msimg32.dll"),
                                 "AlphaBlend") : NULL;
        pDpi = (GETDPIFW)GetProcAddress(GetModuleHandleA("user32.dll"),
                                        "GetDpiForWindow");
        LoadBmp(0); LoadBmp(1); LoadBmp(2);
        SampleBg();
        {
            HANDLE thread = CreateThread(NULL, 0, Monitor, NULL, 0, NULL);
            if (thread) CloseHandle(thread);
        }
        {
            HANDLE thread = CreateThread(NULL, 0, FastGuard, NULL, 0, NULL);
            if (thread) CloseHandle(thread);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_timerStarted) {
            timeEndPeriod(1);
            g_timerStarted = 0;
        }
    }
    return TRUE;
}
