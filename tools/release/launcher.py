from __future__ import annotations

import argparse
import ctypes
import http.client
import json
import os
from pathlib import Path
import queue
import re
import shutil
import struct
import subprocess
import sys
import threading
import time
import tkinter as tk
from collections import deque
from tkinter import filedialog, messagebox, ttk


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
GROUPED_TEST_MARKER = ROOT / "AE3-GROUPED-TEST.txt"
LOCAL = ROOT / "local"
GAME = LOCAL / "game"
# setup_preview.py schreibt dieses Manifest (recomp_release_preflight.MANIFEST), sobald das Spiel eingerichtet ist.
MARKER = GAME / "ae3-release-inputs.json"
TEMPLATE = LOCAL / "release-build" / "windows-runtime"
# Außerhalb von local/: audit_package verbietet einen Ordner "local" im Paket.
PREBUILT = ROOT / "prebuilt"
SETTINGS = LOCAL / "launcher.json"
BUILD_LOG = LOCAL / "launcher-build.log"
DEFAULT_RESOLUTION_SCALE = 1
DISPLAY_RATES = (50, 60, 75, 90, 100, 120, 144, 150, 165, 180, 200, 240, 250)
GUEST_BUSY_EXIT = 75  # setup_preview.py received a busy start from the native preflight.
PYTHON = Path(sys.executable)
if PYTHON.name.lower() == "pythonw.exe":
    PYTHON = PYTHON.with_name("python.exe")

sys.path.insert(0, str(TOOLS))
sys.dont_write_bytecode = True

import launcher_input
import launcher_updates
import launcher_windows
from file_access import retry_locked, write_atomic
from launcher_updates import PROJECT
from launcher_text import GERMAN_GUIDE, Text
from package_identity import (
    compatible_installation, has_backup_card, outdated_installation, read_build_id, read_package_identity, require_build_id,
)
from toolchain import MAX_ROOT_LENGTH, windows_path_length

STEP = re.compile(r"^\s*SCHRITT\s+(\d{1,9})\s*/\s*(\d{1,9})(?:\s+(.*))?$")
EE_PHASE = re.compile(r"EE-Phase: (configure|inputs|previous|copy|verify_copy|build|reused|seal)")
FILES = re.compile(r"EE-Kompilierung:.*\((\d+)/(\d+)\)")
PERCENT = re.compile(r"(?<![\w.,+\-])([0-9]{1,3}(?:[.,][0-9]+)?)\s*%")


def avx2_available() -> bool | None:
    # PF_AVX2_INSTRUCTIONS_AVAILABLE is defined from Windows 10 build 19041.
    try:
        if sys.getwindowsversion().build < 19041 or hasattr(ctypes.windll.ntdll, "wine_get_version"):
            return None
        return bool(ctypes.windll.kernel32.IsProcessorFeaturePresent(40))
    except (AttributeError, OSError):
        return None


def recompiler_diagnostic(reader, offset: int) -> bytes:
    # Only inspect this attempt and the known local log, never a path from stderr.
    path = LOCAL / "release-build/ee-sources/recompiler.log"
    try:
        reader.seek(max(offset, reader.seek(0, os.SEEK_END) - 8192))
        lines = reader.read().decode("utf-8", errors="replace").splitlines()
        if not any(re.fullmatch(r"recompiler exited with status -?\d+\. See " + re.escape(str(path)), line)
                   for line in lines):
            return b""
        if path.resolve() != path or not path.is_file():
            return b""
        with path.open("rb") as log:
            log.seek(max(0, log.seek(0, os.SEEK_END) - 4096))
            detail = log.read(4096).decode("utf-8", errors="replace").strip()
    except OSError:
        return b""
    # The first failed CLI check can precede the last 4 KiB of output.
    report = path.parent / "recompiler/cli_tests/report.json"
    try:
        if report.resolve() == report and report.stat().st_size <= 4 * 1024 * 1024:
            summary = json.loads(report.read_bytes())
            if summary["scope"] == "synthetic body-range CLI tests":
                for case in summary["cases"]:
                    code = case["exit_code"]
                    if case["passed"] is False and type(code) is int:
                        detail += f"\nFirst failed recompiler CLI check: exit {code} (0x{code & 0xffffffff:08X})"
                        break
    except (OSError, ValueError, TypeError, KeyError, RecursionError):
        pass
    return ("\n--- recompiler.log ---\n" + detail + "\n").encode("utf-8") if detail else b""


def package_problem():
    try:
        identity = read_package_identity(ROOT)
        return bool(identity and MARKER.is_file() and
                    not compatible_installation(json.loads(MARKER.read_bytes()), identity))
    except (OSError, ValueError):
        return True


def pending_update():
    try:
        identity = read_package_identity(ROOT)
        if identity is None:
            return False
        if MARKER.is_file() and compatible_installation(json.loads(MARKER.read_bytes()), identity):
            return False
    except (OSError, ValueError):
        return False
    return outdated_installation(MARKER.parent, MARKER.name, identity.build_id) is not None


def parse_progress(line: str) -> tuple[int | None, int | None, float | None]:
    """Liefert Schrittnummer, Schrittzahl und einen Prozentwert von 0 bis 100."""
    step = STEP.match(line.strip())
    k = n = None
    if step:
        current, total = int(step[1]), int(step[2])
        if 1 <= current <= total:
            k, n = current, total
    match = PERCENT.search(line)
    percent = float(match[1].replace(",", ".")) if match else None
    return k, n, percent if percent is not None and percent <= 100 else None


def format_minutes(seconds: float) -> str:
    minutes = max(0, round(seconds / 60))
    if minutes < 1:
        return "unter 1 min"
    if minutes < 60:
        return f"{minutes} min"
    return f"{minutes // 60} h {minutes % 60:02d} min"


def format_clock(seconds: float) -> str:
    """Laufende Uhr für die Fortschrittsanzeige: 0:07, 12:34, 1:02:03."""
    seconds = max(0, int(seconds))
    hours, rest = divmod(seconds, 3600)
    minutes, seconds = divmod(rest, 60)
    return f"{hours}:{minutes:02d}:{seconds:02d}" if hours else f"{minutes}:{seconds:02d}"


def step_detail(step_elapsed: float, build_elapsed: float, english=False) -> str:
    """Detailzeile für Schritte ohne eigene Fortschrittszahlen: zeigt, dass der Bau weiterläuft."""
    if english:
        return (f"Step time {format_clock(step_elapsed)} · Total {format_clock(build_elapsed)}\n"
                "Some steps can take several minutes without new messages.")
    return (f"Dieser Schritt läuft seit {format_clock(step_elapsed)} · Bau insgesamt {format_clock(build_elapsed)}\n"
            "Einzelne Schritte arbeiten einige Minuten ohne neue Meldung; das ist normal.")


def compile_unit(line: str) -> str:
    """"Gruppe", wenn der Bau Gruppen zählt (Zeile 'EE-Kompilierung: 12.3 % Gruppen (k/n)'), sonst "Datei"."""
    return "Gruppe" if re.search(r"%\s+Gruppen\s+\(\d+/\d+\)", line) else "Datei"


def compile_detail(done: int, total: int, elapsed: float, rate: float | None, unit: str = "Datei", english=False) -> str:
    """Detailzeile während des EE-Kompilierens."""
    percent = 100 * done / total if total else 0
    if done < total:
        percent = min(percent, 99.9)
    if english:
        unit = "Group" if unit == "Gruppe" else "File"
        eta = format_clock(max(0, (total - done) / rate)) + " remaining" if rate else "Estimating time …"
        return f"{unit} {done:,} of {total:,} · {percent:.1f}% · {format_clock(elapsed)} elapsed · {eta}"
    parts = [f"{unit} {done:,} von {total:,}".replace(",", "."),
             f"{percent:.1f} %".replace(".", ",") if total else "0 %",
             f"vergangen {format_minutes(elapsed)}"]
    if rate:
        parts.append(f"noch ca. {format_minutes((total - done) / rate)}")
    else:
        parts.append("Restzeit wird berechnet …")
    return " · ".join(parts)


def build_speed_levels(auto_jobs: int, cpus: int) -> list[tuple[str, str, int]]:
    """Unterschiedliche Stufen für parallele Compilerläufe: (Name, Erklärung, Läufe).

    Alle Stufen laufen mit niedriger Priorität; die Stufe bestimmt, wie viele Kerne und wie viel
    Arbeitsspeicher der Bau gleichzeitig belegt."""
    gentle = max(1, min(auto_jobs, cpus // 4))
    balanced = max(1, min(auto_jobs, cpus // 2))
    fast = max(1, min(auto_jobs, cpus * 3 // 4))
    levels = [
        ("Schonend", "Der PC bleibt gut nutzbar, der Bau dauert am längsten.", gentle),
        ("Ausgewogen", "Bis zu etwa die Hälfte der logischen Kerne.", balanced),
        ("Schnell", "Bis zu etwa drei Viertel der logischen Kerne.", fast),
        ("Maximal", "Nutzt die auf diesem PC mögliche Zahl paralleler Läufe.", auto_jobs),
    ]
    return [level for index, level in enumerate(levels)
            if index == 0 or level[2] != levels[index - 1][2]]


def read_settings() -> tuple[int, str | None, int | None]:
    """None means setup is inaccessible. Only an empty string means no resume offer."""
    from build_from_iso import MAX_JOBS, STATE_FILE, retry_access

    try:
        data = json.loads(retry_access(SETTINGS.read_bytes, attempts=2).decode("utf-8"))
    except PermissionError:
        return DEFAULT_RESOLUTION_SCALE, None, None
    except (OSError, ValueError):
        return DEFAULT_RESOLUTION_SCALE, "", None
    if not isinstance(data, dict):
        return DEFAULT_RESOLUTION_SCALE, "", None
    scale, iso = data.get("resolution_scale"), data.get("resume_iso")
    jobs = data.get("build_jobs")
    scale = scale if type(scale) is int and scale in (1, 2, 3) else DEFAULT_RESOLUTION_SCALE
    jobs = jobs if type(jobs) is int and 1 <= jobs <= MAX_JOBS else None
    if isinstance(iso, str) and iso:
        try:
            expected = retry_access(read_build_id, ROOT, attempts=2)
            if expected is not None:
                raw = retry_access((TEMPLATE.parent / STATE_FILE).read_bytes, attempts=2)
                require_build_id(json.loads(raw), expected)
        except PermissionError:
            return scale, None, jobs
        except (OSError, ValueError):
            iso = ""
    return scale, iso if isinstance(iso, str) and Path(iso).is_absolute() else "", jobs


def write_settings(scale: int, resume_iso: str, build_jobs: int | None) -> None:
    LOCAL.mkdir(parents=True, exist_ok=True)
    data = {"resolution_scale": scale, "resume_iso": resume_iso, "build_jobs": build_jobs}
    write_atomic(SETTINGS, json.dumps(data, ensure_ascii=False) + "\n", attempts=3)


def folder_writable() -> bool:
    """False, wenn das Paket schreibgeschützt liegt (z. B. unter Programme): local/ wird für Bau und Einstellungen gebraucht."""
    try:
        LOCAL.mkdir(parents=True, exist_ok=True)
        probe = LOCAL / ".schreibtest"
        probe.write_bytes(b"")
        probe.unlink()
    except OSError:
        return False
    return True


# Bauschritte erben diese Klasse (Treiber, Ninja, Compiler): Fenster und Eingaben behalten Vorrang.
BELOW_NORMAL_PRIORITY = getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)
BUILD_PROCESS_GATE = """
import os
import runpy
import sys

if sys.stdin.buffer.read(1) != b"1":
    sys.exit(1)
# Only this gated driver has a private CREATE_NO_WINDOW console. Ninja reads
# MSVC /showIncludes as UTF-8, including during configuration and resume.
if os.name == "nt":
    import ctypes
    kernel = ctypes.WinDLL("kernel32")
    pids = (ctypes.c_ulong * 2)()
    if kernel.GetConsoleProcessList(pids, 2) == 1 and pids[0] == kernel.GetCurrentProcessId():
        if not kernel.SetConsoleOutputCP(65001) or kernel.GetConsoleOutputCP() != 65001:
            print("UTF-8 build output unavailable. Non-ASCII paths may require rebuilding.", flush=True)
sys.argv = sys.argv[1:]
sys.path.insert(0, os.path.dirname(os.path.abspath(sys.argv[0])))
runpy.run_path(sys.argv[0], run_name="__main__")
"""


def start_process(script: Path, args: list[str], stdout, background: bool = False, gated: bool = False) -> subprocess.Popen:
    flags = getattr(subprocess, "CREATE_NO_WINDOW", 0) | (BELOW_NORMAL_PRIORITY if background else 0)
    command = [str(PYTHON), "-B", "-u", "-X", "utf8"]
    if gated:
        command.extend(("-c", BUILD_PROCESS_GATE))
    return subprocess.Popen(
        [*command, str(script), *args],
        cwd=ROOT,
        stdin=subprocess.PIPE if gated else subprocess.DEVNULL,
        stdout=stdout,
        stderr=subprocess.STDOUT,
        creationflags=flags,
    )


class BuildJob:
    """Beendet unter Windows nach Möglichkeit auch gestartete Compiler."""

    def __init__(self, process: subprocess.Popen):
        self.handle = None
        if os.name != "nt":
            return
        from ctypes import wintypes as w

        api = self.api = ctypes.WinDLL("kernel32", use_last_error=True)
        signatures = (
            ("CreateJobObjectW", (w.LPVOID, w.LPCWSTR), w.HANDLE),
            ("OpenProcess", (w.DWORD, w.BOOL, w.DWORD), w.HANDLE),
            ("AssignProcessToJobObject", (w.HANDLE, w.HANDLE), w.BOOL),
            ("TerminateJobObject", (w.HANDLE, w.UINT), w.BOOL),
            ("CloseHandle", (w.HANDLE,), w.BOOL),
        )
        for name, args, result in signatures:
            function = getattr(api, name)
            function.argtypes, function.restype = args, result
        job = api.CreateJobObjectW(None, None)
        if job:
            handle = api.OpenProcess(0x0100 | 0x0001, False, process.pid)
            try:
                if handle and api.AssignProcessToJobObject(job, handle):
                    self.handle = job
            finally:
                if handle:
                    api.CloseHandle(handle)
                if not self.handle:
                    api.CloseHandle(job)

    def stop(self, process: subprocess.Popen) -> None:
        if self.handle and self.api.TerminateJobObject(self.handle, 1):
            return
        try:
            process.terminate()
        except OSError:
            if process.poll() is None:
                raise

    def close(self) -> None:
        if self.handle:
            self.api.CloseHandle(self.handle)


BACKGROUND = "#0c1120"
PANEL = "#151e32"
TEXT = "#f4f7ff"
MUTED = "#b0bfd8"
ACCENT = "#ffda48"
CYAN = "#59e5de"
LOG_STYLE = dict(bg=PANEL, fg=MUTED, font=("Consolas", 10), relief="flat", borderwidth=0,
                 highlightthickness=0, padx=10, pady=8)
OPTIONS = LOCAL / "launcher-options.json"
BINDINGS = LOCAL / "input-bindings.json"


def crash_report(code: int, tail: list[str]) -> str:
    # The log can contain user names, ISO paths and arbitrary game output.
    # Only export runner diagnostics with a known structure.
    lines = [f"Ape Escape 3 PC {launcher_updates.VERSION}", "Windows x64 / PAL SCES-53642", f"Exit code {code}"]
    for line in reversed(tail):
        error = re.fullmatch(rf"(?:Runnerfehler|Runner error) \(Exit {code}\) [–-] (.+)", line)
        if not error:
            continue
        detail = error[1]
        if re.fullmatch(r"SSBUS L1: unsupported mapping address=0x[\da-fA-F]{1,8} "
                        r"value=0x[\da-fA-F]{1,8} width=(?:8|16|32)", detail):
            lines.append(detail)
        elif re.fullmatch(r"SIF raw call: unsupported server, function, size or reply mode "
                          r"sid=(?:0x[0-9a-fA-F]{1,8}|unbound) fno=[0-9]{1,10} "
                          r"send=[0-9]{1,10} recv=[0-9]{1,10} replymode=[0-9]{1,10} "
                          r"server=0x[0-9a-fA-F]{1,8} buffer=0x[0-9a-fA-F]{1,8} "
                          r"header=0x[0-9a-fA-F]{1,8}", detail):
            lines.append(detail)
        elif re.fullmatch(r"Missing EE function target=0x[0-9a-fA-F]{1,8} source=0x[0-9a-fA-F]{1,8} "
                          r"kind=(?:DirectJump|DirectCall|IndirectJump|IndirectCall|Return|Unknown) "
                          r"op=(?:J|JAL|JR|JALR|<unknown>)", detail):
            lines.append(detail)
        else:
            fields = re.findall(r"\b(?:address|addr|pc|opcode|width|value|cause|epc|target|source)="
                                r"(?:0x[A-Fa-f0-9]{1,16}|[0-9]{1,10})\b", detail)
            if fields:
                lines.append(" ".join(fields[:8]))
        break
    return "\n".join(lines)


def log_view(parent, height: int) -> tk.Text:
    area = ttk.Frame(parent, style="Panel.TFrame")
    area.pack(fill="both", expand=True)
    view = tk.Text(area, height=height, width=66, wrap="char", **LOG_STYLE)
    scroll = ttk.Scrollbar(area, style="Log.Vertical.TScrollbar", command=view.yview)
    view.configure(yscrollcommand=scroll.set)
    scroll.pack(side="right", fill="y", padx=(0, 4), pady=4)
    view.pack(side="left", fill="both", expand=True)
    return view


def read_options():
    try:
        data = json.loads(OPTIONS.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        data = {}
    if not isinstance(data, dict):
        data = {}
    language = data.get("language")
    slot = data.get("controller_slot")
    guid = data.get("controller_guid")
    name = data.get("controller_name")
    rate = data.get("target_fps")
    last = data.get("last_check")
    tag = data.get("newer_tag")
    newer = launcher_updates.version(tag)
    return {
        "language": language if language in ("auto", "de", "en") else "auto",
        "controller_slot": slot if slot in ("auto", "1", "2", "3", "4") else "auto",
        "controller_guid": guid.lower() if isinstance(guid, str) and launcher_input.GUID.fullmatch(guid) else "",
        "controller_name": " ".join(name.split())[:80] if isinstance(name, str) else "",
        "target_fps": rate if type(rate) is int and rate in DISPLAY_RATES else 50,
        "background_controller": data.get("background_controller") is True,
        "vsync": data.get("vsync") is True,
        "show_stats": data.get("show_stats") is True,
        "direct_play": data.get("direct_play") is True,
        "auto_updates": data.get("auto_updates") is True,
        "newer_tag": tag if newer and newer > launcher_updates.version(launcher_updates.VERSION) else None,
        "last_check": last if type(last) is int and 0 <= last <= time.time() else 0,
    }


def save_options(options):
    OPTIONS.parent.mkdir(parents=True, exist_ok=True)
    write_atomic(OPTIONS, json.dumps(options) + "\n", attempts=3)


def configure_theme(window: tk.Tk) -> None:
    style = ttk.Style(window)
    style.theme_use("clam")
    style.configure(".", background=BACKGROUND, foreground=TEXT, font=("Segoe UI", 11))
    style.configure("TLabel", foreground=MUTED)
    style.configure("Title.TLabel", foreground=TEXT, font=("Segoe UI", 17, "bold"))
    style.configure("Hint.TLabel", foreground=CYAN, font=("Segoe UI", 10, "bold"))
    style.configure("Note.TLabel", foreground=ACCENT, font=("Segoe UI", 10))
    style.configure("Panel.TFrame", background=PANEL)
    style.configure("Panel.TLabel", background=PANEL, foreground=TEXT)
    style.configure("TSeparator", background="#283650", lightcolor="#283650", darkcolor="#283650")
    style.configure("TButton", padding=(15, 9), font=("Segoe UI", 11, "bold"),
                    anchor="center", borderwidth=0, focuscolor=CYAN)
    for name, bg, hover, fg in (("TButton", "#26334e", "#324668", TEXT),
                                ("Primary.TButton", ACCENT, "#ffea89", BACKGROUND),
                                ("Link.TButton", BACKGROUND, PANEL, CYAN)):
        style.configure(name, background=bg, foreground=fg)
        style.map(name, background=[("disabled", PANEL), ("active", hover), ("pressed", hover)],
                  foreground=[("disabled", MUTED), ("active", fg)])
    style.configure("Primary.TButton", padding=(22, 10), focuscolor=BACKGROUND)
    style.configure("Link.TButton", padding=(8, 5), width=0, font=("Segoe UI", 10, "bold"))
    style.configure("TCombobox", arrowcolor=CYAN, foreground=TEXT, fieldbackground=PANEL,
                    background="#26334e", bordercolor="#354461", padding=2)
    style.map("TCombobox", fieldbackground=[("readonly", PANEL)], foreground=[("readonly", TEXT)],
              selectbackground=[("readonly", PANEL)], selectforeground=[("readonly", TEXT)])
    window.option_add("*TCombobox*Listbox.background", PANEL)
    window.option_add("*TCombobox*Listbox.foreground", TEXT)
    window.option_add("*TCombobox*Listbox.selectBackground", "#324668")
    window.option_add("*TCombobox*Listbox.selectForeground", TEXT)
    style.configure("TCheckbutton", indicatorbackground=PANEL, indicatorforeground=CYAN)
    style.map("TCheckbutton", background=[("active", PANEL)], foreground=[("active", CYAN)])
    style.configure("TRadiobutton", indicatorbackground=PANEL, indicatorforeground=CYAN)
    style.map("TRadiobutton", background=[("active", PANEL)], foreground=[("active", CYAN)])
    style.configure("Horizontal.TProgressbar", troughcolor=PANEL, background=CYAN,
                    lightcolor=CYAN, darkcolor=CYAN, bordercolor=PANEL, thickness=10)
    # Keep ttk's drag and page bindings, without the arrow buttons on short logs.
    scrollbar = "Log.Vertical.TScrollbar"
    thumb = "Log.Vertical.Scrollbar.thumb"
    if thumb not in style.element_names():
        unit = window.winfo_fpixels("1i") / 96
        width, height = round(14 * unit), round(30 * unit)
        images = []
        for color in ("#718bad", "#a4c6ea", CYAN, PANEL):
            image = tk.PhotoImage(master=window, width=width, height=height)
            for inset, top in ((2, 3), (3, 1), (5, 0)):
                x, y = round(inset * unit), round(top * unit)
                image.put(color, to=(x, y, width - x, height - y))
            images.append(image)
        window.scroll_images = images
        style.element_create(thumb, "image", images[0], ("disabled", images[3]),
                             ("pressed", images[2]), ("active", images[1]), border=round(5 * unit))
    style.layout(scrollbar, [("Vertical.Scrollbar.trough", {"sticky": "nswe", "children": [
        (thumb, {"sticky": "nswe", "expand": True}),
    ]})])
    style.configure(scrollbar, troughcolor=PANEL, bordercolor=PANEL)


def load_beacon(window, size):
    """Use the nearest PNG frame from the Windows icon at the current display scale."""
    path = TOOLS / "beacon.ico"
    try:
        data = path.read_bytes()
        reserved, kind, count = struct.unpack_from("<HHH", data)
        if reserved or kind != 1 or not 1 <= count <= 64:
            return None
        frames = [struct.unpack_from("<B7xII", data, 6 + i * 16) for i in range(count)]
        _, length, offset = min(frames, key=lambda frame: abs((frame[0] or 256) - size))
        image = tk.PhotoImage(master=window, data=data[offset:offset + length], format="png")
        return image
    except (OSError, struct.error, tk.TclError):
        # A missing icon must not prevent setup or play.
        return None


def draw_banner(event, t) -> None:
    canvas = event.widget
    canvas.delete("all")
    w, h = event.width, event.height
    if h < 32:
        return
    unit = h / 158
    cx, cy = w - 134 * unit, 79 * unit
    for i, color in enumerate(("#112139", "#12263f", "#132c48", "#14314f", "#173856")):
        x = w - unit * (310 - 41 * i)
        canvas.create_polygon(x, 0, w, 0, w, h, x - 94 * unit, h, fill=color)
    for radius in (79, 105, 139, 180):
        r = radius * unit
        canvas.create_oval(cx-r, cy-r, cx+r, cy+r, outline="#28506e")
    for x, y, size in ((-95, 16, 5), (90, -39, 6), (83, 45, 3), (-75, -53, 3)):
        x, y, r = cx + x * unit, cy + y * unit, size * unit
        canvas.create_polygon(x, y-r, x+r/4, y-r/4, x+r, y, x+r/4, y+r/4,
                              x, y+r, x-r/4, y+r/4, x-r, y, x-r/4, y-r/4, fill=ACCENT)
    if canvas.beacon is not None:
        canvas.create_image(cx, cy, image=canvas.beacon)

    def label(x, y, text, color, big=False):
        font = (("Segoe UI Black", -round(48*unit), "bold italic") if big
                else ("Segoe UI", -round(13*unit), "bold"))
        return canvas.create_text(x, y*unit, anchor="w", text=text, fill=color, font=font)

    left = 32 * unit
    version = t("build_test") if GROUPED_TEST_MARKER.is_file() else t("preview", version=launcher_updates.VERSION)
    label(left, 34, version, CYAN)
    logo = label(left - 2*unit, 77, "Ape Escape", TEXT, True)
    number = label(canvas.bbox(logo)[2] + 12*unit, 77, "3", ACCENT, True)
    label(canvas.bbox(number)[2] + 12*unit, 77, "PC", TEXT, True)
    label(left, 126, t("region"), MUTED)


class Launcher:
    t = Text("en")

    def __init__(self, window: tk.Tk):
        self.window = window
        self.options = read_options()
        self.in_game = False
        self.status = None
        self.update_tag = self.options.get("newer_tag")
        self.update_state = "available" if self.update_tag else ""
        configure_theme(window)
        self.unit = window.winfo_fpixels("1i") / 96
        launcher_windows.style_windows(window, TOOLS / "beacon.ico")
        self.icons = launcher_windows.footer_icons(window, TOOLS / "launcher-links.png", self.unit)
        width, height = round(764 * self.unit), round(538 * self.unit)
        window.geometry(f"{width}x{height}")
        window.minsize(round(688 * self.unit), round(510 * self.unit))
        window.configure(bg=BACKGROUND)
        window.protocol("WM_DELETE_WINDOW", self.close)
        banner = tk.Canvas(window, bg="#101c32", highlightthickness=0, height=round(158*self.unit))
        banner.beacon = load_beacon(window, round(144 * self.unit))
        banner.pack(fill="x")
        self.banner = banner
        banner.bind("<Configure>", lambda event: draw_banner(event, self.t))
        self.footer = ttk.Frame(window, padding=(23, 8))
        self.footer.pack(side="bottom", fill="x")
        ttk.Separator(window).pack(side="bottom", fill="x")
        self.body = ttk.Frame(window, padding=(round(32*self.unit), 18))
        self.body.pack(fill="both", expand=True)
        self.events = queue.Queue(maxsize=2048)
        self.scale, self.resume_iso, self.jobs = read_settings()
        self.refresh_language()
        window.after(25, self.poll)
        self.check_if_due()

    def start(self, force_launcher=False, iso: str | None = None):
        manual = force_launcher or GROUPED_TEST_MARKER.is_file() or launcher_windows.shift_held()
        if not manual and (iso or self.options.get("direct_play")) and MARKER.is_file() and not package_problem():
            self.play()
            return
        self.window.deiconify()
        if iso and not manual and not self.path_problem and (pending_update() or not package_problem()):
            # A transient dialog inherits a hidden parent if opened during the first idle pass.
            if not self.window.winfo_viewable():
                self.window.wait_visibility()
            self.window.after_idle(self.setup_iso, iso)

    def refresh_language(self):
        self.t = Text(self.options["language"])
        title = "test_title" if GROUPED_TEST_MARKER.is_file() else "window_title"
        self.window.title(self.t(title, version=launcher_updates.VERSION))
        self.banner.event_generate("<Configure>", width=self.banner.winfo_width(),
                                   height=self.banner.winfo_height())
        for child in self.footer.winfo_children():
            child.destroy()
        for key, text, command, side in (
            ("github", "GitHub", lambda: self.open_link(PROJECT), "left"),
            ("bug", self.t("bug"), lambda: self.open_link(PROJECT + "/issues"), "left"),
            ("settings", self.t("settings"), self.settings, "right"),
            ("guide", self.t("guide"), self.guide, "right"),
        ):
            ttk.Button(self.footer, text=text, image=self.icons.get(key, ""), compound="left",
                       command=command, style="Link.TButton").pack(side=side)
        self.update_button = ttk.Button(self.footer, style="Link.TButton", command=self.open_update)
        self.show_update()
        note = "" if folder_writable() else self.t("readonly")
        length = windows_path_length(ROOT)
        if length > MAX_ROOT_LENGTH:
            note = self.t("long_path", length=length, limit=MAX_ROOT_LENGTH)
        self.path_problem = note if not MARKER.is_file() else ""
        self.home(note)

    def display(self):
        dialog = tk.Toplevel(self.window)
        dialog.title(self.t("display_title"))
        dialog.transient(self.window)
        dialog.resizable(False, False)
        panel = ttk.Frame(dialog, padding=(22, 18))
        panel.pack(fill="both", expand=True)
        width = round(424 * self.unit)
        row = ttk.Frame(panel)
        row.pack(fill="x")
        ttk.Label(row, text=self.t("display_target"), style="Hint.TLabel").pack(side="left")
        rates = [self.t("original")] + [f"{rate} FPS" for rate in DISPLAY_RATES[1:]]
        picker = ttk.Combobox(row, state="readonly", width=19, values=rates)
        picker.current(DISPLAY_RATES.index(self.options.get("target_fps", 50)))
        picker.pack(side="right")
        hint = ttk.Label(panel, wraplength=width)
        hint.pack(anchor="w", pady=(8, 14))

        def update_hint(event=None):
            active = picker.current() > 0
            hint.configure(text=self.t("fg_on" if active else "fg_off"), foreground=ACCENT if active else MUTED)

        picker.bind("<<ComboboxSelected>>", update_hint)
        update_hint()
        vsync = tk.BooleanVar(dialog, value=self.options.get("vsync", False))
        stats = tk.BooleanVar(dialog, value=self.options.get("show_stats", False))
        for variable, title, explanation in ((vsync, "VSync", "vsync_hint"), (stats, self.t("show_stats"), "stats_hint")):
            ttk.Checkbutton(panel, text=title, variable=variable).pack(anchor="w")
            ttk.Label(panel, text=self.t(explanation), wraplength=width).pack(anchor="w", pady=(3, 14))
        if self.in_game:
            ttk.Label(panel, text=self.t("display_next"), style="Note.TLabel").pack(anchor="w", pady=(0, 10))

        def apply():
            selected = dict(self.options, target_fps=DISPLAY_RATES[picker.current()],
                            vsync=vsync.get(), show_stats=stats.get())
            try:
                save_options(selected)
            except OSError as exc:
                messagebox.showerror(self.t("failed"), self.t("setting_error", exc=exc), parent=dialog)
                return
            self.options = selected
            dialog.destroy()
            self.home()

        ttk.Button(panel, text=self.t("save"), command=apply, style="Primary.TButton").pack(side="right")
        ttk.Button(panel, text=self.t("cancel"), command=dialog.destroy).pack(side="right", padx=8)
        dialog.bind("<Escape>", lambda event: dialog.destroy())
        dialog.grab_set()
        picker.focus_set()

    def settings(self):
        if self.mode not in ("home", "play"):
            messagebox.showinfo(self.t("busy"), self.t("wait"), parent=self.window)
            return
        dialog = tk.Toplevel(self.window)
        dialog.title(self.t("settings"))
        dialog.transient(self.window)
        dialog.resizable(False, False)
        panel = ttk.Frame(dialog, padding=(22, 16))
        panel.pack(fill="both", expand=True)
        width = round(458 * self.unit)

        def section(title, hint):
            ttk.Label(panel, text=self.t(title), style="Hint.TLabel").pack(anchor="w")
            ttk.Label(panel, text=self.t(hint), wraplength=width).pack(anchor="w", pady=(3, 6))

        def choices(key, values):
            value = tk.StringVar(dialog, value=self.options[key])
            row = ttk.Frame(panel)
            row.pack(anchor="w", pady=(0, 15))
            for code, label in values:
                ttk.Radiobutton(row, text=label, variable=value, value=code).pack(side="left", padx=(0, 15))
            return value

        direct = tk.BooleanVar(dialog, value=self.options.get("direct_play", False))
        ttk.Checkbutton(panel, text=self.t("direct_play"), variable=direct).pack(anchor="w")
        ttk.Label(panel, text=self.t("direct_hint"), wraplength=width).pack(anchor="w", pady=(3, 10))
        section("language", "language_hint")
        language = choices("language", [("auto", self.t("automatic")), ("en", "English"), ("de", "Deutsch")])
        ttk.Label(panel, text=self.t("slot"), style="Hint.TLabel").pack(anchor="w", pady=(0, 5))
        picker = launcher_input.DevicePicker(panel, self.t, self.options, self.scan_controllers)
        if MARKER.is_file() and not package_problem():
            picker.refresh()
        else:
            picker.populate({}, "after_setup")
            picker.button.state(["disabled"])
        background = tk.BooleanVar(dialog, value=self.options.get("background_controller", False))
        ttk.Checkbutton(panel, text=self.t("background_controller"), variable=background).pack(anchor="w", pady=(4, 0))
        section("updates", "update_hint")
        automatic = tk.BooleanVar(dialog, value=self.options["auto_updates"])
        ttk.Checkbutton(panel, text=self.t("auto_check"), variable=automatic).pack(anchor="w")
        row = ttk.Frame(panel)
        row.pack(fill="x", pady=(10, 4))
        ttk.Button(row, text=self.t("check_now"), command=self.check_updates).pack(side="left")
        ttk.Label(row, text=launcher_updates.VERSION).pack(side="right")
        self.status = ttk.Button(panel, style="Link.TButton", command=self.open_update)
        self.show_update()

        def apply():
            selected = dict(self.options, language=language.get(), controller_slot=picker.slot,
                            controller_guid=picker.guid, controller_name=picker.name,
                            background_controller=background.get(),
                            direct_play=direct.get(), auto_updates=automatic.get())
            try:
                save_options(selected)
            except OSError as exc:
                messagebox.showerror(self.t("failed"), self.t("setting_error", exc=exc), parent=dialog)
                return
            self.options = selected
            dialog.destroy()
            self.refresh_language()
            self.check_if_due()

        buttons = ttk.Frame(panel)
        buttons.pack(side="bottom", fill="x", pady=(12, 0))
        ttk.Button(buttons, text=self.t("save"), command=apply, style="Primary.TButton").pack(side="right")
        ttk.Button(buttons, text=self.t("cancel"), command=dialog.destroy).pack(side="right", padx=8)
        dialog.bind("<Escape>", lambda event: dialog.destroy())
        dialog.grab_set()

    def scan_controllers(self, picker):
        def scan():
            try:
                devices = launcher_input.discover(PYTHON, GAME)
            except (OSError, ValueError, subprocess.SubprocessError):
                self.events.put(("devices", (picker, {}, "discovery_failed")))
            else:
                self.events.put(("devices", (picker, devices, None)))

        threading.Thread(target=scan, daemon=True).start()

    def check_if_due(self):
        if self.options["auto_updates"] and time.time() - self.options["last_check"] >= 86400:
            self.check_updates()

    def check_updates(self):
        if self.update_state == "checking_now":
            return
        self.update_state = "checking_now"
        self.show_update()

        def request():
            try:
                tag = launcher_updates.check()
            except (OSError, ValueError, http.client.HTTPException):
                self.events.put(("update", ("offline", None)))
            else:
                self.events.put(("update", ("available" if tag else "current", tag)))

        self.options["last_check"] = int(time.time())
        threading.Thread(target=request, daemon=True).start()

    def show_update(self):
        available = self.update_state == "available"
        label = self.t(self.update_state, tag=self.update_tag) if self.update_state else ""
        if self.status is not None and self.status.winfo_exists():
            if label:
                self.status.configure(text=label, state="normal" if available else "disabled")
                self.status.pack(anchor="w")
        if available:
            self.update_button.configure(text=label)
            self.update_button.pack(side="left")
        else:
            self.update_button.pack_forget()

    def open_update(self):
        if self.update_state == "available":
            self.open_link(PROJECT + "/releases/tag/" + self.update_tag)

    def clear(self) -> None:
        for widget in self.body.winfo_children():
            widget.destroy()

    def open_link(self, target: str) -> None:
        try:
            os.startfile(target)
        except OSError as exc:
            messagebox.showerror(self.t("open_failed"), f"{target}\n\n{exc}", parent=self.window)

    def home(self, note: str = "") -> None:
        self.mode = "play" if self.in_game else "home"
        self.clear()
        updating = not self.in_game and pending_update()
        ready = self.in_game or (MARKER.is_file() and not updating)
        wrap = round(607 * self.unit)
        problem = self.path_problem
        if not ready and not problem and self.resume_iso is None:
            ttk.Label(self.body, text=self.t("setup_locked"), wraplength=wrap).pack(anchor="w", pady=14)
            ttk.Button(self.body, text=self.t("retry_setup"), command=self.retry_setup,
                       style="Primary.TButton").pack(anchor="w")
            return
        if not self.in_game and not updating and package_problem():
            problem = self.t("package_mismatch")
        if problem:
            ttk.Label(self.body, text=self.t("folder"), style="Title.TLabel").pack(anchor="w")
            ttk.Label(self.body, text=problem, wraplength=wrap).pack(anchor="w", pady=14)
            ttk.Button(self.body, text=self.t("close"), command=self.close).pack(anchor="w")
            return

        actions = ttk.Frame(self.body)
        actions.pack(side="bottom", fill="x", pady=(8, 2))
        if note:
            ttk.Label(self.body, text=note, style="Note.TLabel", wraplength=wrap).pack(
                side="bottom", anchor="w")
        if ready:
            heading = self.t("game_active" if self.in_game else "ready")
            heading_row = ttk.Frame(self.body)
            heading_row.pack(fill="x")
            ttk.Label(heading_row, text=heading, style="Title.TLabel").pack(side="left")
            rate = self.options.get("target_fps", 50)
            display = f'{self.t("display")} · {rate} FPS' + (" · VSync" if self.options.get("vsync", False) else "")
            ttk.Button(heading_row, text=display, command=self.display, style="Link.TButton").pack(side="right")
            row = ttk.Frame(self.body, style="Panel.TFrame", padding=(16, 10))
            row.pack(fill="x", pady=(10, 0))
            resolution = self.t("next_resolution" if self.in_game else "resolution")
            ttk.Label(row, text=resolution, style="Panel.TLabel").pack(side="left")
            for scale in (3, 2, 1):
                ttk.Button(row, text=f"{scale}×", width=4,
                           style="Primary.TButton" if scale == self.scale else "TButton",
                           command=lambda value=scale: self.change_scale(value)).pack(side="right", padx=3)
            if self.scale > 1:
                warning = tk.Frame(self.body, bg="#39271e")
                warning.pack(fill="x", pady=(8, 0))
                tk.Frame(warning, bg="#ffad52", width=4).pack(side="left", fill="y")
                ttk.Label(warning, text=self.t("experimental", scale=self.scale), background=warning["bg"],
                          foreground="#ffc374", font=("Segoe UI", 11, "bold")).pack(anchor="w", padx=12, pady=(6, 0))
                ttk.Label(warning, text=self.t("slow"),
                          background=warning["bg"], foreground="#ffebd4", wraplength=wrap).pack(
                              anchor="w", padx=12, pady=(0, 7))
            elif not note:
                ttk.Label(self.body, text=self.t("native"),
                          wraplength=wrap).pack(anchor="w", pady=(12, 0))
            primary = ttk.Button(actions, text=self.t("hide" if self.in_game else "play"),
                                 command=self.window.withdraw if self.in_game else self.play, style="Primary.TButton")
            ttk.Button(actions, text=self.t("controls"), command=self.controls).pack(side="right")
        else:
            resume = bool(self.resume_iso)
            ttk.Label(self.body, text=self.t("continue_setup") if resume else self.t("setup"),
                      style="Title.TLabel").pack(anchor="w")
            description = self.t("resume_text" if resume else "iso_hint")
            if updating:
                description += "\n\n" + self.t("update_save")
            ttk.Label(self.body, text=description, wraplength=wrap).pack(anchor="w", pady=(4, 14))
            info = ttk.Frame(self.body, style="Panel.TFrame", padding=(16, 12))
            info.pack(fill="x")
            ttk.Label(info, text=self.t("space_required"),
                      style="Panel.TLabel", font=("Segoe UI", 11, "bold")).pack(anchor="w")
            ttk.Label(info, text=self.t("build_time"), background=PANEL,
                      wraplength=wrap).pack(anchor="w", pady=(4, 0))
            try:
                free_gb = shutil.disk_usage(ROOT).free / 1_000_000_000
            except OSError:
                free_gb = None
            if free_gb is not None and not note:
                warning = free_gb < 12 and not resume
                space = (self.t("low_space", gb=int(free_gb))
                         if warning else self.t("free", gb=int(free_gb)))
                ttk.Label(self.body, text=space, style="Note.TLabel" if warning else "Hint.TLabel").pack(
                    anchor="w", pady=(8, 0))
            if resume:
                primary = ttk.Button(actions, text=self.t("resume"), command=self.resume_build,
                                     style="Primary.TButton")
                ttk.Button(actions, text=self.t("another"), command=self.choose_iso).pack(side="right")
            else:
                primary = ttk.Button(actions, text=self.t("select"), command=self.choose_iso,
                                     style="Primary.TButton")
        primary.pack(side="left")
        primary.bind("<Return>", lambda event: primary.invoke())
        primary.focus_set()

    def guide(self) -> None:
        try:
            content = (ROOT / "README.md").read_text(encoding="utf-8-sig")
        except (OSError, UnicodeError) as exc:
            messagebox.showerror(self.t("no_guide"), str(exc), parent=self.window)
            return
        dialog = tk.Toplevel(self.window)
        dialog.title("Ape Escape 3 PC  /  README")
        dialog.transient(self.window)
        view = log_view(dialog, 26)
        if not self.t.english:
            view.insert("end", GERMAN_GUIDE)
        view.insert("end", content)
        view.configure(state="disabled")
        dialog.bind("<Escape>", lambda event: dialog.destroy())

    def controls(self) -> None:
        launcher_input.BindingEditor(self.window, BINDINGS, self.t)

    def retry_setup(self) -> None:
        self.scale, self.resume_iso, self.jobs = read_settings()
        self.home()

    def resume_build(self) -> None:
        if self.jobs is None:
            self.jobs = self.ask_build_speed()
            if self.jobs is None:
                return
        self.begin(self.resume_iso, True)

    def change_scale(self, scale: int) -> None:
        if self.resume_iso is None:
            self.retry_setup()
            if self.resume_iso is None:
                messagebox.showerror(self.t("scale_error"), self.t("setup_locked"), parent=self.window)
                return
        try:
            write_settings(scale, self.resume_iso, self.jobs)
        except OSError as exc:
            messagebox.showerror(self.t("scale_error"),
                                 self.t("setting_error", exc=exc),
                                 parent=self.window)
        else:
            self.scale = scale
            self.home()

    def choose_iso(self) -> None:
        iso = filedialog.askopenfilename(
            parent=self.window, title=self.t("choose"),
            filetypes=[(self.t("iso_files"), "*.iso")],
        )
        if iso:
            self.setup_iso(iso)

    def setup_iso(self, iso: str) -> None:
        if self.resume_iso is None:
            self.retry_setup()
            if self.resume_iso is None:
                return
        resume = False
        if self.resume_iso and os.path.normcase(os.path.normpath(iso)) == (
            os.path.normcase(os.path.normpath(self.resume_iso))
        ):
            resume = messagebox.askyesnocancel(
                self.t("resume_question"),
                self.t("resume_choices"),
                parent=self.window,
            )
            if resume is None:
                return
        jobs = self.ask_build_speed()
        if jobs is None:
            return
        self.jobs = jobs
        self.begin(iso, resume)

    def ask_build_speed(self) -> int | None:
        from build_from_iso import default_jobs
        cpus = os.cpu_count() or 2
        job_limit = default_jobs()
        levels = build_speed_levels(job_limit, cpus)
        dialog = tk.Toplevel(self.window)
        dialog.title(self.t("load"))
        dialog.transient(self.window)
        dialog.resizable(False, False)
        frame = ttk.Frame(dialog, padding=16)
        frame.pack(fill="both", expand=True)
        ttk.Label(frame, text=self.t("speed"),
                  font=("Segoe UI", 11, "bold")).pack(anchor="w", pady=(0, 8))
        preferred = len(levels) - (2 if levels[-1][0] == "Maximal" else 1)
        choice = tk.IntVar(master=dialog, value=preferred)
        for index, (name, text, jobs) in enumerate(levels):
            if self.t.english:
                name, text = {
                    "Schonend": ("Gentle", "Keeps your PC responsive while building."),
                    "Ausgewogen": ("Balanced", "Uses up to half of the logical cores."),
                    "Schnell": ("Fast", "Uses up to three quarters of the logical cores."),
                    "Maximal": ("Maximum", "Uses all available build jobs."),
                }[name]
            label = f"{name} ({jobs} parallel)"
            if index == preferred:
                label += self.t("recommended")
            ttk.Radiobutton(frame, text=label, variable=choice, value=index).pack(anchor="w")
            ttk.Label(frame, text=text, foreground=MUTED).pack(anchor="w", padx=(22, 0), pady=(0, 6))
        ttk.Label(frame, text=self.t("cores", cpus=cpus, job_limit=job_limit),
                  foreground=MUTED).pack(anchor="w", pady=(4, 10))
        result: list[int] = []
        buttons = ttk.Frame(frame)
        buttons.pack(fill="x")

        def accept() -> None:
            result.append(levels[choice.get()][2])
            dialog.destroy()

        ttk.Button(buttons, text=self.t("start_build"), command=accept, style="Primary.TButton").pack(side="right")
        ttk.Button(buttons, text=self.t("back"), command=dialog.destroy).pack(side="right", padx=(0, 8))
        dialog.protocol("WM_DELETE_WINDOW", dialog.destroy)
        dialog.bind("<Escape>", lambda event: dialog.destroy())
        dialog.grab_set()
        self.window.wait_window(dialog)
        return result[0] if result else None

    def work_view(self, title: str) -> None:
        self.clear()
        self.heading = tk.StringVar(master=self.window, value=title)
        self.detail = tk.StringVar(master=self.window)
        ttk.Label(self.body, textvariable=self.heading,
                  wraplength=round(610*self.unit), foreground=TEXT, font=("Segoe UI", 14, "bold")).pack(anchor="w")
        ttk.Label(self.body, textvariable=self.detail, wraplength=round(610*self.unit)).pack(anchor="w")
        self.bar = ttk.Progressbar(self.body, maximum=100, mode="indeterminate")
        self.bar.pack(fill="x", pady=8)
        self.bar.start(25)
        footer = ttk.Frame(self.body)
        footer.pack(side="bottom", fill="x", pady=(8, 0))
        self.abort = ttk.Button(footer, text=self.t("cancel"), command=self.cancel_build)
        ttk.Label(footer, text=self.t("build_load"), style="Note.TLabel",
                  wraplength=round(465 * self.unit)).pack(side="left")
        ttk.Label(self.body, text=self.t("log")).pack(anchor="w")
        self.log = log_view(self.body, 6)
        self.log.configure(state="disabled")
        self.log_lines = 0

    def worker(self, event: str, action, *args) -> None:
        def run() -> None:
            try:
                result = action(*args)
            except Exception as exc:
                self.events.put(("fehler", str(exc) or type(exc).__name__))
            else:
                self.events.put((event, result))

        threading.Thread(target=run, daemon=True).start()

    def begin(self, iso: str, resume: bool) -> None:
        self.iso, self.want_resume = iso, resume
        self.installation_completed = None
        self.mode = "check"
        self.work_view(self.t("checking"))
        self.worker("prüfung", self.check_tools, iso)

    def check_tools(self, iso: str) -> tuple[bool, list[str]]:
        from build_from_iso import BuildError, check_iso
        # A retry of the same version can recover its own backup. A different
        # version must not silently start a new card after an interrupted swap.
        if (not os.path.lexists(GAME) and not os.path.lexists(GAME.with_name(GAME.name + ".profile-before-setup"))
                and not pending_update() and has_backup_card(GAME)):
            raise BuildError(self.t("saved_card_found"))
        if avx2_available() is False:
            message = self.t("avx2_required")
            try:
                with BUILD_LOG.open("a", encoding="utf-8") as log:
                    log.write(f"\n--- CPU ---\n{message}\n")
            except OSError:
                pass
            raise BuildError(message)
        path = Path(iso)
        if not path.is_absolute() or iso.startswith(("\\\\", "//")):
            raise ValueError(self.t("local"))
        if os.name == "nt" and ctypes.windll.kernel32.GetDriveTypeW(
            ctypes.c_wchar_p(path.anchor)
        ) == 4:
            raise ValueError(self.t("network"))
        if not path.is_file():
            raise ValueError(self.t("missing_iso"))
        try:
            check_iso(path)
        except BuildError as exc:
            if self.t.english:
                raise BuildError(self.t("bad_iso")) from exc
            raise
        from toolchain import check
        result = check(require_git=True)
        self.vs_install = result.install_path
        if result.ok:
            self.check_environment()
        return result.ok, result.missing

    def check_environment(self) -> None:
        from build_from_iso import BuildError, VsDevCmdError, developer_environment

        def run(command, **kwargs):
            return subprocess.run(command, timeout=60, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
                                  **kwargs)

        try:
            developer_environment(run)
        except (BuildError, subprocess.TimeoutExpired, OSError) as exc:
            if isinstance(exc, VsDevCmdError):
                message = exc.english if self.t.english else str(exc)
            elif isinstance(exc, subprocess.TimeoutExpired):
                message = ("Visual Studio check timed out after 60 seconds." if self.t.english else
                           "Die Visual-Studio-Prüfung hat nach 60 Sekunden nicht geantwortet.")
            elif isinstance(exc, BuildError):
                message = str(exc)
            else:
                message = f"Visual Studio (OS error {exc.errno})"
            try:
                with BUILD_LOG.open("a", encoding="utf-8") as log:
                    log.write(f"\n--- Visual Studio ---\n{message}\n")
            except OSError:
                pass  # Keep the original setup error visible even on a read-only drive.
            raise BuildError(message) from None

    def checked(self, result: tuple[bool, list[str]]) -> None:
        ok, missing = result
        if ok:
            self.build()
            return
        from toolchain import GIT_MISSING
        names = missing
        if self.t.english:
            names = []
            if GIT_MISSING in missing:
                names.append("Git for Windows (git.exe)")
            if any(name != GIT_MISSING for name in missing):
                names.append("Visual Studio 2022 Build Tools (MSVC 14.44 x64, Windows SDK 26100, CMake)")
        items = "\n".join(f"• {name}" for name in names) or self.t("unknown")
        if self.installation_completed is not None:
            reason = (self.t("incomplete")
                      if self.installation_completed else self.t("refused"))
            self.error(f"{reason}\n\n{items}")
            return
        self.need_git = GIT_MISSING in missing
        self.need_msvc = any(name != GIT_MISSING for name in missing)
        wanted = (" and " if self.t.english else " und ").join(name for name, needed in (
            (self.t("msvc"), self.need_msvc),
            (self.t("git"), self.need_git)) if needed)
        if not messagebox.askyesno(
            self.t("missing_tools"),
            self.t("install_question", items=items, wanted=wanted),
            parent=self.window,
        ):
            self.home(self.t("need"))
            return
        self.mode = "install"
        self.heading.set(self.t("installing"))
        self.worker("installation", self.install)

    def install(self) -> bool:
        from toolchain import run_git_install, run_install

        def confirm(text: str) -> bool:
            ready = threading.Event()
            answer: list[bool] = []
            self.events.put(("bestätigung", (text, ready, answer)))
            ready.wait()
            return bool(answer and answer[0])

        log = LOCAL / "winget-install.log"
        existing = getattr(self, "vs_install", None)
        vs_text = self.t("vs_repair", path=existing) if existing else self.t("vs_install")
        if self.need_msvc and not run_install(lambda original: confirm(vs_text if self.t.english else original),
                                             log, existing):
            return False
        if self.need_git and not run_git_install(lambda original: confirm(self.t("git_install")), log):
            return False
        return True

    def build(self) -> None:
        from build_from_iso import default_jobs

        # A check may outlive a file lock or another launcher's setup decision.
        # Never overwrite a newly available resume choice with an implicit --fresh.
        scale, saved, jobs = read_settings()
        if saved is None or saved != self.resume_iso:
            self.scale, self.resume_iso, self.jobs = scale, saved, jobs
            self.home()
            return
        self.jobs = min(self.jobs, default_jobs()) if self.jobs is not None else default_jobs()
        try:
            write_settings(self.scale, self.iso, self.jobs)
        except OSError as exc:
            self.error(self.t("state_error", exc=exc))
            return
        self.resume_iso = self.iso
        self.mode = "build"
        self.cancel = threading.Event()
        self.k = self.n = None
        self.access_error = None
        self.fraction = 0.0
        self.heading.set(self.t("resuming") if self.want_resume else self.t("starting"))
        self.bar.stop()
        self.bar.configure(mode="determinate", value=0)
        self.abort.pack(side="right")
        args = ["--iso", self.iso, "--prebuilt", str(PREBUILT), "--jobs", str(self.jobs)]
        # Ohne --fresh bricht der Treiber ab, sobald ein früherer (auch fehlgeschlagener) Bau existiert.
        args.append("--resume" if self.want_resume else "--fresh")
        if GROUPED_TEST_MARKER.is_file():
            args.append("--grouped-ee")
        self.worker("bau", self.logged_process, TOOLS / "build_from_iso.py",
                    args, self.want_resume, self.cancel)

    def cancel_build(self) -> None:
        if self.mode == "build" and not self.cancel.is_set():
            self.abort.state(["disabled"])
            self.heading.set(self.t("cancelling"))
            self.cancel.set()

    def logged_process(self, script, args, append, cancel=None) -> tuple[int, bool]:
        title = "Bau" if script.name == "build_from_iso.py" else "Einrichtung"
        with retry_locked(BUILD_LOG.open, "ab" if append else "wb") as output:
            output.write(f"\n--- {title} ---\n".encode("utf-8"))
            output.flush()
            offset = output.tell()
            with retry_locked(BUILD_LOG.open, "rb") as reader:
                reader.seek(offset)
                if cancel is not None and cancel.is_set():
                    return 1, True
                with start_process(script, args, output, background=True, gated=cancel is not None) as process:
                    job = None
                    cancelled = False
                    pending = b""
                    try:
                        if cancel is not None:
                            job = BuildJob(process)
                            # Der Treiber darf seine Kinder erst in der registrierten Prozessgruppe starten.
                            with process.stdin as gate:
                                cancelled = cancel.is_set()
                                if not cancelled:
                                    gate.write(b"1")
                        while True:
                            exited = process.poll() is not None
                            if (not exited and not cancelled and cancel is not None
                                    and cancel.is_set()):
                                job.stop(process)
                                cancelled = True
                            chunk = reader.read(65536)
                            if chunk:
                                *lines, pending = (pending + chunk).split(b"\n")
                                for line in lines:
                                    self.emit_line(line)
                            elif exited:
                                break
                            else:
                                time.sleep(0.05)
                        if pending:
                            self.emit_line(pending)
                        status = process.wait()
                        if status and not cancelled and script.name == "build_from_iso.py":
                            detail = recompiler_diagnostic(reader, offset)
                            if detail:
                                try:
                                    output.seek(0, os.SEEK_END)
                                    output.write(detail)
                                    output.flush()
                                except OSError:
                                    pass  # Preserve the original build error.
                        return status, cancelled
                    finally:
                        try:
                            if process.poll() is None:
                                if job is not None:
                                    job.stop(process)
                                else:
                                    process.terminate()
                        finally:
                            if job is not None:
                                job.close()

    def emit_line(self, raw: bytes) -> None:
        for line in raw.rstrip(b"\r").decode("utf-8", errors="replace").split("\r"):
            self.events.put(("zeile", line))

    def show_line(self, line: str) -> None:
        at_end = self.log.yview()[1] >= 0.999
        self.log.configure(state="normal")
        self.log.insert("end", ("\n" if self.log_lines else "") + line)
        if self.log_lines == 500:
            self.log.delete("1.0", "2.0")
        else:
            self.log_lines += 1
        self.log.configure(state="disabled")
        if at_end:
            self.log.see("end")
        if self.mode not in ("build", "prepare") or self.cancel.is_set():
            return
        if match := re.search(r"\[WinError (5|32|33|112|206)\]", line):
            self.access_error = match[1]
        elif "[Errno 13]" in line:
            self.access_error = "13"
        if self.mode == "prepare":
            return
        k, n, percent = parse_progress(line)
        if k is not None:
            if getattr(self, "build_origin", None) is None:
                self.build_origin = time.monotonic()
            self.access_error = None
            self.k, self.n, self.fraction = k, n, 0.0
            self.step_origin = time.monotonic()
            self.compile_origin = None
            self.ee_reused = False
            self.tick()
            name = STEP.match(line.strip())[3]
            if name == "ee-hot":
                name = self.t("ee_hot")
            elif self.t.english:
                name = {"ee-quellen": "Game sources", "ee-makros": "Macros", "vu0": "VU0",
                        "kernel-lookups": "Kernel tables", "hostarchiv": "Host library",
                        "runner-objekte": "Runner", "ui-archive": "Interface", "ee-kompilierung": "Game code",
                        "link": "Linking", "lizenzen": "Licences", "laufzeitvorlage": "Runtime",
                        "pruefung": "Verification"}.get(name, name)
            self.step_name = name
            self.heading.set(self.t("step", k=k, n=n) + (f" · {name}" if name else ""))
        if self.k is not None:
            if percent is not None:
                self.fraction = max(self.fraction, percent / 100)
            self.bar["value"] = 100 * (self.k - 1 + self.fraction) / self.n
        phase = EE_PHASE.fullmatch(line.strip())
        files = FILES.search(line)
        if phase and self.k is not None:
            self.show_ee_phase(phase[1])
        if files:
            done, total = map(int, files.groups())
            if done == total and self.k is not None:
                self.show_ee_phase("finish")
                return
            now = time.monotonic()
            if getattr(self, "compile_origin", None) is None:
                if self.k is not None:
                    self.show_ee_phase("compiling")
                self.compile_origin = (now, done)
                self.build_origin = getattr(self, "build_origin", None) or now
            start, first = self.compile_origin
            rate = (done - first) / (now - start) if now - start >= 30 and done - first >= 20 else None
            self.detail.set(compile_detail(done, total, now - self.build_origin, rate, compile_unit(line), self.t.english))

    def show_ee_phase(self, phase):
        self.compile_origin = None
        if phase == "build":
            self.ee_reused = False
            self.fraction = 0.0
            self.bar["value"] = 100 * (self.k - 1) / self.n
        elif phase == "reused":
            self.ee_reused = True
        self.step_name = self.t("ee_" + phase)
        self.heading.set(self.t("step", k=self.k, n=self.n) + " · " + self.step_name)
        self.tick()

    def failure_message(self, phase, code):
        if self.access_error:
            key = {"112": "build_space", "206": "build_path"}.get(self.access_error, "build_access")
            return self.t(key, phase=phase, winerror=self.access_error)
        return self.t("build_failed", phase=phase, code=code)

    def built(self, result: tuple[int, bool]) -> None:
        code, cancelled = result
        self.compile_origin = self.build_origin = self.step_origin = None
        if cancelled:
            self.home(self.t("cancelled"))
        elif code != 0:
            phase = (f"{self.k}/{self.n} · {self.step_name}" if self.k else self.t("checking"))
            self.error(self.failure_message(phase, code))
        else:
            self.mode = "prepare"
            self.access_error = None
            self.abort.pack_forget()
            self.bar["value"] = 100
            self.heading.set(self.t("preparing"))
            self.detail.set(self.t("almost"))
            updating = pending_update()
            args = self.game_args() + ["--prepare-only"]
            if updating or not MARKER.is_file():
                args += ["--runtime-root", str(TEMPLATE), "--iso", self.iso]
            if updating:
                args.append("--upgrade")
            self.worker("einrichtung", self.logged_process, ROOT / "tools" / "setup_preview.py",
                        args, True)

    def prepared(self, result: tuple[int, bool]) -> None:
        code, _ = result
        if code != 0 or not MARKER.is_file():
            reason = self.t("code", code=code) if code else self.t("no_game")
            if self.access_error:
                self.error(self.failure_message(self.t("preparing"), code))
            else:
                self.error(self.t("setup_failed", reason=reason))
            return
        self.resume_iso = ""
        try:
            write_settings(self.scale, "", self.jobs)
        except OSError:
            self.home(self.t("reset_error"))
        else:
            self.home()

    def game_args(self) -> list[str]:
        return ["--root", str(GAME), "--resolution-scale", str(self.scale)]

    def play(self) -> None:
        if package_problem():
            self.home()
            return
        self.in_game = True
        self.mode = "play"
        self.window.withdraw()
        args = [*self.game_args(), "--no-time-limit", "--launcher-ui", "--live-input-bindings", str(BINDINGS)]
        target = self.options.get("target_fps", 50)
        if target != 50:
            args.extend(["--target-fps", str(target)])
        if self.options.get("vsync", False):
            args.append("--vsync")
        if self.options.get("background_controller", False):
            args.append("--background-controller")
        if self.options.get("show_stats", False):
            args.append("--show-stats")
        slot = self.options["controller_slot"]
        if slot != "auto":
            args.extend(["--controller-slot", slot])
        self.worker("spiel", self.play_process, args)

    def play_process(self, args: list[str]) -> tuple[int, list[str]]:
        try:
            args = [*args, *launcher_input.input_args(BINDINGS)]
        except (OSError, ValueError) as exc:
            raise ValueError(self.t("input_invalid")) from exc
        slot = self.options["controller_slot"]
        if slot != "auto":
            # The runtime checks the model on every sample. Repeating discovery here
            # would verify the full installation twice and block keyboard-only play.
            guid = self.options.get("controller_guid", "")
            if not launcher_input.GUID.fullmatch(guid):
                raise ValueError(self.t("rescan"))
            args.extend(["--controller-guid", guid])
        tail: deque[str] = deque(maxlen=30)
        with start_process(ROOT / "tools" / "setup_preview.py", args, subprocess.PIPE) as process:
            with process.stdout as pipe:
                for line in pipe:
                    text = line.decode("utf-8", errors="replace").rstrip("\r\n")
                    if text in ("[ae3-ui] settings", "[ae3-ui] controls", "[ae3-ui] github"):
                        self.events.put(("menu", text.split()[-1]))
                    else:
                        tail.append(text)
            return process.wait(), list(tail)

    def game_menu(self, action):
        if not self.in_game:
            return
        if action == "github":
            self.open_link(PROJECT)
            return
        if action not in ("settings", "controls"):
            return
        dialog = self.window.grab_current()
        if dialog is not None:
            dialog.lift()
            return
        if action == "controls":
            self.controls()
            return
        self.home()
        self.window.deiconify()
        self.window.lift()
        self.window.focus_force()

    def played(self, result: tuple[int, list[str]]) -> None:
        code, tail = result
        self.in_game = False
        if code == 0 and self.window.state() == "withdrawn" and self.window.grab_current() is None:
            self.window.destroy()
            return
        self.window.deiconify()
        self.home()
        if code == 0:
            return
        if code == GUEST_BUSY_EXIT:
            messagebox.showwarning(self.t("game_busy_title"), self.t("game_busy"), parent=self.window)
            return
        dialog = tk.Toplevel(self.window)
        dialog.title(self.t("crashed"))
        dialog.transient(self.window)
        frame = ttk.Frame(dialog, padding=12)
        frame.pack(fill="both", expand=True)
        ttk.Label(frame, text=self.t("exited", code=code)).pack(anchor="w")
        report = crash_report(code, tail)
        log = log_view(frame, 6)
        log.insert("end", report)
        log.configure(state="disabled")

        if tail:
            details = ttk.Frame(frame)

            def toggle_details():
                if details.winfo_manager():
                    details.pack_forget()
                    toggle.configure(text=self.t("local_log"))
                else:
                    details.pack(fill="both", expand=True, after=toggle)
                    toggle.configure(text=self.t("hide_log"))

            toggle = ttk.Button(frame, text=self.t("local_log"), command=toggle_details, style="Link.TButton")
            toggle.pack(anchor="w", pady=(5, 0))
            raw = log_view(details, 7)
            raw.insert("end", "\n".join(tail))
            raw.configure(state="disabled")

        hint = ttk.Label(frame, text=self.t("report_hint"), style="Note.TLabel")
        hint.pack(anchor="w", pady=(10, 6))

        def copy_error():
            try:
                dialog.clipboard_clear()
                dialog.clipboard_append(report)
            except tk.TclError:
                hint.configure(text=self.t("copy_failed"))
            else:
                hint.configure(text=self.t("error_copied"))

        actions = ttk.Frame(frame)
        actions.pack(fill="x")
        ttk.Button(actions, text=self.t("copy_error"), command=copy_error,
                   style="Primary.TButton").pack(side="left")
        ttk.Button(actions, text=self.t("open_issue"), command=lambda: self.open_link(
            PROJECT + "/issues/new/choose")).pack(side="left", padx=8)
        button = ttk.Button(actions, text=self.t("close"), command=dialog.destroy)
        button.pack(side="right")
        dialog.bind("<Escape>", lambda _event: dialog.destroy())
        dialog.grab_set()
        button.focus_set()

    def error(self, text: str) -> None:
        if self.mode == "play":
            self.in_game = False
            self.window.deiconify()
        self.home()
        messagebox.showerror(self.t("failed"), text, parent=self.window)

    def tick(self) -> None:
        """Aktualisiert die Laufzeit jede Sekunde, solange ein Schritt ohne eigene Zahlen läuft."""
        now = time.monotonic()
        self.last_tick = now
        if (self.mode != "build" or getattr(self, "step_origin", None) is None
                or getattr(self, "compile_origin", None) is not None or self.cancel.is_set()):
            return
        detail = step_detail(now - self.step_origin, now - (self.build_origin or self.step_origin), self.t.english)
        if getattr(self, "ee_reused", False):
            detail = detail.split("\n", 1)[0] + "\n" + self.t("reused_detail")
        self.detail.set(detail)

    def poll(self) -> None:
        if time.monotonic() - getattr(self, "last_tick", 0.0) >= 1.0:
            self.tick()
        try:
            for _ in range(120):
                try:
                    kind, data = self.events.get_nowait()
                except queue.Empty:
                    break
                if kind == "devices":
                    picker, devices, error = data
                    picker.populate(devices, error)
                elif kind == "update":
                    self.update_state, self.update_tag = data
                    if self.options["auto_updates"]:
                        if self.update_state != "offline":
                            self.options["newer_tag"] = self.update_tag
                        try:
                            save_options(self.options)
                        except OSError:
                            pass
                    self.show_update()
                elif kind == "zeile":
                    self.show_line(data)
                elif kind == "prüfung":
                    self.checked(data)
                elif kind == "installation":
                    self.installation_completed = data
                    self.mode = "check"
                    self.heading.set(self.t("recheck"))
                    self.worker("prüfung", self.check_tools, self.iso)
                elif kind == "bestätigung":
                    text, ready, answer = data
                    try:
                        answer.append(messagebox.askyesno(self.t("confirm"), text,
                                                          parent=self.window))
                    finally:
                        ready.set()
                elif kind == "bau":
                    self.built(data)
                elif kind == "einrichtung":
                    self.prepared(data)
                elif kind == "menu":
                    self.game_menu(data)
                elif kind == "spiel":
                    self.played(data)
                    return
                elif kind == "fehler":
                    descriptions = {
                        "check": self.t("check_error"),
                        "install": self.t("install_error"),
                        "build": self.t("run_error"),
                        "prepare": self.t("prepare_error"),
                        "play": self.t("play_error"),
                    }
                    self.error(f"{descriptions[self.mode]}\n\n{data}")
        finally:
            try:
                if self.window.winfo_exists():
                    self.window.after(100 if self.in_game else 25, self.poll)
            except tk.TclError:
                pass  # The hidden launcher closed after normal game exit.

    def close(self) -> None:
        if self.in_game:
            self.window.withdraw()
        elif self.mode == "home":
            self.window.destroy()
        elif self.mode == "build":
            self.cancel_build()
        else:
            messagebox.showinfo(self.t("busy"), self.t("wait"),
                                parent=self.window)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument("--launcher", action="store_true")
    parser.add_argument("--iso")
    args = parser.parse_args()
    launcher_windows.prepare_process()
    root = tk.Tk()
    root.withdraw()
    Launcher(root).start(force_launcher=args.launcher, iso=args.iso)
    root.mainloop()
