#!/usr/bin/env python3
"""Riced, video-ready Hyprflip showcase demo (live desktop & nested compositor).

Launches a realistic, high-contrast 3-pane Hyprflip card designed to stay
crisp and unmistakable even when shrunk down inside promotional videos:

  Front face (1 pane)   Centered, resize-adaptive Fastfetch hero (Omarchy emblem,
                        real hardware/WM specs, RAM bar, bold ANSI swatches).
  Back face  (2 panes)  Real btop (sweeping bold CPU/GPU/Memory graphs with
                        frosted-glass transparency) beside a live 30 fps block
                        clock + spectrum equalizer + CPU/RAM telemetry pulse.

Runs on a clean workspace of your live Hyprland desktop by default (inheriting
your active Omarchy theme, wallpaper, blur and Hyprflip plugin), or inside a
disposable Wayland-nested Hyprland window with --nested.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import tomllib


PROJECT = Path(__file__).resolve().parent.parent
PANES_SCRIPT = Path(__file__).resolve().with_name("showcase_panes.py")
OMARCHY_STATE = Path.home() / ".local/state/omarchy/current"

DEFAULT_PALETTE = {
    "name": "Hyprflip Slate",
    "mode": "dark",
    "accent": "#7AA2F7",
    "selection": "#33467C",
    "selection_foreground": "#E6EDF3",
    "muted": "#7A849A",
    "background": "#161925",
    "dark_background": "#121520",
    "darker_background": "#0E1019",
    "lighter_background": "#1E2233",
    "foreground": "#E6EDF3",
    "bright_foreground": "#FFFFFF",
    "black": "#24283B",
    "red": "#F7768E",
    "green": "#73DACA",
    "yellow": "#E0AF68",
    "blue": "#7AA2F7",
    "magenta": "#BB9AF7",
    "cyan": "#2AC3DE",
    "white": "#C0CAF5",
    "bright_black": "#565F89",
    "bright_red": "#FF7A93",
    "bright_green": "#9ECE6A",
    "bright_yellow": "#F2CC8F",
    "bright_blue": "#89B4FA",
    "bright_magenta": "#CBA6F7",
    "bright_cyan": "#7DCFFF",
    "bright_white": "#FFFFFF",
    "hyprland_active_border": "rgba(7aa2f7ee) rgba(2ac3deee) rgba(bb9af7ee) 45deg",
    "hyprland_inactive_border": "rgba(414868aa)",
}


def pretty_theme_name(slug: str) -> str:
    cleaned = slug.strip()
    if not cleaned:
        return "Omarchy"
    if " " in cleaned:
        return cleaned
    return " ".join(part.capitalize() for part in re.split(r"[-_]+", cleaned) if part)


def find_theme_dir(theme_name: str | None) -> tuple[Path | None, str]:
    if theme_name:
        candidates = [
            Path(theme_name).expanduser(),
            Path.home() / ".config/omarchy/themes" / theme_name,
            Path("/usr/share/omarchy/themes") / theme_name,
        ]
        for cand in candidates:
            if cand.is_dir() and (cand / "colors.toml").is_file():
                return cand, pretty_theme_name(cand.name)
        raise SystemExit(f"Theme not found: {theme_name}")

    current_theme = OMARCHY_STATE / "theme"
    if current_theme.is_dir() and (current_theme / "colors.toml").is_file():
        name_file = OMARCHY_STATE / "theme.name"
        slug = name_file.read_text().strip() if name_file.is_file() else "Omarchy"
        return current_theme, pretty_theme_name(slug)
    return None, DEFAULT_PALETTE["name"]


def find_wallpaper(theme_dir: Path | None, explicit: Path | None, custom_theme: bool) -> Path | None:
    if explicit:
        p = explicit.expanduser().resolve()
        if not p.is_file():
            raise SystemExit(f"Wallpaper not found: {p}")
        return p
    if not custom_theme:
        bg_link = OMARCHY_STATE / "background"
        if bg_link.exists():
            resolved = bg_link.resolve()
            if resolved.is_file() and resolved.suffix.lower() in {".png", ".jpg", ".jpeg", ".webp", ".bmp"}:
                return resolved
    if theme_dir:
        bgs = theme_dir / "backgrounds"
        if bgs.is_dir():
            for entry in sorted(bgs.iterdir()):
                if entry.is_file() and entry.suffix.lower() in {".png", ".jpg", ".jpeg", ".webp", ".bmp"}:
                    return entry
        preview = theme_dir / "preview.png"
        if preview.is_file():
            return preview
    return None


def detect_font_family() -> str:
    foot_cfg = Path.home() / ".config/foot/foot.ini"
    if foot_cfg.is_file():
        try:
            for line in foot_cfg.read_text(errors="replace").splitlines():
                m = re.match(r"^\s*font\s*=\s*([^:]+)", line)
                if m:
                    fam = m.group(1).strip()
                    if fam:
                        return fam
        except OSError:
            pass
    return "JetBrainsMono Nerd Font"


def load_theme(theme_name: str | None, wallpaper_arg: Path | None) -> dict:
    theme_dir, display_name = find_theme_dir(theme_name)
    palette = dict(DEFAULT_PALETTE)
    palette["name"] = display_name

    if theme_dir and (theme_dir / "colors.toml").is_file():
        try:
            raw = tomllib.loads((theme_dir / "colors.toml").read_text())
            for key, val in raw.items():
                if isinstance(val, str) and val.strip():
                    palette[key] = val.strip()
        except (OSError, tomllib.TOMLDecodeError):
            pass
        if (theme_dir / "light.mode").exists():
            palette["mode"] = "light"

    # Normalize light/dark mode from background luminance if omitted.
    if palette.get("mode") not in ("light", "dark"):
        bg = palette["background"].lstrip("#")
        if len(bg) == 6:
            r, g, b = int(bg[0:2], 16), int(bg[2:4], 16), int(bg[4:6], 16)
            palette["mode"] = "light" if (0.299 * r + 0.587 * g + 0.114 * b) > 150 else "dark"

    # Guarantee readable muted ink across all themes (some themes omit `muted`).
    def _lum(hex_c: str) -> float:
        h = strip_hash(hex_c)
        r, g, b = int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16)
        return 0.299 * r + 0.587 * g + 0.114 * b

    def _blend(a: str, b: str, t: float) -> str:
        ha, hb = strip_hash(a), strip_hash(b)
        ra, ga, ba = int(ha[0:2], 16), int(ha[2:4], 16), int(ha[4:6], 16)
        rb, gb, bb = int(hb[0:2], 16), int(hb[2:4], 16), int(hb[4:6], 16)
        return f"#{int(ra + (rb - ra) * t):02x}{int(ga + (gb - ga) * t):02x}{int(ba + (bb - ba) * t):02x}"

    if abs(_lum(palette["muted"]) - _lum(palette["background"])) < 65:
        palette["muted"] = _blend(palette["foreground"], palette["background"], 0.34)

    btop_theme = (theme_dir / "btop.theme") if theme_dir and (theme_dir / "btop.theme").is_file() else None
    foot_theme = (theme_dir / "foot.ini") if theme_dir and (theme_dir / "foot.ini").is_file() else None
    wallpaper = find_wallpaper(theme_dir, wallpaper_arg, custom_theme=bool(theme_name))
    return {
        "palette": palette,
        "theme_dir": theme_dir,
        "btop_theme": btop_theme,
        "foot_theme": foot_theme,
        "wallpaper": wallpaper,
        "font_family": detect_font_family(),
    }


def strip_hash(hex_color: str, fallback: str = "161925") -> str:
    raw = (hex_color or "").strip().lstrip("#")
    return raw if re.fullmatch(r"[0-9A-Fa-f]{6}", raw) else fallback


def safe_hex(hex_color: str, fallback: str = "#161925") -> str:
    return "#" + strip_hash(hex_color, fallback.lstrip("#"))


def safe_ini_value(value: str) -> str:
    return re.sub(r"[\x00-\x1f\x7f]+", " ", str(value)).strip()


def write_foot_config(
    path: Path,
    theme: dict,
    font_size: float,
    pad: tuple[int, int],
    alpha: float,
) -> None:
    p = theme["palette"]
    mode = "light" if p.get("mode") == "light" else "dark"
    section = f"colors-{mode}"
    lines = [
        "[main]",
        "term=xterm-256color",
        f"font={safe_ini_value(theme['font_family'])}:size={font_size:.1f}",
        f"pad={pad[0]}x{pad[1]}",
        "initial-window-mode=windowed",
        f"initial-color-theme={mode}",
        "workers=0",
        "",
        "[cursor]",
        "style=block",
        "blink=no",
        "",
        f"[{section}]",
        f"alpha={alpha:.2f}",
        "alpha-mode=all",
    ]
    if theme["foot_theme"] and theme["foot_theme"].is_file():
        lines.insert(1, f"include={safe_ini_value(str(theme['foot_theme']))}")
    else:
        lines.extend([
            f"background={strip_hash(p['background'])}",
            f"foreground={strip_hash(p['foreground'])}",
            f"selection-background={strip_hash(p['selection'])}",
            f"selection-foreground={strip_hash(p['selection_foreground'])}",
            f"regular0={strip_hash(p['black'])}",
            f"regular1={strip_hash(p['red'])}",
            f"regular2={strip_hash(p['green'])}",
            f"regular3={strip_hash(p['yellow'])}",
            f"regular4={strip_hash(p['blue'])}",
            f"regular5={strip_hash(p['magenta'])}",
            f"regular6={strip_hash(p['cyan'])}",
            f"regular7={strip_hash(p['white'])}",
            f"bright0={strip_hash(p['bright_black'])}",
            f"bright1={strip_hash(p['bright_red'])}",
            f"bright2={strip_hash(p['bright_green'])}",
            f"bright3={strip_hash(p['bright_yellow'])}",
            f"bright4={strip_hash(p['bright_blue'])}",
            f"bright5={strip_hash(p['bright_magenta'])}",
            f"bright6={strip_hash(p['bright_cyan'])}",
            f"bright7={strip_hash(p['bright_white'])}",
        ])
    path.write_text("\n".join(lines) + "\n")


def write_btop_files(runtime_dir: Path, theme: dict, graph_symbol: str) -> tuple[Path, Path]:
    themes_dir = runtime_dir / "btop-themes"
    themes_dir.mkdir(parents=True, exist_ok=True)
    target_theme = themes_dir / "showcase.theme"
    if theme["btop_theme"] and theme["btop_theme"].is_file():
        shutil.copy2(theme["btop_theme"], target_theme)
    else:
        p = theme["palette"]
        c = lambda key: safe_hex(p.get(key, ""), DEFAULT_PALETTE[key])
        target_theme.write_text(
            f'theme[main_bg]="{c("background")}"\n'
            f'theme[main_fg]="{c("foreground")}"\n'
            f'theme[title]="{c("foreground")}"\n'
            f'theme[hi_fg]="{c("accent")}"\n'
            f'theme[selected_bg]="{c("selection")}"\n'
            f'theme[selected_fg]="{c("selection_foreground")}"\n'
            f'theme[inactive_fg]="{c("muted")}"\n'
            f'theme[graph_text]="{c("foreground")}"\n'
            f'theme[meter_bg]="{c("darker_background")}"\n'
            f'theme[proc_misc]="{c("magenta")}"\n'
            f'theme[cpu_box]="{c("magenta")}"\n'
            f'theme[mem_box]="{c("green")}"\n'
            f'theme[net_box]="{c("blue")}"\n'
            f'theme[proc_box]="{c("cyan")}"\n'
            f'theme[div_line]="{c("muted")}"\n'
            f'theme[temp_start]="{c("cyan")}"\n'
            f'theme[temp_mid]="{c("yellow")}"\n'
            f'theme[temp_end]="{c("red")}"\n'
            f'theme[cpu_start]="{c("blue")}"\n'
            f'theme[cpu_mid]="{c("magenta")}"\n'
            f'theme[cpu_end]="{c("red")}"\n'
            f'theme[free_start]="{c("green")}"\n'
            f'theme[free_mid]="{c("bright_green")}"\n'
            f'theme[free_end]="{c("cyan")}"\n'
            f'theme[cached_start]="{c("cyan")}"\n'
            f'theme[cached_mid]="{c("blue")}"\n'
            f'theme[cached_end]="{c("bright_blue")}"\n'
            f'theme[available_start]="{c("yellow")}"\n'
            f'theme[available_mid]="{c("bright_yellow")}"\n'
            f'theme[available_end]="{c("red")}"\n'
            f'theme[used_start]="{c("accent")}"\n'
            f'theme[used_mid]="{c("magenta")}"\n'
            f'theme[used_end]="{c("red")}"\n'
            f'theme[download_start]="{c("cyan")}"\n'
            f'theme[download_mid]="{c("blue")}"\n'
            f'theme[download_end]="{c("bright_blue")}"\n'
            f'theme[upload_start]="{c("accent")}"\n'
            f'theme[upload_mid]="{c("magenta")}"\n'
            f'theme[upload_end]="{c("red")}"\n'
            f'theme[process_start]="{c("green")}"\n'
            f'theme[process_mid]="{c("cyan")}"\n'
            f'theme[process_end]="{c("magenta")}"\n'
        )

    btop_conf = runtime_dir / "btop.conf"
    btop_conf.write_text(
        'color_theme = "showcase"\n'
        "theme_background = false\n"
        "truecolor = true\n"
        "force_tty = false\n"
        "rounded_corners = true\n"
        "terminal_sync = true\n"
        f'graph_symbol = "{graph_symbol}"\n'
        'graph_symbol_cpu = "default"\n'
        'graph_symbol_gpu = "default"\n'
        'graph_symbol_mem = "default"\n'
        'graph_symbol_net = "default"\n'
        'shown_boxes = "cpu mem net"\n'
        "update_ms = 200\n"
        "cpu_single_graph = false\n"
        "cpu_invert_lower = true\n"
        'show_gpu_info = "On"\n'
        "show_uptime = true\n"
        "show_cpu_watts = true\n"
        "show_cpu_freq = true\n"
        "check_temp = true\n"
        "show_coretemp = false\n"
        "mem_graphs = false\n"
        "show_disks = false\n"
        "show_swap = false\n"
        "only_physical = true\n"
        "show_io_stat = false\n"
        "net_auto = true\n"
        "net_sync = true\n"
        'clock_format = "%H:%M"\n'
        "background_update = true\n"
        "save_config_on_exit = false\n"
        'log_level = "ERROR"\n'
    )
    return btop_conf, themes_dir


def parse_hypr_border_lua(spec: str, fallback_rgba: str) -> str:
    tokens = [t.strip() for t in (spec or "").split() if t.strip()]
    colors: list[str] = []
    angle: int | None = None
    for tok in tokens:
        if re.fullmatch(r"-?\d{1,3}deg", tok):
            val = int(tok[:-3])
            if -360 <= val <= 360:
                angle = val
        elif re.fullmatch(r"rgba\([0-9A-Fa-f]{8}\)|rgb\([0-9A-Fa-f]{6}\)", tok):
            colors.append(tok)
    if not colors:
        return json.dumps(fallback_rgba)
    if len(colors) == 1 and angle is None:
        return json.dumps(colors[0])
    quoted = ", ".join(json.dumps(c) for c in colors)
    ang = angle if angle is not None else 45
    return f"{{ colors = {{ {quoted} }}, angle = {ang} }}"


def write_wallpaper_qml(path: Path, wallpaper: Path, bg_hex: str) -> None:
    uri = wallpaper.resolve().as_uri()
    safe_bg = safe_hex(bg_hex, DEFAULT_PALETTE["background"])
    path.write_text(
        "import Quickshell\n"
        "import Quickshell.Wayland\n"
        "import QtQuick\n\n"
        "Scope {\n"
        "  Variants {\n"
        "    model: Quickshell.screens\n"
        "    PanelWindow {\n"
        "      required property var modelData\n"
        "      screen: modelData\n"
        f'      color: {json.dumps(safe_bg)}\n'
        "      anchors { top: true; bottom: true; left: true; right: true }\n"
        "      exclusionMode: ExclusionMode.Ignore\n"
        '      WlrLayershell.namespace: "hyprflip-showcase-bg"\n'
        "      WlrLayershell.layer: WlrLayer.Background\n"
        "      WlrLayershell.keyboardFocus: WlrKeyboardFocus.None\n"
        "      Image {\n"
        "        anchors.fill: parent\n"
        f'        source: {json.dumps(uri)}\n'
        "        fillMode: Image.PreserveAspectCrop\n"
        "        smooth: true\n"
        "        mipmap: true\n"
        "        asynchronous: false\n"
        "      }\n"
        "    }\n"
        "  }\n"
        "}\n"
    )


class HyprIPC:
    def __init__(self, env: dict[str, str]) -> None:
        self.env = env

    def ctl(self, *args: str, check: bool = True, timeout: float = 8.0) -> str:
        res = subprocess.run(
            ["hyprctl", *args],
            env=self.env,
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        out = res.stdout.strip()
        if check and (
            res.returncode
            or out.startswith("error")
            or "could not be loaded" in out
            or "Lua error" in out
        ):
            raise RuntimeError(f"hyprctl {args}: {out} {res.stderr.strip()}")
        return out

    def json(self, *args: str):
        raw = self.ctl("-j", *args)
        return json.loads(raw) if raw else {}

    def status(self) -> dict:
        raw = self.ctl("hyprflip", "status")
        return json.loads(raw)

    def repl(self, lua: str, check: bool = True) -> str:
        return self.ctl("repl", lua, check=check)

    def focus(self, address: str) -> None:
        self.ctl("dispatch", f'hl.dsp.focus({{window="address:{address}"}})')


def find_hyprflip_so(explicit: Path | None) -> Path:
    candidates = []
    if explicit:
        candidates.append(explicit.expanduser())
    candidates.extend([
        PROJECT / "build/hyprflip.so",
        Path.home() / ".local/lib/hyprflip/hyprflip.so",
    ])
    for cand in candidates:
        if cand.is_file():
            return cand.resolve()
    raise SystemExit("No hyprflip.so found (checked build/hyprflip.so and ~/.local/lib/hyprflip/hyprflip.so)")


def pick_render_node(explicit: Path | None) -> Path:
    if explicit:
        return explicit
    for node in sorted(Path("/dev/dri").glob("renderD*")):
        vendor = Path("/sys/class/drm") / node.name / "device/vendor"
        if vendor.exists() and vendor.read_text().strip() != "0x10de":
            return node
    raise SystemExit("No non-NVIDIA render node found; pass --render-node")


def compute_font_sizes(width: int, height: int, scale_mult: float) -> tuple[float, float, float, tuple[int, int]]:
    """Scale terminal fonts boldly to the logical canvas size for shrunk-down clarity."""
    # Baseline calibrated for 1600x900 logical canvas.
    factor = min(width / 1600.0, height / 900.0) * scale_mult
    fetch_pt = max(9.5, min(24.0, round(13.0 * factor, 1)))
    btop_pt = max(7.5, min(16.0, round(8.5 * factor, 1)))
    viz_pt = max(9.0, min(21.0, round(11.5 * factor, 1)))
    pad_x = max(12, int(round(18 * factor)))
    pad_y = max(10, int(round(16 * factor)))
    return fetch_pt, btop_pt, viz_pt, (pad_x, pad_y)


def wait_for_card_idle(ipc: HyprIPC, timeout: float = 3.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            st = ipc.status()
            if not st.get("animating"):
                return
        except Exception:
            return
        time.sleep(0.05)


def interruptible_sleep(seconds: float, stop_flag) -> bool:
    deadline = time.monotonic() + max(0.0, seconds)
    while time.monotonic() < deadline:
        if stop_flag():
            return False
        time.sleep(min(0.05, max(0.0, deadline - time.monotonic())))
    return not stop_flag()


def find_card_id(ipc: HyprIPC, member_address: str) -> int | None:
    st = ipc.status()
    for card in st.get("containers", []):
        for face in card.get("faces", []):
            if member_address in face:
                return int(card["id"])
    return None


def run_choreography(
    ipc: HyprIPC,
    card_id: int,
    fetch_addr: str,
    btop_addr: str,
    sequence: str,
    hold_scale: float,
    loop: bool,
    stop_flag,
    record_t0: float | None = None,
) -> None:
    t0 = record_t0 if record_t0 is not None else time.monotonic()

    def mark(label: str) -> None:
        print(f"  [+{time.monotonic() - t0:5.2f}s] {label}", flush=True)

    def hold(sec: float) -> bool:
        return interruptible_sleep(sec * hold_scale, stop_flag)

    def flip_card(label: str = "flip") -> bool:
        mark(label)
        ipc.ctl("hyprflip", f"card {card_id} flip")
        wait_for_card_idle(ipc)
        return not stop_flag()

    def set_transition(mode: str) -> None:
        ipc.repl(f'hl.config({{plugin={{hyprflip={{transition="{mode}"}}}}}})')

    def unfold_toggle(focus_addr: str) -> bool:
        ipc.focus(focus_addr)
        time.sleep(0.06)
        mark("unfold")
        ipc.ctl("hyprflip", "unfold")
        wait_for_card_idle(ipc)
        return not stop_flag()

    def fold_to(side: str, log: bool = False) -> bool:
        if log:
            mark(f"fold -> {side}")
        ipc.ctl("hyprflip", f"card {card_id} show {side}")
        wait_for_card_idle(ipc)
        return not stop_flag()

    while not stop_flag():
        # Ensure we start settled on Front (Fastfetch hero).
        fold_to("front")
        if not hold(1.9):
            break

        if sequence == "flip-only":
            set_transition("flip")
            if not flip_card("flip -> back") or not hold(2.5):
                break
            if not flip_card("flip -> front") or not hold(1.8):
                break
        elif sequence == "transitions":
            set_transition("flip")
            if not flip_card("flip -> back") or not hold(2.2):
                break
            if not unfold_toggle(btop_addr) or not hold(2.6):
                break
            if not fold_to("back", log=True) or not hold(1.8):
                break
            set_transition("vertical")
            if not flip_card("vertical -> front") or not hold(2.0):
                break
            set_transition("slide")
            if not flip_card("slide -> back") or not hold(2.0):
                break
            set_transition("portal")
            if not flip_card("portal -> front") or not hold(2.0):
                break
            set_transition("flip")
        else:  # standard
            set_transition("flip")
            if not flip_card("flip -> back") or not hold(2.5):
                break
            if not unfold_toggle(btop_addr) or not hold(2.9):
                break
            if not fold_to("back", log=True) or not hold(1.8):
                break
            if not flip_card("flip -> front") or not hold(1.9):
                break

        if not loop:
            break


def start_recorder(
    output: Path,
    live_mode: bool,
    host_ipc: HyprIPC,
    nested_pid: int | None,
    nested_size: tuple[int, int] | None,
    record_size: str | None,
    record_cursor: bool = False,
    log_path: Path | None = None,
) -> tuple[subprocess.Popen | None, dict]:
    if not shutil.which("gpu-screen-recorder"):
        raise SystemExit("--record requires gpu-screen-recorder on PATH")
    output = output.expanduser().resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists():
        output.unlink()

    state: dict = {
        "restore_ws": None,
        "restore_cursor_pos": None,
        "restore_cursor_invisible": None,
        "started_at": time.monotonic(),
    }

    monitors = host_ipc.json("monitors")
    focused_mon = next((m for m in monitors if m.get("focused")), monitors[0])

    if live_mode:
        target = focused_mon["name"]
        size = record_size or "1920x1080"
        cmd = [
            "gpu-screen-recorder",
            "-w", target,
            "-s", size,
            "-k", "h264",
            "-f", "60",
            "-fm", "cfr",
            "-cursor", "yes" if record_cursor else "no",
            "-fallback-cpu-encoding", "yes",
            "-o", str(output),
        ]
    else:
        # Locate the nested Hyprland window by exact PID (never by loose title match).
        win = None
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline and not win:
            clients = host_ipc.json("clients")
            win = next((c for c in clients if c.get("pid") == nested_pid), None)
            if not win:
                win = next((c for c in clients if (c.get("class") or "") == "Hyprland"), None)
            if not win:
                time.sleep(0.1)
        if not win:
            raise RuntimeError("Could not locate the nested Hyprland window on the host compositor for --record")

        # Put the nested window alone on an empty workspace, floating at exact logical size,
        # so nothing occludes or stretches its aspect ratio during recording.
        state["restore_ws"] = int(host_ipc.json("activeworkspace").get("id", 1))
        rec_ws = pick_empty_workspace(host_ipc, None)
        addr = win["address"]
        host_ipc.ctl("dispatch", f'hl.dsp.window.move({{window="address:{addr}",workspace="{rec_ws}",follow=true}})')
        time.sleep(0.15)
        if nested_size:
            monitors = host_ipc.json("monitors")
            focused_mon = next((m for m in monitors if m.get("focused")), monitors[0])
            scale = float(focused_mon.get("scale") or 1.0)
            mon_w = int(round(focused_mon["width"] / scale))
            mon_h = int(round(focused_mon["height"] / scale))
            req_w, req_h = nested_size
            # Clamp to fit inside the host monitor cleanly while preserving aspect ratio.
            fit = min(1.0, (mon_w - 40) / req_w, (mon_h - 60) / req_h)
            fw = int(round(req_w * fit))
            fh = int(round(req_h * fit))
            fw -= fw % 2
            fh -= fh % 2
            cx = int(round(focused_mon["x"] + (mon_w - fw) / 2))
            cy = int(round(focused_mon["y"] + (mon_h - fh) / 2))
            host_ipc.ctl("dispatch", f'hl.dsp.window.float({{window="address:{addr}",action="enable"}})', check=False)
            host_ipc.ctl("dispatch", f'hl.dsp.window.resize({{window="address:{addr}",x={fw},y={fh}}})', check=False)
            host_ipc.ctl("dispatch", f'hl.dsp.window.move({{window="address:{addr}",x={cx},y={cy}}})', check=False)
            # Let the host move/resize animation and nested SIGWINCH redraw settle completely
            # before frame 0 of the recording.
            time.sleep(0.7)

        clients = host_ipc.json("clients")
        win = next((c for c in clients if c.get("address") == addr), win)
        # gpu-screen-recorder expects compositor logical coordinates directly (same as slurp).
        x = int(round(win["at"][0]))
        y = int(round(win["at"][1]))
        w = int(round(win["size"][0]))
        h = int(round(win["size"][1]))
        w -= w % 2
        h -= h % 2
        region = f"{w}x{h}+{x}+{y}"
        out_size = record_size or f"{w}x{h}"
        cmd = [
            "gpu-screen-recorder",
            "-w", region,
            "-s", out_size,
            "-k", "h264",
            "-f", "60",
            "-fm", "cfr",
            "-cursor", "yes" if record_cursor else "no",
            "-fallback-cpu-encoding", "yes",
            "-o", str(output),
        ]

    # Hide host software cursor (NVIDIA/Hyprland may composite it directly into the DRM
    # framebuffer even when gsr passes -cursor no) and park it outside the capture box.
    if not record_cursor:
        try:
            pos = host_ipc.json("cursorpos")
            if isinstance(pos, dict) and "x" in pos and "y" in pos:
                state["restore_cursor_pos"] = (int(pos["x"]), int(pos["y"]))
        except Exception:
            pass
        try:
            opt = host_ipc.json("getoption", "cursor:invisible")
            if isinstance(opt, dict) and "int" in opt:
                state["restore_cursor_invisible"] = bool(opt["int"])
            else:
                state["restore_cursor_invisible"] = False
        except Exception:
            state["restore_cursor_invisible"] = False
        host_ipc.ctl(
            "dispatch",
            f'hl.dsp.cursor.move({{x={int(focused_mon["x"]) + 2},y={int(focused_mon["y"]) + 2}}})',
            check=False,
        )
        host_ipc.repl("hl.config({cursor={invisible=true}})", check=False)
        time.sleep(0.15)

    # Run recorder in its own session so terminal Ctrl+C stops showcase.py first,
    # letting it cleanly finalize the MP4 before tearing down any showcase windows.
    # Redirect stderr to a log file (or DEVNULL) instead of an unread PIPE so
    # long recordings never block when the 64 KiB pipe buffer fills.
    rec_log = log_path or output.with_suffix(".gsr.log")
    try:
        with rec_log.open("wb") as err_file:
            proc = subprocess.Popen(
                cmd, stdout=subprocess.DEVNULL, stderr=err_file, start_new_session=True
            )
    except BaseException:
        restore_recorder_host_state(host_ipc, state)
        raise
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            err = rec_log.read_text(errors="replace") if rec_log.is_file() else ""
            restore_recorder_host_state(host_ipc, state)
            raise RuntimeError(f"gpu-screen-recorder exited early: {err.strip()}")
        if output.exists() and output.stat().st_size > 0:
            state["started_at"] = time.monotonic()
            return proc, state
        time.sleep(0.15)
    state["started_at"] = time.monotonic()
    return proc, state


def restore_recorder_host_state(host_ipc: HyprIPC, state: dict | None) -> None:
    if not state:
        return
    inv = state.get("restore_cursor_invisible")
    if inv is not None:
        host_ipc.repl(f"hl.config({{cursor={{invisible={'true' if inv else 'false'}}}}})", check=False)
    pos = state.get("restore_cursor_pos")
    if pos is not None:
        host_ipc.ctl("dispatch", f"hl.dsp.cursor.move({{x={pos[0]},y={pos[1]}}})", check=False)
    ws = state.get("restore_ws")
    if ws is not None:
        host_ipc.ctl("dispatch", f"hl.dsp.focus({{workspace={ws}}})", check=False)


def stop_recorder(proc: subprocess.Popen | None) -> None:
    if not proc or proc.poll() is not None:
        return
    # Let the final settled frame sit briefly before signaling EOF to the recorder.
    time.sleep(0.15)
    proc.send_signal(signal.SIGINT)
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()


def pick_empty_workspace(ipc: HyprIPC, preferred: int | None) -> int:
    if preferred is not None:
        return preferred
    used = {int(ws["id"]) for ws in ipc.json("workspaces") if int(ws.get("id", 0)) > 0 and ws.get("windows", 0) > 0}
    for candidate in (8, 9, 10, 7, 6, 11, 12):
        if candidate not in used:
            return candidate
    return 10


def launch_panes(
    runtime_dir: Path,
    env: dict[str, str],
    theme: dict,
    canvas_w: int,
    canvas_h: int,
    args: argparse.Namespace,
) -> tuple[list[subprocess.Popen], dict[str, str]]:
    palette_path = runtime_dir / "palette.json"
    palette_path.write_text(json.dumps(theme["palette"], indent=2))

    alpha = args.alpha
    if alpha is None:
        alpha = 0.78 if theme["palette"].get("mode") == "light" else 0.78

    fetch_pt, btop_pt, viz_pt, pad = compute_font_sizes(canvas_w, canvas_h, args.scale)
    foot_fetch = runtime_dir / "foot-fetch.ini"
    foot_btop = runtime_dir / "foot-btop.ini"
    foot_viz = runtime_dir / "foot-viz.ini"
    write_foot_config(foot_fetch, theme, fetch_pt, pad, alpha)
    write_foot_config(foot_btop, theme, btop_pt, (max(8, pad[0] // 2), max(8, pad[1] // 2)), alpha)
    write_foot_config(foot_viz, theme, viz_pt, pad, alpha)
    btop_conf, btop_themes = write_btop_files(runtime_dir, theme, args.btop_graph)

    # App IDs under org.omarchy.hyprflip-* get Omarchy's +terminal tag (acrylic
    # blur, crisp opacity override) while NOT triggering floating-window rules.
    app_ids = {
        "fetch": "org.omarchy.hyprflip-showcase-fetch",
        "btop": "org.omarchy.hyprflip-showcase-btop",
        "viz": "org.omarchy.hyprflip-showcase-viz",
    }

    fetch_cmd = [sys.executable, str(PANES_SCRIPT), "fetch", "--palette", str(palette_path)]
    if args.logo:
        fetch_cmd.extend(["--logo", str(args.logo.expanduser().resolve())])
    btop_cmd = ["btop", "--config", str(btop_conf), "--themes-dir", str(btop_themes)]
    viz_cmd = [sys.executable, str(PANES_SCRIPT), "viz", "--palette", str(palette_path)]
    if args.live_audio:
        viz_cmd.append("--live-audio")

    specs = [
        ("fetch", "System", foot_fetch, fetch_cmd),
        ("btop", "Monitor", foot_btop, btop_cmd),
        ("viz", "Pulse", foot_viz, viz_cmd),
    ]
    procs: list[subprocess.Popen] = []
    try:
        for key, title, cfg, inner_cmd in specs:
            with (runtime_dir / f"{key}.log").open("wb") as log_file:
                proc = subprocess.Popen(
                    [
                        "foot",
                        "--config", str(cfg),
                        "--app-id", app_ids[key],
                        "--title", title,
                        *inner_cmd,
                    ],
                    env=env,
                    stdout=log_file,
                    stderr=subprocess.STDOUT,
                    start_new_session=True,
                )
            procs.append(proc)
    except BaseException:
        for proc in reversed(procs):
            if proc.poll() is None:
                proc.terminate()
        for proc in reversed(procs):
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
        raise
    return procs, app_ids


def wait_for_windows(
    ipc: HyprIPC,
    app_ids: dict[str, str],
    procs: list[subprocess.Popen] | None = None,
    runtime_dir: Path | None = None,
    timeout: float = 12.0,
) -> dict[str, str]:
    deadline = time.monotonic() + timeout
    expected = set(app_ids.values())
    keys = list(app_ids.keys())
    while time.monotonic() < deadline:
        if procs:
            for key, proc in zip(keys, procs):
                if proc.poll() is not None:
                    detail = ""
                    if runtime_dir and (runtime_dir / f"{key}.log").is_file():
                        detail = "\n" + (runtime_dir / f"{key}.log").read_text(errors="replace").strip()
                    raise RuntimeError(f"Showcase pane '{key}' exited early (code {proc.returncode}){detail}")
        clients = ipc.json("clients")
        found = {c.get("class"): c.get("address") for c in clients if c.get("class") in expected and c.get("mapped", True)}
        if expected.issubset(found):
            return {key: found[cid] for key, cid in app_ids.items()}
        time.sleep(0.06)
    raise RuntimeError("Showcase terminals did not map in time")


def build_showcase_card(
    ipc: HyprIPC,
    addrs: dict[str, str],
    canvas_w: int,
    canvas_h: int,
    floating: bool,
) -> int:
    if floating:
        w = int(round(canvas_w * 0.86))
        h = int(round(canvas_h * 0.84))
        x = (canvas_w - w) // 2
        y = (canvas_h - h) // 2
        mode = "floating"
    else:
        x, y, w, h = 0, 0, canvas_w, canvas_h
        mode = "tiled"

    # Assemble atomically with Hyprflip's restore IPC:
    #   Front: 1 full hero pane (Fastfetch)
    #   Back:  2 live panes (btop 63% | clock+spectrum 37%)
    restore_cmd = (
        f"restore {mode} 0 0 {x} {y} {w} {h} "
        f"front horizontal {addrs['fetch']} {addrs['fetch']}:1 "
        f"back horizontal {addrs['btop']} {addrs['btop']}:1.26 {addrs['viz']}:0.74"
    )
    ipc.ctl("hyprflip", restore_cmd)
    card_id = find_card_id(ipc, addrs["fetch"])
    if card_id is None:
        raise RuntimeError("Hyprflip card created but not found in status")
    ipc.ctl("hyprflip", f"card {card_id} name 1 System", check=False)
    ipc.ctl("hyprflip", f"card {card_id} name 2 Monitor", check=False)
    return card_id


def parse_size(text: str) -> tuple[int, int]:
    m = re.fullmatch(r"(\d+)x(\d+)", text.strip())
    if not m:
        raise SystemExit(f"Invalid --size {text!r}; expected WIDTHxHEIGHT, e.g. 1600x900")
    return int(m.group(1)), int(m.group(2))


def run_live(args: argparse.Namespace, theme: dict) -> int:
    ipc = HyprIPC(os.environ.copy())
    try:
        orig_status = ipc.status()
    except Exception as exc:
        raise SystemExit(f"Live Hyprland/Hyprflip session not reachable: {exc}")

    if not orig_status.get("native_cards"):
        raise SystemExit("Hyprflip core with native cards is not loaded in this session")

    orig_ws = ipc.json("activeworkspace").get("id", 1)
    monitors = ipc.json("monitors")
    focused_mon = next((m for m in monitors if m.get("focused")), monitors[0])
    scale = float(focused_mon.get("scale") or 1.0)
    reserved = focused_mon.get("reserved") or [0, 0, 0, 0]
    canvas_w = int(round(focused_mon["width"] / scale)) - int(reserved[0]) - int(reserved[2])
    canvas_h = int(round(focused_mon["height"] / scale)) - int(reserved[1]) - int(reserved[3])

    target_ws = pick_empty_workspace(ipc, args.workspace)
    runtime_dir = Path(tempfile.mkdtemp(prefix="hf-showcase-"))

    stopping = False
    def on_stop(signum, frame):
        nonlocal stopping
        stopping = True
    signal.signal(signal.SIGINT, on_stop)
    signal.signal(signal.SIGTERM, on_stop)

    procs: list[subprocess.Popen] = []
    recorder: subprocess.Popen | None = None
    record_state: dict | None = None
    card_id: int | None = None
    modified_cfg: dict[str, object] = {}

    orig_options: dict[str, object] = dict(orig_status)
    for opt_name, is_bool in (("duration_ms", False), ("notifications", True)):
        try:
            opt = ipc.json("getoption", f"plugin:hyprflip:{opt_name}")
            if isinstance(opt, dict):
                if is_bool:
                    if "bool" in opt:
                        orig_options[opt_name] = bool(opt["bool"])
                    elif "int" in opt:
                        orig_options[opt_name] = bool(opt["int"])
                elif "int" in opt:
                    orig_options[opt_name] = int(opt["int"])
        except Exception:
            pass

    def apply_temp_config(**overrides) -> None:
        parts = []
        for k, v in overrides.items():
            if v is None:
                continue
            modified_cfg.setdefault(k, orig_options.get(k))
            if isinstance(v, bool):
                parts.append(f"{k}={'true' if v else 'false'}")
            elif isinstance(v, str):
                parts.append(f"{k}={json.dumps(v)}")
            else:
                parts.append(f"{k}={v}")
        if parts:
            ipc.repl(f"hl.config({{plugin={{hyprflip={{{','.join(parts)}}}}}}})")

    try:
        ipc.ctl("dispatch", f"hl.dsp.focus({{workspace={target_ws}}})")
        time.sleep(0.15)

        if args.play and "transition" not in modified_cfg and orig_options.get("transition") is not None:
            modified_cfg["transition"] = orig_options["transition"]
        apply_temp_config(
            duration_ms=args.duration if args.duration is not None else (520 if args.play else None),
            transition=args.transition,
            card_frame=args.card_frame,
            accent_ring=args.accent_ring,
            notifications=False if args.play else None,
        )

        procs, app_ids = launch_panes(runtime_dir, os.environ.copy(), theme, canvas_w, canvas_h, args)
        addrs = wait_for_windows(ipc, app_ids, procs, runtime_dir)
        time.sleep(0.25)
        card_id = build_showcase_card(ipc, addrs, canvas_w, canvas_h, args.floating)
        time.sleep(0.35)

        if args.record:
            recorder, record_state = start_recorder(
                args.record, True, ipc, None, None, args.record_size, args.record_cursor,
                log_path=runtime_dir / "recorder.log",
            )
            time.sleep(0.3)

        if args.play:
            print(
                f"SHOWCASE LIVE (workspace {target_ws}, card #{card_id}, theme: {theme['palette']['name']}) — playing {args.sequence}...",
                flush=True,
            )
            run_choreography(
                ipc, card_id, addrs["fetch"], addrs["btop"],
                args.sequence, args.hold_scale, args.loop, lambda: stopping,
                record_t0=record_state["started_at"] if record_state else None,
            )
        else:
            print(
                f"SHOWCASE LIVE (workspace {target_ws}, card #{card_id}, theme: {theme['palette']['name']})\n"
                "  Use your normal Hyprflip shortcuts (Super+Ctrl+Alt+Tab to flip, O to unfold).\n"
                "  Press Ctrl+C here when finished to close the demo and restore your workspace.",
                flush=True,
            )
            while not stopping and all(p.poll() is None for p in procs):
                time.sleep(0.2)
    finally:
        stop_recorder(recorder)
        restore_recorder_host_state(ipc, record_state)
        if card_id is not None:
            ipc.ctl("hyprflip", f"card {card_id} ungroup", check=False)
        for p in reversed(procs):
            if p.poll() is None:
                p.terminate()
        for p in reversed(procs):
            try:
                p.wait(timeout=4)
            except subprocess.TimeoutExpired:
                p.kill()
        if modified_cfg:
            restore_parts = []
            for k, v in modified_cfg.items():
                if v is None:
                    continue
                if isinstance(v, bool):
                    restore_parts.append(f"{k}={'true' if v else 'false'}")
                elif isinstance(v, str):
                    restore_parts.append(f"{k}={json.dumps(v)}")
                else:
                    restore_parts.append(f"{k}={v}")
            if restore_parts:
                ipc.repl(f"hl.config({{plugin={{hyprflip={{{','.join(restore_parts)}}}}}}})", check=False)
        if not args.stay_on_workspace:
            ipc.ctl("dispatch", f"hl.dsp.focus({{workspace={orig_ws}}})", check=False)
        shutil.rmtree(runtime_dir, ignore_errors=True)
    return 0


def run_nested(args: argparse.Namespace, theme: dict) -> int:
    width, height = parse_size(args.size)
    library = find_hyprflip_so(args.plugin)

    # Keep socket directory <= 18 bytes so sockaddr_un.sun_path never truncates.
    root = Path(tempfile.mkdtemp(prefix="hfs-", dir="/tmp"))
    for sub in ("runtime", "config", "cache", "data", "state"):
        (root / sub).mkdir(mode=0o700, exist_ok=True)
    runtime = root / "runtime"

    host_env = os.environ.copy()
    host_ipc = HyprIPC(host_env)
    env = host_env.copy()

    if args.aquamarine:
        if not (args.aquamarine / "libaquamarine.so").exists():
            raise SystemExit(f"No libaquamarine.so in {args.aquamarine}")
        env.update(
            LD_LIBRARY_PATH=str(args.aquamarine),
            AQ_TEST_RENDER_NODE=str(pick_render_node(args.render_node)),
            __EGL_VENDOR_LIBRARY_FILENAMES="/usr/share/glvnd/egl_vendor.d/50_mesa.json",
        )

    parent = Path(env.get("WAYLAND_DISPLAY", "wayland-1"))
    if not parent.is_absolute():
        parent = Path(env["XDG_RUNTIME_DIR"]) / parent
    if not parent.exists():
        raise SystemExit("A running parent Wayland compositor is required for --nested")

    env.update(
        WAYLAND_DISPLAY=str(parent),
        XDG_RUNTIME_DIR=str(runtime),
        XDG_CONFIG_HOME=str(root / "config"),
        XDG_CACHE_HOME=str(root / "cache"),
        XDG_DATA_HOME=str(root / "data"),
        XDG_STATE_HOME=str(root / "state"),
        LIBSEAT_BACKEND="hyprflip-showcase-nested",
        AQ_DRM_DEVICES="/dev/null",
        HYPRLAND_NO_SD_VARS="1",
        HYPRLAND_NO_SD_NOTIFY="1",
        HYPRLAND_NO_CRASHREPORTER="1",
    )
    for key in ("HYPRLAND_INSTANCE_SIGNATURE", "DISPLAY", "DBUS_SESSION_BUS_ADDRESS"):
        env.pop(key, None)

    p = theme["palette"]
    active_border_lua = parse_hypr_border_lua(p.get("hyprland_active_border", ""), "rgba(7aa2f7ee)")
    inactive_border_lua = parse_hypr_border_lua(p.get("hyprland_inactive_border", ""), "rgba(414868aa)")
    bg_hex = strip_hash(p.get("darker_background", p["background"]))
    duration_ms = args.duration if args.duration is not None else 520
    transition = args.transition or "flip"
    card_frame_lua = "true" if args.card_frame else "false"
    accent_ring_lua = "true" if args.accent_ring else "false"
    accent_hex = safe_hex(p.get("accent", "#7AA2F7"), "#7AA2F7")

    cursor_invisible_lua = "true" if ((args.record or args.play) and not args.record_cursor) else "false"

    base_config = f'''hl.monitor({{output="",mode="{width}x{height}@60",position="auto",scale=1}})
hl.config({{
    general={{
        gaps_in=14,
        gaps_out=22,
        border_size=2,
        layout="dwindle",
        col={{
            active_border={active_border_lua},
            inactive_border={inactive_border_lua},
        }},
    }},
    group={{
        col={{
            border_active={active_border_lua},
            border_inactive={inactive_border_lua},
            border_locked_active={active_border_lua},
            border_locked_inactive={inactive_border_lua},
        }},
    }},
    decoration={{
        rounding=10,
        rounding_power=2.6,
        active_opacity=1.0,
        inactive_opacity=1.0,
        dim_inactive=false,
        blur={{enabled=true,size=8,passes=3,ignore_opacity=false,vibrancy=0.22}},
        shadow={{enabled=true,range=26,render_power=3,color="rgba(00000033)"}},
    }},
    animations={{
        enabled=true,
    }},
    cursor={{
        invisible={cursor_invisible_lua},
        hide_at_startup=true,
        inactive_timeout=1,
        hide_on_key_press=true,
    }},
    misc={{
        disable_hyprland_logo=true,
        disable_splash_rendering=true,
        disable_watchdog_warning=true,
        force_default_wallpaper=0,
        background_color="rgb({bg_hex})",
    }},
    input={{follow_mouse=1}},
    debug={{disable_logs=false,enable_stdout_logs=true}},
}})
'''
    config = root / "hyprland.lua"
    config.write_text(base_config)

    stopping = False
    def on_stop(signum, frame):
        nonlocal stopping
        stopping = True
    signal.signal(signal.SIGINT, on_stop)
    signal.signal(signal.SIGTERM, on_stop)

    processes: list[subprocess.Popen] = []
    recorder: subprocess.Popen | None = None
    record_state: dict | None = None
    try:
        with (root / "compositor.log").open("wb") as log:
            compositor = subprocess.Popen(
                ["Hyprland", "--config", str(config)],
                env=env,
                stdout=log,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )
        processes.append(compositor)

        deadline = time.monotonic() + 20
        socket = None
        while time.monotonic() < deadline:
            if compositor.poll() is not None:
                raise RuntimeError(f"Nested Hyprland exited early; see {root / 'compositor.log'}")
            sockets = list(runtime.glob("hypr/*/.socket.sock"))
            displays = [d for d in runtime.glob("wayland-*") if not d.name.endswith(".lock")]
            if sockets and displays:
                socket = sockets[-1]
                env.update(
                    HYPRLAND_INSTANCE_SIGNATURE=socket.parent.name,
                    WAYLAND_DISPLAY=displays[-1].name,
                )
                break
            time.sleep(0.1)
        if socket is None:
            raise RuntimeError("Timed out waiting for nested Hyprland")

        ipc = HyprIPC(env)
        time.sleep(0.8)

        # Render the real wallpaper behind blurred glass when Quickshell is installed.
        if theme["wallpaper"] and shutil.which("quickshell") and not args.no_wallpaper:
            qml_path = root / "wallpaper.qml"
            write_wallpaper_qml(qml_path, theme["wallpaper"], p["background"])
            qs_env = env | {
                "QT_QPA_PLATFORM": "wayland",
                "QSG_RHI_BACKEND": "opengl",
            }
            with (root / "wallpaper.log").open("wb") as wlog:
                qs = subprocess.Popen(
                    ["quickshell", "-p", str(qml_path)],
                    env=qs_env,
                    stdout=wlog,
                    stderr=subprocess.STDOUT,
                    start_new_session=True,
                )
            processes.append(qs)
            time.sleep(0.6)

        copied_lib = root / "hyprflip.so"
        shutil.copy2(library, copied_lib)
        ipc.ctl("plugin", "load", str(copied_lib))

        config.write_text(
            base_config
            + f'''
if hl.plugin.hyprflip then
    hl.config({{plugin={{hyprflip={{
        duration_ms={duration_ms},
        transition="{transition}",
        notifications=false,
        card_frame={card_frame_lua},
        card_gap=14,
        accent_ring={accent_ring_lua},
        accent_color="{accent_hex}",
    }}}}}})
    local modes = {{"flip", "vertical", "slide", "fade", "dissolve", "portal"}}
    local mode_idx = 1
    local frame_on = {card_frame_lua}
    local function run(action, argument)
        return function()
            local plugin = hl.plugin.hyprflip
            if plugin and plugin[action] then plugin[action](argument) end
        end
    end
    hl.bind("F8", run("flip"), {{description="Showcase: flip card"}})
    hl.bind("SUPER + CTRL + ALT + TAB", run("flip"), {{description="Showcase: flip card"}})
    hl.bind("F9", run("unfold"), {{description="Showcase: unfold or fold card"}})
    hl.bind("SUPER + CTRL + ALT + O", run("unfold"), {{description="Showcase: unfold or fold card"}})
    hl.bind("F10", function()
        mode_idx = (mode_idx % #modes) + 1
        hl.config({{plugin={{hyprflip={{transition=modes[mode_idx]}}}}}})
    end, {{description="Showcase: cycle transition"}})
    hl.bind("F11", function()
        frame_on = not frame_on
        hl.config({{plugin={{hyprflip={{card_frame=frame_on}}}}}})
    end, {{description="Showcase: toggle card frame"}})
end
'''
        )
        ipc.ctl("reload")
        errs = ipc.ctl("configerrors", check=False)
        if errs:
            raise RuntimeError(f"Nested config errors: {errs}")

        # Pass original user PipeWire/Pulse env into panes only if live audio enabled.
        pane_env = env.copy()
        if args.live_audio and "XDG_RUNTIME_DIR" in host_env:
            # PipeWire socket lives in host XDG_RUNTIME_DIR.
            pw_sock = Path(host_env["XDG_RUNTIME_DIR"]) / "pipewire-0"
            pa_sock = Path(host_env["XDG_RUNTIME_DIR"]) / "pulse/native"
            if pw_sock.exists():
                pane_env["PIPEWIRE_RUNTIME_DIR"] = host_env["XDG_RUNTIME_DIR"]
            if pa_sock.exists():
                pane_env["PULSE_SERVER"] = f"unix:{pa_sock}"

        # Query the nested compositor's real monitor size (which adapts if the host
        # tiles the nested window) so fonts scale boldly to the actual canvas.
        eff_w, eff_h = width, height
        if not args.record:
            try:
                nested_mons = ipc.json("monitors")
                if nested_mons:
                    m0 = nested_mons[0]
                    sc = float(m0.get("scale") or 1.0)
                    eff_w = max(640, int(round(m0["width"] / sc)))
                    eff_h = max(400, int(round(m0["height"] / sc)))
            except Exception:
                pass

        # Build panes without initial flip animation, then restore configured duration.
        ipc.repl("hl.config({plugin={hyprflip={duration_ms=0}}})")
        pane_procs, app_ids = launch_panes(root, pane_env, theme, eff_w, eff_h, args)
        processes.extend(pane_procs)
        addrs = wait_for_windows(ipc, app_ids, pane_procs, root)
        time.sleep(0.35)
        card_id = build_showcase_card(ipc, addrs, eff_w, eff_h, args.floating)
        ipc.repl(f"hl.config({{plugin={{hyprflip={{duration_ms={duration_ms}}}}}}})")
        time.sleep(0.35)

        if args.session_file:
            session_data = {
                "XDG_RUNTIME_DIR": env["XDG_RUNTIME_DIR"],
                "WAYLAND_DISPLAY": env["WAYLAND_DISPLAY"],
                "HYPRLAND_INSTANCE_SIGNATURE": env["HYPRLAND_INSTANCE_SIGNATURE"],
                "card_id": card_id,
            }
            args.session_file.write_text(json.dumps(session_data))

        if args.record:
            recorder, record_state = start_recorder(
                args.record,
                False,
                host_ipc,
                compositor.pid,
                (width, height),
                args.record_size,
                args.record_cursor,
                log_path=root / "recorder.log",
            )
            time.sleep(0.35)

        if args.play:
            print(
                f"SHOWCASE NESTED ({width}x{height}, card #{card_id}, theme: {theme['palette']['name']}) — playing {args.sequence}...",
                flush=True,
            )
            run_choreography(
                ipc, card_id, addrs["fetch"], addrs["btop"],
                args.sequence, args.hold_scale, args.loop, lambda: stopping,
                record_t0=record_state["started_at"] if record_state else None,
            )
        else:
            print(
                f"SHOWCASE NESTED ({width}x{height}, card #{card_id}, theme: {theme['palette']['name']})\n"
                "  Click inside the nested window:\n"
                "    F8  Flip card       F9   Unfold / fold all 3 panes\n"
                "    F10 Cycle motion    F11  Toggle card frame\n"
                "  Press Ctrl+C here to exit cleanly.",
                flush=True,
            )
            while not stopping and compositor.poll() is None:
                time.sleep(0.2)
    finally:
        stop_recorder(recorder)
        for proc in reversed(processes):
            if proc.poll() is None:
                proc.terminate()
        for proc in reversed(processes):
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        restore_recorder_host_state(host_ipc, record_state)
        if args.session_file:
            args.session_file.unlink(missing_ok=True)
        shutil.rmtree(root, ignore_errors=True)
    return 0


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--nested",
        action="store_true",
        help="Run in an isolated Wayland-nested Hyprland window instead of the live desktop",
    )
    parser.add_argument(
        "--play",
        action="store_true",
        help="Run the timed demonstration choreography automatically",
    )
    parser.add_argument(
        "--sequence",
        choices=("standard", "transitions", "flip-only"),
        default="standard",
        help="Choreography sequence for --play (default: standard)",
    )
    parser.add_argument(
        "--loop",
        action="store_true",
        help="Repeat --play choreography continuously until Ctrl+C",
    )
    parser.add_argument(
        "--hold-scale",
        type=float,
        default=1.0,
        help="Multiplier for choreography hold durations (default: 1.0)",
    )
    parser.add_argument(
        "--workspace",
        type=int,
        help="Live desktop workspace number (default: first unused workspace >= 6)",
    )
    parser.add_argument(
        "--stay-on-workspace",
        action="store_true",
        help="Live mode: stay on the showcase workspace after exit",
    )
    parser.add_argument(
        "--floating",
        action="store_true",
        help="Build the card as a centered floating showcase frame over the wallpaper",
    )
    parser.add_argument(
        "--size",
        default="1600x900",
        help="Nested window resolution WIDTHxHEIGHT (default: 1600x900)",
    )
    parser.add_argument(
        "--theme",
        help="Omarchy theme slug or path (default: current active desktop theme)",
    )
    parser.add_argument(
        "--wallpaper",
        type=Path,
        help="Wallpaper image path for --nested mode (default: active theme background)",
    )
    parser.add_argument(
        "--no-wallpaper",
        action="store_true",
        help="Nested mode: use solid theme backdrop instead of wallpaper layer",
    )
    parser.add_argument(
        "--logo",
        type=Path,
        help="Optional ASCII logo file for the Fastfetch front pane",
    )
    parser.add_argument(
        "--scale",
        type=float,
        default=1.0,
        help="Font size multiplier across all 3 panes (default: 1.0; try 1.15 for tiny insets)",
    )
    parser.add_argument(
        "--alpha",
        type=float,
        help="Override frosted-glass terminal alpha 0.0..1.0 (default: follows light/dark theme)",
    )
    parser.add_argument(
        "--btop-graph",
        choices=("block", "braille"),
        default="block",
        help="btop graph symbol style (default: block — thickest and cleanest when shrunk down)",
    )
    parser.add_argument(
        "--live-audio",
        action="store_true",
        help="React to desktop PipeWire audio in the visualizer pane when sound plays",
    )
    parser.add_argument(
        "--duration",
        type=int,
        help="Flip animation duration in ms (default: 520 in --play/--nested)",
    )
    parser.add_argument(
        "--transition",
        choices=("flip", "vertical", "slide", "fade", "dissolve", "portal"),
        help="Starting transition mode",
    )
    parser.add_argument(
        "--card-frame",
        action=argparse.BooleanOptionalAction,
        default=None,
        help="Enable or disable Hyprflip's card frame header",
    )
    parser.add_argument(
        "--accent-ring",
        action=argparse.BooleanOptionalAction,
        default=None,
        help="Enable or disable Hyprflip's accent ring around the card",
    )
    parser.add_argument(
        "--record",
        type=Path,
        help="Record the showcase directly to an MP4 file via gpu-screen-recorder",
    )
    parser.add_argument(
        "--record-size",
        help="Output resolution for --record (e.g. 1920x1080)",
    )
    parser.add_argument(
        "--record-cursor",
        action="store_true",
        help="Include the mouse cursor in --record captures (hidden by default)",
    )
    parser.add_argument(
        "--plugin",
        type=Path,
        help="Nested mode: path to hyprflip.so (default: build/hyprflip.so or installed core)",
    )
    parser.add_argument(
        "--aquamarine",
        type=Path,
        help="Nested mode: patched Aquamarine build dir for non-NVIDIA headless rendering",
    )
    parser.add_argument(
        "--render-node",
        type=Path,
        help="Nested mode: render node for --aquamarine",
    )
    parser.add_argument(
        "--session-file",
        type=Path,
        help=argparse.SUPPRESS,
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    theme = load_theme(args.theme, args.wallpaper)
    if args.nested:
        return run_nested(args, theme)
    return run_live(args, theme)


if __name__ == "__main__":
    raise SystemExit(main())
