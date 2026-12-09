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

static MulDivProc pOriginalMulDiv = NULL;
static HMODULE g_hDll = NULL;
static char g_ini[MAX_PATH], g_logp[MAX_PATH];
static int g_iconSize = 0;
static int g_log = 0;
static DWORD g_seen[128];
static int g_seenN = 0;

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

static void LoadConfig(void)
{
    g_iconSize = GetPrivateProfileIntA("Taskbar", "IconSize", 0, g_ini);
    g_log = GetPrivateProfileIntA("Diag", "Log", 0, g_ini);
}

static void LogHit(DWORD rva, int num, int den, int replaced)
{
    int i;
    if (g_log < 2) {
        for (i = 0; i < g_seenN; i++)
            if (g_seen[i] == rva) return;
        if (g_seenN < 128) g_seen[g_seenN++] = rva;
    }
    {
        FILE *f = fopen(g_logp, "a");
        if (f) {
            fprintf(f, "HIT rva=0x%X num=%d den=%d replaced=%d tid=%lu\n",
                    rva, num, den, replaced, (unsigned long)GetCurrentThreadId());
            fclose(f);
        }
    }
}

static int WINAPI MulDivHook(int nNumber, int nNumerator, int nDenominator)
{
    if (nDenominator == 96 && nNumber == 24) {
        void *ret = __builtin_return_address(0);
        DWORD rva = (DWORD)((char *)ret - (char *)GetModuleHandle(NULL));
        int allow = (rva >= RVA_TB_LO && rva < RVA_TB_HI) &&
                    rva != RVA_MENU_A && rva != RVA_MENU_B;
        LoadConfig();
        if (g_log) LogHit(rva, nNumber, nDenominator, allow && g_iconSize > 0);
        if (allow && g_iconSize > 0)
            nNumber = g_iconSize;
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
    LoadConfig();
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_hDll = hModule;
        DisableThreadLibraryCalls(hModule);
        Paths();
        CreateThread(NULL, 0, InstallHookThread, NULL, 0, NULL);
    }
    return TRUE;
}
