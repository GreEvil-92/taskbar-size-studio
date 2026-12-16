# 构建 Windows 封装版

## 环境

- Windows 10/11 x64
- Python 3.13 或 3.15（含 tkinter）
- 依赖：`python -m pip install -r requirements.txt`

## 构建 EXE

在本目录执行：

```powershell
python -m PyInstaller --noconfirm --clean --onefile --windowed --name TaskbarStudio --hidden-import win32timezone TaskbarStudio.py
```

生成的 `dist/TaskbarStudio.exe` 需要与以下文件放在同一目录：

- `taskbar_hook_v6.dll`
- `taskbar_hook_v12r21.dll`
- `taskbar_hook_v27patch2.dll`
- `taskbar_hook_v33fix2.dll`
- `taskbar_hook_start_v7.dll`
- `start_btn_0.bmp`、`start_btn_1.bmp`、`start_btn_2.bmp`

INI、状态、日志、图标缓存和备份会保存在 EXE 所在目录，不写入 PyInstaller 临时解压目录。

## 命令行

```powershell
TaskbarStudio.exe --check
TaskbarStudio.exe --install-startup
TaskbarStudio.exe --uninstall-startup
TaskbarStudio.exe --background
```

## 发布包

将 EXE、5 个 DLL、3 个 BMP、`README.txt` 和 `LICENSE` 一起打包为 ZIP。最终用户无需安装 Python。
