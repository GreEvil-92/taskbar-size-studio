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

/* ---- IAT helpers ---- */

static void **FindIat(HMODULE base, const char *mod, const char *func)
{
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((BYTE *)base + dos->e_lfanew);
    DWORD rva = nt->OptionalHeader.DataDirectory[1].VirtualAddress;
    IMAGE_IMPORT_DESCRIPTOR *imp;
    if (!rva) return NULL;
    imp = (IMAGE_IMPORT_DESCRIPTOR *)((BYTE *)base + rva);
    for (; imp->Name; imp++) {
        char *nm = (char *)base + imp->Name;
        IMAGE_THUNK_DATA *oft, *ft;
        if (lstrcmpiA(nm, mod)) continue;
        oft = imp->OriginalFirstThunk
                  ? (IMAGE_THUNK_DATA *)((BYTE *)base + imp->OriginalFirstThunk)
                  : (IMAGE_THUNK_DATA *)((BYTE *)base + imp->FirstThunk);
        ft = (IMAGE_THUNK_DATA *)((BYTE *)base + imp->FirstThunk);
        for (; oft->u1.Function; oft++, ft++) {
            IMAGE_IMPORT_BY_NAME *ibn;
            if (oft->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
            ibn = (IMAGE_IMPORT_BY_NAME *)((BYTE *)base + oft->u1.AddressOfData);
            if (!lstrcmpiA((char *)ibn->Name, func))
                return (void **)&ft->u1.Function;
        }
    }
    return NULL;
}

static void PatchSlot(ULONG_PTR rva, void *hook, void **real, const char *name)
{
    void **slot = (void **)(g_expBase + rva);
    DWORD old;
    *real = *slot;
    if (!*real) { Logf("%s slot empty", name); return; }
    VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old);
    *slot = hook;
    VirtualProtect(slot, sizeof(void *), old, &old);
    Logf("%s hooked (real %X)", name, (unsigned)(ULONG_PTR)*real);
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
                DWORD old;
                if (slot && *slot) {
                    pRealSetPos = (SETPOS)*slot;
                    VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old);
                    *slot = (void *)HookSetPos;
                    VirtualProtect(slot, sizeof(void *), old, &old);
                    Logf("comctl32 SetWindowPos hooked (slot %X)", (unsigned)(ULONG_PTR)slot);
                } else Logf("comctl32 SetWindowPos IAT not found");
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
        CreateThread(NULL, 0, Monitor, NULL, 0, NULL);
    }
    return TRUE;
}
