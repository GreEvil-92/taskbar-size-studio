@echo off
chcp 65001 >nul
cd /d "%~dp0"
echo 启动 任务栏尺寸调节工作室 ...
python TaskbarSizeStudio.py
if errorlevel 1 (
  echo.
  echo 启动失败：请确认已安装 Python 3（带 tkinter），或用 pythonw TaskbarSizeStudio.py 无控制台启动。
  pause
)
