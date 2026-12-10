/* taskbar_hook_v33fix.c - final fix for lower-row tray clicks in 2-row layout.
 *
 * Complete root cause (see 2026-12-05 log):
 *  1. Explorer's normal click path resolves the clicked icon by looking up
 *     the NM_CLICK pt in ITS OWN single-row icon table, X-major: x=18 -> icon0,
 *     x=54 -> icon1, x=90 -> icon2, x=126 -> icon3.  In the 2-row layout the
 *     lower row sits at columns 0/1 (x=18/54), so lower clicks always resolved
 *     to icon0/icon1 (wrong).  v23 folded pt.y which changed nothing because
 *     the table lookup is X-major.
 *  2. comctl only sends NM_CLICK when its DOWN/UP pairing survives; the
 *     relayout transient + explorer's ghost WM_LBUTTONDOWN during UP breaks
 *     it, so the fallback machinery (explorer+0x2678c4) engaged instead and
 *     for system icons (uCallbackMessage==0) delivered nothing.
 *
 * Fix (all in one DLL):
 *  - SendMessageW delay-IAT hook (+0x45D780):
 *      * a real WM_LBUTTONDOWN (button physically down) to the tray toolbar
 *        opens a 700ms click window,
 *      * a WM_LBUTTONDOWN while the button is UP = explorer's ghost DOWN
 *        during UP processing -> swallow (return 0) so comctl's DOWN/UP
 *        pairing survives and NM_CLICK fires,
 *  - SetWindowPos hooks (explorer delay IAT +0x45D640 + comctl32 IAT):
 *        freeze the tray toolbar width during the click window (geometry),
 *  - SysPager subclass (installed via WH_CALLWNDPROC thread hook, v12r
 *    technique): WM_NOTIFY code -2 (NM_CLICK) / -20 (NM_LDOWN) from the
 *    tray toolbar -> rewrite pt to the single-row table position of the
 *    ACTUAL item:  pt.x = dwItemSpec*36 + 18,  pt.y = 24.
 *
 * Requires taskbar_hook_v27patch (TB_GETHOTITEM guard NOP) to stay applied.
 * ini: [Diag] Freeze=1 FixClick=1
 */
#include <windows.h>
#include <string.h>
#include <stdio.h>

typedef LRESULT (WINAPI *SENDMSG)(HWND, UINT, WPARAM, LPARAM);
typedef BOOL (WINAPI *SETPOS)(HWND, HWND, int, int, int, int, UINT);
typedef BOOL (WINAPI *SETSUB)(HWND, void *, UINT_PTR, DWORD_PTR);
typedef LRESULT (WINAPI *DEFSUB)(HWND, UINT, WPARAM, LPARAM);

static SENDMSG pRealSend = NULL;
static SETPOS pRealSetPos = NULL;
static SETSUB pSetSub = NULL;
static DEFSUB pDefSub = NULL;
static FILE *g_fp;
static char g_ini[MAX_PATH], g_logp[MAX_PATH];
static CRITICAL_SECTION g_cs;
static volatile LONG g_lines = 0;
static HWND g_tb = NULL, g_pg = NULL;
static volatile DWORD g_clickUntil = 0;
static volatile LONG g_freeze = 1, g_fixclick = 1;
static ULONG_PTR g_expBase = 0;
static HHOOK g_hCwp = NULL;
static DWORD g_cwpTid = 0;

#define RVA_SENDMSG 0x45D780
#define RVA_SETPOS  0x45D640
#define SWP_NOSIZE_F 0x0001

static void Logf(const char *fmt, ...)
{
    char buf[700];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    buf[sizeof(buf) - 1] = 0;
    va_end(ap);
    EnterCriticalSection(&g_cs);
    if (g_fp && g_lines < 100000) { fprintf(g_fp, "%s\n", buf); g_lines++; fflush(g_fp); }
    LeaveCriticalSection(&g_cs);
}

static BOOL CALLBACK EnumCls(HWND h, LPARAM lp)
{
    char b[64];
    char **want = (char **)lp;
    GetClassNameA(h, b, 64);
    if (!lstrcmpA(b, *want)) { *(want + 1) = (char *)h; return FALSE; }
    return TRUE;
}

static HWND Child(HWND parent, const char *cls)
{
    char *pair[2];
    pair[0] = (char *)cls; pair[1] = NULL;
    EnumChildWindows(parent, EnumCls, (LPARAM)pair);
    return (HWND)pair[1];
}

static LRESULT WINAPI HookSend(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (h && h == g_tb && m == 0x201) {
        SHORT down = GetAsyncKeyState(VK_LBUTTON);
        if (down & 0x8000) {
            g_clickUntil = GetTickCount() + 700;    /* real press */
        } else {
            /* ghost DOWN re-sent by explorer inside UP processing: swallow */
            Logf("GHOST DOWN swallowed (wp=%X lp=%X)", (unsigned)wp, (unsigned)lp);
            return 0;
        }
    }
    return pRealSend(h, m, wp, lp);
}

static BOOL WINAPI HookSetPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT fl)
{
    if (h && h == g_tb && g_freeze && !(fl & SWP_NOSIZE_F) &&
        (long)(GetTickCount() - g_clickUntil) < 0) {
        RECT rc;
        if (GetWindowRect(h, &rc)) {
            int cur = rc.right - rc.left;
            if (cx != cur) {
                Logf("FREEZE SetPos cx %d -> %d", cx, cur);
                cx = cur;
            }
        }
    }
    return pRealSetPos(h, after, x, y, cx, cy, fl);
}

/* ---- SysPager subclass: rewrite NM_CLICK pt to single-row table slot ---- */

static LRESULT CALLBACK PagerProc(HWND h, UINT m, WPARAM wp, LPARAM lp,
                                  UINT_PTR id, DWORD_PTR ref)
{
    if (g_fixclick && h == g_pg && m == 0x4E && lp) {
        NMHDR *nmh = (NMHDR *)lp;
        if (nmh->hwndFrom == g_tb && (nmh->code == -2 || nmh->code == -20)) {
            DWORD_PTR *mm = (DWORD_PTR *)lp;   /* NMMOUSE: item, data, pt, hit */
            int item = (int)(LONG_PTR)mm[0];
            int btnw = 36;
            if (item >= 0) {
                int oldx = (int)(short)((mm[2] >> 0) & 0xFFFF);   /* pt.x low */
                int oldy = (int)(short)((mm[2] >> 16) & 0xFFFF);
                int newx = item * btnw + btnw / 2;
                int newy = 24;
                mm[2] = (DWORD_PTR)(MAKELONG(newx, newy));
                Logf("NM%s item=%d pt (%d,%d) -> (%d,%d)",
                     nmh->code == -2 ? "CLICK" : "LDOWN",
                     item, oldx, oldy, newx, newy);
            }
        }
    }
    return pDefSub(h, m, wp, lp);
}

static LRESULT CALLBACK CwpProc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        MSG *cm = (MSG *)lp;    /* CWPSTRUCT layout: lParam, wParam, message, hwnd */
        struct CWP { LPARAM lp; WPARAM wp; UINT m; HWND h; };
        struct CWP *p = (struct CWP *)lp;
        (void)cm;
        if (p && p->h == g_pg) {
            BOOL ok = pSetSub(p->h, (void *)PagerProc, 8, 0);
            if (ok) {
                Logf("SysPager subclass installed hwnd=%X", (unsigned)(ULONG_PTR)p->h);
                UnhookWindowsHookEx(g_hCwp);
                g_hCwp = NULL;
                g_cwpTid = 0;
            }
        }
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

static void TryInstallPager(void)
{
    DWORD tid;
    if (!g_pg || !pSetSub || g_hCwp) return;
    if (pDefSub && pSetSub(g_pg, (void *)PagerProc, 8, 0)) {
        Logf("SysPager subclass installed (direct)");
        return;
    }
    tid = GetWindowThreadProcessId(g_pg, NULL);
    if (tid && tid != g_cwpTid) {
        g_hCwp = SetWindowsHookExW(WH_CALLWNDPROC, CwpProc, NULL, tid);
        if (g_hCwp) { g_cwpTid = tid; Logf("queued install tid=%u", (unsigned)tid); }
        else Logf("WH_CALLWNDPROC fail err=%d", (int)GetLastError());
    }
}

/* ---- v8: patch guard (纯校验，替代 tcc 编不了的 __try/__except) ----
 * 任何写内存的补丁动作之前，先确认
 *   1) 地址区间落在目标模块的 SizeOfImage 之内（上界校验，防 RVA 写错）
 *   2) 目标页已提交(MEM_COMMIT)、可读、非 PAGE_GUARD/NOACCESS
 *   3) 原槽位里装的指针指向可执行页（确认确实是函数地址，不是垃圾）
 * 不满足就放弃补丁并写日志：表现为"钩子没装上"，而不是把 explorer 打崩。
 * VirtualQuery 对坏地址返回 0 而不抛异常，可安全用于校验。 */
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

/* ---- IAT helpers ---- */

static void **FindIat(HMODULE base, const char *mod, const char *func)
{
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    IMAGE_IMPORT_DESCRIPTOR *imp;
    IMGRANGE img;
    DWORD rva;
    if (!ImgRangeOf(base, &img)) return NULL;
    dos = (IMAGE_DOS_HEADER *)base;
    nt = (IMAGE_NT_HEADERS *)((BYTE *)base + dos->e_lfanew);
    rva = nt->OptionalHeader.DataDirectory[1].VirtualAddress;
    if (!rva) return NULL;
    imp = (IMAGE_IMPORT_DESCRIPTOR *)((BYTE *)base + rva);
    for (; imp->Name; imp++) {
        char *nm;
        IMAGE_THUNK_DATA *oft, *ft;
        if (!InImg(&img, imp, sizeof(*imp))) break;
        nm = (char *)base + imp->Name;
        if (!InImg(&img, nm, 1)) break;
        if (lstrcmpiA(nm, mod)) continue;
        oft = imp->OriginalFirstThunk
                  ? (IMAGE_THUNK_DATA *)((BYTE *)base + imp->OriginalFirstThunk)
                  : (IMAGE_THUNK_DATA *)((BYTE *)base + imp->FirstThunk);
        ft = (IMAGE_THUNK_DATA *)((BYTE *)base + imp->FirstThunk);
        for (;; oft++, ft++) {
            IMAGE_IMPORT_BY_NAME *ibn;
            /* v8: 每次取值前先确认 thunk 在镜像内，畸形导入表不再越界读 */
            if (!InImg(&img, oft, sizeof(*oft)) ||
                !InImg(&img, ft, sizeof(*ft)))
                break;
            if (!oft->u1.Function) break;
            if (oft->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
            ibn = (IMAGE_IMPORT_BY_NAME *)((BYTE *)base + oft->u1.AddressOfData);
            if (!InImg(&img, ibn, sizeof(*ibn))) continue;
            if (!lstrcmpiA((char *)ibn->Name, func))
                return (void **)&ft->u1.Function;
        }
    }
    return NULL;
}

/* v8: 补丁槽位先过 SizeOfImage 上界 + 页可读 + 目标可执行三重校验，
 *     VirtualProtect 的返回值必须检查；失败只记日志、不写内存。 */
static void PatchSlot(ULONG_PTR rva, void *hook, void **real, const char *name)
{
    IMGRANGE img;
    void **slot;
    void *cur;
    DWORD old, back;
    if (!g_expBase) { Logf("%s skip: no exe base", name); return; }
    if (!ImgRangeOf((HMODULE)g_expBase, &img)) {
        Logf("%s skip: bad exe image", name);
        return;
    }
    slot = (void **)(g_expBase + rva);
    if (!InImg(&img, slot, sizeof(void *))) {
        Logf("%s skip: rva %X out of image (size %X)", name,
             (unsigned)rva, (unsigned)(img.end - img.base));
        return;
    }
    if (!MemReadable(slot, sizeof(void *))) {
        Logf("%s skip: slot %X not readable", name, (unsigned)(ULONG_PTR)slot);
        return;
    }
    memcpy(&cur, slot, sizeof(cur));
    if (!cur) { Logf("%s slot empty", name); return; }
    if (!MemExecutable(cur)) {
        Logf("%s skip: slot %X target %X not executable", name,
             (unsigned)(ULONG_PTR)slot, (unsigned)(ULONG_PTR)cur);
        return;
    }
    if (!VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old)) {
        Logf("%s skip: VirtualProtect err=%d", name, (int)GetLastError());
        return;
    }
    memcpy(slot, &hook, sizeof(hook));
    if (!VirtualProtect(slot, sizeof(void *), old, &back))
        Logf("%s WARN restore prot err=%d", name, (int)GetLastError());
    *real = cur;
    Logf("%s hooked (real %X)", name, (unsigned)(ULONG_PTR)cur);
}

static DWORD WINAPI Monitor(LPVOID lp)
{
    int done = 0, pagerTried = 0;
    g_fp = fopen(g_logp, "a");
    Logf("v33fix alive pid=%d", (int)GetCurrentProcessId());
    for (;;) {
        g_freeze = GetPrivateProfileIntA("Diag", "Freeze", 1, g_ini);
        g_fixclick = GetPrivateProfileIntA("Diag", "FixClick", 1, g_ini);
        {
            HWND tray = FindWindowA("Shell_TrayWnd", NULL);
            HWND tb = NULL, pg = NULL;
            if (tray) {
                HWND tn = Child(tray, "TrayNotifyWnd");
                if (tn) {
                    pg = Child(tn, "SysPager");
                    if (pg) tb = Child(pg, "ToolbarWindow32");
                }
            }
            g_pg = pg;
            g_tb = tb;
        }
        if (!done && g_expBase) {
            PatchSlot(RVA_SENDMSG, (void *)HookSend, (void **)&pRealSend, "SendMessageW");
            PatchSlot(RVA_SETPOS, (void *)HookSetPos, (void **)&pRealSetPos, "SetWindowPos");
            {
                HMODULE cc = GetModuleHandleA("comctl32.dll");
                void **slot = cc ? FindIat(cc, "user32.dll", "SetWindowPos") : NULL;
                DWORD old, back;
                void *cur = NULL;
                void *np = (void *)HookSetPos;
                if (slot) memcpy(&cur, slot, sizeof(cur));
                if (slot && cur && MemExecutable(cur) &&
                    VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old)) {
                    pRealSetPos = (SETPOS)cur;
                    memcpy(slot, &np, sizeof(np));
                    if (!VirtualProtect(slot, sizeof(void *), old, &back))
                        Logf("comctl32 WARN restore prot err=%d", (int)GetLastError());
                    Logf("comctl32 SetWindowPos hooked (slot %X)", (unsigned)(ULONG_PTR)slot);
                } else Logf("comctl32 SetWindowPos IAT not patched (slot %X)",
                            (unsigned)(ULONG_PTR)slot);
            }
            done = 1;
        }
        if (!pagerTried && g_pg && pSetSub) {
            TryInstallPager();
            pagerTried = 1;
        }
        Sleep(250);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID lpRes)
{
    if (reason == DLL_PROCESS_ATTACH) {
        char nm[MAX_PATH], *t;
        HMODULE c = GetModuleHandleA("comctl32.dll");
        IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)GetModuleHandleA(NULL);
        DisableThreadLibraryCalls(hMod);
        g_expBase = (ULONG_PTR)dos;
        GetModuleFileNameA(hMod, g_ini, MAX_PATH);
        {
            char *s = strrchr(g_ini, '\\');
            if (s) *(s + 1) = 0;
            strcpy(g_logp, g_ini);
            GetModuleFileNameA(hMod, nm, MAX_PATH);
            t = strrchr(nm, '\\'); t = t ? t + 1 : nm;
            strcat(g_logp, t);
            s = strrchr(g_logp, '.');
            if (s) *s = 0;
            strcat(g_logp, ".log");
            strcat(g_ini, "taskbar_size.ini");
        }
        if (c) {
            pSetSub = (SETSUB)GetProcAddress(c, "SetWindowSubclass");
            pDefSub = (DEFSUB)GetProcAddress(c, "DefSubclassProc");
        }
        InitializeCriticalSection(&g_cs);
        {
            HANDLE thread = CreateThread(NULL, 0, Monitor, NULL, 0, NULL);
            if (thread) CloseHandle(thread);
        }
    }
    return TRUE;
}
