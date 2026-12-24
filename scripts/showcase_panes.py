#!/usr/bin/env python3
"""Responsive, video-ready terminal panes for the Hyprflip showcase demo.

Subcommands:
  fetch  Centered, resize-adaptive fastfetch hero with crisp logo, live specs
         and bold ANSI color swatches. Adapts cleanly when Hyprflip unfolds
         the card from full width to half width.
  viz    30 fps synchronized-output oversized block clock, smooth spectrum
         equalizer (audio-reactive via PipeWire when audio plays, gently
         breathing multi-harmonic wave when silent) and live CPU/RAM pulse.
"""
from __future__ import annotations

import argparse
from collections import deque
import json
import math
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess
import sys
import threading
import time


ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[ -/]*[@-~]")
SYNC_START = "\x1b[?2026h"
SYNC_END = "\x1b[?2026l"
ALT_ON = "\x1b[?1049h\x1b[?25l"
ALT_OFF = "\x1b[?25h\x1b[?1049l"
RESET = "\x1b[0m"


def visible_len(text: str) -> int:
    return len(ANSI_RE.sub("", text))


def hex_to_rgb(value: str, fallback: tuple[int, int, int] = (128, 128, 128)) -> tuple[int, int, int]:
    raw = (value or "").strip().lstrip("#")
    if len(raw) == 6:
        try:
            return int(raw[0:2], 16), int(raw[2:4], 16), int(raw[4:6], 16)
        except ValueError:
            pass
    return fallback


def fg_rgb(rgb: tuple[int, int, int], bold: bool = False) -> str:
    r, g, b = rgb
    prefix = "1;" if bold else ""
    return f"\x1b[{prefix}38;2;{r};{g};{b}m"


def bg_rgb(rgb: tuple[int, int, int]) -> str:
    r, g, b = rgb
    return f"\x1b[48;2;{r};{g};{b}m"


def lerp_rgb(a: tuple[int, int, int], b: tuple[int, int, int], t: float) -> tuple[int, int, int]:
    t = max(0.0, min(1.0, t))
    return (
        int(round(a[0] + (b[0] - a[0]) * t)),
        int(round(a[1] + (b[1] - a[1]) * t)),
        int(round(a[2] + (b[2] - a[2]) * t)),
    )


def load_palette(path: Path | None) -> dict:
    default = {
        "name": "hyprflip-dark",
        "mode": "dark",
        "background": "#151922",
        "darker_background": "#10141c",
        "foreground": "#e6edf3",
        "muted": "#7d8899",
        "accent": "#58a6ff",
        "red": "#f7768e",
        "green": "#73daca",
        "yellow": "#e0af68",
        "blue": "#7aa2f7",
        "magenta": "#bb9af7",
        "cyan": "#2ac3de",
        "bright_red": "#ff7a93",
        "bright_green": "#9ece6a",
        "bright_yellow": "#f2cc8f",
        "bright_blue": "#89b4fa",
        "bright_magenta": "#cba6f7",
        "bright_cyan": "#7dcfff",
    }
    if path and path.exists():
        try:
            data = json.loads(path.read_text())
            default.update({k: v for k, v in data.items() if v})
        except (OSError, json.JSONDecodeError):
            pass
    return default


def term_size() -> tuple[int, int]:
    size = shutil.get_terminal_size((96, 30))
    return max(20, size.columns), max(10, size.lines)


# ---------------------------------------------------------------------------
# Fastfetch Hero Pane
# ---------------------------------------------------------------------------

HYPR_LOGO = [
    "  ▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄▄  ",
    "  ████▀▀▀▀▀▀▀████▀▀▀▀▀▀▀████  ",
    "  ████       ████       ████  ",
    "  ████   ████████████   ████  ",
    "  ████   ████    ████   ████  ",
    "  ███████████    ███████████  ",
    "  ████   ████    ████   ████  ",
    "  ████   ████████████   ████  ",
    "  ████       ████       ████  ",
    "  ████▄▄▄▄▄▄▄████▄▄▄▄▄▄▄████  ",
    "  ▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀  ",
]

COMPACT_LOGO = [
    "████████████████████",
    "███      ██      ███",
    "███  ██████████  ███",
    "███  ██      ██  ███",
    "███████      ███████",
    "███  ██      ██  ███",
    "███  ██████████  ███",
    "███      ██      ███",
    "████████████████████",
]


def load_ascii_logo(logo_path: Path | None) -> list[str]:
    candidates = []
    if logo_path:
        candidates.append(logo_path)
    candidates.extend([
        Path("/usr/share/omarchy/icon.txt"),
        Path.home() / ".config/omarchy/branding/about.txt",
    ])
    for candidate in candidates:
        if candidate.is_file():
            try:
                lines = [line.rstrip("\r\n") for line in candidate.read_text(errors="replace").splitlines()]
                while lines and not lines[0].strip():
                    lines.pop(0)
                while lines and not lines[-1].strip():
                    lines.pop()
                if lines:
                    width = max(len(line) for line in lines)
                    return [line.ljust(width) for line in lines]
            except OSError:
                continue
    return HYPR_LOGO


def scale_logo(lines: list[str], target_w: int, target_h: int) -> list[str]:
    """Nearest-neighbor block downsample for crisp geometric ASCII emblems."""
    src_h = len(lines)
    src_w = max((len(line) for line in lines), default=1)
    if src_w <= target_w and src_h <= target_h:
        return lines
    # Prefer exact 1:2 integer reduction when it fits (keeps geometric logos razor-sharp).
    if src_w // 2 <= target_w and src_h // 2 <= target_h and src_w >= 24 and src_h >= 12:
        dst_w, dst_h = src_w // 2, src_h // 2
    else:
        scale = min(target_w / src_w, target_h / src_h)
        dst_w = max(12, int(round(src_w * scale)))
        dst_h = max(6, int(round(src_h * scale)))
    padded = [line.ljust(src_w) for line in lines]
    out: list[str] = []
    for y in range(dst_h):
        sy = min(src_h - 1, int(y * src_h / dst_h))
        row_chars = []
        for x in range(dst_w):
            sx = min(src_w - 1, int(x * src_w / dst_w))
            ch = padded[sy][sx]
            row_chars.append("█" if ch != " " else " ")
        out.append("".join(row_chars))
    return out


def probe_fastfetch(theme_name: str) -> dict[str, str]:
    """Collect real live system facts via fastfetch JSON (with fast fallbacks)."""
    info = {
        "os": "Omarchy Linux",
        "wm": "Hyprland · Hyprflip",
        "kernel": "",
        "cpu": "",
        "gpu": "",
        "display": "",
        "memory": "",
        "uptime": "",
        "theme": theme_name,
        "host": os.uname().nodename,
    }
    try:
        proc = subprocess.run(
            [
                "fastfetch",
                "--format",
                "json",
                "--structure",
                "OS:Kernel:WM:CPU:GPU:Display:Memory:Uptime",
            ],
            capture_output=True,
            text=True,
            timeout=4,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            modules = json.loads(proc.stdout)
            gpus: list[str] = []
            for mod in modules:
                mtype = mod.get("type", "")
                res = mod.get("result")
                if not res:
                    continue
                if mtype == "OS" and isinstance(res, dict):
                    pretty = res.get("prettyName") or res.get("name") or ""
                    if pretty:
                        info["os"] = pretty
                elif mtype == "Kernel" and isinstance(res, dict):
                    rel = res.get("release") or ""
                    if rel:
                        info["kernel"] = f"Linux {rel}"
                elif mtype == "WM" and isinstance(res, dict):
                    name = res.get("prettyName") or res.get("processName") or "Hyprland"
                    ver = res.get("version") or ""
                    info["wm"] = f"{name} {ver}".strip() + " · Hyprflip"
                elif mtype == "CPU" and isinstance(res, dict):
                    name = (res.get("cpu") or "").strip()
                    name = re.sub(r"\b(AMD|Intel\(R\)|Core\(TM\)|Processor|\d+-Core)\b", "", name)
                    name = re.sub(r"\s+", " ", name).strip()
                    cores = res.get("cores", {}).get("logical") or res.get("cores", {}).get("online")
                    if name:
                        info["cpu"] = f"{name} ({cores})" if cores else name
                elif mtype == "GPU" and isinstance(res, list):
                    for g in res:
                        gname = (g.get("name") or "").strip()
                        if gname:
                            gpus.append(gname)
                elif mtype == "Display" and isinstance(res, list) and res:
                    primary = next((d for d in res if d.get("primary")), res[0])
                    out = primary.get("output") or {}
                    w, h = out.get("width"), out.get("height")
                    hz = out.get("refreshRate")
                    if w and h:
                        hz_str = f" @ {int(round(hz))}Hz" if hz else ""
                        info["display"] = f"{w}×{h}{hz_str}"
                elif mtype == "Memory" and isinstance(res, dict):
                    used = res.get("used") or 0
                    total = res.get("total") or 0
                    if total > 0:
                        gib = 1024 ** 3
                        pct = int(round(100 * used / total))
                        info["memory"] = f"{used / gib:.1f} / {total / gib:.0f} GiB ({pct}%)"
                elif mtype == "Uptime" and isinstance(res, dict):
                    ms = res.get("uptime") or 0
                    mins = int(ms // 60000)
                    days, rem = divmod(mins, 1440)
                    hrs, mins = divmod(rem, 60)
                    if days:
                        info["uptime"] = f"{days}d {hrs}h {mins}m"
                    elif hrs:
                        info["uptime"] = f"{hrs}h {mins}m"
                    else:
                        info["uptime"] = f"{mins}m"
            if gpus:
                # Prefer discrete GPU (RTX/Radeon RX/Arc) over integrated iGPU.
                discrete = next(
                    (g for g in gpus if any(tok in g for tok in ("RTX", "GTX", "RX ", "Arc ", "Pro "))),
                    gpus[-1],
                )
                discrete = re.sub(r"^(NVIDIA|AMD)\s+", "", discrete).strip()
                info["gpu"] = discrete
    except (OSError, subprocess.SubprocessError, json.JSONDecodeError):
        pass

    # Prefer Omarchy's own version string when present.
    if shutil.which("omarchy-version"):
        try:
            ver = subprocess.run(
                ["omarchy-version"], capture_output=True, text=True, timeout=2
            ).stdout.strip()
            if ver:
                info["os"] = f"Omarchy {ver}"
        except (OSError, subprocess.SubprocessError):
            pass
    elif Path("/usr/share/omarchy/version").is_file():
        try:
            ver = Path("/usr/share/omarchy/version").read_text().strip()
            if ver:
                info["os"] = f"Omarchy {ver}"
        except OSError:
            pass
    if not info["kernel"]:
        info["kernel"] = f"Linux {os.uname().release}"
    if not info["memory"]:
        used_g, total_g, pct = read_memory_stats()
        if total_g > 0:
            info["memory"] = f"{used_g:.1f} / {total_g:.0f} GiB ({pct}%)"
    return info


def read_memory_stats() -> tuple[float, float, int]:
    mem: dict[str, int] = {}
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            parts = line.split()
            if len(parts) >= 2:
                mem[parts[0].rstrip(":")] = int(parts[1])
    except OSError:
        return 0.0, 0.0, 0
    total = mem.get("MemTotal", 0)
    avail = mem.get("MemAvailable", mem.get("MemFree", 0))
    if total <= 0:
        return 0.0, 0.0, 0
    used = max(0, total - avail)
    gib = 1024 * 1024
    return used / gib, total / gib, int(round(100 * used / total))


def read_uptime_short() -> str:
    try:
        secs = int(float(Path("/proc/uptime").read_text().split()[0]))
        mins = secs // 60
        days, rem = divmod(mins, 1440)
        hrs, mins = divmod(rem, 60)
        if days:
            return f"{days}d {hrs}h"
        if hrs:
            return f"{hrs}h {mins:02d}m"
        return f"{mins}m"
    except OSError:
        return ""


def truncate_plain(text: str, width: int) -> str:
    if width <= 0:
        return ""
    if len(text) <= width:
        return text
    if width == 1:
        return "…"
    return text[: width - 1] + "…"


def render_fetch_frame(
    cols: int,
    rows: int,
    info: dict[str, str],
    raw_logo: list[str],
    palette: dict,
) -> str:
    accent = hex_to_rgb(palette["accent"])
    fg = hex_to_rgb(palette["foreground"])
    muted = hex_to_rgb(palette["muted"])
    green = hex_to_rgb(palette["green"])
    blue = hex_to_rgb(palette["blue"])
    cyan = hex_to_rgb(palette["cyan"])
    magenta = hex_to_rgb(palette["magenta"])
    yellow = hex_to_rgb(palette["yellow"])
    red = hex_to_rgb(palette["red"])

    # Refresh dynamic memory & uptime on every render so values stay real & live.
    used_g, total_g, mem_pct = read_memory_stats()
    if total_g > 0:
        info["memory"] = f"{used_g:.1f} / {total_g:.0f} GiB ({mem_pct}%)"
    up = read_uptime_short()
    if up:
        info["uptime"] = up

    swatches_primary = [
        hex_to_rgb(palette["accent"]),
        hex_to_rgb(palette["red"]),
        hex_to_rgb(palette["green"]),
        hex_to_rgb(palette["yellow"]),
        hex_to_rgb(palette["blue"]),
        hex_to_rgb(palette["magenta"]),
        hex_to_rgb(palette["cyan"]),
        hex_to_rgb(palette["foreground"]),
    ]
    swatches_bright = [
        hex_to_rgb(palette["muted"]),
        hex_to_rgb(palette["bright_red"]),
        hex_to_rgb(palette["bright_green"]),
        hex_to_rgb(palette["bright_yellow"]),
        hex_to_rgb(palette["bright_blue"]),
        hex_to_rgb(palette["bright_magenta"]),
        hex_to_rgb(palette["bright_cyan"]),
        hex_to_rgb(palette["accent"]),
    ]

    def swatch_row(colors: list[tuple[int, int, int]], block_w: int) -> str:
        block = "█" * block_w
        return "".join(f"{fg_rgb(c)}{block}" for c in colors) + RESET

    spec_rows = [
        ("OS", info["os"], blue),
        ("WM", info["wm"], cyan),
        ("Kernel", info["kernel"], blue),
        ("CPU", info["cpu"], green),
        ("GPU", info["gpu"], green),
        ("Display", info["display"], cyan),
        ("Memory", info["memory"], magenta),
        ("Theme", info["theme"], yellow),
        ("Uptime", info["uptime"], magenta),
    ]
    spec_rows = [(k, v, c) for k, v, c in spec_rows if v]

    def build_spec_lines(max_w: int, compact: bool = False) -> list[str]:
        out: list[str] = []
        title = f"{info['host']}"
        tag = "OMARCHY"
        rule_w = max(14, min(max_w, 44 if not compact else max_w))
        header_gap = max(1, rule_w - len(title) - len(tag))
        out.append(
            f"{fg_rgb(accent, bold=True)}{title}{RESET}"
            + (" " * header_gap)
            + f"{fg_rgb(muted, bold=True)}{tag}{RESET}"
        )
        out.append(f"{fg_rgb(muted)}{'━' * rule_w}{RESET}")
        out.append("")

        key_w = 7 if not compact else 6
        val_w = max(8, rule_w - key_w - 3)
        rows_to_show = spec_rows if not compact else spec_rows[:7]
        for label, value, color in rows_to_show:
            k_str = truncate_plain(label, key_w).ljust(key_w)
            v_str = truncate_plain(value, val_w)
            out.append(
                f"{fg_rgb(color, bold=True)}{k_str}{RESET}"
                f"{fg_rgb(muted)} │ {RESET}"
                f"{fg_rgb(fg)}{v_str}{RESET}"
            )

        out.append("")
        # Memory bar pill for instant visual readability even when shrunk down.
        bar_w = max(10, min(26, rule_w - 11))
        filled = int(round(bar_w * mem_pct / 100.0))
        bar = (
            f"{fg_rgb(accent)}{'█' * filled}"
            f"{fg_rgb(muted)}{'░' * max(0, bar_w - filled)}{RESET}"
        )
        out.append(
            f"{fg_rgb(muted, bold=True)}RAM    {RESET} {bar} {fg_rgb(fg, bold=True)}{mem_pct:2d}%{RESET}"
        )
        out.append("")
        block_w = 4 if rule_w >= 34 else (3 if rule_w >= 26 else 2)
        out.append(swatch_row(swatches_primary, block_w))
        out.append(swatch_row(swatches_bright, block_w))
        return out

    # Decide layout mode based on terminal geometry (handles folded & unfolded!).
    side_by_side = cols >= 78 and rows >= 17
    content_lines: list[str] = []

    if side_by_side:
        gap = 5 if cols >= 90 else 3
        logo_max_w = min(40, max(20, int(cols * 0.36)))
        logo_max_h = min(19, max(11, rows - 6))
        logo = scale_logo(raw_logo, logo_max_w, logo_max_h)
        logo_w = max(len(line) for line in logo)
        spec_max_w = max(24, min(46, cols - logo_w - gap - 6))
        specs = build_spec_lines(spec_max_w, compact=False)

        # Color the logo with a sleek subtle top-to-bottom theme gradient.
        colored_logo: list[str] = []
        lh = max(1, len(logo) - 1)
        for i, line in enumerate(logo):
            t = i / lh
            col_rgb = lerp_rgb(accent, cyan, t * 0.65)
            colored_logo.append(f"{fg_rgb(col_rgb, bold=True)}{line}{RESET}")

        total_h = max(len(colored_logo), len(specs))
        logo_pad_top = (total_h - len(colored_logo)) // 2
        spec_pad_top = (total_h - len(specs)) // 2
        empty_logo = " " * logo_w

        for i in range(total_h):
            li = i - logo_pad_top
            si = i - spec_pad_top
            l_part = colored_logo[li] if 0 <= li < len(colored_logo) else empty_logo
            s_part = specs[si] if 0 <= si < len(specs) else ""
            content_lines.append(f"{l_part}{' ' * gap}{s_part}")
    else:
        # Stacked / compact unfolded layout: never wraps, stays bold and clean.
        spec_w = max(18, min(cols - 4, 40))
        specs = build_spec_lines(spec_w, compact=(rows < 24 or cols < 38))
        avail_logo_h = rows - len(specs) - 3
        if avail_logo_h >= 8:
            logo = scale_logo(raw_logo, min(spec_w, 30), min(13, avail_logo_h))
            lh = max(1, len(logo) - 1)
            for i, line in enumerate(logo):
                col_rgb = lerp_rgb(accent, cyan, (i / lh) * 0.65)
                content_lines.append(f"{fg_rgb(col_rgb, bold=True)}{line}{RESET}")
            content_lines.append("")
        content_lines.extend(specs)

    block_w = max((visible_len(line) for line in content_lines), default=0)
    pad_left = max(0, (cols - block_w) // 2)
    pad_top = max(0, (rows - len(content_lines)) // 2)

    buf = [SYNC_START, "\x1b[H\x1b[2J"]
    for idx, line in enumerate(content_lines):
        row_num = pad_top + idx + 1
        if 1 <= row_num <= rows:
            buf.append(f"\x1b[{row_num};{pad_left + 1}H{line}{RESET}")
    buf.append(SYNC_END)
    return "".join(buf)


def run_fetch(palette: dict, logo_path: Path | None) -> int:
    raw_logo = load_ascii_logo(logo_path)
    info = probe_fastfetch(palette.get("name", "Omarchy"))
    running = True
    dirty = True

    def on_stop(signum, frame):
        nonlocal running
        running = False

    def on_resize(signum, frame):
        nonlocal dirty
        dirty = True

    signal.signal(signal.SIGINT, on_stop)
    signal.signal(signal.SIGTERM, on_stop)
    signal.signal(signal.SIGWINCH, on_resize)

    sys.stdout.write(ALT_ON)
    sys.stdout.flush()
    last_refresh = 0.0
    last_size = (0, 0)
    try:
        while running:
            now = time.monotonic()
            size = term_size()
            if dirty or size != last_size or (now - last_refresh) >= 4.0:
                dirty = False
                last_size = size
                last_refresh = now
                frame = render_fetch_frame(size[0], size[1], info, raw_logo, palette)
                sys.stdout.write(frame)
                sys.stdout.flush()
            time.sleep(0.08)
    finally:
        sys.stdout.write(RESET + ALT_OFF)
        sys.stdout.flush()
    return 0


# ---------------------------------------------------------------------------
# Bold Block Clock + Live Spectrum Visualizer + Telemetry Pulse Pane
# ---------------------------------------------------------------------------

BIG_DIGITS: dict[str, list[str]] = {
    "0": ["█████", "█   █", "█   █", "█   █", "█████"],
    "1": ["  ██ ", " ███ ", "  ██ ", "  ██ ", "█████"],
    "2": ["█████", "    █", "█████", "█    ", "█████"],
    "3": ["█████", "    █", "█████", "    █", "█████"],
    "4": ["█   █", "█   █", "█████", "    █", "    █"],
    "5": ["█████", "█    ", "█████", "    █", "█████"],
    "6": ["█████", "█    ", "█████", "█   █", "█████"],
    "7": ["█████", "    █", "   █ ", "  █  ", "  █  "],
    "8": ["█████", "█   █", "█████", "█   █", "█████"],
    "9": ["█████", "█   █", "█████", "    █", "█████"],
    ":": ["     ", "  █  ", "     ", "  █  ", "     "],
}

COMPACT_DIGITS: dict[str, list[str]] = {
    "0": ["███", "█ █", "█ █", "█ █", "███"],
    "1": [" ██", "  █", "  █", "  █", "  █"],
    "2": ["███", "  █", "███", "█  ", "███"],
    "3": ["███", "  █", "███", "  █", "███"],
    "4": ["█ █", "█ █", "███", "  █", "  █"],
    "5": ["███", "█  ", "███", "  █", "███"],
    "6": ["███", "█  ", "███", "█ █", "███"],
    "7": ["███", "  █", "  █", "  █", "  █"],
    "8": ["███", "█ █", "███", "█ █", "███"],
    "9": ["███", "█ █", "███", "  █", "███"],
    ":": ["   ", " █ ", "   ", " █ ", "   "],
}

SUB_BLOCKS = [" ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"]


class CpuSampler:
    def __init__(self) -> None:
        self.prev_total = 0
        self.prev_idle = 0
        self.value = 0.0
        self.sample()

    def sample(self) -> float:
        try:
            parts = Path("/proc/stat").read_text().splitlines()[0].split()[1:]
            nums = [int(x) for x in parts[:8]]
            idle = nums[3] + (nums[4] if len(nums) > 4 else 0)
            total = sum(nums)
            if self.prev_total:
                dt = total - self.prev_total
                di = idle - self.prev_idle
                if dt > 0:
                    self.value = max(0.0, min(100.0, 100.0 * (1.0 - di / dt)))
            self.prev_total = total
            self.prev_idle = idle
        except (OSError, IndexError, ValueError):
            pass
        return self.value


class AudioSpectrumTap:
    """Optional non-blocking PipeWire/PulseAudio monitor tap for live bars."""

    def __init__(self, bands: int = 24) -> None:
        self.bands = bands
        self.levels = [0.0] * bands
        self.active = False
        self.stop_event = threading.Event()
        self.lock = threading.Lock()
        self.proc: subprocess.Popen[bytes] | None = None
        self.thread: threading.Thread | None = None

    def start(self) -> None:
        if not shutil.which("parec"):
            return
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def stop(self) -> None:
        self.stop_event.set()
        with self.lock:
            proc = self.proc
        if proc is not None:
            if proc.poll() is None:
                try:
                    proc.terminate()
                except OSError:
                    pass
            try:
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                try:
                    proc.kill()
                    proc.wait(timeout=1)
                except OSError:
                    pass

    def _run(self) -> None:
        # Read 16 kHz mono s16le from default monitor sink if available.
        cmd = [
            "parec",
            "--format=s16le",
            "--channels=1",
            "--rate=16000",
            "--latency-msec=30",
        ]
        # Try to pick the default sink's .monitor explicitly when pactl exists.
        if shutil.which("pactl"):
            try:
                out = subprocess.run(
                    ["pactl", "get-default-sink"],
                    capture_output=True,
                    text=True,
                    timeout=1.5,
                )
                sink = out.stdout.strip()
                if sink:
                    cmd.extend(["-d", f"{sink}.monitor"])
            except (OSError, subprocess.SubprocessError):
                pass
        if self.stop_event.is_set():
            return
        try:
            proc = subprocess.Popen(
                cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL
            )
        except OSError:
            return
        with self.lock:
            self.proc = proc
        if self.stop_event.is_set():
            try:
                proc.terminate()
                proc.wait(timeout=1)
            except (OSError, subprocess.TimeoutExpired):
                pass
            if proc.stdout is not None:
                proc.stdout.close()
            return

        # Precompute Goertzel coefficients for logarithmically spaced bands (65 Hz .. 6500 Hz).
        sample_rate = 16000.0
        n_samples = 256
        freqs = [65.0 * ((6500.0 / 65.0) ** (i / max(1, self.bands - 1))) for i in range(self.bands)]
        coeffs = [2.0 * math.cos(2.0 * math.pi * f / sample_rate) for f in freqs]
        window = [0.5 - 0.5 * math.cos(2.0 * math.pi * i / (n_samples - 1)) for i in range(n_samples)]
        buf_bytes = n_samples * 2
        quiet_frames = 0

        assert proc.stdout is not None
        try:
            while not self.stop_event.is_set():
                raw = proc.stdout.read(buf_bytes)
                if len(raw) < buf_bytes:
                    break
                samples = [s / 32768.0 for s in struct.unpack(f"<{n_samples}h", raw)]
                rms = math.sqrt(sum(s * s for s in samples) / n_samples)
                if rms < 0.012:
                    quiet_frames += 1
                    if quiet_frames > 14:
                        with self.lock:
                            self.active = False
                    continue
                quiet_frames = 0
                windowed = [samples[i] * window[i] for i in range(n_samples)]
                mags = []
                for coeff in coeffs:
                    s0 = s1 = s2 = 0.0
                    for x in windowed:
                        s0 = x + coeff * s1 - s2
                        s2 = s1
                        s1 = s0
                    power = max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)
                    amp = math.sqrt(power) / (n_samples * 0.08)
                    mags.append(min(1.0, math.pow(amp, 0.55)))
                peak = max(mags) if mags else 0.0
                if peak < 0.12:
                    quiet_frames += 1
                    if quiet_frames > 14:
                        with self.lock:
                            self.active = False
                    continue
                # Auto-gain normalize so active music fills the vertical equalizer cleanly.
                gain = min(2.2, 0.88 / max(0.25, peak))
                mags = [min(0.98, m * gain) for m in mags]
                with self.lock:
                    self.levels = mags
                    self.active = True
        finally:
            try:
                proc.stdout.close()
            except OSError:
                pass
            if proc.poll() is None:
                try:
                    proc.terminate()
                    proc.wait(timeout=1)
                except (OSError, subprocess.TimeoutExpired):
                    try:
                        proc.kill()
                        proc.wait(timeout=1)
                    except (OSError, subprocess.TimeoutExpired):
                        pass

    def read(self, count: int) -> tuple[bool, list[float]]:
        with self.lock:
            if not self.active:
                return False, []
            src = self.levels
            if len(src) == count:
                return True, list(src)
            out = []
            for i in range(count):
                pos = i * (len(src) - 1) / max(1, count - 1)
                lo = int(math.floor(pos))
                hi = min(len(src) - 1, lo + 1)
                frac = pos - lo
                out.append(src[lo] * (1.0 - frac) + src[hi] * frac)
            return True, out


def ambient_spectrum(t: float, count: int, cpu_norm: float) -> list[float]:
    """Organic multi-harmonic equalizer wave that reads alive in silent video."""
    # Gentle bass beat envelope + traveling harmonic ridges.
    beat = 0.5 + 0.5 * math.sin(t * 2.55)
    beat_pulse = (beat ** 3) * 0.24
    sweep = 0.5 + 0.42 * math.sin(t * 0.62)
    out: list[float] = []
    for i in range(count):
        u = i / max(1, count - 1)  # 0..1 across frequency spectrum
        # Natural bell/bass tilt so the spectrum silhouette looks musical.
        arch = 0.36 + 0.44 * math.sin(math.pi * (0.12 + 0.78 * u))
        w1 = 0.20 * math.sin(u * 9.5 - t * 2.9)
        w2 = 0.14 * math.sin(u * 17.0 + t * 4.1 + 1.1)
        w3 = 0.10 * math.cos(u * 5.2 - t * 1.45)
        ridge = 0.24 * math.exp(-((u - sweep) ** 2) / 0.032)
        bass = beat_pulse * math.exp(-((u - 0.18) ** 2) / 0.045)
        sparkle = 0.08 * (0.5 + 0.5 * math.sin(t * 6.3 + i * 2.37)) * (0.4 + 0.6 * cpu_norm)
        val = arch + w1 + w2 + w3 + ridge + bass + sparkle
        out.append(max(0.08, min(0.97, val)))
    return out


def render_clock_lines(now: time.struct_time, cols: int, palette: dict) -> list[str]:
    fg = hex_to_rgb(palette["foreground"])
    accent = hex_to_rgb(palette["accent"])
    muted = hex_to_rgb(palette["muted"])

    hhmm = time.strftime("%H:%M", now)
    sec = now.tm_sec
    blink_on = (int(time.monotonic() * 2) % 2) == 0
    glyphs = BIG_DIGITS if cols >= 34 else COMPACT_DIGITS
    gap = "  " if cols >= 40 else " "

    rows_out: list[str] = []
    for r in range(5):
        parts = []
        for ch in hhmm:
            g = glyphs[ch][r]
            if ch == ":":
                color = accent if blink_on else muted
            else:
                # Subtle top-to-bottom ink gradient across digits for crisp depth.
                color = lerp_rgb(fg, accent, (r / 4.0) * 0.38)
            parts.append(f"{fg_rgb(color, bold=True)}{g}{RESET}")
        rows_out.append(gap.join(parts))

    date_str = time.strftime("%a · %d %b", now).upper()
    sec_str = f":{sec:02d}"
    subtitle = f"{fg_rgb(muted, bold=True)}{date_str}{RESET}   {fg_rgb(accent, bold=True)}{sec_str}{RESET}"
    rows_out.append("")
    rows_out.append(subtitle)
    return rows_out


def run_viz(palette: dict, audio_reactive: bool = True) -> int:
    running = True

    def on_stop(signum, frame):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, on_stop)
    signal.signal(signal.SIGTERM, on_stop)

    accent = hex_to_rgb(palette["accent"])
    cyan = hex_to_rgb(palette["cyan"])
    blue = hex_to_rgb(palette["blue"])
    green = hex_to_rgb(palette["green"])
    magenta = hex_to_rgb(palette["magenta"])
    red = hex_to_rgb(palette["red"])
    fg = hex_to_rgb(palette["foreground"])
    muted = hex_to_rgb(palette["muted"])

    # Theme-native 4-stop vertical gradient for the equalizer bars.
    grad_stops = [accent, cyan, blue, magenta]

    def bar_color(norm_y: float) -> tuple[int, int, int]:
        pos = max(0.0, min(1.0, norm_y)) * (len(grad_stops) - 1)
        idx = min(len(grad_stops) - 2, int(pos))
        return lerp_rgb(grad_stops[idx], grad_stops[idx + 1], pos - idx)

    cpu_sampler = CpuSampler()
    audio_tap = AudioSpectrumTap(bands=24)
    if audio_reactive:
        audio_tap.start()

    smooth_bars: list[float] = []
    peak_bars: list[float] = []
    peak_hold: list[int] = []
    last_stat_ts = 0.0
    cpu_pct = 0.0
    mem_pct = 0
    mem_used_g = 0.0
    mem_total_g = 0.0

    sys.stdout.write(ALT_ON)
    sys.stdout.flush()
    t0 = time.monotonic()
    try:
        while running:
            frame_start = time.monotonic()
            t = frame_start - t0
            cols, rows = term_size()

            if frame_start - last_stat_ts >= 0.75:
                last_stat_ts = frame_start
                cpu_pct = cpu_sampler.sample()
                mem_used_g, mem_total_g, mem_pct = read_memory_stats()

            now = time.localtime()
            clock_lines = render_clock_lines(now, cols, palette)
            clock_h = len(clock_lines)

            # Footer telemetry height.
            footer_h = 3 if rows >= 18 else 1
            top_margin = 2 if rows >= 24 else 1
            mid_gap = 2 if rows >= 22 else 1
            eq_h = max(4, rows - top_margin - clock_h - mid_gap - footer_h - 1)

            # Compute thick, legible bar count + bar width for current terminal width.
            inner_w = max(12, cols - 6)
            if inner_w >= 46:
                bar_w, bar_gap = 3, 1
            elif inner_w >= 26:
                bar_w, bar_gap = 2, 1
            else:
                bar_w, bar_gap = 1, 1
            stride = bar_w + bar_gap
            bar_count = max(6, min(22, (inner_w + bar_gap) // stride))
            eq_w = bar_count * bar_w + (bar_count - 1) * bar_gap

            if len(smooth_bars) != bar_count:
                smooth_bars = [0.2] * bar_count
                peak_bars = [0.25] * bar_count
                peak_hold = [0] * bar_count

            live_audio, targets = audio_tap.read(bar_count)
            if not live_audio:
                targets = ambient_spectrum(t, bar_count, cpu_pct / 100.0)

            for i in range(bar_count):
                target = targets[i]
                cur = smooth_bars[i]
                # Fast attack, silky exponential release.
                alpha = 0.42 if target > cur else 0.16
                val = cur + (target - cur) * alpha
                smooth_bars[i] = val
                if val >= peak_bars[i]:
                    peak_bars[i] = val
                    peak_hold[i] = 10
                elif peak_hold[i] > 0:
                    peak_hold[i] -= 1
                else:
                    peak_bars[i] = max(val, peak_bars[i] - 0.022)

            buf = [SYNC_START, "\x1b[H\x1b[2J"]

            # 1. Centered Block Clock
            row_y = top_margin + 1
            for line in clock_lines:
                pad_x = max(1, (cols - visible_len(line)) // 2 + 1)
                if 1 <= row_y <= rows:
                    buf.append(f"\x1b[{row_y};{pad_x}H{line}{RESET}")
                row_y += 1

            # 2. Equalizer Spectrum Bars
            eq_top = row_y + mid_gap
            eq_left = max(1, (cols - eq_w) // 2 + 1)
            for r in range(eq_h):
                screen_r = eq_top + r
                if screen_r > rows - footer_h:
                    break
                # Row index from bottom (0 .. eq_h-1)
                row_from_bottom = eq_h - 1 - r
                norm_y = (row_from_bottom + 0.5) / max(1, eq_h)
                col_rgb = bar_color(norm_y)
                row_color = fg_rgb(col_rgb)
                peak_color = fg_rgb(red if norm_y > 0.72 else accent, bold=True)

                cells: list[str] = []
                for i in range(bar_count):
                    bar_units = smooth_bars[i] * eq_h
                    peak_row = min(eq_h - 1, int(peak_bars[i] * eq_h))
                    if bar_units >= row_from_bottom + 1.0:
                        cells.append(f"{row_color}{'█' * bar_w}")
                    elif bar_units > row_from_bottom:
                        frac = bar_units - row_from_bottom
                        idx = max(1, min(8, int(round(frac * 8))))
                        cells.append(f"{row_color}{SUB_BLOCKS[idx] * bar_w}")
                    elif peak_row == row_from_bottom and peak_bars[i] > 0.14:
                        cells.append(f"{peak_color}{'▄' * bar_w}")
                    else:
                        cells.append(" " * bar_w)
                line_str = (" " * bar_gap).join(cells) + RESET
                buf.append(f"\x1b[{screen_r};{eq_left}H{line_str}")

            # 3. Clean Baseline + Live System Telemetry Pills
            base_row = min(rows - 1, eq_top + eq_h)
            rule_w = min(cols - 4, max(eq_w, 18))
            rule_x = max(1, (cols - rule_w) // 2 + 1)
            if footer_h >= 3 and base_row + 1 <= rows:
                buf.append(f"\x1b[{base_row};{rule_x}H{fg_rgb(muted)}{'─' * rule_w}{RESET}")
                cpu_i = int(round(cpu_pct))
                mode_tag = "AUDIO" if live_audio else "LIVE"
                if cols >= 38:
                    mini_w = max(5, min(10, (rule_w - 22) // 2))
                    c_fill = int(round(mini_w * cpu_i / 100.0))
                    m_fill = int(round(mini_w * mem_pct / 100.0))
                    c_bar = f"{fg_rgb(green)}{'█' * c_fill}{fg_rgb(muted)}{'░' * (mini_w - c_fill)}{RESET}"
                    m_bar = f"{fg_rgb(blue)}{'█' * m_fill}{fg_rgb(muted)}{'░' * (mini_w - m_fill)}{RESET}"
                    pill = (
                        f"{fg_rgb(green, bold=True)}CPU{RESET} {c_bar} {fg_rgb(fg)}{cpu_i:2d}%{RESET}   "
                        f"{fg_rgb(blue, bold=True)}RAM{RESET} {m_bar} {fg_rgb(fg)}{mem_pct:2d}%{RESET}"
                    )
                else:
                    pill = (
                        f"{fg_rgb(green, bold=True)}CPU {cpu_i:2d}%{RESET}  "
                        f"{fg_rgb(muted)}·{RESET}  "
                        f"{fg_rgb(blue, bold=True)}RAM {mem_pct:2d}%{RESET}"
                    )
                px = max(1, (cols - visible_len(pill)) // 2 + 1)
                buf.append(f"\x1b[{base_row + 1};{px}H{pill}{RESET}")
                if base_row + 2 <= rows:
                    foot = f"{fg_rgb(accent, bold=True)}●{RESET} {fg_rgb(muted)}{mode_tag} · HYPRFLIP{RESET}"
                    fx = max(1, (cols - visible_len(foot)) // 2 + 1)
                    buf.append(f"\x1b[{base_row + 2};{fx}H{foot}{RESET}")
            elif base_row <= rows:
                pill = f"{fg_rgb(green, bold=True)}CPU {int(round(cpu_pct)):2d}%{RESET}  {fg_rgb(blue, bold=True)}RAM {mem_pct:2d}%{RESET}"
                px = max(1, (cols - visible_len(pill)) // 2 + 1)
                buf.append(f"\x1b[{base_row};{px}H{pill}{RESET}")

            buf.append(SYNC_END)
            sys.stdout.write("".join(buf))
            sys.stdout.flush()

            elapsed = time.monotonic() - frame_start
            sleep_for = max(0.005, (1.0 / 30.0) - elapsed)
            time.sleep(sleep_for)
    finally:
        audio_tap.stop()
        sys.stdout.write(RESET + ALT_OFF)
        sys.stdout.flush()
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pane", choices=("fetch", "viz"))
    parser.add_argument("--palette", type=Path, help="JSON theme palette file")
    parser.add_argument("--logo", type=Path, help="Optional ASCII logo file for fetch pane")
    parser.add_argument("--live-audio", action="store_true", help="Enable PipeWire audio tap in viz pane")
    args = parser.parse_args()

    palette = load_palette(args.palette)
    if args.pane == "fetch":
        return run_fetch(palette, args.logo)
    return run_viz(palette, audio_reactive=args.live_audio)


if __name__ == "__main__":
    raise SystemExit(main())
