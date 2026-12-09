@echo off
chcp 65001 >nul
cd /d "%~dp0"
set "PY=C:\Python315\python.exe"
if not exist "%PY%" set "PY=%LOCALAPPDATA%\Programs\Python\Python314\python.exe"
if not exist "%PY%" set "PY=python"
"%PY%" TaskbarSizeStudio.py
if errorlevel 1 (
    echo.
    echo 启动失败，请确认 Python 3.15/3.14 已安装（需带 tkinter）。
    pause
)
