"""Player-one device discovery and local input profiles for the Windows launcher."""

import json
import re
import subprocess
import tkinter as tk
from tkinter import messagebox, ttk


BUTTONS = ("Up", "Down", "Left", "Right", "Cross", "Circle", "Square", "Triangle",
           "L1", "R1", "L2", "R2", "L3", "R3", "Start", "Select")
AXES = ("LeftX", "LeftY", "RightX", "RightY")
DIRECTIONS = tuple(axis + sign for axis in AXES for sign in "-+")
# Physical inputs in the runtime's raylib order. Missing entries retain all aliases.
DEFAULT_KEYS = dict(zip(BUTTONS + DIRECTIONS, (
    (265,), (264,), (263,), (262,), (88, 32), (67,), (90, 320), (86, 321),
    (81,), (69,), (340,), (344,), (341,), (345,), (257,), (258,),
    (65,), (68,), (87,), (83,), (74,), (76,), (73,), (75,),
), strict=True))
DEFAULT_BUTTONS = dict(zip(BUTTONS, (1, 3, 4, 2, 7, 6, 8, 5, 9, 11, 10, 12, 16, 17, 15, 13), strict=True))
DEFAULT_AXES = {name: index for index, name in enumerate(AXES, 1)}
GUID = re.compile(r"[a-fA-F0-9]{32}")


def parse_devices(raw):
    devices = json.loads(raw)
    if not isinstance(devices, list) or len(devices) > 4:
        raise ValueError("Invalid controller list")
    result = {}
    for entry in devices:
        if not isinstance(entry, dict):
            raise ValueError("Invalid controller")
        slot, name, guid = entry.get("slot"), entry.get("name"), entry.get("guid")
        if (type(slot) is not int or not 1 <= slot <= 4 or str(slot) in result
                or not isinstance(name, str) or not isinstance(guid, str)
                or type(entry.get("mapped")) is not bool):
            raise ValueError("Invalid controller entry")
        name = " ".join(name.split())[:80] or "Controller"
        if not GUID.fullmatch(guid):
            raise ValueError("Invalid controller GUID")
        result[str(slot)] = dict(slot=str(slot), name=name, guid=guid.lower(), mapped=entry["mapped"])
    return result


def discover(python, game):
    """Use the verified game backend, never guess GLFW slots from a Windows device list."""
    setup = game.parents[1] / "tools/setup_preview.py"
    response = subprocess.run(
        [str(python), "-B", "-X", "utf8", str(setup), "--root", str(game), "--list-controllers"],
        cwd=game.parents[1], capture_output=True, stdin=subprocess.DEVNULL, check=True,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0), timeout=30,
    )
    return parse_devices(response.stdout.decode("utf-8-sig"))


def resolve(devices, slot, guid):
    """A model GUID is not a serial number. Never silently pick a different slot."""
    device = devices.get(slot)
    if device and device["mapped"] and guid and device["guid"].lower() == guid.lower():
        return device
    return None


class DevicePicker:
    def __init__(self, parent, t, options, scan):
        self.t, self.scan = t, scan
        self.slot = options["controller_slot"]
        self.guid = options.get("controller_guid", "")
        self.name = options.get("controller_name", "")
        self.items = []
        row = ttk.Frame(parent)
        row.pack(fill="x")
        self.combo = ttk.Combobox(row, state="readonly", width=28, font=("Segoe UI", 10))
        self.combo.pack(side="left", fill="x", expand=True)
        self.combo.bind("<<ComboboxSelected>>", self.pick)
        self.combo.bind("<MouseWheel>", lambda event: "break")
        self.button = ttk.Button(row, text=t("refresh"), command=self.refresh, style="Link.TButton")
        self.button.pack(side="right", padx=(6, 0))
        self.hint = ttk.Label(parent, wraplength=round(458 * parent.winfo_fpixels("1i") / 96))
        self.hint.pack(anchor="w", pady=(3, 10))
        self.populate({})

    def pick(self, _event):
        choice = self.items[self.combo.current()]
        if choice is not None:
            self.slot, self.guid, self.name = choice["slot"], choice["guid"], choice["name"]
            if self.items[-1] is None:
                self.items.pop()
                self.combo.configure(values=self.combo.cget("values")[:-1])

    def refresh(self):
        self.button.state(["disabled"])
        self.hint.configure(text=self.t("scanning"))
        self.scan(self)

    def populate(self, devices, error=None):
        if not self.combo.winfo_exists():
            return
        self.button.state(["!disabled"])
        labels = [self.t("automatic")]
        self.items = [dict(slot="auto", guid="", name="")]
        selected = 0
        skipped = []
        for slot in sorted(devices):
            device = devices[slot]
            if not device["mapped"]:
                skipped.append(device["name"])
                continue
            if slot == self.slot and (not self.guid or resolve(devices, slot, self.guid)):
                selected = len(labels)
                self.name, self.guid = device["name"], device["guid"]
            labels.append(f'{device["name"]}   ·   {slot}')
            self.items.append(device)
        if self.slot != "auto" and not selected:
            selected = len(labels)
            labels.append(self.t("unavailable", name=self.name or "Controller", slot=self.slot))
            self.items.append(None)
        self.combo.configure(values=labels)
        self.combo.current(selected)
        if error:
            hint = self.t(error)
        elif skipped:
            hint = self.t("unsupported", devices=", ".join(skipped)[:65])
        else:
            hint = self.t("slot_hint" if devices else "no_devices")
        self.hint.configure(text=hint)


def key_names(english):
    codes = {i: chr(i) for i in (*range(48, 58), *range(65, 91), 39, 44, 45, 46, 47, 59, 61, 91, 92, 93, 96)}
    codes.update({
        32: "Space" if english else "Leertaste", 257: "Enter", 258: "Tab",
        259: "Backspace", 260: "Insert", 261: "Delete", 262: "→", 263: "←", 264: "↓", 265: "↑",
        266: "Page Up", 267: "Page Down", 268: "Home", 269: "End",
        280: "Caps Lock", 281: "Scroll Lock", 282: "Num Lock", 283: "Print Screen", 284: "Pause",
        340: "Shift L", 341: "Ctrl L", 342: "Alt L", 343: "Win L",
        344: "Shift R", 345: "Ctrl R", 346: "Alt R", 347: "Win R", 348: "Menu",
    })
    codes.update({289 + n: f"F{n}" for n in range(1, 13) if n != 11})
    codes.update({320 + i: "Num " + label for i, label in enumerate([*"0123456789", ".", "/", "*", "-", "+", "Enter", "="])})
    return codes


def button_names(english):
    dpad = "D-pad" if english else "Steuerkreuz"
    return dict(enumerate((
        dpad + " ↑", dpad + " →", dpad + " ↓", dpad + " ←",
        "Y / △", "B / ○", "A / ×", "X / □", "LB / L1", "LT / L2", "RB / R1", "RT / R2",
        "Back / Select", "Guide", "Start", "LS / L3", "RS / R3",
    ), 1))


def axis_names(english):
    names = ("Left X", "Left Y", "Right X", "Right Y") if english else ("Links X", "Links Y", "Rechts X", "Rechts Y")
    return {i * sign: label + ("" if sign == 1 else " (−)") for i, label in enumerate(names, 1) for sign in (1, -1)}


def read_bindings(path):
    if not path.exists():
        return {"schema": 1, "keyboard": {}, "gamepad": {}}
    def unique_fields(pairs):
        fields = dict(pairs)
        if len(fields) != len(pairs):
            raise ValueError("Duplicate input binding")
        return fields

    with path.open("rb") as source:
        raw = source.read(4097)
    if len(raw) > 4096:
        raise ValueError("Input profile too large")
    try:
        data = json.loads(raw.decode("utf-8"), object_pairs_hook=unique_fields)
    except RecursionError as exc:
        raise ValueError("Invalid input profile") from exc
    if (not isinstance(data, dict) or data.keys() - {"schema", "keyboard", "gamepad"}
            or type(data.get("schema")) is not int or data["schema"] != 1):
        raise ValueError("Invalid input profile")
    keys = key_names(True)
    for group in ("keyboard", "gamepad"):
        if not isinstance(data.setdefault(group, {}), dict):
            raise ValueError("Invalid binding group")
        for action, code in data[group].items():
            if group == "keyboard":
                valid = action in DEFAULT_KEYS
                allowed = keys
            else:
                valid = action in BUTTONS or action in AXES
                allowed = range(1, 18) if action in BUTTONS else (-4, -3, -2, -1, 1, 2, 3, 4)
            if not valid or (code is not None and (type(code) is not int or code not in allowed)):
                raise ValueError("Invalid input binding")
    return data


def write_bindings(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(".json.tmp")
    temporary.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    temporary.replace(path)


def input_args(path):
    profile = read_bindings(path)
    return ["--input-bindings", str(path)] if profile["keyboard"] or profile["gamepad"] else []


def action_label(action, english):
    if action in BUTTONS[:4]:
        return ("D-pad " if english else "Steuerkreuz ") + "↑↓←→"[BUTTONS.index(action)]
    if action in BUTTONS[4:8] and not english:
        return ("Kreuz", "Kreis", "Quadrat", "Dreieck")[BUTTONS.index(action) - 4]
    if action in BUTTONS:
        return action
    stick = ("Left stick" if english else "Stick L") if action.startswith("Left") else (
        "Right stick" if english else "Stick R")
    if action in AXES:
        return f"{stick} {action[-1]}"
    return stick + " " + {"X-": "←", "X+": "→", "Y-": "↑", "Y+": "↓"}[action[-2:]]


class BindingEditor:
    def __init__(self, parent, path, t):
        self.path, self.t = path, t
        self.window = tk.Toplevel(parent)
        self.window.title(t("controls"))
        # A transient follows its owner into hiding during direct play.
        if parent.state() != "withdrawn":
            self.window.transient(parent)
        self.window.resizable(False, False)
        panel = ttk.Frame(self.window, padding=(18, 14))
        panel.pack(fill="both", expand=True)
        try:
            self.data = read_bindings(path)
        except (OSError, ValueError):
            if not messagebox.askyesno(t("failed"), t("reset_invalid"), parent=self.window):
                self.window.destroy()
                return
            self.data = {"schema": 1, "keyboard": {}, "gamepad": {}}
        tabs = ttk.Frame(panel)
        tabs.pack(fill="x")
        self.tabs = {}
        for group in ("keyboard", "gamepad"):
            button = ttk.Button(tabs, text=t(group), command=lambda mode=group: self.draw(mode))
            button.pack(side="left", padx=(0, 6))
            self.tabs[group] = button
        ttk.Button(tabs, text=t("defaults"), command=self.reset).pack(side="right")
        self.help = ttk.Label(panel)
        self.help.pack(anchor="w", pady=(10, 4))
        self.grid = ttk.Frame(panel)
        self.grid.pack(fill="both", expand=True)
        self.note = ttk.Label(panel, style="Note.TLabel")
        self.note.pack(anchor="w", pady=5)
        buttons = ttk.Frame(panel)
        buttons.pack(fill="x")
        ttk.Button(buttons, text=t("save"), command=self.save, style="Primary.TButton").pack(side="right")
        ttk.Button(buttons, text=t("cancel"), command=self.window.destroy).pack(side="right", padx=8)
        self.window.bind("<Escape>", lambda event: self.window.destroy())
        self.draw("keyboard")
        self.window.update_idletasks()
        self.window.minsize(self.window.winfo_reqwidth(), self.window.winfo_reqheight())
        self.window.grab_set()
        if parent.state() == "withdrawn":
            self.window.lift()
            self.window.focus_force()

    def draw(self, group):
        self.group = group
        for key, tab in self.tabs.items():
            tab.configure(style="Primary.TButton" if key == group else "TButton")
        for widget in self.grid.winfo_children():
            widget.destroy()
        self.help.configure(text=self.t(group + "_hint"))
        keyboard = group == "keyboard"
        actions = BUTTONS + (DIRECTIONS if keyboard else AXES)
        names = key_names(self.t.english) if keyboard else button_names(self.t.english)
        axes = axis_names(self.t.english)
        self.boxes = {}
        for index, action in enumerate(actions):
            column, row = divmod(index, 12)
            offset = 18 if column else 0
            ttk.Label(self.grid, text=action_label(action, self.t.english), width=15).grid(
                row=row, column=column * 2, padx=(offset, 4), sticky="w")
            if keyboard:
                default = " / ".join(names[n] for n in DEFAULT_KEYS[action])
            elif action in AXES:
                default = axes[DEFAULT_AXES[action]]
            else:
                default = names[DEFAULT_BUTTONS[action]]
            choices = {"default": "• " + default, None: self.t("unbound")}
            choices.update(axes if action in AXES else names)
            selected = self.data[group].get(action, "default")
            if keyboard and selected != 299:  # GLFW_KEY_F10 opens the overlay.
                choices.pop(299)
            box = ttk.Combobox(self.grid, state="readonly", values=list(choices.values()),
                               width=18, height=14, font=("Segoe UI", 10))
            box.current(list(choices).index(selected))
            box.grid(row=row, column=column * 2 + 1, pady=2, sticky="ew")
            box.bind("<<ComboboxSelected>>", lambda event, key=action: self.assign(key))
            box.bind("<MouseWheel>", lambda event: "break")
            self.boxes[action] = box, list(choices)
        self.warn_conflicts()

    def assign(self, action):
        box, choices = self.boxes[action]
        code = choices[box.current()]
        if code == "default":
            self.data[self.group].pop(action, None)
        else:
            self.data[self.group][action] = code
        self.warn_conflicts()

    def warn_conflicts(self):
        used = {}
        for action in self.boxes:
            if self.group == "keyboard":
                values = DEFAULT_KEYS[action]
            elif action in AXES:
                values = (DEFAULT_AXES[action],)
            else:
                values = (DEFAULT_BUTTONS[action],)
            if action in self.data[self.group]:
                values = (self.data[self.group][action],)
            for value in values:
                if value is None:
                    continue
                key = (action in AXES, abs(value))
                if key in used:
                    self.note.configure(text=self.t("duplicate", first=action_label(used[key], self.t.english),
                                                    second=action_label(action, self.t.english)))
                    return
                used[key] = action
        self.note.configure(text=self.t("default_hint"))

    def reset(self):
        self.data[self.group].clear()
        self.draw(self.group)

    def save(self):
        try:
            write_bindings(self.path, self.data)
        except OSError as exc:
            messagebox.showerror(self.t("failed"), self.t("setting_error", exc=exc), parent=self.window)
            return
        self.window.destroy()
