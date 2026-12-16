# Taskbar Studio / 任务栏与图标工作室

Windows 10（19045）任务栏与快捷方式图标工作室：**连续调节任务栏图标大小（36–64 px）**、**托盘通知区域横向双排**、**开始按钮自定义图案**、**本机快捷方式图标替换 / 图标包**，并可一键还原系统默认样式。

一个窗口、两个标签页；界面用 Python + Tkinter 编写，任务栏改动由注入到 `explorer.exe` 的 5 个 C 写的 DLL 完成（全部可逆）。

## 功能

| 功能 | 实现 | 开关 |
|---|---|---|
| 连续调节图标尺寸 36–64 px | IAT hook `MulDiv`，只改任务栏按钮度量区间 | `[Taskbar] IconSize` |
| 托盘通知区横向双排 | 子类化托盘 toolbar / SysPager，改写 `TB_SETROWS` 与容器宽度 | `[Taskbar] TrayRows=2` |
| 开始按钮三态图案 | 子类化 Start 窗口，`WM_PAINT` 里 AlphaBlend 用户 BMP | `[StartBtn] Enabled` |
| 点击守卫 / 宽度冻结 | NOP 补丁 + 宽度夹紧 + 幽灵 DOWN 吞噬 | `[Diag] Patch/FixClick/FixJump/Freeze` |
| 本机快捷方式图标替换 / 图标包 | 扫描 lnk、拖入图标、多尺寸 ICO、自动备份、任务栏小图标自动修复 | 「图标替换」标签页 |

## 运行

### Windows 封装版（无需安装 Python）

从 [Releases](https://github.com/GreEvil-92/taskbar-size-studio/releases) 下载最新的 Windows x64 ZIP，解压后双击 `TaskbarStudio.exe`。请将 EXE、5 个 DLL 和 3 个 BMP 保持在同一目录。

### 源码运行

```
双击 启动.bat        # 或  python TaskbarStudio.py
```

- 依赖：Python 3.x（自带 tkinter）+ pywin32 + Pillow。Pillow 用于图标预览、多尺寸 ICO 生成和开始按钮三态图导入。
- DLL 必须与 `TaskbarStudio.py` / `TaskbarSizeStudio.py` **同目录**（程序按自身路径查找）。
- 需要以能写 `explorer.exe` 内存的权限运行；部分安全软件会拦截远程线程注入。
- 仓库里的 `taskbar_size.ini` 中 `[StartBtn] Bmp0~2` 是作者机器的绝对路径，克隆到别的机器后请在界面里重新导入三态图，或把三条路径改成自己的实际路径。

## 开机自启动与后台注入

界面底部新增「开机自动启动（登录后后台静默注入）」。勾选后写入当前用户的
`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`，登录时用 `pythonw.exe`
运行 `--background`：等待 explorer 就绪、检查并补齐 5 个 DLL，然后自动退出，不显示窗口。

也可用命令行管理：

```
python TaskbarStudio.py --install-startup
python TaskbarStudio.py --uninstall-startup
python TaskbarStudio.py --background
```

后台运行日志位于同目录 `taskbar_studio_background.log`。点击「卸载 Hook」会同时关闭开机自启动，
避免下次登录又重新注入。

## 配置 `taskbar_size.ini`

```ini
[Taskbar]
IconSize=59          ; 0=系统默认；36..64 连续生效
TrayRows=2           ; 0=单排；2=双排
TrayBtnH=0           ; 0=自动（=任务栏高度/行数）

[Diag]
Log=0                ; 0 关；1 每个调用点记一次；2 全量（写 tb_size_log.txt）
Repop=1
Patch=1
Freeze=1
FixClick=1
FixJump=1

[StartBtn]
Size=56
Enabled=1
Fit=1
Bmp0=... # 普通
Bmp1=... # 悬停
Bmp2=... # 按下
```

改 ini 后 DLL 会自行轮询生效；图标尺寸变化需要一次任务栏重排（程序里点「应用」即会触发 `SHChangeNotify`）。

## 右键菜单比例为什么不会乱

老版本把 `explorer.exe` 里所有 `MulDiv(24, dpi, 96)` 都替换成 `IconSize`。实测该模式在 explorer 里共有 5 个调用点：

| RVA | 用途 | 处理 |
|---|---|---|
| `0x5264D` `0x5269F` `0x527A1` | 任务栏按钮 / 图标度量 | 替换 |
| `0x30C18A` `0x30DA17` | 右键菜单度量 | 透传（绝不替换） |

一旦菜单度量被替换，行高会跟着放大到 ~100 px 并被 explorer 缓存，只有重启 explorer 才恢复。现在 `src/taskbar_hook_v8size.c` 只在 `0x52600–0x52800` 区间替换，菜单保持系统默认尺寸。

> RVA 绑定当前 explorer 版本（Win10 19045）。若系统大版本升级，表现为「图标不再放大」而不是菜单被撑坏；此时需按下面的方法重新采集 RVA。

## 自己编译 DLL

TinyCC（`-shared` 即可产出 64 位 DLL）：

```
tcc\tcc\tcc.exe -shared -o taskbar_hook_v6.dll      src\taskbar_hook_v8size.c
tcc\tcc\tcc.exe -shared -o taskbar_hook_v12r21.dll  src\taskbar_hook_v12r15.c
tcc\tcc\tcc.exe -shared -o taskbar_hook_v27patch2.dll src\taskbar_hook_v27patch.c
tcc\tcc\tcc.exe -shared -o taskbar_hook_v33fix2.dll src\taskbar_hook_v33fix.c
tcc\tcc\tcc.exe -shared -o taskbar_hook_start_v7.dll src\taskbar_hook_start_v7.c -lwinmm
:: start_v7 用到 timeBeginPeriod，需要 winmm 导入库（lib\winmm.def，随 tcc 分发）
```

重新采集 RVA 的思路：给 hook 加 `__builtin_return_address(0)`，记录每次命中 `MulDiv(24,dpi,96)` 的 `RVA = 返回地址 - explorer 基址`，再分「布局阶段 / 打开菜单阶段」各采一轮，落在菜单阶段的那几个就是必须排除的。

## 完整还原系统默认

1. 界面里关掉「托盘双排」、`StartBtn Enabled=0`；或直接把 ini 写成 `IconSize=0 / TrayRows=0 / [StartBtn] Enabled=0`
2. 重启 explorer（任务管理器 → 重启 Windows 资源管理器），所有 hook 卸载

脚本 `emergency_restore` 类逻辑见程序内的卸载流程：先写关闭态 ini，再按 `Shell_TrayWnd` 所属 PID 结束任务栏资源管理器，让系统自动重启；不会按进程名结束其他资源管理器窗口。

## 许可证与构建

本项目以 [MIT License](LICENSE) 开源，允许自由使用、修改和分发，只需保留版权与许可声明。

依赖安装与 PyInstaller 封装步骤见 [BUILD.md](BUILD.md)。

## 已知限制

- 仅针对 Win10 19045 的 explorer 布局；Win11 任务栏架构不同，不适用。
- 双排效果依赖任务栏高度 ≥ 2 行按钮高度，配合大图标（`IconSize` ≥ 40）时观感最好。
- 注入有杀软误报风险，源码全部附带，可自行编译。

## 目录

```
TaskbarStudio.py             合并主程序（一个窗口 / 两个标签页）
TaskbarSizeStudio.py         任务栏调节模块（也可独立运行）
IconPackPOC.py               图标替换界面（也可独立运行）
iconpack.py                  图标替换底层模块
taskbar_hook_v6.dll         图标尺寸 hook（窄口径）
taskbar_hook_v12r21.dll     托盘双排
taskbar_hook_v27patch2.dll  点击守卫
taskbar_hook_v33fix2.dll    宽度冻结 + 幽灵 DOWN
taskbar_hook_start_v7.dll   开始按钮图案
taskbar_size.ini            配置
start_btn_0/1/2.bmp         开始按钮三态图
src/                        上述 DLL 的 C 源码
```

## 变更记录

### 2026-12-10（Code review 后修复 P0）
- 去掉 `import psutil` 探针：此前没装 psutil 的机器 `dll_loaded_in_explorer` 返回 `None`，
  `ensure_combo()` 把它当“已注入”跳过，导致“打开即生效”完全静默失效。
- `taskbar_hook_v12r15.c`：`g_sub[8]` → `g_sub[16]`。实际注册 9 个 tag，第 9 个 `tag12`
  （MSTaskSwWClass）会被静默丢弃，`FIXJUMP/BAND` 分支失效 → 任务按钮区被推成方块；
  现在按 `sizeof` 判界，溢出时写 `SUB SLOT OVERFLOW` 日志。
- ini 改为原子写（临时文件 + `os.replace`），消除 120/250ms 轮询读到半截内容导致的
  图标/双排/按钮闪烁。
- ctypes 补齐 `VirtualAllocEx / CreateRemoteThread / WriteProcessMemory` 等
  `argtypes/restype`，避免 x64 下 64 位指针被截断。
- 注入改为用 `GetExitCodeThread`（LoadLibrary 返回值）判定成功，并复查模块列表，
  失败时在状态栏显示原因，不再一律报“注入成功”。
- `ensure_ini_fix_keys()` 改为段落感知写入 `[Diag]`：此前追加到文件尾实际落进
  `[StartBtn]`，`Patch` 读不到默认值 0，点击守卫补丁静默不生效。
- ini 读写编码由 `ascii(ignore)` 改为 `mbcs`，中文目录下的 BMP 路径不再被丢弃。

### 2026-12-10（修复 #4：补丁写入的边界校验）
tcc 不支持 `__try/__except`，所以不用 SEH，改成**纯校验**：写内存之前先过三道关，
任一条不过就放弃补丁并写日志 —— 表现为「钩子没装上」，而不是把 explorer 打崩。

- 新增 `IMGrange / ImgRangeOf() / InImg() / MemReadable() / MemExecutable()`：
  - `InImg`：区间必须完整落在目标模块 `SizeOfImage` 内，且用减法比较长度，避免指针溢出；
  - `MemReadable`：逐页 `VirtualQuery`，要求 `MEM_COMMIT`、非 `PAGE_GUARD`、权限可读；
  - `MemExecutable`：确认槽位里装的指针指向可执行页（真的是函数地址，不是垃圾）。
- `taskbar_hook_start_v7.c`
  - `PatchForwarderEntry` 新增 `mod` 参数：`entry` 必须在镜像内、前两字节必须是 `FF 25`、
    `p+6+disp32` 算出的槽位先校验范围与可读性、槽位里的原目标还要可执行，然后才改；
    槽位落在镜像外时退化为页校验并写 `WARN forwarder slot ... outside image`。
  - `HookIatEntry`：PE 头校验、导入描述符/名称/thunk/IAT 槽位逐项判界，
    畸形导入表不再越界遍历（原来 `oft->u1.Ordinal` 直接当循环条件解引用）。
  - 转发器补丁结果记录到 `g_fwd` 位标记，`[StartBtn] Probe=1` 时会写进
    `iat status: slots=.. swp=.. dwp=.. move=.. fwd=3`（安装发生在毫秒级，日志开关
    那时还没读到，所以结果必须留到 Probe 里看）。
- `taskbar_hook_v33fix.c`
  - `PatchSlot`：`g_expBase + rva` 先校验在 exe 镜像内、页可读、原目标可执行，
    `VirtualProtect` 返回值必须判断，恢复失败也记 `WARN`。
  - `FindIat`：模块合法性、导入描述符/名称/thunk 全部判界。
  - comctl32 IAT 补丁同上一套校验。
- `taskbar_hook_v27patch.c`
  - 原来 `SizeOfImage` 判界失败的分支里仍然 `sprintf("%02X", p[i])` 读那 5 个字节，
    RVA 对不上时会读飞；现在统一走 `GuardTarget()`，越界直接 `PATCH SKIP`。
  - `VirtualProtect` 成功/失败、恢复失败都有日志。
- 验证：`guard_test` 单测 16 项（野指针 `0x1`、`0x7FFFFFFF0000`、`end-4` 越界、
  `len=SIZE_MAX` 溢出、NULL 镜像）全部按预期拒绝且不崩；线上两个转发器槽
  （`user32!SetWindowPos` / `MoveWindow`）在 explorer 内存里读出来指向本 DLL，
  说明新校验没有误杀正常补丁；栏高 101、托盘双排、右键菜单 453×752 行高 48/57 不变。

### 2026-12-10（修复 #8：MulDiv 热路径不再读 ini）
实测这个钩子确实在热路径上：**开关一次记事本，5 秒内 `MulDiv(24,dpi,96)` 命中 6000–10000 次**，
其中还包含右键菜单那两个调用点（`replaced=0` 透传）。旧实现每次命中都要
`LoadConfig()` → 两次 `GetPrivateProfileIntA`，等于每 5 秒上万次 ini 解析。

- 配置改由后台线程轮询：`ConfigThread` 每 200ms 读一次 ini，写入
  `volatile LONG g_iconSize / g_log`；`MulDivHook` 只读这两个变量，
  **零文件 I/O、零锁**。首次读取仍在注入线程里同步做，注入即生效。
- `g_expBase` 缓存 explorer 基址，不再每次命中都 `GetModuleHandle(NULL)`。
- 未启用且不记日志时直接透传，连 `__builtin_return_address(0)` 都不取。
- `IconSize` 加范围保护（24–96），ini 被写坏成 200/负数时按「关闭」处理，
  不会把任务栏撑爆。
- `[Diag] Log=2` 加 20000 行上限，超出写一行 `LOG TRUNCATED` 后停写
  （这个量级不封顶几秒就能写出几十 MB）。
- 坑：**tcc 的 `InterlockedIncrement` 返回值恒为 1**（变量本身自增正常），
  所以上限判断必须「先自增、再读变量」，不能用返回值。

验证：`IconSize` 59 → 40 → 200 → 59 运行中切换，日志里 `size=` 依次为
`59 / 40 / 0 / 59`（200 被保护成 0），无需重启 explorer；轮询线程 3 秒 CPU 0ms；
栏高 101、托盘双排、开始按钮 84px、右键菜单 453×752 行高 48/57 均不变。

### 2026-12-10（修复 #7：开始按钮大小按真实 DPI 换算）
- 三处写死的 `1.5` 全部改为当前窗口 DPI 换算，标签和状态栏同步显示真实 DPI。
- 滑块不再固定 48~56 逻辑像素，而是把物理目标 72~84px 按 `DPI/96` 反推：
  100% 为 72~84，150% 为 48~56，200% 为 36~42，避免换缩放后区间失真。
- `start_v7` 固定大小模式允许 DPI 反推出的小于 36 的逻辑值；跟随任务栏图标模式
  仍保留原有 36 逻辑像素门槛。
- 验证：Python 语法检查通过；96/120/144/192/240/288 DPI 区间单测通过；
  `taskbar_hook_start_v7.dll` 已用 tcc 重新编译。

### 2026-12-10（修复 #12：删除未使用的 SetWindowPos IAT hook）
- 删除从未调用的 `InstallSPHook` / `HookSP` / `SPLog`，以及仅它们使用的
  模块枚举、调用者解析、IAT 查找和 RVA/全局变量，共 179 行。
- 保留 `CalcGeom`：当前 `WM_WINDOWPOSCHANGING`、`TrayWantWidth` 和监控线程仍在调用。
- 生效路径不变，仍是 `WM_WINDOWPOSCHANGING` 改写 + 监控线程绝对坐标校正。
- `taskbar_hook_v12r21.dll` 已重新编译：x64，39424 → 35840 字节；
  新 DLL 中已不含死代码日志字符串。

### 2026-12-10（修复 #16：线程句柄与计时器精度配对）
- 所有 `CreateThread` 返回的句柄都在线程启动后立即 `CloseHandle`，线程本身继续运行；
  覆盖 `start_v7` 的两个线程，以及 `v8size`、`v12r15`、`v27patch`、`v33fix` 的工作线程。
- `start_v7` 删除被两个线程覆写的 `g_started`，改为局部句柄及时关闭。
- `timeBeginPeriod(1)` 仅在成功时记录状态，`DLL_PROCESS_DETACH` 中调用对应的
  `timeEndPeriod(1)`，避免 DLL 生命周期内持续占用 1ms 系统定时器精度。
- 五个 DLL 均已重新编译并验证为 x64；`start_v7` 的导入表中同时存在
  `timeBeginPeriod` / `timeEndPeriod`。

### 2026-12-12（开机自启动 + 后台静默注入）
- 新增 `--background`：登录后最多等待 explorer 20 秒，补齐缺失 DLL 后退出，无 GUI、无控制台窗口。
- 新增 HKCU Run 自启动管理：`--install-startup` / `--uninstall-startup`，界面提供复选框。
- 使用命名互斥量防止多个后台实例同时注入；运行日志写入 `taskbar_studio_background.log`。
- 「卸载 Hook」会同时关闭开机自启动，避免下次登录重新注入。

### 2026-12-16（合并任务栏调节 + 图标替换）
- 新增 `TaskbarStudio.py`：一个 Tk root + `ttk.Notebook` 两个标签页，原两个程序仍可独立运行。
- `TaskbarSizeStudio.build_gui(parent=...)` 支持嵌入 Frame；`IconPackPOC.App(root, container=..., embedded=True)` 支持嵌入，同时保留顶层 Win32 拖放与关闭钩子。
- 开机自启动与 `--background/--install-startup/--uninstall-startup/--check` 统一走合并主程序；`_startup_command()` 优先指向 `TaskbarStudio.py`。
- `_apply_rows` 增加 ICO 兜底，任何入口写入快捷方式的永远是 ICO，避免 PNG 导致 explorer 显示白色文档图标。
- 启动脚本与发布包同步更新。

### 待办（未修）
