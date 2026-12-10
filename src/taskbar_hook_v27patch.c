/* taskbar_hook_v27patch.c - patch explorer.exe tray UP-click hot-item guard.
 * Root cause (reverse engineered): explorer's tray toolbar mouse handler
 * (RVA 0x2678C4) resolves the clicked icon via its own stored idCommand and
 * delivers WM_LBUTTONDOWN on press; on release (0x202/0x205) function
 * 0x265F58 guards the delivery with TB_GETHOTITEM(toolbar) != -1.
 * With the 2-row tray layout the transient relayout between press and
 * release resets comctl's hot item to -1, so every lower-row click is
 * silently dropped.  The hot item value itself is never used downstream -
 * it is a pure guard.  Fix: NOP the `cmp eax,-1 / je exit` at RVA
 * 0x2660E4..0x2660E8 (5 bytes 83 F8 FF 74 62) so the release is delivered.
 * Memory patch only - reverts on explorer restart.
 * ini: [Diag] Patch=1  Log: <dllname>.log next to DLL.
 */
#include <windows.h>
#include <string.h>
#include <stdio.h>

static FILE *g_fp;
static char g_ini[MAX_PATH], g_logp[MAX_PATH];
static CRITICAL_SECTION g_cs;

static void Logf(const char *fmt, ...)
{
    char buf[700];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    buf[sizeof(buf) - 1] = 0;
    va_end(ap);
    EnterCriticalSection(&g_cs);
    if (g_fp) { fprintf(g_fp, "%s\n", buf); fflush(g_fp); }
    LeaveCriticalSection(&g_cs);
}

/* 0x2660E4: cmp eax,-1 ; 0x2660E7: je exit  (5 bytes) */
#define GUARD_RVA 0x2660E4
static const BYTE ORIG[5] = { 0x83, 0xF8, 0xFF, 0x74, 0x62 };
static const BYTE PATCH[5] = { 0x90, 0x90, 0x90, 0x90, 0x90 };

/* v8: 纯校验（tcc 不支持 __try/__except）。
 * 越界时绝不去读那 5 个字节 —— 原实现在 SizeOfImage 检查不通过的分支里
 * 仍然 sprintf("%02X", p[i])，RVA 对不上时会直接读飞把 explorer 打崩。 */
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

/* 补丁目标 = exe 镜像内 + 页已提交可读，否则返回 NULL */
static BYTE *GuardTarget(char *why, int whyLen)
{
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt;
    BYTE *p;
    ULONG_PTR base = (ULONG_PTR)dos, end;
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        if (why) lstrcpyA(why, "bad exe image");
        return NULL;
    }
    nt = (IMAGE_NT_HEADERS *)((BYTE *)dos + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        if (why) lstrcpyA(why, "bad nt headers");
        return NULL;
    }
    end = base + nt->OptionalHeader.SizeOfImage;
    p = (BYTE *)base + GUARD_RVA;
    if ((ULONG_PTR)p < base || (ULONG_PTR)p + 8 > end) {
        if (why) lstrcpyA(why, "rva out of image");
        return NULL;
    }
    if (!MemReadable(p, 5)) {
        if (why) lstrcpyA(why, "target not readable");
        return NULL;
    }
    if (why) why[0] = 0;
    return p;
}

static DWORD WINAPI Monitor(LPVOID lp)
{
    int applied = 0, state = -1;
    g_fp = fopen(g_logp, "a");
    for (;;) {
        int want = GetPrivateProfileIntA("Diag", "Patch", 0, g_ini);
        if (want && !applied) {
            char why[64];
            BYTE *p = GuardTarget(why, sizeof(why));
            DWORD old, back;
            if (!p) {
                Logf("PATCH SKIP: %s (exp+%X)", why, GUARD_RVA);
                applied = 1; state = 0;
            } else if (memcmp(p, ORIG, 5) == 0) {
                if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) {
                    Logf("PATCH SKIP: VirtualProtect err=%d", (int)GetLastError());
                    applied = 1; state = 0;
                } else {
                    memcpy(p, PATCH, 5);
                    if (!VirtualProtect(p, 5, old, &back))
                        Logf("PATCH WARN restore prot err=%d", (int)GetLastError());
                    FlushInstructionCache(GetCurrentProcess(), p, 5);
                    applied = 1; state = 1;
                    Logf("PATCH applied exp+%X: 83F8FF 7462 -> NOPs", GUARD_RVA);
                }
            } else {
                char b[16];
                int i;
                for (i = 0; i < 5; i++) sprintf(b + i * 2, "%02X", p[i]);
                b[10] = 0;
                Logf("PATCH FAILED bytes=%s (expect 83F8FF7462)", b);
                applied = 1; state = 0;
            }
        } else if (!want && applied && state == 1) {
            char why[64];
            BYTE *p = GuardTarget(why, sizeof(why));
            DWORD old, back;
            if (!p) {
                Logf("REVERT SKIP: %s", why);
                applied = 0; state = 0;
            } else if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) {
                Logf("REVERT SKIP: VirtualProtect err=%d", (int)GetLastError());
            } else {
                memcpy(p, ORIG, 5);
                if (!VirtualProtect(p, 5, old, &back))
                    Logf("REVERT WARN restore prot err=%d", (int)GetLastError());
                FlushInstructionCache(GetCurrentProcess(), p, 5);
                applied = 0; state = 0;
                Logf("PATCH reverted");
            }
        }
        Sleep(250);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID lpRes)
{
    if (reason == DLL_PROCESS_ATTACH) {
        char nm[MAX_PATH], *t;
        DisableThreadLibraryCalls(hMod);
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
        InitializeCriticalSection(&g_cs);
        {
            HANDLE thread = CreateThread(NULL, 0, Monitor, NULL, 0, NULL);
            if (thread) CloseHandle(thread);
        }
    }
    return TRUE;
}
