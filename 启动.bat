@echo off
chcp 65001 >nul
cd /d "%~dp0"
echo 启动 任务栏与图标工作室 ...
python TaskbarStudio.py
if errorlevel 1 (
  echo.
  echo 启动失败：请确认已安装 Python 3（带 tkinter），或用 pythonw TaskbarStudio.py 无控制台启动。
  pause
)
