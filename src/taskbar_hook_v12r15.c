/* taskbar_hook_v12r.c - horizontal tray multi-row, fully reversible.
 * v12r15: Monitor resync now ALSO detects TrayNotifyWnd width drift.
 * Symptom: after re-inject, rows=2 + clock/TrayButton/SD all pulled left
 * correctly, but TN keeps its single-row width (no SetWindowPos targets TN
 * after inject, so tag3 never fires) -> a blank strip stays between the
 * SD button and the screen edge, and the old resync checks (pgw-tbw / clock
 * gap) both read "fine" so it never healed.  Fix: measure TN width vs
 * 36+twoRow+children; when drifted, SetWindowPos(TN, x=trayRight-(tnw-delta),
 * cx=tnw) so the tag3 0x46 rewrite subtracts delta exactly once.
 * v12r: adds TrayRows=0 RESTORE path.  Before the first shrink we SAVE the
 * original padding (TB_GETPADDING) ; when TrayRows goes back below 2 we
 * restore padding, button size (cx, TN height) and rows=1 via the real
 * class proc, then stop enforcing.  Supports repeated on/off toggling.
 * v12: bypass explorer's tray normalizer by calling comctl's REAL
 * toolbar class proc directly (obtained from a reference toolbar we create
 * in-process).  The normalizer (somewhere in explorer's subclass chain)
 * rejects cy shrink; the class proc accepts it (proven by _tb_ct tests).
 * v9 lessons applied:
 *  - NO global hooks (they inject the DLL into every GUI process and caused
 *    a shell crash loop).  Instead: per-thread WH_CBT hooks on THIS process's
 *    threads only, refreshed by the monitor thread as new threads appear.
 *  - Deterministic TB_SETBUTTONSIZE rewrite: target = TN height / rows.
 *  - TB_SETROWS(rows=1) rewritten to TrayRows.
 *  - Monitor thread triggers a tray repopulation (SHChangeNotify) a few
 *    seconds after startup so icons actually land in the main toolbar.
 * ini: [Taskbar] TrayRows=0(off)/2/3  TrayBtnH=0(auto)  [Diag] Log=0/1 Repop=1
 * Log: <dllname>.log next to DLL.
 */
#include <windows.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

/* minimal thread-enumeration decls (tcc lacks tlhelp32.h) */
#define TH32CS_SNAPTHREAD 4
typedef struct { DWORD dwSize; DWORD cntUsage; DWORD th32ThreadID;
                 DWORD th32OwnerProcessID; LONG tpBasePri; LONG tpDeltaPri;
                 DWORD dwFlags; } THREADENTRY32;
extern HANDLE WINAPI CreateToolhelp32Snapshot(DWORD, DWORD);
extern BOOL WINAPI Thread32First(HANDLE, THREADENTRY32 *);
extern BOOL WINAPI Thread32Next(HANDLE, THREADENTRY32 *);
typedef BOOL (WINAPI *SETSUB)(HWND, void *, UINT_PTR, DWORD_PTR);
typedef BOOL (WINAPI *GETSUB)(HWND, void *, UINT_PTR, DWORD_PTR *);
typedef LRESULT (WINAPI *DEFSUB)(HWND, UINT, WPARAM, LPARAM);
static SETSUB pSetSub;
static GETSUB pGetSub;
static DEFSUB pDefSub;
static void LoadSubclassApi(void)
{
    HMODULE c = GetModuleHandleA("comctl32.dll");
    if (!c) c = LoadLibraryA("comctl32.dll");
    if (!c) return;
    pSetSub = (SETSUB)GetProcAddress(c, "SetWindowSubclass");
    pGetSub = (GETSUB)GetProcAddress(c, "GetWindowSubclass");
    pDefSub = (DEFSUB)GetProcAddress(c, "DefSubclassProc");
}

extern LONG_PTR WINAPI SetWindowLongPtrW(HWND, int, LONG_PTR);

typedef LRESULT (CALLBACK *WNP)(HWND, UINT, WPARAM, LPARAM);
typedef struct { HWND hwnd; int tag; } SUB;
/* v12r26: 实际注册 9 个 tag（3,4,1,7,8,9,10,11,12），原来的 [8] 会把 tag12
 * 静默丢掉 -> FIXJUMP/BAND tsw 分支失效，任务按钮区被推成方块。
 * 扩到 16 并按 sizeof 判界，丢弃时必须留日志，避免再次静默失效。 */
static SUB g_sub[16];
static int g_nsub = 0;
static volatile LONG g_log = 0, g_lines = 0;
static int g_ever = 0;
static int g_didSecond = 0;
/* pending cross-thread subclass installs, delivered via WH_CALLWNDPROC */
#define NPEND 8
static struct { HWND hwnd; int tag; int done; } g_pend[NPEND];
static int g_npend = 0;
static HHOOK g_hCwp[NPEND];
static DWORD g_cwpTid[NPEND];
static int g_ncwp = 0;
static HMODULE g_hMod = NULL;
static HHOOK g_hCbt[64];
static DWORD g_hookTid[64];
static int g_nhook = 0;
static FILE *g_fp = NULL;
static char g_ini[MAX_PATH], g_logp[MAX_PATH];
static CRITICAL_SECTION g_cs;
static int g_rows = 0, g_btnh = 0;
static HWND g_hTb = NULL, g_hPager = NULL, g_hTn = NULL, g_lastTb = NULL;
static HWND g_hClk = NULL, g_hTrayBtn = NULL, g_hSd = NULL;
static int g_modified = 0;          /* we have shrunk padding/btnsize */
static int g_padX = 12, g_padY = 36; /* original values captured pre-shrink */
static int g_n = 0;
static volatile int g_fixjump = 0;   /* Diag FixJump: WM_WINDOWPOSCHANGING rewrite */
static void CalcGeom(int *twoRow, int *single);   /* fwd, defined below */
/* v12r25: single source of truth for the two-row TrayNotifyWnd width */
static int TrayWantWidth(HWND tn, HWND tray, int *pTwoRow);
typedef struct {
    int iBitmap; int idCommand; BYTE fsState; BYTE fsStyle; BYTE bReserved[6];
    DWORD_PTR dwData; DWORD_PTR iString;
} MYBTN;
typedef LRESULT (CALLBACK *CLSWNDPROC)(HWND, UINT, WPARAM, LPARAM);
static CLSWNDPROC g_realProc = NULL;   /* comctl's own ToolbarWndProc */
static void Logf(const char *fmt, ...);
static void QueueInstall(HWND h, int tag);

static void ResolveRealProc(void)
{
    HWND parent, tb;
    static char cls = 0;
    WNDCLASSA wc;
    HINSTANCE hI = GetModuleHandleA(NULL);
    if (g_realProc) return;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = hI;
    wc.lpszClassName = "TBv12RefParent";
    RegisterClassA(&wc);
    parent = CreateWindowExA(0, "TBv12RefParent", "", 0, 0, 0, 100, 50,
                             NULL, NULL, hI, NULL);
    if (!parent) { Logf("refparent fail"); return; }
    tb = CreateWindowExA(0, "ToolbarWindow32", NULL, WS_CHILD,
                         0, 0, 100, 30, parent, NULL, hI, NULL);
    if (!tb) { Logf("reftb fail"); return; }
    {
        /* GWLP_WNDPROC of a clean toolbar == comctl's real ToolbarWndProc.
         * (GetClassLongPtrW returns garbage for GCLP_WNDPROC here.) */
        typedef LONG_PTR (WINAPI *GWLPF)(HWND, int);
        HMODULE u32 = GetModuleHandleA("user32.dll");
        GWLPF f = (GWLPF)GetProcAddress(u32, "GetWindowLongPtrW");
        g_realProc = f ? (CLSWNDPROC)f(tb, -4) : NULL;
    }
    Logf("realProc=%X", (unsigned)(ULONG_PTR)g_realProc);
    {
        HMODULE cc = GetModuleHandleA("comctl32.dll");
        if (cc) {
            unsigned lo = (unsigned)(ULONG_PTR)cc, hi = lo + 0x200000;
            unsigned pa = (unsigned)(ULONG_PTR)g_realProc;
            Logf("comctl32=%X..%X realProc %s range", lo, hi,
                 (pa >= lo && pa < hi) ? "IN" : "OUT-OF");
        }
    }
    if (g_realProc) {
        LRESULT bs, r2;
        r2 = g_realProc(tb, 0x041F, 0, MAKELONG(36, 60));
        bs = g_realProc(tb, 0x043A, 0, 0);
        Logf("selftest set ret=%d read=%dx%d", (int)r2,
             (int)(unsigned short)bs, (int)((unsigned)bs >> 16));
        r2 = g_realProc(tb, 0x041F, 0, MAKELONG(36, 30));
        bs = g_realProc(tb, 0x043A, 0, 0);
        Logf("selftest shrink ret=%d read=%dx%d", (int)r2,
             (int)(unsigned short)bs, (int)((unsigned)bs >> 16));
    }
    DestroyWindow(tb);
    DestroyWindow(parent);
}

static int Noisy(UINT m, int tag)
{
    switch (m) {
    case 0x0F: case 0x14: case 0x20: case 0x84: case 0x85: case 0x1F: case 0x86:
    case 0x113: case 0x200: case 0x2A1: case 0x2A3: case 0x20A: case 0x20B:
    case 0x317: case 0x318: case 0x3D: case 0x21: case 0x7F: case 0xA:
    case 0x2E0: case 0x2E1: case 0x313: case 0x111: case 0x49:
    case 0x231: case 0x230: case 0x215: case 0x216: case 0x233: case 0x4E:
    case 0x418: case 0x43F: case 0x444: case 0x445: case 0x44D: case 0x417:
    case 0x446: case 0x447: case 0x448: case 0x44B: case 0x422: case 0x443:
    case 0x440: case 0x416: case 0x421: case 0x442: case 0x426: case 0x441:
        return 1;
    }
    return 0;
}

static void Logf(const char *fmt, ...)
{
    char buf[700];
    va_list ap;
    DWORD t = GetTickCount();
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    buf[sizeof(buf) - 1] = 0;
    va_end(ap);
    EnterCriticalSection(&g_cs);
    if (g_fp && g_lines < 400000) {
        fprintf(g_fp, "[%u] %s\n", t, buf);
        g_lines++;
        fflush(g_fp);
    }
    LeaveCriticalSection(&g_cs);
}


/* query REAL internal button size (bypassing our forge) */
static int g_probe = 0;
static void RealBtnSize(char *out, int n)
{
    LRESULT bs;
    if (!g_hTb || !IsWindow(g_hTb)) { out[0] = 0; return; }
    g_probe = 1;
    bs = SendMessageW(g_hTb, 0x043A, 0, 0);
    g_probe = 0;
    wsprintfA(out, " real=%dx%d", (int)(unsigned short)bs, (int)((unsigned)bs >> 16));
    out[n - 1] = 0;
}

/* Ghost-strip eraser: explorer's TrayNotifyWnd paints its own single-row
 * icon strip (its internal layout state stays rows=1) OVER the wrapped
 * toolbar, so the region right of the real toolbar shows duplicated icons
 * that don't respond to clicks.
 * Fix: BitBlt the always-blank lower-band-right patch (real taskbar
 * background, perfect color match) over the ghost region.  The blank patch
 * width (upper-row-width) is always >= ghost width (lower-row-width).
 * NOTE: GetPixel on the parent DC returns CLR_INVALID over child-covered
 * points, so color sampling is not usable here.
 */
extern BOOL WINAPI BitBlt(HDC, int, int, int, int, HDC, int, int, DWORD);
#define SRCCOPY 0x00CC0020
static void EraseGhost(void)
{
    RECT rp, rt, rtn;
    LRESULT bs;
    int cy, gl, gw, tnX, tnY;
    HDC dc;
    int dx, dy, sx, sy;
    if (g_rows < 2) return;
    if (!g_hTn || !IsWindow(g_hTn)) return;
    if (!g_hPager || !IsWindow(g_hPager)) return;
    if (!g_hTb || !IsWindow(g_hTb)) return;
    if (!GetWindowRect(g_hPager, &rp) || !GetWindowRect(g_hTb, &rt)) return;
    
    /* horizontal taskbar only, and only when there is extra strip area */
    if (rp.bottom - rp.top >= rp.right - rp.left) return;
    if (rt.right - rt.left >= rp.right - rp.left) return;
    bs = SendMessageW(g_hTb, 0x043A, 0, 0);   /* TB_GETBUTTONSIZE */
    cy = (int)((unsigned)bs >> 16);
    if (cy <= 0) return;
    gl = rt.right; gw = rp.right - gl;
    if (gw < 8) return;
    if (rp.bottom - rp.top <= cy) return;  /* no lower band to copy from */
    dc = GetDC(g_hPager);
    if (!dc) return;
    /* NOTE: TrayNotifyWnd has WS_CLIPCHILDREN - its DC is clipped over
     * SysPager, so we must paint via SysPager's own window DC. */
    tnX = rp.left; tnY = rp.top;   /* client origin of SysPager */
    dx = gl - tnX;        dy = rp.top - tnY;          /* ghost region (upper band) */
    sx = rp.right - gw - tnX; sy = rp.top + cy - tnY; /* blank lower-band patch */
    BitBlt(dc, dx, dy, gw, cy, dc, sx, sy, SRCCOPY);
    ReleaseDC(g_hPager, dc);
}

static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref)
{
    LRESULT r;
    SUB *s = NULL;
    int i, log;
    char pre[160];
    pre[0] = 0;
    for (i = 0; i < g_nsub; i++) if (g_sub[i].hwnd == h) { s = &g_sub[i]; break; }
    if (!s) return (pDefSub ? pDefSub(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp));

    if (s->tag == 3 && m == 0x000F) {          /* WM_PAINT on TrayNotifyWnd */
        r = (pDefSub ? pDefSub(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp));
        if (g_rows >= 2) EraseGhost();
        return r;
    }

    if (s->tag == 4 && m == 0x000F) {          /* WM_PAINT on SysPager */
        r = (pDefSub ? pDefSub(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp));
        if (g_rows >= 2) EraseGhost();
        return r;
    }

    if (s->tag == 1 && h == g_hTb && m == 0x8001 && g_realProc) {
        /* enforce (rows>=2) or restore (rows<2 && modified) via the real
         * class proc (ground truth).  Runs on the window thread. */
        int cx, cy, half = 0, tnh = 0, rows, cnt;
        LRESULT bs;
        RECT irc, rc;
        if (g_hTn && GetWindowRect(g_hTn, &rc)) tnh = rc.bottom - rc.top;
        if (tnh <= 0) {
            HWND tray = FindWindowA("Shell_TrayWnd", NULL);
            if (tray && GetWindowRect(tray, &rc)) tnh = rc.bottom - rc.top;
        }
        bs = g_realProc(h, 0x043A, 0, 0);
        cx = (int)(unsigned short)bs; cy = (int)((unsigned)bs >> 16);
        cnt = (int)g_realProc(h, 0x0418, 0, 0);
        rows = (int)g_realProc(h, 0x0428, 0, 0);
        if (g_rows >= 2) {
            half = (g_btnh > 0) ? g_btnh : (tnh > 0 ? tnh / g_rows : 0);
            if (g_ever == 0) {
                HFONT hf;
                LOGFONTA lf;
                LRESULT pad, ext, b0;
                MYBTN btn;
                hf = (HFONT)g_realProc(h, 0x0031 /*WM_GETFONT*/, 0, 0);
                if (hf && GetObjectA(hf, sizeof(lf), &lf))
                    Logf("DIAG font '%s' h=%d weight=%d", lf.lfFaceName, lf.lfHeight, lf.lfWeight);
                pad = g_realProc(h, 0x0456 /*TB_GETPADDING*/, 0, 0);
                Logf("DIAG padding=%dx%d", (int)(unsigned short)pad, (int)((unsigned)pad >> 16));
                ext = g_realProc(h, 0x0455 /*TB_GETEXTENDEDSTYLE*/, 0, 0);
                Logf("DIAG extstyle=%X", (unsigned)ext);
                ZeroMemory(&btn, sizeof(btn));
                b0 = g_realProc(h, 0x0417 /*TB_GETBUTTON*/, 0, (LPARAM)&btn);
                Logf("DIAG btn0 ret=%d fsState=%02X fsStyle=%02X", (int)b0, btn.fsState, btn.fsStyle);
                g_ever = 1;
            }
            if (half > 0 && (cy != half || rows != g_rows)) {
                if (!g_modified) {
                    /* first shrink: remember original padding */
                    LRESULT pad = g_realProc(h, 0x0456, 0, 0);
                    g_padX = (int)(unsigned short)pad;
                    g_padY = (int)((unsigned)pad >> 16);
                    g_modified = 1;
                    Logf("SAVE original padding=%dx%d btnsize=%dx%d rows=%d",
                         g_padX, g_padY, cx, cy, rows);
                }
                g_realProc(h, 0x0457, 0, MAKELONG(12, 6));   /* shrink padding first */
                g_realProc(h, 0x041F, 0, MAKELONG(cx, half));
                bs = g_realProc(h, 0x043A, 0, 0);
                Logf("ENF set btnsize %dx%d -> now %dx%d (cnt=%d)",
                     cx, half, (int)(unsigned short)bs,
                     (int)((unsigned)bs >> 16), cnt);
                rows = (int)g_realProc(h, 0x0428, 0, 0);
            }
            if (rows != g_rows) {
                RECT crc;
                GetClientRect(h, &crc);
                g_realProc(h, 0x0427, MAKELONG(g_rows, 1), (LPARAM)&crc);
                rows = (int)g_realProc(h, 0x0428, 0, 0);
                Logf("ENF set rows=%d -> now %d (client %dx%d)",
                     g_rows, rows, crc.right - crc.left, crc.bottom - crc.top);
            }
            if (cnt > 0) {
                g_realProc(h, 0x041D, 0, (LPARAM)&irc);
                Logf("TRUTH btnsize %dx%d rows=%d item0=(%d,%d)-(%d,%d) cnt=%d",
                     (int)(unsigned short)bs, (int)((unsigned)bs >> 16), rows,
                     irc.left, irc.top, irc.right, irc.bottom, cnt);
            }
        } else if (g_modified) {
            /* TrayRows<2: put everything back the way explorer had it */
            RECT crc;
            LRESULT pad;
            int fixed = 1;
            GetClientRect(h, &crc);
            pad = g_realProc(h, 0x0456, 0, 0);
            if ((int)(unsigned short)pad != g_padX || (int)((unsigned)pad >> 16) != g_padY) {
                g_realProc(h, 0x0457, 0, MAKELONG(g_padX, g_padY));
                pad = g_realProc(h, 0x0456, 0, 0);
                fixed &= ((int)(unsigned short)pad == g_padX &&
                          (int)((unsigned)pad >> 16) == g_padY);
            }
            if (tnh > 0 && cy != tnh) {
                g_realProc(h, 0x041F, 0, MAKELONG(cx, tnh));
                bs = g_realProc(h, 0x043A, 0, 0);
                cy = (int)((unsigned)bs >> 16);
                fixed &= (cy == tnh);
            }
            if (rows != 1) {
                g_realProc(h, 0x0427, MAKELONG(1, 1), (LPARAM)&crc);
                rows = (int)g_realProc(h, 0x0428, 0, 0);
                fixed &= (rows == 1);
            }
            Logf("RESTORE rows=%d btnsize=%dx%d padding=%dx%d (saved %dx%d) ok=%d",
                 rows, cx, cy, (int)(unsigned short)pad,
                 (int)((unsigned)pad >> 16), g_padX, g_padY, fixed);
            if (fixed) g_modified = 0;
        }
        return 0;
    }
    if (s->tag == 1 && h == g_hTb) {
        if (m == 0x041F && g_rows >= 2) {                 /* TB_SETBUTTONSIZE */
            int cx = (int)(unsigned short)lp, cy = (int)((unsigned)lp >> 16);
            int tnh = 0, target = 0;
            RECT rc;
            if (g_hTn && GetWindowRect(g_hTn, &rc)) tnh = rc.bottom - rc.top;
            if (tnh <= 0) {
                HWND tray = FindWindowA("Shell_TrayWnd", NULL);
                if (tray && GetWindowRect(tray, &rc)) tnh = rc.bottom - rc.top;
            }
            if (tnh > 0) target = tnh / g_rows;
            if (target > 0 && target != cy) {
                Logf("SETBUTTONSIZE %dx%d -> %dx%d", cx, cy, cx, target);
                lp = MAKELONG(cx, target);
            }
        } else if (m == 0x0457 && g_rows >= 2) {          /* TB_SETPADDING */
            /* explorer relayouts (icon add/remove, clicks) re-send
             * padding (12,36) which raises the cy floor back to 60 and
             * collapses the two rows until our next 250ms pass.  Rewrite
             * it synchronously so the rows never collapse. */
            int px = (int)(unsigned short)lp, py = (int)((unsigned)lp >> 16);
            if (py != 6) {
                Logf("SETPADDING %dx%d -> 12x6", px, py);
                lp = MAKELONG(12, 6);
            }
        } else if (m == 0x0427 && g_rows >= 2) {          /* TB_SETROWS */
            int rows = (int)(unsigned short)wp, larger = (int)((unsigned)wp >> 16);
            if (rows != g_rows) {
                Logf("SETROWS %d(larger=%d) -> %d", rows, larger, g_rows);
                wp = MAKELONG(g_rows, larger);
            }
        }
    }
    if (s->tag == 1 && h == g_hTb && m == 0x0418) {
        r = (pDefSub ? pDefSub(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp));
        g_n = (int)r;
        return r;
    }

    /* v12r22: band geometry must be enforced on EVERY relayout, not only
     * when CalcGeom() reports single > twoRow.  A toast/notification adds
     * or removes a tray icon, which can make single <= twoRow and skip the
     * whole FixJump chain below -- explorer then shoves MSTaskSwWClass to
     * the far right (360 px wide), leaving a huge empty strip and crushing
     * the notification area (white ^/v scrollbar, missing tray icons).
     * Anchor ReBar / Cicero / tsw to the LIVE TrayNotifyWnd left edge and
     * the Start button right edge, in BOTH directions (grow and shrink). */
    if (m == 0x46 && g_fixjump && g_rows >= 2 && lp &&
        (s->tag == 10 || s->tag == 11 || s->tag == 12) &&
        g_hTn && IsWindow(g_hTn)) {
        WINDOWPOS *p = (WINDOWPOS *)lp;
        RECT rrn;
        if (GetWindowRect(g_hTn, &rrn)) {
            HWND reb = (s->tag == 10) ? h : GetParent(h);
            POINT org;
            org.x = 0; org.y = 0;
            if (reb) ClientToScreen(reb, &org);
            HWND st = reb ? FindWindowExA(GetParent(reb), NULL,
                                          "Start", NULL) : NULL;
            RECT rst, rme;
            if (st && GetWindowRect(st, &rst) && GetWindowRect(h, &rme)) {
                if (s->tag == 10) {
                    /* ReBar: right edge flush with TN's left edge */
                    int want = rrn.left - rme.left;
                    if (want > 0 && !(p->flags & 0x1) && p->cx != want) {
                        Logf("BAND reb cx %d -> %d", p->cx, want);
                        p->cx = want;
                    }
                } else if (s->tag == 11) {
                    /* Cicero band: 56 px, right edge flush with TN */
                    int wantX = rrn.left - 56 - org.x;
                    if (!(p->flags & 0x1) && p->cx != 56) {
                        Logf("BAND cic cx %d -> 56", p->cx);
                        p->cx = 56;
                    }
                    if (p->x != wantX) {
                        Logf("BAND cic x %d -> %d", p->x, wantX);
                        p->x = wantX;
                        p->flags &= ~0x2;   /* allow move */
                    }
                } else {
                    /* tsw: left = Start.right, right = TN.left - 89 */
                    int wantX = rst.right - org.x;
                    int wantCx = (rrn.left - 89) - rst.right;
                    if (p->x != wantX) {
                        Logf("BAND tsw x %d -> %d", p->x, wantX);
                        p->x = wantX;
                        p->flags &= ~0x2;   /* allow move */
                    }
                    if (wantCx > 0 && !(p->flags & 0x1) &&
                        p->cx != wantCx) {
                        Logf("BAND tsw cx %d -> %d", p->cx, wantCx);
                        p->cx = wantCx;
                    }
                }
            }
        }
    }

    /* v12r24: clicking the ^ "show hidden icons" chevron makes explorer
     * momentarily stretch TrayNotifyWnd to its single-row width (483 ->
     * 786 px) before snapping back ~100 ms later.  On our narrow two-row
     * tray this reads as a visible FLICKER of the whole notification area
     * (the overflow flyout also jumps from x=3012 to x=3315).
     * Clamp TN to the fixed two-row width in ABSOLUTE parent-client
     * coords on every 0x46 so the ^ button never moves and the flyout
     * docks in one step.  No relative delta -> cannot accumulate/drift.
     * v12r25: width now comes from TrayWantWidth() -- the v12r24 inline
     * formula forgot the 8 px show-desktop sliver and clipped it away. */
    if (m == 0x46 && g_fixjump && g_rows >= 2 && lp && s->tag == 3 &&
        h == g_hTn) {
        WINDOWPOS *p = (WINDOWPOS *)lp;
        if (!(p->flags & 0x1)) {
            HWND trayX = FindWindowA("Shell_TrayWnd", NULL);
            RECT rtrayX;
            if (trayX && GetWindowRect(trayX, &rtrayX)) {
                int wantW = TrayWantWidth(g_hTn, trayX, NULL);
                int trayW = rtrayX.right - rtrayX.left;
                if (wantW > 0 && wantW < trayW &&
                    (p->cx > wantW + 4)) {
                    Logf("CHEVRON clamp tn cx %d -> %d", p->cx, wantW);
                    p->cx = wantW;
                    p->x = trayW - wantW;
                    p->flags &= ~0x2;   /* allow move */
                }
            }
        }
    }

    /* FixJump: rewrite WM_WINDOWPOSCHANGING so the tray geometry stays
     * 2-row no matter which module (explorer/twinui) calls SetWindowPos.
     * Kills both the 1-row/2-row flip on icon updates (icon "jumping")
     * and the single-row-minus-2-row gap right of the wrapped toolbar. */
    if (m == 0x46 && g_fixjump && g_rows >= 2 && lp) {
        WINDOWPOS *p = (WINDOWPOS *)lp;
        if (!(p->flags & 0x1) && IsWindow(g_hTb) && IsWindow(g_hPager)) {
            RECT rp, rt;
            if (GetWindowRect(g_hPager, &rp) && GetWindowRect(g_hTb, &rt) &&
                rp.right - rp.left > rp.bottom - rp.top) {  /* horizontal */
                int twoRow = 0, single = 0, delta;
                CalcGeom(&twoRow, &single);
                if (twoRow > 0 && single > twoRow) {
                    delta = single - twoRow;
                    if (s->tag == 1 && p->cx != twoRow) {
                        Logf("FIXJUMP tb cx %d -> %d", p->cx, twoRow);
                        p->cx = twoRow;
                    } else if (s->tag == 4 && p->cx != twoRow && p->cx > twoRow) {
                        Logf("FIXJUMP pg cx %d -> %d", p->cx, twoRow);
                        p->cx = twoRow;
                    } else if (s->tag == 7 && h == g_hClk && p->x != 36 + twoRow) {
                        /* clock is re-positioned every 500 ms based on
                         * explorer's single-row model; anchor it right
                         * after the wrapped toolbar instead */
                        Logf("FIXJUMP clk x %d -> %d", p->x, 36 + twoRow);
                        p->x = 36 + twoRow;
                    } else if (s->tag == 8 && h == g_hTrayBtn) {
                        RECT rcw;
                        if (g_hClk && GetWindowRect(g_hClk, &rcw)) {
                            int nx = 36 + twoRow + (rcw.right - rcw.left);
                            if (p->x != nx) {
                                Logf("FIXJUMP btn x %d -> %d", p->x, nx);
                                p->x = nx;
                            }
                        }
                    } else if (s->tag == 9 && h == g_hSd) {
                        RECT rcw, rcc;
                        if (g_hTrayBtn && g_hClk &&
                            GetWindowRect(g_hTrayBtn, &rcw) &&
                            GetWindowRect(g_hClk, &rcc)) {
                            int nx = 36 + twoRow + (rcc.right - rcc.left)
                                     + (rcw.right - rcw.left);
                            if (p->x != nx) {
                                Logf("FIXJUMP sd x %d -> %d", p->x, nx);
                                p->x = nx;
                            }
                        }
                    } else if (s->tag == 10) {
                        /* v12r19: ReBar must stay wide enough that its
                         * right edge (and with it the "CH" language band)
                         * hugs TrayNotifyWnd's left edge */
                        RECT rme, rrn;
                        if (GetWindowRect(h, &rme) &&
                            g_hTn && GetWindowRect(g_hTn, &rrn)) {
                            int want = rrn.left - rme.left;
                            if (want > 0 && p->cx != want) {
                                Logf("FIXJUMP reb cx %d -> %d",
                                     p->cx, want);
                                p->cx = want;
                            }
                        }
                    } else if (s->tag == 11) {
                        /* v12r20: Cicero band ("CH" input indicator):
                         * 56 px wide, right edge flush against TN's left
                         * edge.  Coordinates in 0x46 for a CHILD window
                         * are relative to the parent's client area. */
                        HWND reb = GetParent(h);
                        RECT rrn;
                        if (reb && g_hTn && GetWindowRect(g_hTn, &rrn)) {
                            POINT org;
                            org.x = 0; org.y = 0;
                            ClientToScreen(reb, &org);
                            int wantCx = 56;
                            int wantX = rrn.left - wantCx - org.x;
                            if (!(p->flags & 0x1) && p->cx != wantCx) {
                                Logf("FIXJUMP cic cx %d -> %d",
                                     p->cx, wantCx);
                                p->cx = wantCx;
                            }
                            if (!(p->flags & 0x2) && p->x != wantX) {
                                Logf("FIXJUMP cic x %d -> %d",
                                     p->x, wantX);
                                p->x = wantX;
                            }
                        }
                    } else if (s->tag == 12) {
                        /* v12r20: task-switch band stretches so its right
                         * edge sits 33 px left of the Cicero band (native
                         * spacing).  Only stretch, never shrink -- with
                         * many task buttons the natural width may exceed
                         * the target.
                         * v12r21: the left edge follows the Start button's
                         * real right edge (start_v3 may enlarge it), not
                         * the native 72 px model. */
                        HWND reb = GetParent(h);
                        RECT rrn;
                        if (reb && g_hTn && GetWindowRect(g_hTn, &rrn)) {
                            POINT org;
                            org.x = 0; org.y = 0;
                            ClientToScreen(reb, &org);
                            RECT rme;
                            if (GetWindowRect(h, &rme)) {
                                int sl = (p->flags & 0x2)
                                             ? rme.left
                                             : (p->x + org.x);
                                {
                                    /* Start button right edge (screen) */
                                    HWND st = FindWindowExA(
                                        GetParent(reb), NULL, "Start", NULL);
                                    RECT rst;
                                    if (st && GetWindowRect(st, &rst) &&
                                        rst.right != sl) {
                                        Logf("FIXJUMP tsw x %d -> %d",
                                             sl, (int)rst.right);
                                        p->x = rst.right - org.x;
                                        p->flags &= ~0x2;  /* allow move */
                                        sl = rst.right;
                                    }
                                }
                                {
                                    int want = (rrn.left - 89) - sl;
                                    if (want > 0 && p->cx < want) {
                                        Logf("FIXJUMP tsw cx %d -> %d",
                                             p->cx, want);
                                        p->cx = want;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    log = g_log && !Noisy(m, s->tag);
    if (log) {
        if (m == 0x41D) Logf("tag%d m=041D IN", s->tag);
        else if (m == 0x46 || m == 0x47) {
            WINDOWPOS *p = (WINDOWPOS *)lp;
            Logf("tag%d m=%04X pos=(%d,%d %dx%d fl=%X)", s->tag, m,
                 p ? p->x : 0, p ? p->y : 0, p ? p->cx : 0, p ? p->cy : 0, p ? p->flags : 0);
        } else if (m == 0x464 && s->tag == 3 && g_rows >= 2) {
            /* rows are native now; explorer's ideal-width math is correct */
            r = (pDefSub ? pDefSub(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp));
            return r;
        } else if (m == 0x463) {
            Logf("tag%d m=0463 IN", s->tag);
            r = (pDefSub ? pDefSub(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp));
            return r;
        } else
            Logf("tag%d m=%04X wp=%X lp=%X IN", s->tag, m, (unsigned)wp, (unsigned)lp);
    }
    r = (pDefSub ? pDefSub(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp));
    if (s->tag == 1 && h == g_hTb && (m == 0x47 || m == 0x0418 || m == 0x0422 || m == 0x0427 || m == 0x043)) {
        char rb[64];
        RealBtnSize(rb, sizeof(rb));
        Logf("PROBE m=%04X wp=%X%s", m, (unsigned)wp, rb);
    }
    if (log) {
        if (m == 0x41D) {
            RECT *rc = (RECT *)lp;
            Logf("tag%d m=041D ret=%d rect=(%d,%d,%d,%d)", s->tag, (int)r,
                 rc ? rc->left : 0, rc ? rc->top : 0, rc ? rc->right : 0, rc ? rc->bottom : 0);
        } else if (m == 0x428)
            Logf("tag%d m=0428 ret=%d rows=%d", s->tag, (int)r, (int)r);
        else if (m == 0x427) {
            RECT *rc = (RECT *)lp;
            Logf("tag%d m=0427 ret=%d OUT=(%d,%d,%d,%d)", s->tag, (int)r,
                 rc ? rc->left : 0, rc ? rc->top : 0, rc ? rc->right : 0, rc ? rc->bottom : 0);
        } else if (m != 0x46 && m != 0x47)
            Logf("tag%d m=%04X ret=%X", s->tag, m, (unsigned)r);
    }
    return r;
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

static void Hook(HWND h, int tag, HWND parent)
{
    int i;
    char b[80], pb[80] = "-";
    RECT rc;
    LRESULT bs;
    DWORD pid = 0;
    if (!h) return;
    if (parent) GetClassNameA(parent, pb, 80);
    if (tag == 1) {
        if (lstrcmpA(pb, "SysPager")) {
            if (!lstrcmpA(pb, "NotifyIconOverflowWindow")) tag = 2;
            else tag = 5;
        }
    }
    if (tag == 5) return;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return;
    for (i = 0; i < g_nsub; i++) {
        if (g_sub[i].tag == tag) {
            if (g_sub[i].hwnd == h && IsWindow(h)) return;
            g_sub[i].hwnd = h;
            {
                BOOL ok = FALSE;
                if (pGetSub && !pGetSub(h, (void *)Proc, 1, 0) && pSetSub)
                    ok = pSetSub(h, (void *)Proc, 1, 0);
                Logf("rehook tag%d setsub ok=%d", tag, (int)ok);
                if (!ok) QueueInstall(h, tag);
            }
            if (tag == 1) g_hTb = h;
            if (tag == 4) g_hPager = h;
            if (tag == 3) g_hTn = h;
            Logf("rehook tag%d hwnd=%X", tag, (unsigned)h);
            return;
        }
    }
    if (g_nsub >= (int)(sizeof g_sub / sizeof g_sub[0])) {
        Logf("SUB SLOT OVERFLOW tag=%d (max=%d)", tag,
             (int)(sizeof g_sub / sizeof g_sub[0]));
        return;
    }
    g_sub[g_nsub].hwnd = h; g_sub[g_nsub].tag = tag;
    {
        BOOL ok = FALSE;
        if (pSetSub) ok = pSetSub(h, (void *)Proc, 1, 0);
        Logf("hook setsub tag%d ok=%d", tag, (int)ok);
        if (!ok) QueueInstall(h, tag);
        else {
            if (tag == 1) g_hTb = h;
            if (tag == 4) g_hPager = h;
            if (tag == 3) g_hTn = h;
        }
    }
    g_nsub++;
    if (tag == 1) g_hTb = h;
    if (tag == 4) g_hPager = h;
    if (tag == 3) g_hTn = h;
    GetClassNameA(h, b, 80);
    GetWindowRect(h, &rc);
    bs = SendMessageW(h, 0x043A, 0, 0);
    Logf("hook tag%d hwnd=%X cls=%s parent=%s btnsize=%dx%d count=%d rows=%d",
         tag, (unsigned)h, b, pb,
         (int)(unsigned short)bs, (int)((unsigned)bs >> 16),
         (int)SendMessageW(h, 0x0418, 0, 0),
         (int)SendMessageW(h, 0x0428, 0, 0));
}

typedef struct { LPARAM lParam; WPARAM wParam; UINT message; HWND hwnd; } CWPSTRUCT_;
static LRESULT CALLBACK CwpProc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        CWPSTRUCT_ *p = (CWPSTRUCT_ *)lp;
        int k;
        if (p && p->hwnd) {
            for (k = 0; k < g_npend; k++) {
                if (!g_pend[k].done && g_pend[k].hwnd == p->hwnd) {
                    BOOL ok1 = pSetSub(p->hwnd, (void *)Proc, 1, 0);
                    BOOL ok2 = pSetSub(p->hwnd, (void *)Proc, 2, 0);
                    Logf("cwp install hwnd=%X tag=%d ok1=%d ok2=%d",
                         (unsigned)p->hwnd, g_pend[k].tag, (int)ok1, (int)ok2);
                    g_pend[k].done = 1;
                    if (g_pend[k].tag == 1) g_hTb = p->hwnd;
                    if (g_pend[k].tag == 4) g_hPager = p->hwnd;
                    if (g_pend[k].tag == 3) g_hTn = p->hwnd;
                    /* keep hook a bit longer for rehooks; monitor cleans up */
                }
            }
        }
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

static void QueueInstall(HWND h, int tag)
{
    DWORD tid;
    int k, j;
    if (!h || !pSetSub) return;
    for (k = 0; k < g_npend; k++)
        if (g_pend[k].hwnd == h && !g_pend[k].done) return;
    if (g_npend < NPEND) {
        g_pend[g_npend].hwnd = h; g_pend[g_npend].tag = tag;
        g_pend[g_npend].done = 0;
        g_npend++;
    } else {
        for (k = 0; k < NPEND; k++) if (g_pend[k].done) break;
        if (k == NPEND) return;
        g_pend[k].hwnd = h; g_pend[k].tag = tag; g_pend[k].done = 0;
    }
    tid = GetWindowThreadProcessId(h, NULL);
    /* one WH_CALLWNDPROC hook per target thread */
    for (j = 0; j < g_ncwp; j++)
        if (g_cwpTid[j] == tid) return;
    if (g_ncwp < NPEND) {
        g_hCwp[g_ncwp] = SetWindowsHookExW(WH_CALLWNDPROC, CwpProc, NULL, tid);
        Logf("queued install hwnd=%X tag=%d tid=%u cwp=%X err=%d",
             (unsigned)h, tag, (unsigned)tid,
             (unsigned)(ULONG_PTR)g_hCwp[g_ncwp], (int)GetLastError());
        if (g_hCwp[g_ncwp]) { g_cwpTid[g_ncwp] = tid; g_ncwp++; }
    }
}

static LRESULT CALLBACK CbtProc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HCBT_CREATEWND) {
        HWND h = (HWND)wp;
        CBT_CREATEWND *cw = (CBT_CREATEWND *)lp;
        char cls[64] = {0};
        if (cw && cw->lpcs && cw->lpcs->lpszClass && ((ULONG_PTR)cw->lpcs->lpszClass & ~0xFFFF)) {
            if (!GetClassNameA(h, cls, 64))
                lstrcpynA(cls, (const char *)cw->lpcs->lpszClass, 63);
            if (cls[0]) {
                int tag = 0;
                if (!lstrcmpA(cls, "ToolbarWindow32")) tag = 1;
                else if (!lstrcmpA(cls, "SysPager")) tag = 4;
                else if (!lstrcmpA(cls, "TrayNotifyWnd")) tag = 3;
                if (tag) Hook(h, tag, cw->lpcs->hwndParent);
            }
        }
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

/* install per-thread CBT hooks for every thread of THIS process */
static void HookOurThreads(void)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te;
    DWORD pid = GetCurrentProcessId();
    int newHooks = 0;
    if (snap == INVALID_HANDLE_VALUE) return;
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            int j, have = 0;
            if (te.th32OwnerProcessID != pid) continue;
            for (j = 0; j < g_nhook; j++)
                if (g_hookTid[j] == te.th32ThreadID) { have = 1; break; }
            if (have || g_nhook >= 64) continue;
            g_hCbt[g_nhook] = SetWindowsHookExW(WH_CBT, CbtProc, g_hMod, te.th32ThreadID);
            if (g_hCbt[g_nhook]) {
                g_hookTid[g_nhook] = te.th32ThreadID;
                g_nhook++;
                newHooks++;
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    if (newHooks) Logf("thread hooks +%d total=%d", newHooks, g_nhook);
}

static void UnhookAll(void)
{
    int j;
    for (j = 0; j < g_nhook; j++)
        if (g_hCbt[j]) UnhookWindowsHookEx(g_hCbt[j]);
    g_nhook = 0;
}

/* ---- SetWindowPos enforcement (FixJump) --------------------------------
 * Explorer's internal layout state stays single-row, so on every tray
 * icon update it re-sizes the toolbar/SysPager/TrayNotifyWnd to the
 * SINGLE-row geometry (iconcount * btnw).  comctl then re-wraps the
 * toolbar to one row and our next pass pulls it back to 2 rows -- the
 * visible one-frame flip is what makes icons "jump" whenever an app
 * (e.g. WeChat) flashes its tray icon, and the gap right of the wrapped
 * toolbar (single-row width minus 2-row width) never closes.
 * Fix: rewrite explorer's SetWindowPos on those three windows to the
 * enforced 2-row geometry so the flip and the gap never appear. ---- */
#define RVA_SETPOS  0x45D640    /* explorer delay-IAT SetWindowPos */
typedef BOOL (WINAPI *SPFN)(HWND, HWND, int, int, int, int, UINT);
static SPFN pRealSP = NULL;
/* (g_fixjump declared at top of file) */
static DWORD g_spBusyTid = 0;   /* reentrancy guard (CalcGeom sends msgs) */
static ULONG_PTR g_expBase2 = 0, g_ccBase2 = 0;

/* module table for caller resolution (twinui.dll etc. own the tray layout) */
#define NMODS 512
static struct { ULONG_PTR base; DWORD size; char name[40]; } g_mods[NMODS];
static int g_nmods = 0;

/* minimal tlhelp32 module walk (tcc lacks tlhelp32.h) */
#define TH32CS_SNAPMODULE2 8
typedef struct { DWORD dwSize; DWORD th32ModuleID; DWORD th32ProcessID;
                 DWORD GlblcntUsage; DWORD ProccntUsage; BYTE *modBaseAddr;
                 DWORD modBaseSize; HMODULE hModule; char szModule[256];
                 char szExePath[260]; } MODULEENTRY32;
extern BOOL WINAPI Module32First(HANDLE, MODULEENTRY32 *);
extern BOOL WINAPI Module32Next(HANDLE, MODULEENTRY32 *);
extern int WINAPI WideCharToMultiByte(UINT, DWORD, const wchar_t *, int,
                                      char *, int, const char *, BOOL *);

static void BuildModuleTable(void)
{
    HANDLE snap;
    MODULEENTRY32 me;
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE2, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;
    me.dwSize = sizeof(me);
    if (Module32First(snap, &me)) {
        while (g_nmods < NMODS) {
            struct { ULONG_PTR base; DWORD size; char name[40]; } *m;
            m = &g_mods[g_nmods];
            m->base = (ULONG_PTR)me.modBaseAddr;
            m->size = me.modBaseSize;
            lstrcpynA(m->name, me.szModule, 39);
            m->name[39] = 0;
            g_nmods++;
            if (!Module32Next(snap, &me)) break;
            me.dwSize = sizeof(me);
        }
    }
    CloseHandle(snap);
    Logf("module table: %d modules", g_nmods);
}

static void ResolveCaller(void *ra, const char **who, unsigned *off)
{
    int i;
    ULONG_PTR p = (ULONG_PTR)ra;
    *who = "?"; *off = 0;
    for (i = 0; i < g_nmods; i++) {
        if (p >= g_mods[i].base && p < g_mods[i].base + g_mods[i].size) {
            *who = g_mods[i].name;
            *off = (unsigned)(p - g_mods[i].base);
            return;
        }
    }
}

static void **FindIatSP(HMODULE base, const char *mod, const char *func)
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

static void CalcGeom(int *twoRow, int *single)
{
    LRESULT bs;
    int cnt, vis = 0, i, btnw;
    *twoRow = 0; *single = 0;
    if (!g_hTb || !IsWindow(g_hTb) || g_rows < 2) return;
    bs = SendMessageW(g_hTb, 0x043A, 0, 0);            /* TB_GETBUTTONSIZE */
    btnw = (int)(unsigned short)bs;
    if (btnw <= 0) btnw = 36;
    cnt = (int)SendMessageW(g_hTb, 0x0418, 0, 0);      /* TB_BUTTONCOUNT */
    for (i = 0; i < cnt; i++) {
        MYBTN b;
        ZeroMemory(&b, sizeof(b));
        if (SendMessageW(g_hTb, 0x0417, (WPARAM)i, (LPARAM)&b)) {
            if (!(b.fsState & 0x08)) vis++;             /* not hidden */
        } else vis++;
    }
    if (vis <= 0) return;
    *single = vis * btnw;
    *twoRow = ((vis + g_rows - 1) / g_rows) * btnw;
}

/* v12r25: SINGLE source of truth for the two-row TrayNotifyWnd width.
 * Must count EVERY right-side chrome: chevron(36) + pager(twoRow) +
 * clock + action-center + the show-desktop sliver.
 * v12r24's chevron clamp omitted the show-desktop button (8 px), so TN
 * was 8 px too narrow and explorer laid that button at parent-client
 * x=475..483, i.e. screen x=3840..3848 -- beyond the right screen edge.
 * The button window still existed and was visible, just clipped away:
 * the classic "show desktop button disappeared".  All width decisions
 * (0x46 clamp, 120 ms monitor sync, 4 s resync) MUST use this helper so
 * they can never disagree again.  Returns 0 when geometry is not ready
 * or the essential chrome is missing -> caller should not touch TN. */
static int TrayWantWidth(HWND tn, HWND tray, int *pTwoRow)
{
    int twoRow = 0, single = 0, fixedW = 0;
    RECT r;
    HWND w;
    CalcGeom(&twoRow, &single);
    if (pTwoRow) *pTwoRow = twoRow;
    if (twoRow <= 0 || !tn || !tray) return 0;
    w = FindWindowExA(tn, NULL, "TrayClockWClass", NULL);
    if (!w || !GetWindowRect(w, &r)) return 0;
    fixedW += r.right - r.left;
    w = FindWindowExA(tn, NULL, "TrayButton", NULL);
    if (!w || !GetWindowRect(w, &r)) return 0;
    fixedW += r.right - r.left;
    /* show-desktop sliver is optional (taskbar setting may hide it) */
    w = FindWindowExA(tn, NULL, "TrayShowDesktopButtonWClass", NULL);
    if (w && GetWindowRect(w, &r)) fixedW += r.right - r.left;
    return 36 + twoRow + fixedW;
}

static void SPLog(const char *what, HWND h, int x, int y, int cx, int cy,
                  UINT fl, void *ra)
{
    char cls[32];
    const char *who;
    unsigned off;
    cls[0] = 0;
    GetClassNameA(h, cls, 32);
    ResolveCaller(ra, &who, &off);
    Logf("%s %X(%s) pos=(%d,%d %dx%d fl=%X) c=%s+%X",
         what, (unsigned)(ULONG_PTR)h, cls, x, y, cx, cy, fl, who, off);
}

static BOOL WINAPI HookSP(HWND h, HWND after, int x, int y, int cx, int cy,
                          UINT fl)
{
    BOOL r;
    int busy = (g_spBusyTid == GetCurrentThreadId());
    int interested = h && (h == g_hTb || h == g_hPager || h == g_hTn);
    void *ra = __builtin_return_address(0);
    if (busy || !interested)
        return pRealSP(h, after, x, y, cx, cy, fl);
    g_spBusyTid = GetCurrentThreadId();
    if (g_log) SPLog("SP", h, x, y, cx, cy, fl, ra);
    if (g_fixjump && g_rows >= 2 && !(fl & 0x1) && IsWindow(g_hTb)) {
        int twoRow = 0, single = 0;
        CalcGeom(&twoRow, &single);
        if (twoRow > 0) {
            if (h == g_hTb && cx != twoRow) {
                Logf("FIXJUMP tb cx %d -> %d", cx, twoRow);
                cx = twoRow;
            } else if (h == g_hPager && cx != twoRow && cx > twoRow) {
                Logf("FIXJUMP pg cx %d -> %d", cx, twoRow);
                cx = twoRow;
            }
            /* v12r23: TrayNotifyWnd is deliberately NOT rewritten here.
             * Shifting cx without shifting x left the right edge floating,
             * and the compensating x shift accumulated on every relayout
             * (explorer re-sends the value it reads back).  TN is sized
             * instead by the monitor's absolute, idempotent pass. */
        }
    }
    r = pRealSP(h, after, x, y, cx, cy, fl);
    g_spBusyTid = 0;
    return r;
}

static void InstallSPHook(void)
{
    void **slot;
    DWORD old;
    int i;
    g_expBase2 = (ULONG_PTR)GetModuleHandleA(NULL);
    BuildModuleTable();
    /* hook user32!SetWindowPos in EVERY module's IAT -- the tray layout
     * code lives in twinui.dll (not explorer.exe), so a two-slot patch
     * misses the SysPager/TrayNotifyWnd resize calls */
    for (i = 0; i < g_nmods; i++) {
        HMODULE hmod = (HMODULE)g_mods[i].base;
        if (!hmod || hmod == g_hMod) continue;      /* never hook ourselves */
        if (!lstrcmpiA(g_mods[i].name, "user32.dll")) continue;
        if (!lstrcmpiA(g_mods[i].name, "KernelBase.dll")) continue;
        slot = FindIatSP(hmod, "user32.dll", "SetWindowPos");
        if (!slot || !*slot) continue;
        if ((void *)*slot == (void *)HookSP) continue;
        if (!pRealSP) pRealSP = (SPFN)*slot;
        VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old);
        *slot = (void *)HookSP;
        VirtualProtect(slot, sizeof(void *), old, &old);
        Logf("SetWindowPos hooked in %s", g_mods[i].name);
    }
    /* belt & braces: explorer delay-IAT slot in case the table missed it */
    slot = (void **)(g_expBase2 + RVA_SETPOS);
    if (pRealSP && (void *)*slot != (void *)HookSP) {
        VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old);
        *slot = (void *)HookSP;
        VirtualProtect(slot, sizeof(void *), old, &old);
        Logf("explorer delay-IAT SetWindowPos hooked");
    }
}

static DWORD WINAPI Monitor(LPVOID lp)
{
    int inited = 0, repopDone = 0, startTick = 0;
    int i;
    for (;;) {
        HWND tray, tn, pg, tb;
        int want, repop;
        if (!inited) {
            inited = 1;
            startTick = GetTickCount();
            /* open the log FIRST so early diagnostics are visible */
            EnterCriticalSection(&g_cs);
            g_fp = fopen(g_logp, "a"); g_lines = 0;
            LeaveCriticalSection(&g_cs);
            g_log = 1;
            Logf("v12 alive pid=%d", (int)GetCurrentProcessId());
            LoadSubclassApi();
            Logf("subapi %p %p %p", (void *)(ULONG_PTR)pSetSub, (void *)(ULONG_PTR)pGetSub, (void *)(ULONG_PTR)pDefSub);
            HookOurThreads();
            /* SetWindowPos IAT hook superseded by WM_WINDOWPOSCHANGING rewrite */
        }
        want = GetPrivateProfileIntA("Diag", "Log", 0, g_ini);
        if (want && !g_log) {
            EnterCriticalSection(&g_cs);
            g_fp = fopen(g_logp, "a"); g_lines = 0;
            LeaveCriticalSection(&g_cs);
            Logf("--- logging started ---");
        } else if (!want && g_log) {
            FILE *f;
            EnterCriticalSection(&g_cs); f = g_fp; g_fp = NULL; LeaveCriticalSection(&g_cs);
            if (f) fclose(f);
        }
        g_log = want;
        g_rows = GetPrivateProfileIntA("Taskbar", "TrayRows", 0, g_ini);
        g_btnh = GetPrivateProfileIntA("Taskbar", "TrayBtnH", 0, g_ini);
        g_fixjump = GetPrivateProfileIntA("Diag", "FixJump", 0, g_ini);
        repop = GetPrivateProfileIntA("Diag", "Repop", 0, g_ini);
        HookOurThreads();
        for (i = 0; i < g_npend; i++)
            if (!g_pend[i].done) QueueInstall(g_pend[i].hwnd, g_pend[i].tag);
        tray = FindWindowA("Shell_TrayWnd", NULL);
        if (tray) {
            HWND clkx, sdx;
            tn = Child(tray, "TrayNotifyWnd");
            if (tn) {
                Hook(tn, 3, tray);
                pg = Child(tn, "SysPager");
                if (pg) { Hook(pg, 4, tn); tb = Child(pg, "ToolbarWindow32"); Hook(tb, 1, pg); }
                clkx = FindWindowExA(tn, NULL, "TrayClockWClass", NULL);
                if (clkx) { Hook(clkx, 7, tn); g_hClk = clkx; }
                sdx = FindWindowExA(tn, NULL, "TrayButton", NULL);
                if (sdx) { Hook(sdx, 8, tn); g_hTrayBtn = sdx; }
                sdx = FindWindowExA(tn, NULL, "TrayShowDesktopButtonWClass", NULL);
                if (sdx) { Hook(sdx, 9, tn); g_hSd = sdx; }
            }
            /* v12r20: ReBar hosts the language indicator ("CH") band and
             * the task-switch band; tags 10/11/12 re-layout them in
             * two-row mode so the "CH" band hugs TrayNotifyWnd */
            {
                HWND rebx = Child(tray, "ReBarWindow32");
                if (rebx) {
                    Hook(rebx, 10, tray);
                    sdx = Child(rebx, "CiceroUIWndFrame");
                    if (sdx) Hook(sdx, 11, tray);
                    sdx = Child(rebx, "MSTaskSwWClass");
                    if (sdx) Hook(sdx, 12, tray);
                }
            }
        }
        /* enforce half-height button size + row count via the REAL class
         * proc, bypassing explorer's normalizer entirely.
         * g_modified toolbar (re)created -> our saved state is void */
        if (g_hTb != g_lastTb) { g_modified = 0; g_lastTb = g_hTb; }
        if ((g_rows >= 2 || g_modified) && g_hTb && IsWindow(g_hTb)) {
            if (!g_realProc) {
                ResolveRealProc();
                Logf("lazy resolve realProc=%X", (unsigned)(ULONG_PTR)g_realProc);
            }
            if (!g_didSecond && pSetSub) {
                /* install a SECOND instance: last-installed is called FIRST,
                 * so we see messages before explorer's own subclass */
                pSetSub(g_hTb, (void *)Proc, 2, 0);
                g_didSecond = 1;
                Logf("second subclass installed");
            }
            if (g_realProc)
                SendMessageW(g_hTb, 0x8001, 0, 0);
        }
        /* repopulate the tray a few seconds after start so icons reach the
         * main toolbar even if init-time layout was in flux */
        if (g_rows >= 2 && repop && !repopDone && g_hTb && GetTickCount() - startTick > 6000) {
            int cnt = (int)SendMessageW(g_hTb, 0x0418, 0, 0);
            Logf("repop check count=%d", cnt);
            if (cnt < 2) {
                Logf("repop: SHChangeNotify trigger");
                SendMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, 0);
                {
                    typedef void (WINAPI *SHCNF)(LONG, UINT, LPCVOID, LPCVOID);
                    HMODULE sh = GetModuleHandleA("shell32.dll");
                    SHCNF f = (SHCNF)GetProcAddress(sh, "SHChangeNotify");
                    if (f) f(0x08000000, 0x0000, NULL, NULL);   /* SHCNE_ASSOCCHANGED */
                }
            }
            repopDone = 1;
        }
        if (g_rows >= 2) EraseGhost();   /* repaint-ghost cleanup */

        /* v12r22: high-frequency band sync.  Runs on EVERY 250 ms loop
         * tick with NO CalcGeom()/horizontal/FixJump gating and NO 4 s
         * throttle.  A toast changes TrayNotifyWnd's width for several
         * seconds (animation), and the 0x46 rewrites only fire when
         * explorer itself moves a band.  Without this, ReBar's right
         * edge lags TN's left edge by ~216 px for ~8 s, which covers the
         * notification area -> "blank bottom-right corner". */
        if (g_rows >= 2) {
            HWND trayB = FindWindowA("Shell_TrayWnd", NULL);
            if (trayB) {
                HWND rebB = FindWindowExA(trayB, NULL, "ReBarWindow32", NULL);
                HWND tnB  = FindWindowExA(trayB, NULL, "TrayNotifyWnd", NULL);
                HWND stB  = FindWindowExA(trayB, NULL, "Start", NULL);
                if (rebB && tnB && stB) {
                    RECT rrebB, rtnB, rstB, rtswB, rcicB;
                    if (GetWindowRect(rebB, &rrebB) &&
                        GetWindowRect(tnB, &rtnB) &&
                        GetWindowRect(stB, &rstB)) {
                        POINT orgB;
                        orgB.x = 0; orgB.y = 0;
                        ClientToScreen(rebB, &orgB);
                        /* 0) v12r23: TrayNotifyWnd FIRST, written in ABSOLUTE
                         *    client coords of Shell_TrayWnd, so the rest of
                         *    this pass anchors to the FINAL tray edge and the
                         *    whole layout converges in a single tick.
                         *    Explorer sizes TN with its single-row model (216
                         *    px too wide) and a toast makes it bounce for
                         *    several frames.  The old relative 0x46 rewrite
                         *    added its delta on every relayout, which walked
                         *    TN down the screen (y 2061 -> 4122 -> ...) and
                         *    left the notification area blank. */
                        {
                            /* v12r25: shared width helper -- the clamp
                             * above, this sync and the 4 s resync must all
                             * agree, otherwise the last writer wins and
                             * clips a piece of chrome off the tray edge. */
                            RECT rtrayB;
                            int wantW = TrayWantWidth(tnB, trayB, NULL);
                            if (wantW > 0 && GetWindowRect(trayB, &rtrayB)) {
                                int trayW = rtrayB.right - rtrayB.left;
                                int trayH = rtrayB.bottom - rtrayB.top;
                                int curW = rtnB.right - rtnB.left;
                                if (wantW < trayW &&
                                    (curW < wantW - 4 ||
                                     curW > wantW + 4 ||
                                     rtnB.top != rtrayB.top ||
                                     rtnB.right != rtrayB.right)) {
                                    Logf("SYNC tn w=%d->%d top=%d->%d",
                                         curW, wantW, (int)rtnB.top,
                                         (int)rtrayB.top);
                                    SetWindowPos(tnB, NULL,
                                                 trayW - wantW, 0,
                                                 wantW, trayH,
                                                 SWP_NOZORDER |
                                                 SWP_NOACTIVATE);
                                    GetWindowRect(tnB, &rtnB);
                                }
                            }
                        }
                        /* 1) ReBar right edge follows TN left edge,
                         *    both grow and shrink. */
                        {
                            int want = rtnB.left - rrebB.left;
                            int cur  = rrebB.right - rrebB.left;
                            if (want > 0 && (cur < want - 4 || cur > want + 4)) {
                                SetWindowPos(rebB, NULL, 0, 0, want,
                                             rrebB.bottom - rrebB.top,
                                             SWP_NOMOVE | SWP_NOZORDER |
                                             SWP_NOACTIVATE);
                            }
                        }
                        /* 2) tsw: left = Start.right, right = TN.left-89 */
                        {
                            HWND tswB = FindWindowExA(rebB, NULL,
                                                      "MSTaskSwWClass", NULL);
                            if (tswB && GetWindowRect(tswB, &rtswB)) {
                                int wantL = rstB.right;
                                int wantR = rtnB.left - 89;
                                int wantW = wantR - wantL;
                                if (wantW > 0 &&
                                    (rtswB.left < wantL - 4 ||
                                     rtswB.left > wantL + 4 ||
                                     rtswB.right < wantR - 4 ||
                                     rtswB.right > wantR + 4)) {
                                    SetWindowPos(tswB, NULL,
                                                 wantL - orgB.x,
                                                 rtswB.top - orgB.y,
                                                 wantW,
                                                 rtswB.bottom - rtswB.top,
                                                 SWP_NOZORDER |
                                                 SWP_NOACTIVATE);
                                }
                            }
                        }
                        /* 3) Cicero band: 56 px flush against TN */
                        {
                            HWND cicB = FindWindowExA(rebB, NULL,
                                                      "CiceroUIWndFrame", NULL);
                            if (cicB && GetWindowRect(cicB, &rcicB)) {
                                int wantL = rtnB.left - 56;
                                if (rcicB.left < wantL - 4 ||
                                    rcicB.left > wantL + 4 ||
                                    rcicB.right - rcicB.left > 60) {
                                    SetWindowPos(cicB, NULL,
                                                 wantL - orgB.x,
                                                 rcicB.top - orgB.y, 56,
                                                 rcicB.bottom - rcicB.top,
                                                 SWP_NOZORDER |
                                                 SWP_NOACTIVATE);
                                    RedrawWindow(cicB, NULL, NULL,
                                                 0x0001 | 0x0004 | 0x0080 |
                                                 0x0100);
                                }
                            }
                        }
                    }
                }
            }
        }

        /* FixJump backstop: if tray geometry drifted out of sync (startup
         * flux), pull it back.  Checks:
         *  1. pager wider than toolbar      (row-wrap lost)
         *  2. clock gap too large           (right-side group displaced)
         *  3. TN width vs content mismatch  (v12r15: the "blank strip after
         *     SD" case -- TN keeps single-row width because nothing sends
         *     SetWindowPos to TN after injection, so tag3 never runs)
         * Direct TN fix: pass cx = current (too-wide) TN width; the tag3
         * WM_WINDOWPOSCHANGING rewrite subtracts delta exactly once.
         * Throttled to once per 4 s. */
        if (g_rows >= 2 && g_fixjump && g_hTb && IsWindow(g_hTb) &&
            g_hPager && IsWindow(g_hPager) && g_hTn && IsWindow(g_hTn)) {
            RECT rp2, rt2, rc2, rn2;
            static DWORD lastFix = 0;
            if (GetWindowRect(g_hPager, &rp2) && GetWindowRect(g_hTb, &rt2) &&
                GetWindowRect(g_hTn, &rn2) &&
                rp2.right - rp2.left > rp2.bottom - rp2.top) {   /* horizontal */
                int pgw = rp2.right - rp2.left;
                int tbw = rt2.right - rt2.left;
                HWND clk2 = FindWindowExA(g_hTn, NULL, "TrayClockWClass", NULL);
                HWND btn2 = FindWindowExA(g_hTn, NULL, "TrayButton", NULL);
                HWND sd2 = FindWindowExA(g_hTn, NULL, "TrayShowDesktopButtonWClass", NULL);
                int gap = (clk2 && GetWindowRect(clk2, &rc2))
                              ? rc2.left - rp2.right : 0;
                int twoRow = 0, single = 0;
                int tnw = rn2.right - rn2.left;
                int cw = 0, bw = 0, sw = 0, expected, tnDrift, drift;
                CalcGeom(&twoRow, &single);
                if (clk2 && GetWindowRect(clk2, &rc2)) cw = rc2.right - rc2.left;
                if (btn2 && GetWindowRect(btn2, &rc2)) bw = rc2.right - rc2.left;
                if (sd2 && GetWindowRect(sd2, &rc2)) sw = rc2.right - rc2.left;
                /* v12r25: same shared width as the 0x46 clamp & monitor
                 * sync.  Fallback below still counts the 8 px SD sliver. */
                expected = TrayWantWidth(g_hTn,
                                         FindWindowA("Shell_TrayWnd", NULL),
                                         NULL);
                if (expected <= 0)
                    expected = 36 + twoRow + cw + bw + sw;
                tnDrift = tnw - expected;
                drift = pgw - tbw;
                if ((drift > 8 || gap > 40 || tnDrift > 8) &&
                    GetTickCount() - lastFix > 4000) {
                    lastFix = GetTickCount();
                    Logf("resync: pg=%d tb=%d gap=%d tn=%d exp=%d",
                         pgw, tbw, gap, tnw, expected);
                    /* v12r23: TN must be sized in the PARENT's CLIENT
                     * coordinates.  The old code passed rn2.top -- a SCREEN
                     * y (2061) -- straight into SetWindowPos on a CHILD
                     * window, so every call pushed TrayNotifyWnd down by
                     * another 2061 px.  During a toast this ran repeatedly
                     * (2061 -> 4122 -> 6183 -> 8244 -> 10305) and walked
                     * the whole notification area off screen: the classic
                     * "blank bottom-right corner after a notification".
                     * Fixed by always writing absolute coords:
                     *   x = trayW - wantW, y = 0, w = wantW, h = trayH
                     * which is idempotent no matter how often it runs. */
                    HWND tray2 = FindWindowA("Shell_TrayWnd", NULL);
                    RECT rr2;
                    if (tnDrift > 8 && expected > 0 && tray2 &&
                        GetWindowRect(tray2, &rr2)) {
                        int trayW = rr2.right - rr2.left;
                        int trayH = rr2.bottom - rr2.top;
                        if (expected < trayW) {
                            Logf("resync: TN x=%d w=%d (was w=%d top=%d)",
                                 trayW - expected, expected, tnw,
                                 (int)rn2.top);
                            SetWindowPos(g_hTn, NULL, trayW - expected, 0,
                                         expected, trayH,
                                         SWP_NOZORDER | SWP_NOACTIVATE);
                        }
                    } else if (tnDrift <= 8) {
                        SendMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, 0);
                    }
                }
                /* v12r20: language-band layout.  Explorer sizes ReBar's
                 * children with its single-row model, so in two-row mode
                 * the "CH" band ends ~216 px left of the real TN -> dead
                 * strip between the indicator and the ^ chevron.  Fix:
                 * rebar right edge on TN left (tag10), Cicero band 56 px
                 * flush against TN (tag11), task band stretched to fill
                 * the rest (tag12).  The monitor triggers the initial
                 * SetWindowPos calls; the 0x46 rewrites keep explorer's
                 * later relayouts in sync.  Throttled 4 s. */
                {
                    HWND reb = FindWindowExA(tray, NULL, "ReBarWindow32",
                                             NULL);
                    static DWORD lastReb = 0;
                    if (reb && GetTickCount() - lastReb > 4000) {
                        HWND cic = FindWindowExA(reb, NULL,
                                                 "CiceroUIWndFrame", NULL);
                        HWND tsw = FindWindowExA(reb, NULL,
                                                 "MSTaskSwWClass", NULL);
                        RECT rreb, rcic, rtsw;
                        int fixed = 0;
                        POINT org;
                        org.x = 0; org.y = 0;
                        ClientToScreen(reb, &org);
                        if (GetWindowRect(reb, &rreb)) {
                            int want = rn2.left - rreb.left;
                            int curw = rreb.right - rreb.left;
                            /* v12r22: BOTH directions.  When a toast
                             * widens TrayNotifyWnd its left edge moves
                             * LEFT, so ReBar must shrink too or it
                             * overlaps the notification area. */
                            if (want > 0 && (curw < want - 4 ||
                                             curw > want + 4)) {
                                Logf("resync: rebar %d -> %d",
                                     curw, want);
                                SetWindowPos(reb, NULL, 0, 0, want,
                                             rreb.bottom - rreb.top,
                                             SWP_NOMOVE | SWP_NOZORDER |
                                             SWP_NOACTIVATE);
                                fixed = 1;
                            }
                        }
                        if (cic && GetWindowRect(cic, &rcic)) {
                            int wantL = rn2.left - 56;
                            if (rcic.left < wantL - 4 ||
                                rcic.left > wantL + 4 ||
                                rcic.right - rcic.left > 60) {
                                Logf("resync: cicero %d..%d -> %d..%d",
                                     (int)rcic.left, (int)rcic.right,
                                     wantL, wantL + 56);
                                SetWindowPos(cic, NULL, wantL - org.x,
                                             rcic.top - org.y, 56,
                                             rcic.bottom - rcic.top,
                                             SWP_NOZORDER |
                                             SWP_NOACTIVATE);
                                /* band glyphs paint at the frame's rect;
                                 * force a repaint so they follow */
                                RedrawWindow(cic, NULL, NULL,
                                             0x0001 | 0x0004 | 0x0080 |
                                             0x0100);
                                fixed = 1;
                            }
                        }
                        if (tsw && GetWindowRect(tsw, &rtsw)) {
                            /* v12r22: fix BOTH edges.  A notification can
                             * make explorer shove the task-switch band to
                             * the far right as a 360 px block; SWP_NOMOVE
                             * + stretch-only left a ~3000 px empty strip
                             * and crushed the notification area.  Anchor
                             * left to Start.right and right to TN.left-89,
                             * in both directions. */
                            HWND stx = FindWindowExA(tray, NULL,
                                                     "Start", NULL);
                            RECT rstx;
                            if (stx && GetWindowRect(stx, &rstx)) {
                                int wantL = rstx.right;
                                int wantR = rn2.left - 89;
                                int wantW = wantR - wantL;
                                if (wantW > 0 &&
                                    (rtsw.left < wantL - 4 ||
                                     rtsw.left > wantL + 4 ||
                                     rtsw.right < wantR - 4 ||
                                     rtsw.right > wantR + 4)) {
                                    Logf("resync: tsw %d..%d -> %d..%d",
                                         (int)rtsw.left, (int)rtsw.right,
                                         wantL, wantR);
                                    SetWindowPos(tsw, NULL,
                                                 wantL - org.x,
                                                 rtsw.top - org.y,
                                                 wantW,
                                                 rtsw.bottom - rtsw.top,
                                                 SWP_NOZORDER |
                                                 SWP_NOACTIVATE);
                                    fixed = 1;
                                }
                            }
                        }
                        if (fixed) lastReb = GetTickCount();
                    }
                }
            }
        }
        Sleep(120);   /* v12r23: was 250 -- keeps the toast animation
                       * (TN width bounces for several frames) inside one
                       * tick so the tray never shows an uncovered strip */
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID lpRes)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hMod);
        g_hMod = hMod;
        GetModuleFileNameA(hMod, g_ini, MAX_PATH);
        {
            char nm[MAX_PATH], *t;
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
        InitializeCriticalSection(&g_cs);
        CreateThread(NULL, 0, Monitor, NULL, 0, NULL);
    } else if (reason == DLL_PROCESS_DETACH) {
        UnhookAll();
    }
    return TRUE;
}
