# -*- coding: utf-8 -*-
"""
TaskbarStudio.py —— 任务栏调节 + 图标替换 合并主程序

一个窗口、两个标签页：
  * 任务栏调节：图标尺寸、托盘双排、开始按钮图案、注入 / 还原 / 自启动
  * 图标替换：扫描快捷方式、拖入图标、应用 / 还原、任务栏小图标自动修复

两个功能模块仍在同目录独立保留，方便维护和回退：
  TaskbarSizeStudio.py  原任务栏调节程序（也可独立运行）
  IconPackPOC.py        原图标替换程序（也可独立运行）
  iconpack.py           图标替换的底层扫描 / 写入模块

命令行参数与原 TaskbarSizeStudio 保持一致：
  --background          登录后静默注入（供开机自启动使用）
  --install-startup     注册开机自启动
  --uninstall-startup   移除开机自启动
  --check               打印注入 / DLL 状态
"""
import os
import sys

# 先导入功能模块：它们会在导入 tkinter 前完成高 DPI 感知设置。
import TaskbarSizeStudio as tss
import IconPackPOC as ipp

import tkinter as tk
from tkinter import ttk


def build_gui():
    root = tk.Tk()
    root.title("任务栏与图标工作室")

    scale = root.winfo_fpixels("1i") / 96.0

    def px(v):
        return max(1, int(round(v * scale)))

    root.geometry(f"{px(1120)}x{px(740)}")
    root.minsize(px(900), px(600))

    # 与图标替换页保持统一外观。
    style = ttk.Style()
    try:
        style.theme_use("clam")
    except Exception:
        pass

    notebook = ttk.Notebook(root)
    notebook.pack(fill="both", expand=True, padx=px(4), pady=px(4))

    tab_taskbar = ttk.Frame(notebook)
    tab_icon = ttk.Frame(notebook)
    notebook.add(tab_taskbar, text="任务栏调节")
    notebook.add(tab_icon, text="图标替换")

    # 先构建图标替换页：App 会在真正的顶层 root 上安装 Win32 拖放与关闭协议。
    icon_app = ipp.App(root, container=tab_icon, embedded=True)
    # 再构建任务栏调节页：嵌入 Frame，不创建第二个 Tk 窗口。
    tss.build_gui(parent=tab_taskbar)

    # 显式保持引用，避免回调 / ctypes 窗口过程被 GC。
    root._icon_app = icon_app
    root._taskbar_module = tss

    root.mainloop()


if __name__ == "__main__":
    if "--install-startup" in sys.argv:
        print("开机自启动已设置：", tss.set_startup(True))
        sys.exit(0)
    if "--uninstall-startup" in sys.argv:
        tss.set_startup(False)
        print("开机自启动已关闭")
        sys.exit(0)
    if "--background" in sys.argv:
        sys.exit(tss.run_background())
    if "--check" in sys.argv:
        pid = tss.find_explorer_pid()
        print("explorer PID:", pid)
        print("v6 已加载:", tss.dll_loaded_in_explorer(tss.DLL)[0])
        print("v12r 已加载:", tss.dll_loaded_in_explorer(tss.DLL_TRAY)[0])
        tb = tss._tray_toolbar()
        if tb:
            print("托盘行数:", tss.user32.SendMessageW(tb, 0x0428, 0, 0))
        print("DLL 存在:", os.path.exists(tss.DLL), os.path.exists(tss.DLL_TRAY))
        sys.exit(0)
    build_gui()
