#!/usr/bin/env python3
"""GazeGuard settings: a window for choosing how flip_gate protects you, and
for turning the protection on and off.

Only settings that cannot take the gate below the photosensitivity guideline
are offered, and each shows what changing it does. The kernel module checks
every value again, so this window cannot weaken the gate either.

    python3 prevention/flip_gate/gazeguard_settings.py

Needs flip_gate loaded with owner_uid set to your user, so the settings can be
written without root:
    sudo insmod prevention/flip_gate/flip_gate.ko owner_uid=$(id -u)
"""

import json
import math
import os
import re
import subprocess
import tkinter as tk
from tkinter import messagebox, ttk

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
DETECTOR = os.path.join(REPO, "prevention", "detector", "gate_detector")
LUT = os.path.join(REPO, "prevention", "detector", "inverseGammaLUT.bin")
SYS = "/sys/kernel/flip_gate"
CONFIG = os.path.expanduser("~/.config/gazeguard/settings.json")
LOG = os.path.expanduser("~/.config/gazeguard/gate_detector.log")

# Ranges. The kernel enforces the same limits (flip_gate.c); these are only so
# the sliders never offer a value the kernel would refuse.
SPACING_MIN, SPACING_MAX = 170, 1000      # ms; the kernel raises it to the
                                          # guideline floor for the refresh rate
WINDOW_MIN, WINDOW_MAX = 1, 6             # transitions per second; 6 is the guideline
DEADLINE_MIN, DEADLINE_MAX = 15, 100      # ms
DISTANCE_MIN, DISTANCE_MAX = 20, 60       # cm; 60 is the reference distance
REFRESH_MAX_MS = 99                       # what the kernel assumes when the
                                          # refresh rate cannot be read

DEFAULTS = {"mode": "spacing", "spacing_ms": 200, "window_n": 6,
            "deadline_ms": 40, "distance_cm": 60, "high_luminance": False,
            "screen_in_manual": None}

PRESETS = {  # illustrative, not clinical advice
    "Standard (guideline)": {"mode": "spacing", "spacing_ms": 200},
    "More cautious": {"mode": "spacing", "spacing_ms": 333},
    "Most cautious": {"mode": "spacing", "spacing_ms": 500},
}


# ---- screen ------------------------------------------------------------

def detect_screen():
    """Physical size and resolution of the primary display, from xrandr (which
    reads the monitor's EDID). Returns (name, width_px, height_px, width_mm,
    height_mm), or None if the display does not report a size."""
    try:
        out = subprocess.run(["xrandr", "--query"], capture_output=True,
                             text=True, timeout=5).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    best = None
    for line in out.splitlines():
        m = re.match(r"(\S+) connected (primary )?(\d+)x(\d+)\+\d+\+\d+.*?(\d+)mm x (\d+)mm", line)
        if m:
            cand = (m.group(1), int(m.group(3)), int(m.group(4)), int(m.group(5)), int(m.group(6)))
            if m.group(2) or best is None:
                best = cand
    if best and best[3] > 0 and best[4] > 0:
        return best
    return None


def min_flash_area(width_px, height_px, screen_in, distance_cm):
    """The detector's minimum flashing area in pixels: the same formula as
    pixelDensity and minSafeArea in prevention/detector/detector.cpp (25% of a 10 x 7.5
    degree field at the viewing distance), with the same integer inputs."""
    pd = math.sqrt(width_px * width_px + height_px * height_px) / screen_in
    return int(distance_cm * distance_cm * pd * pd * 0.1745 * 0.1309 * 0.25)


# ---- kernel settings ----------------------------------------------------

def module_loaded():
    return os.path.isdir(SYS)


def read_status():
    try:
        with open(os.path.join(SYS, "status")) as f:
            return dict(line.split(None, 1) for line in f if line.strip())
    except OSError:
        return None


def refresh_ms():
    """One refresh period of the display, as the kernel read it on the latest
    flip; the kernel's cautious assumption until then."""
    st = read_status() if module_loaded() else None
    try:
        us = int(st["refresh_us"])
    except (TypeError, KeyError, ValueError):
        us = 0
    return us / 1000 if us else REFRESH_MAX_MS


def write_setting(name, value):
    with open(os.path.join(SYS, name), "w") as f:
        f.write(str(value))


# ---- the window ---------------------------------------------------------

class App:
    def __init__(self, root):
        self.root = root
        self.proc = None
        root.title("GazeGuard - flash protection")
        root.minsize(620, 0)

        self.cfg = dict(DEFAULTS)
        try:
            with open(CONFIG) as f:
                self.cfg.update(json.load(f))
        except (OSError, ValueError):
            pass

        self.screen = detect_screen()
        self.v_mode = tk.StringVar(value=self.cfg["mode"])
        self.v_spacing = tk.IntVar(value=self.cfg["spacing_ms"])
        self.v_window = tk.IntVar(value=self.cfg["window_n"])
        self.v_deadline = tk.IntVar(value=self.cfg["deadline_ms"])
        self.v_distance = tk.IntVar(value=self.cfg["distance_cm"])
        self.v_hl = tk.BooleanVar(value=self.cfg["high_luminance"])
        self.v_manual = tk.StringVar(value=str(self.cfg["screen_in_manual"] or ""))

        pad = {"padx": 10, "pady": 4}
        wrap = 580
        frm = ttk.Frame(root, padding=10)
        frm.pack(fill="both", expand=True)

        # status and on/off
        top = ttk.Frame(frm)
        top.pack(fill="x", **pad)
        self.status = ttk.Label(top, text="", font=("TkDefaultFont", 11, "bold"), wraplength=wrap)
        self.status.pack(side="left", fill="x", expand=True)
        self.btn = ttk.Button(top, text="Turn protection on", command=self.toggle)
        self.btn.pack(side="right")

        # presets
        box = ttk.LabelFrame(frm, text="Quick choice")
        box.pack(fill="x", **pad)
        for name in PRESETS:
            ttk.Button(box, text=name, command=lambda n=name: self.preset(n)).pack(side="left", padx=6, pady=6)
        ttk.Label(box, text="Examples only, not medical advice.", foreground="gray").pack(side="left", padx=6)

        # how flashing is slowed
        box = ttk.LabelFrame(frm, text="How flashing is slowed down")
        box.pack(fill="x", **pad)
        ttk.Radiobutton(box, text="Evenly (recommended): flashes are spread out at a steady, slow rate",
                        variable=self.v_mode, value="spacing", command=self.refresh).pack(anchor="w", padx=6)
        ttk.Radiobutton(box, text="In short bursts: a few flashes at full speed, then the picture holds still",
                        variable=self.v_mode, value="window", command=self.refresh).pack(anchor="w", padx=6)

        self.f_spacing = ttk.Frame(box)
        ttk.Label(self.f_spacing, text="Minimum time between flashes (ms)").pack(anchor="w")
        tk.Scale(self.f_spacing, from_=SPACING_MIN, to=SPACING_MAX, orient="horizontal",
                 resolution=10, variable=self.v_spacing, command=lambda _: self.refresh(),
                 length=wrap).pack(anchor="w")
        self.l_spacing = ttk.Label(self.f_spacing, wraplength=wrap, justify="left")
        self.l_spacing.pack(anchor="w")

        self.f_window = ttk.Frame(box)
        ttk.Label(self.f_window, text="Changes allowed per second").pack(anchor="w")
        tk.Scale(self.f_window, from_=WINDOW_MIN, to=WINDOW_MAX, orient="horizontal",
                 variable=self.v_window, command=lambda _: self.refresh(), length=wrap).pack(anchor="w")
        self.l_window = ttk.Label(self.f_window, wraplength=wrap, justify="left")
        self.l_window.pack(anchor="w")

        # what counts as a flash
        box = ttk.LabelFrame(frm, text="What counts as a flash")
        box.pack(fill="x", **pad)
        self.l_screen = ttk.Label(box, wraplength=wrap, justify="left")
        self.l_screen.pack(anchor="w", padx=6)
        self.f_manual = ttk.Frame(box)
        ttk.Label(self.f_manual, text="Screen size (inches, diagonal):").pack(side="left")
        e = ttk.Entry(self.f_manual, textvariable=self.v_manual, width=6)
        e.pack(side="left", padx=4)
        e.bind("<KeyRelease>", lambda _: self.refresh())
        ttk.Label(box, text="How far you sit from the screen (cm)").pack(anchor="w", padx=6)
        tk.Scale(box, from_=DISTANCE_MIN, to=DISTANCE_MAX, orient="horizontal",
                 variable=self.v_distance, command=lambda _: self.refresh(), length=wrap).pack(anchor="w", padx=6)
        self.l_distance = ttk.Label(box, wraplength=wrap, justify="left")
        self.l_distance.pack(anchor="w", padx=6)
        ttk.Checkbutton(box, text="Also check high-luminance transitions (flashes between bright shades)",
                        variable=self.v_hl, command=self.refresh).pack(anchor="w", padx=6, pady=(6, 0))
        self.l_hl = ttk.Label(box, wraplength=wrap, justify="left")
        self.l_hl.pack(anchor="w", padx=6)

        # responsiveness
        box = ttk.LabelFrame(frm, text="Responsiveness")
        box.pack(fill="x", **pad)
        ttk.Label(box, text="Longest a frame may wait to be checked (ms)").pack(anchor="w", padx=6)
        tk.Scale(box, from_=DEADLINE_MIN, to=DEADLINE_MAX, orient="horizontal",
                 variable=self.v_deadline, command=lambda _: self.refresh(), length=wrap).pack(anchor="w", padx=6)
        self.l_deadline = ttk.Label(box, wraplength=wrap, justify="left")
        self.l_deadline.pack(anchor="w", padx=6)

        # fixed
        box = ttk.LabelFrame(frm, text="Always on (cannot be changed)")
        box.pack(fill="x", **pad)
        ttk.Label(box, wraplength=wrap, justify="left", text=(
            "- A frame that cannot be checked in time is treated as a flash, so a slow "
            "check can cause a pause but never lets a flash through.\n"
            "- No pause lasts longer than about 1 second, so the screen cannot freeze.\n"
            "- Nothing here can make detection less strict than the photosensitivity "
            "guideline (WCAG 2.3.1).")).pack(anchor="w", padx=6, pady=4)

        bottom = ttk.Frame(frm)
        bottom.pack(fill="x", **pad)
        ttk.Button(bottom, text="Apply", command=self.apply).pack(side="right")
        self.note = ttk.Label(bottom, text="", foreground="gray", wraplength=wrap - 80)
        self.note.pack(side="left")

        root.protocol("WM_DELETE_WINDOW", self.on_close)
        self.refresh()
        self.poll()

    # -- helpers --

    def screen_inches(self):
        """Diagonal in whole inches, rounded up: a smaller figure would make
        pixels look denser and flashes smaller, so rounding up is the safe
        direction. The detector takes whole inches.

        A detected size is rounded up only past its measurement error. EDID
        reports whole millimetres, which puts up to ~0.06 in on the diagonal,
        so a 27-inch panel reporting 598 x 336 mm (27.005 in) stays 27. An
        entered size is always rounded up."""
        if self.screen:
            _, _, _, wmm, hmm = self.screen
            return math.ceil(math.hypot(wmm, hmm) / 25.4 - 0.06)
        try:
            v = float(self.v_manual.get())
            return math.ceil(v - 1e-9) if 5 <= v <= 150 else None
        except ValueError:
            return None

    def resolution(self):
        if self.screen:
            return self.screen[1], self.screen[2]
        return 1920, 1080

    # -- live explanations --

    def refresh(self):
        s = self.v_spacing.get()
        steady = 1000 / s
        worst = int((1000 + refresh_ms()) / s) + 1
        self.l_spacing.config(text=(
            f"Flashing content: about {steady:.1f} changes per second get through "
            f"({steady / 2:.1f} flashes), and never more than {min(worst, 6)} changes in any "
            f"one second. Higher is safer, but flashing video looks choppier. Ordinary "
            f"video is only slowed if two scene cuts come closer together than {s} ms. "
            f"Longest pause: {s} ms."))
        n = self.v_window.get()
        self.l_window.config(text=(
            f"Up to {n} changes ({n / 2:g} flashes) in any one second play at full speed. "
            f"After that the picture holds still until a second has passed, so pauses can "
            f"last up to about 1 second. Lower is safer, but the pauses get longer."))
        if self.v_mode.get() == "spacing":
            self.f_window.pack_forget()
            self.f_spacing.pack(fill="x", padx=6, pady=4)
        else:
            self.f_spacing.pack_forget()
            self.f_window.pack(fill="x", padx=6, pady=4)

        inches = self.screen_inches()
        if self.screen:
            name, w, h, wmm, hmm = self.screen
            self.f_manual.pack_forget()
            self.l_screen.config(text=(
                f"Screen: {name}, {w} x {h}, {wmm} x {hmm} mm "
                f"({math.hypot(wmm, hmm) / 25.4:.1f} in), detected automatically."))
        else:
            self.f_manual.pack(anchor="w", padx=6)
            self.l_screen.config(text=(
                "This display does not report its size. Enter the diagonal; if unsure, "
                "err on the large side, which makes detection more sensitive."))
        d = self.v_distance.get()
        if inches:
            w, h = self.resolution()
            area = min_flash_area(w, h, inches, d)
            self.l_distance.config(text=(
                f"At {d} cm, a flash covering {100 * area / (w * h):.1f}% of the screen "
                f"({area:,} pixels) or more counts. Closer is stricter: flashes take up more of "
                f"your view, so smaller ones count. Use your real distance or closer; farther "
                f"than 60 cm is not offered, as it would make detection less strict."))
        else:
            self.l_distance.config(text="Enter the screen size to see the flash area.")
        self.l_hl.config(text=(
            "For HDR or very bright displays. The guideline judges flashes between bright "
            "shades by contrast instead: on, these are checked as well; off, only the "
            "standard rule applies." if self.v_hl.get() else
            "Off: only the standard rule applies. Turn on for HDR or very bright displays, "
            "where the guideline also judges flashes between bright shades."))
        t = self.v_deadline.get()
        self.l_deadline.config(text=(
            f"Every frame waits up to {t} ms for its check. Lower means less delay on every "
            f"frame, but checks that miss the limit count as flashes, so you may see more "
            f"pauses. Higher means fewer pauses, but more delay. Your protection is the "
            f"same either way."))

    # -- actions --

    def preset(self, name):
        p = PRESETS[name]
        self.v_mode.set(p["mode"])
        self.v_spacing.set(p["spacing_ms"])
        self.refresh()
        self.note.config(text=f'"{name}" selected. Press Apply to use it.')

    def settings(self):
        return {"mode": self.v_mode.get(), "spacing_ms": self.v_spacing.get(),
                "window_n": self.v_window.get(), "deadline_ms": self.v_deadline.get(),
                "distance_cm": self.v_distance.get(), "high_luminance": self.v_hl.get(),
                "screen_in_manual": None if self.screen else self.v_manual.get() or None}

    def apply(self):
        cfg = self.settings()
        os.makedirs(os.path.dirname(CONFIG), exist_ok=True)
        with open(CONFIG, "w") as f:
            json.dump(cfg, f, indent=2)
        detector_changed = any(cfg[k] != self.cfg.get(k) for k in
                               ("distance_cm", "high_luminance", "screen_in_manual"))
        self.cfg = cfg
        if not module_loaded():
            self.note.config(text="Saved. The protection module is not loaded, so nothing else changed.")
            return
        try:
            for k in ("mode", "spacing_ms", "window_n", "deadline_ms"):
                write_setting(k, cfg[k])
        except PermissionError:
            messagebox.showerror("GazeGuard", "Saved, but the settings could not be applied: the "
                                 "module was not loaded for your user. Ask an administrator to load "
                                 f"it with owner_uid={os.getuid()}.")
            return
        except OSError as e:
            messagebox.showerror("GazeGuard", f"The module refused a setting: {e}")
            return
        if detector_changed and self.running():
            self.stop()
            self.start()
            self.note.config(text="Applied. Protection restarted to use the new flash settings.")
        else:
            self.note.config(text="Applied.")

    def running(self):
        return self.proc is not None and self.proc.poll() is None

    def start(self):
        if not module_loaded():
            messagebox.showerror("GazeGuard", "The protection module is not loaded. Ask an "
                                 "administrator to run:\n\nsudo insmod prevention/flip_gate/flip_gate.ko "
                                 f"owner_uid={os.getuid()}")
            return
        inches = self.screen_inches()
        if not inches:
            messagebox.showerror("GazeGuard", "Enter the screen size first.")
            return
        if not os.access(DETECTOR, os.X_OK):
            messagebox.showerror("GazeGuard", f"{DETECTOR} is missing. Build it with: make -C prevention/flip_gate")
            return
        args = [DETECTOR, "-size", str(inches), "-d", str(self.v_distance.get()), "-lut", LUT]
        if self.v_hl.get():
            args.append("-HDR")
        os.makedirs(os.path.dirname(LOG), exist_ok=True)
        log = open(LOG, "w")
        self.proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=log,
                                     stderr=subprocess.STDOUT, cwd=REPO)

    def stop(self):
        if not self.running():
            return
        try:
            self.proc.stdin.write(b"\n")        # the detector stops on Enter
            self.proc.stdin.flush()
            self.proc.wait(timeout=3)
        except (OSError, subprocess.TimeoutExpired):
            self.proc.terminate()
            self.proc.wait(timeout=3)

    def toggle(self):
        if self.running():
            self.stop()
        else:
            self.apply()
            self.start()
        self.poll(reschedule=False)

    def poll(self, reschedule=True):
        st = read_status() if module_loaded() else None
        if not module_loaded():
            text = "Protection module not loaded."
        elif self.running() and st and st.get("detector", "").strip() == "attached":
            ok = int(st.get("ok", 0)); late = int(st.get("late", 0)); paced = int(st.get("paced", 0))
            text = (f"Protection ON - {ok:,} frames checked, {paced:,} slowed down"
                    + (f", {late:,} too late (treated as flashes)" if late else ""))
        elif self.running():
            text = "Starting protection..."
        else:
            text = "Protection OFF - frames are shown without being checked."
        self.status.config(text=text)
        self.btn.config(text="Turn protection off" if self.running() else "Turn protection on")
        if reschedule:
            self.root.after(1000, self.poll)

    def on_close(self):
        if self.running() and not messagebox.askyesno(
                "GazeGuard", "Closing this window turns protection off. Close anyway?"):
            return
        self.stop()
        self.root.destroy()


if __name__ == "__main__":
    root = tk.Tk()
    App(root)
    root.mainloop()
