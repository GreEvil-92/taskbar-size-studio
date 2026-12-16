@echo off
chcp 65001 >nul
cd /d "%~dp0"
set "PY=C:\Python315\python.exe"
if not exist "%PY%" set "PY=%LOCALAPPDATA%\Programs\Python\Python314\python.exe"
if not exist "%PY%" set "PY=python"
"%PY%" "%~dp0TaskbarStudio.py"
if errorlevel 1 (
    echo.
    echo Start failed. Please install Python 3 with tkinter.
    pause
)
