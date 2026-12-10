/*
 * taskbar_hook_v8size.dll - 任务栏图标尺寸 hook（窄口径版）
 *
 * 背景：旧版把 explorer 里所有 MulDiv(24, dpi, 96) 都替换成 IconSize。
 * 实测 explorer 里同一模式共有 5 个调用点：
 *   0x5264D / 0x5269F / 0x527A1  -> 任务栏按钮/图标度量（要改）
 *   0x30C18A / 0x30DA17          -> 右键菜单度量（不能改，改了菜单比例就失调）
 * 所以这里只在任务栏按钮度量区间内替换，其余一律原样透传。
 *
 * ini: [Taskbar] IconSize=0(默认/关闭) / 36..64
 *      [Diag] Log=0/1(每个 RVA 只记一次)/2(全量)
 *
 * v9: MulDivHook 原来每次命中都调 LoadConfig() -> 两次 GetPrivateProfileIntA，
 *     而这个钩子挂在 explorer 的布局热路径上（每次重排/hover 都会进来）。
 *     现在改为：后台线程每 200ms 读一次 ini，热路径只读两个 volatile 变量，
 *     零文件 I/O、零锁；首次读取在注入线程里同步做，注入即生效。
 *     另外缓存 explorer 基址（原来每次命中都 GetModuleHandle(NULL)），
 *     并对 IconSize 做范围保护 —— ini 被写坏成天文数字时不会把任务栏撑爆。
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef int (WINAPI *MulDivProc)(int, int, int);

/* explorer.exe 任务栏按钮度量所在的代码区间（Win10 19045） */
#define RVA_TB_LO 0x52600u
#define RVA_TB_HI 0x52800u
/* 已知的菜单度量调用点：命中时一律透传 */
#define RVA_MENU_A 0x30C18Au
#define RVA_MENU_B 0x30DA17u
/* 配置轮询间隔：够快（肉眼无感），又完全不占热点路径 */
#define CFG_POLL_MS 200
/* IconSize 合理区间，超出视为坏配置、按"关闭"处理 */
#define ICON_SIZE_MIN 24
#define ICON_SIZE_MAX 96

static MulDivProc pOriginalMulDiv = NULL;
static HMODULE g_hDll = NULL;
static BYTE *g_expBase = NULL;
static char g_ini[MAX_PATH], g_logp[MAX_PATH];
static volatile LONG g_iconSize = 0;
static volatile LONG g_log = 0;
static DWORD g_seen[128];
static volatile LONG g_seenN = 0;
/* v9: Log=2 全量日志有上限。实测开一个记事本 5 秒就命中 6000+ 次，
 * 不封顶会几秒钟写出几十 MB。 */
#define LOG_MAX_LINES 20000
static volatile LONG g_logLines = 0;
static volatile LONG g_logFull = 0;

static void Paths(void)
{
    GetModuleFileNameA(g_hDll, g_ini, MAX_PATH);
    {
        char *s = strrchr(g_ini, '\\');
        if (s) *(s + 1) = 0;
    }
    strcpy(g_logp, g_ini);
    strcat(g_logp, "tb_size_log.txt");
    strcat(g_ini, "taskbar_size.ini");
}

/* 只在后台线程 / 注入线程里调用；热路径（MulDivHook）绝不调用它。
 * 值变化时才写回，避免无意义的 volatile 写和日志噪音。 */
static void LoadConfig(void)
{
    int size = GetPrivateProfileIntA("Taskbar", "IconSize", 0, g_ini);
    int lg = GetPrivateProfileIntA("Diag", "Log", 0, g_ini);
    if (size < ICON_SIZE_MIN || size > ICON_SIZE_MAX) size = 0;  /* 0=关闭 */
    if (lg < 0 || lg > 2) lg = 0;
    if (size != (int)g_iconSize) InterlockedExchange(&g_iconSize, size);
    if (lg != (int)g_log) InterlockedExchange(&g_log, lg);
}

static DWORD WINAPI ConfigThread(LPVOID lp)
{
    (void)lp;
    for (;;) {
        LoadConfig();
        Sleep(CFG_POLL_MS);
    }
    return 0;
}

static void LogHit(DWORD rva, int num, int den, int size, int replaced)
{
    int i, n;
    if (g_log < 2) {
        n = (int)g_seenN;
        for (i = 0; i < n && i < 128; i++)
            if (g_seen[i] == rva) return;
        if (n >= 0 && n < 128) {
            g_seen[n] = rva;
            InterlockedIncrement(&g_seenN);
        }
    }
    /* 注意：tcc 的 InterlockedIncrement 返回值恒为 1（变量本身自增是对的），
     * 所以必须自增后读变量来判断上限，不能用返回值。 */
    InterlockedIncrement(&g_logLines);
    if (g_logLines > LOG_MAX_LINES) {
        if (!g_logFull) {
            FILE *ft = fopen(g_logp, "a");
            if (ft) {
                fprintf(ft, "LOG TRUNCATED at %d lines (Log=2 已停写)\n",
                        (int)LOG_MAX_LINES);
                fclose(ft);
            }
            InterlockedExchange(&g_logFull, 1);
        }
        return;
    }
    {
        FILE *f = fopen(g_logp, "a");
        if (f) {
            fprintf(f, "HIT rva=0x%X num=%d den=%d size=%d replaced=%d tid=%lu\n",
                    rva, num, den, size, replaced,
                    (unsigned long)GetCurrentThreadId());
            fclose(f);
        }
    }
}

static int WINAPI MulDivHook(int nNumber, int nNumerator, int nDenominator)
{
    if (nNumber == 24 && nDenominator == 96) {
        int size = (int)g_iconSize;
        int lg = (int)g_log;
        /* v9: 未启用且不记日志时直接透传，连返回值地址都不取 */
        if (size > 0 || lg) {
            void *ret = __builtin_return_address(0);
            DWORD rva = (DWORD)((char *)ret - (char *)g_expBase);
            int allow = (rva >= RVA_TB_LO && rva < RVA_TB_HI) &&
                        rva != RVA_MENU_A && rva != RVA_MENU_B;
            if (lg) LogHit(rva, nNumber, nDenominator, size, allow && size > 0);
            if (allow && size > 0) nNumber = size;
        }
    }
    if (pOriginalMulDiv)
        return pOriginalMulDiv(nNumber, nNumerator, nDenominator);
    return MulDiv(nNumber, nNumerator, nDenominator);
}

static void **FindIatEntry(HMODULE hMod, LPCSTR dll, LPCSTR func)
{
    PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)hMod;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return NULL;
    {
        PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)((BYTE *)hMod + dos->e_lfanew);
        DWORD impRva;
        PIMAGE_IMPORT_DESCRIPTOR imp;
        if (nt->Signature != IMAGE_NT_SIGNATURE) return NULL;
        impRva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
        if (!impRva) return NULL;
        imp = (PIMAGE_IMPORT_DESCRIPTOR)((BYTE *)hMod + impRva);
        for (; imp->Name; imp++) {
            LPCSTR name = (LPCSTR)((BYTE *)hMod + imp->Name);
            PIMAGE_THUNK_DATA orig, iat;
            if (_stricmp(name, dll)) continue;
            orig = (PIMAGE_THUNK_DATA)((BYTE *)hMod + imp->OriginalFirstThunk);
            iat = (PIMAGE_THUNK_DATA)((BYTE *)hMod + imp->FirstThunk);
            for (; orig->u1.Ordinal; orig++, iat++) {
                PIMAGE_IMPORT_BY_NAME ib;
                if (IMAGE_SNAP_BY_ORDINAL(orig->u1.Ordinal)) continue;
                ib = (PIMAGE_IMPORT_BY_NAME)((BYTE *)hMod + orig->u1.AddressOfData);
                if (!_stricmp((char *)ib->Name, func))
                    return (void **)&iat->u1.Function;
            }
        }
    }
    return NULL;
}

static DWORD WINAPI InstallHookThread(LPVOID lp)
{
    HMODULE hExp = GetModuleHandle(NULL);
    const char *dlls[] = {
        "api-ms-win-core-largeinteger-l1-1-0.dll",
        "api-ms-win-core-kernel32-legacy-l1-1-1.dll",
        "api-ms-win-core-kernel32-legacy-l1-1-0.dll",
        "kernel32.dll"
    };
    void **pp = NULL;
    int i;
    g_expBase = (BYTE *)hExp;          /* v9: 热路径不再每次 GetModuleHandle */
    for (i = 0; i < 4; i++) {
        pp = FindIatEntry(hExp, dlls[i], "MulDiv");
        if (pp) break;
    }
    if (pp) {
        DWORD old;
        if (VirtualProtect(pp, sizeof(void *), PAGE_READWRITE, &old)) {
            pOriginalMulDiv = (MulDivProc)*pp;
            *pp = (void *)MulDivHook;
            FlushInstructionCache(GetCurrentProcess(), pp, sizeof(void *));
            VirtualProtect(pp, sizeof(void *), old, &old);
        }
    }
    LoadConfig();                       /* 注入即按当前 ini 生效，不用等轮询 */
    {
        HANDLE thread = CreateThread(NULL, 0, ConfigThread, NULL, 0, NULL);
        if (thread) CloseHandle(thread);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_hDll = hModule;
        DisableThreadLibraryCalls(hModule);
        Paths();
        {
            HANDLE thread = CreateThread(NULL, 0, InstallHookThread, NULL, 0, NULL);
            if (thread) CloseHandle(thread);
        }
    }
    return TRUE;
}
