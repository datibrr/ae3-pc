"""Windows presentation for the launcher, including native top-level frames."""

import ctypes
from ctypes import wintypes
import sys
import tkinter as tk


def prepare_process():
    if sys.platform != "win32":
        return
    # Tk 8.6 scales widgets at startup. Avoid bitmap stretching by Windows.
    ctypes.windll.user32.SetProcessDPIAware()
    try:
        ctypes.windll.shell32.SetCurrentProcessExplicitAppUserModelID("ApeEscape3PC.Launcher")
    except (AttributeError, OSError):
        pass


def shift_held():
    return sys.platform == "win32" and bool(ctypes.windll.user32.GetAsyncKeyState(0x10) & 0x8000)


def apps_dark():
    if sys.platform != "win32":
        return False
    import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER,
                            r"Software\Microsoft\Windows\CurrentVersion\Themes\Personalize") as key:
            return winreg.QueryValueEx(key, "AppsUseLightTheme")[0] == 0
    except OSError:
        return False


def style_windows(root, icon):
    """Style Tk's wrapper HWND for the main window and each mapped dialog."""
    if sys.platform != "win32":
        return
    user = ctypes.windll.user32
    user.GetParent.restype = wintypes.HWND
    user.LoadImageW.restype = wintypes.HANDLE
    user.LoadImageW.argtypes = [wintypes.HINSTANCE, wintypes.LPCWSTR, wintypes.UINT,
                                ctypes.c_int, ctypes.c_int, wintypes.UINT]
    handles = []
    if icon.is_file():
        for metric in (49, 11):  # SM_CXSMICON, SM_CXICON
            pixels = user.GetSystemMetrics(metric)
            handles.append(user.LoadImageW(None, str(icon), 1, pixels, pixels, 0x10))

    def apply(event):
        widget = event.widget
        if not isinstance(widget, (tk.Tk, tk.Toplevel)):
            return
        hwnd = user.GetParent(wintypes.HWND(widget.winfo_id()))
        if not hwnd:
            return
        frame = wintypes.HWND(hwnd)
        for kind, handle in enumerate(handles):
            if handle:
                user.SendMessageW(frame, 0x80, kind, wintypes.HANDLE(handle))  # WM_SETICON
        try:
            dark = wintypes.BOOL(apps_dark())
            for attribute in (20, 19):  # DWMWA_USE_IMMERSIVE_DARK_MODE, older Windows 10
                if ctypes.windll.dwmapi.DwmSetWindowAttribute(
                        frame, attribute, ctypes.byref(dark), ctypes.sizeof(dark)) == 0:
                    break
        except (AttributeError, OSError):
            pass

    def release(event):
        if event.widget is root:
            for handle in handles:
                if handle:
                    user.DestroyIcon(wintypes.HANDLE(handle))

    root.bind_all("<Map>", apply, add="+")
    root.bind_all("<FocusIn>", apply, add="+")
    root.bind("<Destroy>", release, add="+")


def footer_icons(window, path, scale):
    """Select the pre-rendered vector row for the current text scale."""
    sizes = (16, 20, 24, 28, 32, 36, 40, 48)
    size = min(sizes, key=lambda n: abs(n - 16 * scale))
    y = sum(n for n in sizes if n < size)
    try:
        sheet = tk.PhotoImage(master=window, file=str(path))
        icons = {}
        for column, key in enumerate(("github", "bug", "settings", "guide")):
            icon = tk.PhotoImage(master=window, width=size, height=size)
            x = column * size
            window.tk.call(icon, "copy", sheet, "-from", x, y, x + size, y + size)
            icons[key] = icon
        return icons
    except tk.TclError:
        return {}
