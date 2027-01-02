#!/usr/bin/env python3
"""Shared card workflows with a replaceable choice/input/progress frontend."""
import argparse
from copy import deepcopy
from contextlib import contextmanager, nullcontext
from dataclasses import dataclass, replace
import fcntl
import hashlib
import html
import json
from itertools import combinations
import math
import os
from pathlib import Path
import re
import select
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import time
import unicodedata
import urllib.parse
import uuid

_SUBPROCESS_RUN = subprocess.run
_TIME_SLEEP = time.sleep
_WAKE_EVENTS = (
    b'openwindow>>',
    b'activewindowv2>>',
    b'workspacev2>>',
    b'windowtitlev2>>',
    b'closewindow>>',
    b'movewindowv2>>',
)


# The most faces a saved recipe may have. A schema bound, deliberately above the core's own cap
# (container_max_faces), so that a core holding more never makes an older library unreadable.
RECIPE_MAX_FACES = 8


class SetupError(RuntimeError):
    pass


class Cancelled(Exception):
    pass


class MenuUnavailable(SetupError):
    pass


class Busy(SetupError):
    pass


class CoreUnavailable(SetupError):
    """Hyprland answered, but not as a Hyprflip core does: none is loaded."""


def fullscreen_card_only(card, windows, workspace):
    """True when every fullscreen app on the workspace belongs to this native card.

    Native dwindle/floating cards keep editing while fullscreen; two-window
    groups, or an unrelated fullscreen app, still need it left first.
    """
    fullscreen = {a for a, w in windows.items() if w.get('fullscreen') and w['workspace']['id'] == workspace}
    members = {a for face in card.get('faces', []) for a in face}
    return bool(fullscreen) and bool(card.get('native_group')) and fullscreen <= members


def mark_address(ipc, address):
    """Mark an app without focusing it; focus would pull a card out of fullscreen."""
    if not isinstance(address, str) or not re.fullmatch(r'0x[0-9a-fA-F]+', address):
        raise SetupError('The selected window is no longer available.')
    ipc.action('mark ' + address)


def face_name(index):
    """A card face as the core names it: Front, Back, then Face 3, Face 4 and so on."""
    return ('Front', 'Back')[index] if index in (0, 1) else f'Face {index + 1}'


def name_words(names):
    """Face names for the core's restore line: name <face from 1> <percent-encoded name>."""
    words = []
    for index, name in enumerate(names):
        if isinstance(name, str) and name.strip():
            words += ["name", str(index + 1), urllib.parse.quote(name.strip()[:47], safe="")]
    return words


def restore_words(count):
    """The words that open each face of the core's restore line: front, back, then face for the rest."""
    return ['front', 'back'][:count] + ['face'] * max(0, count - 2)


def max_faces(state):
    """The faces a card may have. A core that does not say holds two."""
    value = state.get('container_max_faces')
    return value if type(value) is int and value >= 2 else 2


def show_face(ipc, card, index, state):
    """Turns a card straight to one face; a core without numbered faces turns it once."""
    if 'container_max_faces' in state:
        ipc.action(f'card {int(card["id"])} show {int(index) + 1}')
    else:
        ipc.focused((card['current'], 'flip'))


def card_layout_available(state, layout):
    """Cards live on Omarchy's default dwindle layout, built by the core itself."""
    return bool(state.get('container_provider') and state.get('native_cards')) and layout == 'dwindle'


MENU_BACKENDS = ('auto', 'omarchy', 'fuzzel', 'rofi', 'wofi')


def menu_preference(env=None):
    env = os.environ if env is None else env
    value = env.get('HYPRFLIP_MENU', 'auto').strip().lower() or 'auto'
    if value not in MENU_BACKENDS:
        raise SetupError('HYPRFLIP_MENU must be auto, omarchy, fuzzel, rofi or wofi.')
    return value


def omarchy_running(env=None):
    env = os.environ if env is None else env
    if not shutil.which('omarchy-shell', path=env.get('PATH', os.defpath)):
        return False
    try:
        result = subprocess.run(['omarchy-shell', 'shell', 'ping'], capture_output=True,
                                text=True, timeout=2, env=env | {'OMARCHY_SHELL_IPC_TIMEOUT': '1s'})
        return result.returncode == 0 and result.stdout.strip() == 'ok'
    except (OSError, subprocess.TimeoutExpired):
        return False


def select_menu_backend(env=None, omarchy_available=None):
    env = os.environ if env is None else env
    preference = menu_preference(env)
    if preference in ('auto', 'omarchy'):
        if omarchy_available is None:
            omarchy_available = omarchy_running(env)
        if omarchy_available:
            return 'omarchy'
        if preference == 'omarchy':
            raise MenuUnavailable('The Omarchy shell is unavailable. Start it or use HYPRFLIP_MENU=auto.')
    candidates = MENU_BACKENDS[2:] if preference == 'auto' else (preference,)
    for name in candidates:
        if shutil.which(name, path=env.get('PATH', os.defpath)):
            return name
    if preference != 'auto':
        raise MenuUnavailable(f'{preference.capitalize()} is not installed. Install it or use HYPRFLIP_MENU=auto.')
    raise MenuUnavailable('No card menu is available. Install Fuzzel, Rofi with Wayland support, or Wofi, '
                          'then open Hyprflip again. A running Omarchy shell also works.')


TRANSITIONS = {
    'flip': ('Flip', 'Turn sideways'),
    'vertical': ('Vertical flip', 'Turn top to bottom'),
    'slide': ('Slide', 'Move faces sideways'),
    'fade': ('Fade', 'Blend faces gently'),
    'dissolve': ('Dissolve', 'Experimental · Reveal in soft fragments'),
    'portal': ('Portal', 'Experimental · Reveal from the centre'),
    'instant': ('Instant', 'Switch without motion'),
}

# Chromium-based browsers name --app windows <browser>-<host>__<path>-<profile>.
# Helium reports the chrome- prefix. Saved cards compare the part after the
# prefix so a web app still matches after the default browser changes.
WEB_APP_CLASS = re.compile(r'(?:brave|chrome|chromium|google-chrome|msedge|microsoft-edge|vivaldi|opera|helium)-(.+__.*)')

# hyprctl's own last line when a request got no answer from Hyprland. After a
# batch it still exits 0 (0.56), so these are read from its output.
NO_ANSWER = re.compile(r"(Couldn't .+|HYPRLAND_INSTANCE_SIGNATURE was not set!.+) \([1-6]\)")
# A special workspace that Hyprctl.move reaches by its name.
SPECIAL_NAME = re.compile(r'special:[A-Za-z0-9_.-]{1,56}')
# A monitor as a focus names it. Hyprland reads a lone letter or a number as a direction or an id.
MONITOR_NAME = re.compile(r'[A-Za-z][A-Za-z0-9_.-]{1,55}')


class Hyprctl:
    def __init__(self, env=None):
        self.env = env
        self._socket_cache = None

    def _socket_path(self):
        # Tests that patch subprocess.run or place a recording hyprctl wrapper
        # ahead of the system binary on PATH keep using subprocess.run.
        if subprocess.run is not _SUBPROCESS_RUN:
            return None
        env = os.environ if self.env is None else self.env
        key = (env.get('PATH', os.defpath), env.get('XDG_RUNTIME_DIR', ''),
               env.get('HYPRLAND_INSTANCE_SIGNATURE', ''), env.get('HYPRFLIP_USE_HYPRCTL', ''))
        if self._socket_cache is not None and self._socket_cache[0] == key:
            return self._socket_cache[1]
        path = None
        if not key[3] and key[1] and key[2]:
            binary = shutil.which('hyprctl', path=key[0])
            if binary and os.path.realpath(binary) in ('/usr/bin/hyprctl', '/bin/hyprctl'):
                candidate = Path(key[1]) / 'hypr' / key[2] / '.socket.sock'
                try:
                    if stat.S_ISSOCK(candidate.stat().st_mode):
                        path = str(candidate)
                except OSError:
                    pass
        self._socket_cache = (key, path)
        return path

    @staticmethod
    def _socket_payload(args):
        if len(args) >= 2 and args[0] == '-j' and not args[1].startswith('-'):
            return 'j/' + ' '.join(args[1:])
        if len(args) >= 2 and args[0] in ('hyprflip', 'dispatch', 'eval', 'repl'):
            return '/' + ' '.join(args)
        return None

    @staticmethod
    def _send_socket(path, payload, timeout=8):
        max_bytes = 16 * 1024 * 1024
        chunks, total = [], 0
        deadline = time.monotonic() + timeout
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
                sock.settimeout(timeout)
                sock.connect(path)
                sock.sendall(payload.encode('utf-8'))
                while True:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise TimeoutError('Hyprland socket timed out.')
                    sock.settimeout(remaining)
                    chunk = sock.recv(65536)
                    if not chunk:
                        break
                    total += len(chunk)
                    if total > max_bytes:
                        raise SetupError('Hyprland reply exceeded size limit.')
                    chunks.append(chunk)
        except SetupError:
            raise
        except (OSError, TimeoutError) as error:
            raise SetupError('Hyprland is not responding.') from error
        if not chunks:
            raise SetupError('Hyprland is not responding.')
        return b''.join(chunks).decode('utf-8', errors='replace')

    @staticmethod
    def _check_reply(args, reply):
        if reply == 'unknown request':
            if args and args[0] == 'hyprflip':
                raise CoreUnavailable('Hyprflip is unavailable. Load the container plugin and try again.')
            raise SetupError('Hyprland is not responding.')
        if reply == 'Invalid dispatcher':
            raise SetupError(reply)
        if reply.startswith('error') or (not reply.startswith(('{', '[')) and 'Lua error' in reply):
            raise SetupError(reply.removeprefix('error: ').strip() or 'Hyprland is not responding.')

    def call(self, *args):
        # Replies carry text that apps and people choose (window classes, workspace
        # names), so bytes that are not UTF-8 are replaced, and "Lua error" counts
        # only in a reply that is not JSON.
        sock = self._socket_path()
        payload = self._socket_payload(args) if sock else None
        if sock and payload is not None:
            reply = self._send_socket(sock, payload).strip()
            self._check_reply(args, reply)
            return reply
        result = subprocess.run(['hyprctl', *args], env=self.env, capture_output=True,
                                encoding='utf-8', errors='replace', timeout=8)
        reply = result.stdout.strip()
        if result.returncode:
            raise SetupError(reply.removeprefix('error: ').strip() or 'Hyprland is not responding.')
        self._check_reply(args, reply)
        return reply

    def data(self, *args):
        try:
            return json.loads(self.call(*args))
        except ValueError as error:
            # Such as "unknown request": Hyprland has no hyprflip command to run.
            raise CoreUnavailable('Hyprflip is unavailable. Load the container plugin and try again.') from error

    def windows(self):
        result = {}
        for w in self.data('-j', 'clients'):
            # Hyprland 0.57 omits workspace.id on special workspaces.
            ws = w.get('workspace')
            if isinstance(ws, dict) and 'id' not in ws:
                ws['id'] = 0
            result[w['address']] = w
        return result

    def status(self):
        return self.data('hyprflip', 'status')

    def action(self, action):
        return self.call('hyprflip', action)

    def batch(self, commands):
        # One request that Hyprland runs whole, with one reply per command. A
        # refused command is just its reply; only a request that got no answer
        # raises. Hyprland splits the request on ';' outside brackets.
        if not commands or any(not isinstance(c, str) or not c.strip() or set(c) & set(';[]\x00\r\n') for c in commands):
            raise SetupError('The card action is unavailable.')
        sock = self._socket_path()
        if sock:
            output = self._send_socket(sock, '[[BATCH]]' + ' ; '.join(commands)).strip()
            if not output or NO_ANSWER.fullmatch(output.rpartition('\n')[2]):
                raise SetupError('Hyprland is not responding.')
            return [reply.strip() for reply in output.split('\n\n\n')]
        try:
            result = subprocess.run(['hyprctl', '--batch', ' ; '.join(commands)], env=self.env,
                                    capture_output=True, encoding='utf-8', errors='replace', timeout=8)
        except (OSError, subprocess.TimeoutExpired) as error:
            raise SetupError('Hyprland is not responding.') from error
        output = result.stdout.strip()
        if result.returncode or not output or NO_ANSWER.fullmatch(output.rpartition('\n')[2]):
            raise SetupError('Hyprland is not responding.')
        return [reply.strip() for reply in output.split('\n\n\n')]

    def _state_root(self):
        env = self.env if self.env is not None else os.environ
        home = Path(env.get('HOME') or Path.home())
        root = Path(env.get('XDG_STATE_HOME') or str(home / '.local/state')) / 'hyprflip'
        root.mkdir(parents=True, exist_ok=True)
        return root

    def save_transition(self, mode):
        if mode not in TRANSITIONS:
            raise SetupError('Choose a transition from the menu.')
        root = self._state_root()
        path = root / 'transition'
        previous = path.read_bytes() if path.exists() else None
        old_mode = self.status()['transition']
        # This is a plain mode name, not a sourced configuration program.
        temporary = path.with_name('transition-' + uuid.uuid4().hex)
        try:
            temporary.write_text(mode + '\n')
            temporary.replace(path)
            self.call('eval', f'hl.config({{plugin={{hyprflip={{transition="{mode}"}}}}}})')
            if self.status()['transition'] != mode:
                raise SetupError('The transition preference could not be applied.')
        except Exception:
            if previous is None:
                path.unlink(missing_ok=True)
            else:
                temporary.write_bytes(previous)
                temporary.replace(path)
            if old_mode in TRANSITIONS:
                try:
                    self.call('eval', f'hl.config({{plugin={{hyprflip={{transition="{old_mode}"}}}}}})')
                except (SetupError, OSError, subprocess.TimeoutExpired):
                    pass
            raise
        finally:
            temporary.unlink(missing_ok=True)

    def focus(self, address):
        if not re.fullmatch(r'0x[0-9a-fA-F]+', address):
            raise SetupError('The selected window is no longer available.')
        self.call('dispatch', f'hl.dsp.focus({{window="address:{address}"}})')
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if self.data('-j', 'activewindow').get('address') == address:
                return
            time.sleep(.01)
        raise SetupError('The window could not receive focus. Close any fullscreen overlay and try again.')

    def save_duration(self, value):
        if type(value) is not int or not 0 <= value <= 2000:
            raise SetupError('Choose a duration between 0 and 2000 milliseconds.')
        root = self._state_root()
        path = root / 'duration_ms'
        previous = path.read_bytes() if path.exists() else None
        old = self.data('-j', 'getoption', 'plugin:hyprflip:duration_ms')['int']
        if type(old) is not int or not 0 <= old <= 2000:
            raise SetupError('The current duration could not be read.')
        temporary = path.with_name('duration-' + uuid.uuid4().hex)
        try:
            temporary.write_text(str(value) + '\n')
            temporary.replace(path)
            self.call('eval', 'hl.config({plugin={hyprflip={duration_ms=%d}}})' % value)
            if self.data('-j', 'getoption', 'plugin:hyprflip:duration_ms')['int'] != value:
                raise SetupError('The duration could not be applied.')
        except Exception:
            if previous is None: path.unlink(missing_ok=True)
            else:
                temporary.write_bytes(previous); temporary.replace(path)
            try: self.call('eval', 'hl.config({plugin={hyprflip={duration_ms=%d}}})' % old)
            except (SetupError, OSError, subprocess.TimeoutExpired): pass
            raise
        finally:
            temporary.unlink(missing_ok=True)

    def _save_preference(self, filename, text, field, value, old, lua, failure):
        # Persist first so the next login matches; restore both on any failure.
        root = self._state_root()
        path = root / filename
        previous = path.read_bytes() if path.exists() else None
        temporary = path.with_name(filename + '-' + uuid.uuid4().hex)
        def apply(current):
            self.call('eval', 'hl.config({plugin={hyprflip={%s=%s}}})' % (field, lua(current)))
        try:
            temporary.write_text(text + '\n'); temporary.replace(path)
            apply(value)
            if self.status().get(field) != value:
                raise SetupError(failure)
        except Exception:
            if previous is None: path.unlink(missing_ok=True)
            else:
                temporary.write_bytes(previous); temporary.replace(path)
            try: apply(old)
            except (SetupError, OSError, subprocess.TimeoutExpired): pass
            raise
        finally:
            temporary.unlink(missing_ok=True)

    def save_appearance(self, style):
        if style not in ('classic', 'frame'):
            raise SetupError('Choose Classic tabs or Card frame.')
        if style == 'frame':
            raise SetupError('Card frame appearance is currently disabled.')
        current = self.status().get('card_frame')
        if type(current) is not bool:
            raise SetupError('Update Hyprflip to change the card appearance here.')
        # Card frame is disabled; remove any stale saved appearance preference.
        (self._state_root() / 'appearance').unlink(missing_ok=True)

    def save_spacing(self, value):
        if type(value) is not int or not -1 <= value <= 128:
            raise SetupError('Choose Desktop spacing or a gap between 0 and 128 pixels.')
        old = self.status().get('card_gap')
        if type(old) is not int or not -1 <= old <= 128:
            raise SetupError('Update Hyprflip to change app spacing.')
        self._save_preference('card_gap', str(value), 'card_gap', value, old, lambda gap: '%d' % gap,
                              'The app spacing could not be applied.')

    def save_accent_ring(self, enabled):
        if type(enabled) is not bool:
            raise SetupError('Turn the accent ring on or off.')
        current = self.status().get('accent_ring')
        if type(current) is not bool:
            raise SetupError('Update Hyprflip to use the accent ring.')
        self._save_preference('accent_ring', 'on' if enabled else 'off', 'accent_ring', enabled, current,
                              lambda on: 'true' if on else 'false', 'The accent ring could not be applied.')

    def save_nearby_card(self, enabled):
        """Card keys from a window in no card (a terminal beside its card) act on the card on its workspace."""
        if type(enabled) is not bool:
            raise SetupError('Turn card keys beside a card on or off.')
        current = self.status().get('nearby_card')
        if type(current) is not bool:
            raise SetupError('Update Hyprflip to use card keys beside a card.')
        self._save_preference('nearby_card', 'on' if enabled else 'off', 'nearby_card', enabled, current,
                              lambda on: 'true' if on else 'false', 'Card keys beside a card could not be changed.')

    def save_accent_color(self, color):
        if not isinstance(color, str) or not re.fullmatch(r'#[0-9A-Fa-f]{6}', color):
            raise SetupError('Use an accent color like #F78DBB.')
        color = color.upper()
        current = self.status().get('accent_color')
        if not isinstance(current, str) or not re.fullmatch(r'(#[0-9A-Fa-f]{6})?', current):
            raise SetupError('Update Hyprflip to use the accent ring.')
        if current == color:
            return
        self._save_preference('accent_color', color, 'accent_color', color, current, lambda c: '"%s"' % c,
                              'The accent color could not be applied.')

    def save_fullscreen_divider(self, width):
        if type(width) is not int or not 0 <= width <= 16:
            raise SetupError('Choose a divider between 0 and 16 pixels.')
        current = self.status().get('fullscreen_divider')
        if type(current) is not int or not 0 <= current <= 16:
            raise SetupError('Update Hyprflip to use card fullscreen.')
        self._save_preference('fullscreen_divider', str(width), 'fullscreen_divider', width, current, lambda w: '%d' % w,
                              'The fullscreen divider could not be applied.')

    def save_divider_color(self, color):
        # Empty follows the accent color, then the active border.
        if not isinstance(color, str) or not re.fullmatch(r'(#[0-9A-Fa-f]{6})?', color):
            raise SetupError('Use a divider color like #F78DBB, or follow the accent.')
        color = color.upper()
        current = self.status().get('divider_color')
        if not isinstance(current, str) or not re.fullmatch(r'(#[0-9A-Fa-f]{6})?', current):
            raise SetupError('Update Hyprflip to use card fullscreen.')
        if current == color:
            return
        self._save_preference('divider_color', color, 'divider_color', color, current, lambda c: '"%s"' % c,
                              'The divider color could not be applied.')

    def leave_fullscreen(self, address):
        if not re.fullmatch(r'0x[0-9a-fA-F]+', address):
            raise SetupError('The selected window is no longer available.')
        self.call('dispatch', f'hl.dsp.window.fullscreen({{window="address:{address}",action="unset"}})')

    def focused(self, *operations):
        # Keep focus validation and the action together; a pointer/app focus
        # event can otherwise arrive between separate hyprctl requests.
        chunks = []
        for address, action in operations:
            if not re.fullmatch(r'0x[0-9a-fA-F]+', address):
                raise SetupError('The selected window is no longer available.')
            name, _, argument = action.partition(' ')
            if not (name in ('mark', 'pair', 'card', 'release', 'unpair', 'other_side', 'flip', 'unfold', 'floating', 'fullscreen') and not argument or
                    name == 'workspace' and re.fullmatch(r'[1-9][0-9]{0,9}', argument) and int(argument) <= 2147483647 or
                    name == 'other_side' and re.fullmatch(r'0x[0-9a-fA-F]+', argument) or
                    name == 'attach' and argument in ('horizontal', 'vertical', 'face') or
                    name == 'layout' and argument in ('horizontal', 'vertical', 'balance') or
                    name == 'arrange' and re.fullmatch(r'(horizontal|vertical)( 0x[0-9a-fA-F]+:[0-9.eE+-]+){1,5}', argument) or
                    name == 'replace' and re.fullmatch(r'0x[0-9a-fA-F]+ 0x[0-9a-fA-F]+', argument) or
                    name == 'preview' and argument in TRANSITIONS):
                raise SetupError('The card action is unavailable.')
            parameter = json.dumps(argument) if argument else ''
            chunks.append(f'''do
                local target = hl.get_window("address:{address}")
                assert(target, "The selected app closed. Open the picker again.")
                hl.dispatch(hl.dsp.focus({{window="address:{address}"}}))
                local current = hl.get_active_window()
                assert(current and current.address == target.address,
                       "The selected app could not receive focus. Close any overlay and try again.")
                assert(hl.plugin.hyprflip.{name}({parameter}))
            end''')
        self.call('eval', '\n'.join(chunks))

    def move(self, address, workspace):
        # A workspace number, or a special workspace by its name: an app taken
        # from one goes back there if the card cannot be made.
        special = isinstance(workspace, str)
        if (not re.fullmatch(r'0x[0-9a-fA-F]+', address) or
                not (SPECIAL_NAME.fullmatch(workspace) if special else 0 < workspace < 2**31)):
            raise SetupError('The selected app or workspace is no longer available.')
        self.call('dispatch', f'hl.dsp.window.move({{window="address:{address}",workspace="{workspace}",follow=false}})')
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            window = self.windows().get(address)
            if window and window['workspace']['name' if special else 'id'] == workspace:
                return
            time.sleep(.04)
        raise SetupError('The app could not move to the card workspace. Open the picker and try again.')

    def tile(self, window):
        address = window['address']
        if not re.fullmatch(r'0x[0-9a-fA-F]+', address):
            raise SetupError('The selected app is no longer available.')
        chilled = any(t.rstrip('*') == 'chillmode' for t in window.get('tags', []))
        if chilled:
            self.call('eval', f'assert(chillmode and chillmode.handoff and chillmode.handoff("{address}"), '
                      '"Chill mode needs the Hyprflip integration before this app can join a card.")')
        else:
            self.call('dispatch', f'hl.dsp.window.float({{window="address:{address}",action="disable"}})')
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            current = self.windows().get(address)
            if current and not current['floating']:
                return
            time.sleep(.04)
        raise SetupError('The app could not stay inside the card layout. Check its floating window rule, then try again.')

    def restore_float(self, window):
        address = window['address']
        if not re.fullmatch(r'0x[0-9a-fA-F]+', address):
            raise SetupError('The selected app is no longer available.')
        x, y = map(int, window['at'])
        width, height = map(int, window['size'])
        chilled = any(t.rstrip('*') == 'chillmode' for t in window.get('tags', []))
        if chilled:
            self.call('eval', f'assert(chillmode and chillmode.handback and '
                      f'chillmode.handback("{address}", {x}, {y}, {width}, {height}), '
                      '"Chill mode could not restore the app position.")')
        else:
            self.call('eval', f'hl.dispatch(hl.dsp.window.float({{window="address:{address}",action="enable"}})); '
                      f'hl.dispatch(hl.dsp.window.resize({{window="address:{address}",x={width},y={height}}})); '
                      f'hl.dispatch(hl.dsp.window.move({{window="address:{address}",x={x},y={y}}}))')


HERDR_POPOUT_TITLE = re.compile(r'^(?:Herdr · (?:Spaces|Agents|Spaces & Agents|Recap|Team Chat)$|Chat · .+)')


def window_has_tag(window, tag):
    tags = window.get('tags') if isinstance(window, dict) else None
    if not isinstance(tags, (list, tuple)):
        return False
    return any(isinstance(t, str) and t.rstrip('*') == tag for t in tags)


def is_main_herdr_window(window):
    if not isinstance(window, dict):
        return False
    cls = str(window.get('initialClass') or window.get('class') or '').lower()
    if cls != 'herdr-app':
        return False
    if window_has_tag(window, 'omarelay-main-herdr'):
        return True
    if window_has_tag(window, 'omarelay-popout'):
        return False
    if window_has_tag(window, 'hyprflip-cover-only'):
        return True
    for key in ('title', 'initialTitle'):
        title = window.get(key)
        if isinstance(title, str) and HERDR_POPOUT_TITLE.match(title):
            return False
    return True


def is_cover_only_window(window):
    return isinstance(window, dict) and (window_has_tag(window, 'hyprflip-cover-only') or is_main_herdr_window(window))


def _trusted_ovis_script(root):
    try:
        raw = Path(root)
        if not raw.is_absolute():
            return None
        resolved_root = raw.resolve(strict=True)
        ovis = (resolved_root / 'scripts/ovis.py').resolve(strict=True)
        if not ovis.is_file():
            return None
        # Keep the launcher inside the resolved root and refuse world-writable script/parent.
        ovis.relative_to(resolved_root)
        for path in (resolved_root, ovis.parent, ovis):
            st = path.stat()
            if st.st_mode & 0o002:
                return None
        return ovis
    except (OSError, ValueError):
        return None


def inapse_space_create_command():
    roots = []
    env_root = os.environ.get('OMARELAY_ROOT')
    if env_root:
        roots.append(env_root)
    xdg_data = os.environ.get('XDG_DATA_HOME')
    if xdg_data and Path(xdg_data).is_absolute():
        roots.append(Path(xdg_data) / 'omarelay/current')
    home = os.environ.get('HOME')
    if home and Path(home).is_absolute():
        roots.append(Path(home) / '.local/share/omarelay/current')
    for root in roots:
        ovis = _trusted_ovis_script(root)
        if ovis is not None:
            return [sys.executable, '--', str(ovis), 'workspace-browsers', 'cards', 'key', 'create', '--app']
    return None


def clean(text, limit=120):
    return ' '.join(''.join(' ' if unicodedata.category(c).startswith('C') else c
                            for c in str(text)).split())[:limit]


def app_name(window):
    name = window.get('class') or window.get('initialClass') or 'Window'
    lower = name.lower()
    if 'gmail' in lower or 'mail.google.com' in lower:
        return 'Gmail'
    if 'whatsapp' in lower:
        return 'WhatsApp'
    return clean({'org.telegram.desktop': 'Telegram', 'brave-browser': 'Brave', 'herdr-app': 'Herdr',
                  'foot': 'Terminal', 'kitty': 'Terminal', 'Alacritty': 'Terminal'}.get(name, name), 60)


def joined(*parts):
    return ' · '.join(part for part in parts if part)


@dataclass(frozen=True)
class Choice:
    value: str
    label: str
    detail: str = ''
    # A window title. Menus that take rows on stdin show it; the Omarchy menu
    # does not unless HYPRFLIP_MENU_TITLES is set, because its rows travel on
    # command lines other users can read.
    title: str = ''


def window_choices(windows, arranging=False):
    result, seen = [], set()
    for window in windows:
        label, title = app_name(window), clean(window.get('title') or 'Open window')
        detail = 'Resizes to fit card' if arranging and window.get('floating') else ''
        original, number = label, 1
        while (label, detail, title) in seen:
            number += 1
            label = f'{original} ({number})'
        seen.add((label, detail, title))
        result.append(Choice(window['address'], label, detail, title))
    return result


def workspace_name(window):
    workspace = window['workspace']
    number, name = workspace.get('id', 0), clean(workspace.get('name', ''), 40)
    if not number and name:
        return name
    return str(number) if not name or name == str(number) else f'{number} ({name})'


# What bootstrap.py installed into ~/.local/lib/hyprflip, file by file, kept in the state directory beside
# installed-commit: {"commit": ..., "files": {name: {"sha256", "size", "mtime_ns"}}}.
INSTALLED_FILES = 'installed-files.json'


def library_files(lib):
    """The files an install puts in lib: the core and its helpers, never a backup, cache or directory."""
    try:
        return {p.name: p for p in lib.iterdir()
                if p.is_file() and p.suffix in ('.so', '.py', '.lua') and '.bak' not in p.name}
    except OSError:
        return {}


def file_print(path):
    info = path.stat()
    return {'sha256': hashlib.sha256(path.read_bytes()).hexdigest(), 'size': info.st_size, 'mtime_ns': info.st_mtime_ns}


def record_installed_files(lib, state, commit):
    """Records each installed file as it is now, for install_check."""
    data = {'commit': commit, 'files': {name: file_print(path) for name, path in sorted(library_files(lib).items())}}
    temporary = state / (INSTALLED_FILES + '-' + uuid.uuid4().hex)
    try:
        descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(descriptor, 'w', encoding='utf-8') as handle:
            json.dump(data, handle, indent=2)
            handle.write('\n')
            handle.flush()
            os.fsync(handle.fileno())
        temporary.replace(state / INSTALLED_FILES)
    finally:
        temporary.unlink(missing_ok=True)


def install_check(lib, state, status):
    """Whether what runs is what was installed, or None without a record of the install.

    loaded: 'same' when the core status names was loaded from lib's hyprflip.so as that file is now, 'differs'
    when another file or an older copy of it is loaded, 'unknown' for a core that does not say. changed: the
    files in lib that are not as installed, missing or added. A file whose size and time are as recorded is
    taken as it was, so the core is hashed only when it changed.
    """
    try:
        recorded = json.loads((state / INSTALLED_FILES).read_text())['files']
        if not isinstance(recorded, dict): return None
    except (OSError, ValueError, KeyError, TypeError):
        return None
    present, changed = library_files(lib), []
    for name, info in recorded.items():
        path = present.get(name)
        try:
            if path is None:
                changed.append(name)
            elif ((path.stat().st_size, path.stat().st_mtime_ns) != (info.get('size'), info.get('mtime_ns')) and
                  hashlib.sha256(path.read_bytes()).hexdigest() != info.get('sha256')):
                changed.append(name)
        except (OSError, AttributeError):
            changed.append(name)
    changed += [name for name in present if name not in recorded]
    loaded, core, running = 'unknown', lib / 'hyprflip.so', status.get('loaded_file')
    if isinstance(running, dict):
        try:
            now = core.stat()
            same = (Path(str(running.get('path', ''))).resolve() == core.resolve() and
                    (running.get('inode'), running.get('size'), running.get('mtime_ns')) ==
                    (now.st_ino, now.st_size, now.st_mtime_ns))
        except OSError:
            same = False
        loaded = 'same' if same else 'differs'
    return {'loaded': loaded, 'changed': sorted(changed)}


class Request:
    """A newer create/edit request supersedes a waiting picker."""
    def __init__(self, runtime, instance):
        suffix = hashlib.sha256(instance.encode()).hexdigest()[:16]
        self.current = runtime / f'hyprflip-setup-{suffix}.current'
        self.lock = runtime / f'hyprflip-setup-{suffix}.lock'
        self.token = uuid.uuid4().hex

    @contextmanager
    def exclusive(self, timeout=None, cancelled=None):
        # Menus wait for the lock. A program that cannot wait gives a timeout
        # in seconds and gets Busy instead; cancelled() is asked between tries.
        with self.lock.open('a') as handle:
            if timeout is None and cancelled is None:
                fcntl.flock(handle, fcntl.LOCK_EX)
            else:
                deadline = time.monotonic() + (math.inf if timeout is None else timeout)
                while True:
                    if cancelled and cancelled():
                        raise Cancelled()
                    try:
                        fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
                        break
                    except BlockingIOError:
                        if time.monotonic() >= deadline:
                            raise Busy('Another card change is still in progress. Try again in a moment.')
                        time.sleep(.05)
            yield

    def start(self):
        with self.exclusive():
            temporary = self.current.with_name(self.current.name + '-' + uuid.uuid4().hex)
            try:
                descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
                with os.fdopen(descriptor, 'w', encoding='utf-8') as handle:
                    handle.write(self.token)
                    handle.flush()
                temporary.replace(self.current)
            finally:
                temporary.unlink(missing_ok=True)

    def check(self):
        try:
            if self.current.read_text() != self.token:
                raise Cancelled()
        except FileNotFoundError:
            raise Cancelled() from None

    def finish(self):
        with self.exclusive():
            try:
                if self.current.read_text() == self.token:
                    self.current.unlink(missing_ok=True)
            except FileNotFoundError:
                pass


class OmarchyMenu:
    def __init__(self, directory, request, env=None):
        self.directory, self.request, self.serial = directory, request, 0
        self.env = os.environ if env is None else env

    def request_value(self, prompt, rows=(), mode='select'):
        self.request.check()
        self.serial += 1
        selection = self.directory / f'{self.serial}.selection'
        done = self.directory / f'{self.serial}.done'
        payload = {'mode': mode, 'prompt': prompt, 'options': list(rows), 'width': 560,
                   'maxHeight': 560, 'selectionFile': str(selection), 'doneFile': str(done)}
        try:
            result = subprocess.run(['omarchy-shell', 'shell', 'summon', 'omarchy.menu', json.dumps(payload)],
                                    capture_output=True, text=True, timeout=8,
                                    env=self.env | {'OMARCHY_SHELL_IPC_TIMEOUT': self.env.get('OMARCHY_SHELL_IPC_TIMEOUT', '5s')})
        except (OSError, subprocess.TimeoutExpired) as error:
            raise MenuUnavailable('The Omarchy menu is unavailable.') from error
        if result.returncode or result.stdout.strip() != 'ok':
            raise MenuUnavailable('The Omarchy menu is unavailable.')
        deadline = time.monotonic() + 300
        while not done.exists():
            self.request.check()
            if time.monotonic() >= deadline:
                raise SetupError('Window selection expired. Press Escape, then open setup again.')
            time.sleep(.06)
        self.request.check()
        if not selection.exists():
            raise Cancelled()
        return selection.read_text().rstrip('\n')

    def input(self, prompt):
        return self.request_value(prompt, mode='input')

    def choose(self, prompt, choices):
        # The shell accepts <icon> TAB <label> TAB <detail> and returns label/detail.
        # Rows reach it as a command-line argument, so they carry titles only on
        # request; windows the title would have told apart are numbered instead.
        titles = self.env.get('HYPRFLIP_MENU_TITLES', '').strip().lower() in ('1', 'true', 'yes', 'on')
        keys = {}
        for choice in choices:
            detail = joined(choice.detail, choice.title) if titles else choice.detail
            label, number = choice.label, 1
            while label + ('\t' + detail if detail else '') in keys:
                number += 1
                label = f'{choice.label} ({number})'
            keys[label + ('\t' + detail if detail else '')] = choice.value
        selected = self.request_value(prompt, ['\t' + key for key in keys])
        if selected not in keys:
            raise SetupError('That window selection changed. Open setup again.')
        return keys[selected]


class DesktopMenu:
    """Small dmenu adapters: display plain text, return checked row indices."""
    def __init__(self, backend, request, env=None):
        self.backend, self.request = backend, request
        self.env = os.environ if env is None else env

    def command(self, prompt, selecting):
        prompt = clean(prompt, 240)
        if self.backend == 'fuzzel':
            command = ['fuzzel', '--dmenu', '--no-sort', '--no-icons']
            return command + (['--prompt', prompt + ': ', '--index', '--only-match'] if selecting
                              else ['--prompt-only', prompt + ': '])
        if self.backend == 'rofi':
            command = ['rofi', '-dmenu', '-i', '-no-sort', '-no-markup-rows', '-no-auto-select',
                       '-sync', '-p', prompt, '-sep', '\n']
            return command + (['-format', 'i', '-no-custom'] if selecting else ['-format', 'f'])
        if self.backend == 'wofi':
            command = ['wofi', '--dmenu', '--insensitive', '--prompt', prompt, '--cache-file', '/dev/null',
                       '--define=allow_markup=false', '--define=allow_images=false',
                       '--define=normal_window=false', '--define=fork=false', '--define=sort_order=default',
                       '--define=dmenu-parse_action=false', r'--define=dmenu-separator=\n']
            return command + (['--no-custom-entry', '--define=exec_search=false', '--define=dmenu-print_line_num=true']
                              if selecting else ['--define=no_custom_entry=false', '--exec-search',
                                                 '--define=dmenu-print_line_num=false'])
        raise MenuUnavailable('Choose a supported card menu.')

    def run(self, prompt, rows=None):
        self.request.check()
        command = self.command(prompt, rows is not None)
        data = ''.join(row + '\n' for row in rows) if rows is not None else ''
        try:
            process = subprocess.Popen(command, env=self.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                       stderr=subprocess.PIPE, encoding='utf-8', errors='replace')
        except OSError as error:
            raise MenuUnavailable(f'Could not open {self.backend.capitalize()}. Check its installation.') from error
        try:
            deadline = time.monotonic() + 300
            while True:
                self.request.check()
                if time.monotonic() >= deadline:
                    raise SetupError('Card selection expired. Open Hyprflip again.')
                try:
                    output, errors = process.communicate(input=data, timeout=.1)
                    break
                except subprocess.TimeoutExpired:
                    data = None
            self.request.check()
            if process.returncode in (1, 2):
                raise Cancelled()
            if process.returncode:
                raise MenuUnavailable(f'{self.backend.capitalize()} could not open the card menu. '
                                      + clean(errors, 200))
            return output.rstrip('\n')
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=1)
            for stream in (process.stdin, process.stdout, process.stderr):
                stream.close()

    def choose(self, prompt, choices):
        if not choices:
            raise Cancelled()
        rows = [clean(c.label, 120) + (' — ' + clean(joined(c.detail, c.title), 240) if c.detail or c.title else '')
                for c in choices]
        selected = self.run(prompt, rows)
        if not re.fullmatch(r'[0-9]{1,8}', selected) or int(selected) >= len(choices):
            raise SetupError('That selection is no longer available. Open Hyprflip again.')
        return choices[int(selected)].value

    def input(self, prompt):
        value = self.run(prompt)
        if len(value) > 512:
            raise SetupError('Enter a short card name.')
        return value


class AutoMenu:
    """Prefer the responding shell; never interpret user cancellation as failure."""
    def __init__(self, directory, request, env=None, omarchy_available=None):
        self.directory, self.request = directory, request
        self.env = os.environ if env is None else env
        self.backend = select_menu_backend(self.env, omarchy_available)
        self.frontend = self.make_frontend()

    def make_frontend(self):
        if self.backend == 'omarchy':
            return OmarchyMenu(self.directory, self.request, self.env)
        return DesktopMenu(self.backend, self.request, self.env)

    def call(self, method, *arguments):
        try:
            return getattr(self.frontend, method)(*arguments)
        except MenuUnavailable:
            if self.backend != 'omarchy' or menu_preference(self.env) != 'auto':
                raise
            self.backend = select_menu_backend(self.env, omarchy_available=False)
            self.frontend = self.make_frontend()
            return getattr(self.frontend, method)(*arguments)

    def choose(self, prompt, choices):
        return self.call('choose', prompt, choices)

    def input(self, prompt):
        return self.call('input', prompt)

    def opening(self, name, labels):
        return Opening(name, labels, self.env,
                       app_name='omarchy-action' if self.backend == 'omarchy' else 'Hyprflip')


@dataclass(frozen=True)
class FindPlan:
    kind: str
    ident: int
    faces: list
    windows: dict
    address: str


class Find:
    """Reveal a selected live app without rebuilding or relocating its card."""
    def __init__(self, ipc, menu):
        self.ipc, self.menu = ipc, menu

    @staticmethod
    def cards(state):
        for card in state.get('containers', []):
            yield 'containers', card
        for pair in state.get('pairs', []):
            yield 'pairs', pair | {'faces': [[pair['front']], [pair['back']]],
                                  'active': int(pair['current'] == pair['back']), 'unfolded': False}

    def prepare(self):
        windows, state = self.ipc.windows(), self.ipc.status()
        workspace = self.ipc.data('-j', 'activeworkspace')['id']
        targets = {}
        for kind, card in self.cards(state):
            members = {a: windows[a] for face in card['faces'] for a in face if a in windows}
            if len(members) != sum(map(len, card['faces'])): continue
            for index, face in enumerate(card['faces']):
                for address in face:
                    window = windows[address]
                    if not window.get('mapped', True) or window['workspace']['id'] < 1: continue
                    targets[address] = (kind, card, members, index)
        if not targets:
            raise SetupError('No cards are open. Open a saved card or create one first.')
        ordered = sorted(targets, key=lambda a: (windows[a]['workspace']['id'] != workspace,
                         windows[a]['workspace']['id'], app_name(windows[a]).casefold(),
                         windows[a].get('focusHistoryID', 1_000_000)))
        choices = []
        for choice in window_choices([windows[a] for a in ordered]):
            _, card, _, side = targets[choice.value]
            visible = card.get('unfolded') or card['active'] == side
            choices.append(replace(choice, detail=joined(f'Workspace {workspace_name(windows[choice.value])}',
                                                         face_name(side),
                                                         'Visible' if visible else 'Hidden', choice.detail)))
        address = self.menu.choose('Find an app in your cards', choices)
        if address not in targets:
            raise SetupError('That app is no longer available. Open Find app again.')
        kind, card, members, _ = targets[address]
        return FindPlan(kind, card['id'], deepcopy(card['faces']), deepcopy(members), address)

    def check(self, plan):
        request = getattr(self.menu, 'request', None)
        if request: request.check()
        windows, state = self.ipc.windows(), self.ipc.status()
        card = next((c for kind, c in self.cards(state) if kind == plan.kind and c['id'] == plan.ident), None)
        if not card or card['faces'] != plan.faces:
            raise SetupError('That card changed. Open Find app again.')
        for address, original in plan.windows.items():
            current = windows.get(address)
            if (not current or not current.get('mapped', True)
                    or any(current.get(k) != original.get(k) for k in ('pid', 'class', 'initialClass', 'workspace'))):
                raise SetupError('An app closed or moved. Open Find app again.')
        workspace = plan.windows[plan.address]['workspace']['id']
        # Revealing focuses only this card's members. Another app's fullscreen
        # would end on focus, so it still blocks; the card's own is handled in apply.
        fullscreen = {a for a, w in windows.items() if w.get('fullscreen') and w['workspace']['id'] == workspace}
        if fullscreen - {a for face in card['faces'] for a in face}:
            raise SetupError('Leave fullscreen on the card’s workspace, then use Find app again.')
        return card, state

    def settled(self, plan):
        deadline = time.monotonic() + 8
        while True:
            card, state = self.check(plan)
            if not state.get('animating'): return card
            if time.monotonic() >= deadline:
                raise SetupError('The turn has not finished. Return to the card and try again.')
            time.sleep(.04)

    def apply(self, plan):
        request = getattr(self.menu, 'request', None)
        exclusive = request.exclusive if request else nullcontext
        self.settled(plan)
        side = next(i for i, face in enumerate(plan.faces) if plan.address in face)
        with exclusive():
            card, state = self.check(plan)
            if state.get('animating'):
                raise SetupError('Another turn started. Open Find app again.')
            # Native cards and pairs turn while fullscreen; any other card cannot,
            # so revealing a hidden app there leaves fullscreen first.
            if (plan.kind == 'containers' and not card.get('native_group') and not card.get('unfolded')
                    and card['active'] != side):
                windows = self.ipc.windows()
                for address in (a for face in card['faces'] for a in face):
                    if windows.get(address, {}).get('fullscreen'):
                        self.ipc.leave_fullscreen(address)
            if not card.get('unfolded') and card['active'] != side:
                if plan.kind == 'containers': show_face(self.ipc, card, side, state)
                else: self.ipc.focused((card['current'], 'flip'))
        card = self.settled(plan)
        with exclusive():
            card, state = self.check(plan)
            if state.get('animating') or (not card.get('unfolded') and card['active'] != side):
                raise SetupError('The visible side changed. Open Find app again.')
            self.ipc.focus(plan.address)


class Setup:
    def __init__(self, ipc, menu):
        self.ipc, self.menu = ipc, menu

    def eligible(self, windows, state, workspace=None, special=False, stage_workspace=None):
        # The menus offer apps on numbered workspaces only; with special, apps
        # waiting on a special workspace count too; with stage_workspace, only
        # this request's hidden staging workspace counts too.
        owned = {a for card in state.get('containers', []) for face in card['faces'] for a in face}
        owned.update(card['cover'] for card in state.get('containers', []) if card.get('cover'))
        owned.update(a for pair in state.get('pairs', []) for a in (pair['front'], pair['back']))
        return {a: w for a, w in windows.items() if a not in owned and w.get('mapped', True)
                and not is_cover_only_window(w)
                and (not w.get('floating') or state.get('workspace_protection'))
                and not any(w.get(k) for k in ('pinned', 'grouped', 'fullscreen', 'hidden'))
                and (special or w['workspace']['id'] > 0 or
                     (stage_workspace is not None and w['workspace'].get('name') == stage_workspace))
                and (workspace is None or w['workspace']['id'] == workspace)}

    @contextmanager
    def reserve(self, selected, state, destination=None):
        tokens = []
        try:
            if state.get('workspace_protection'):
                workspaces = {w['workspace']['id'] for w in selected.values()}
                if destination is not None: workspaces.add(destination)
                # Only numbered workspaces take a lease; an app leaving a
                # special workspace needs none.
                for workspace in sorted(w for w in workspaces if w > 0):
                    token = uuid.uuid4().hex
                    tokens.append(token)
                    self.ipc.action(f'reserve {workspace} {token}')
            yield
        finally:
            for token in tokens:
                try:
                    self.ipc.action('unreserve ' + token)
                except (SetupError, OSError, subprocess.TimeoutExpired):
                    pass  # A disconnected helper's reservation expires within a minute.

    @contextmanager
    def stage(self, state, destination, recipe, chosen, launchers, timeout=20, windows=None, edit=None):
        """Stage launching apps on a private special workspace until assembly finishes.

        Pre-sizes each launching slot to its predicted final pane size when known,
        and on cancellation, timeout, or failure ends the stage with release so
        already-mapped apps un-float (if staged floating) and move onto destination.
        """
        if not state.get('stage') or not launchers or not isinstance(destination, int) or destination < 1:
            yield None
            return
        token = uuid.uuid4().hex[:16]
        workspace = 'special:hyprflip-stage-' + token[:12]
        exec_token = 'hfstage-' + token
        ttl = min(120, max(30, int(math.ceil(timeout)) + 30))
        parts = ['stage', 'start', token, workspace, str(destination), 'ttl', str(ttl)]
        slot_meta = []
        edit_layouts = edit.card.get('layouts') if edit and isinstance(edit.card.get('layouts'), list) else None
        for side, face in enumerate(recipe['faces']):
            axis_name = face.get('axis', 'horizontal')
            if (edit and edit_layouts and side < len(edit.card.get('faces', []))
                    and len(edit.card['faces'][side]) > 1 and side < len(edit_layouts)):
                axis_name = edit_layouts[side].get('axis', axis_name)
            axis = 'v' if axis_name == 'vertical' else 'h'
            count = len(face['apps'])
            ratios = face.get('ratios') or [1.0 / count] * count
            for app, ratio in zip(face['apps'], ratios):
                slot_meta.append((app, axis, count, float(ratio)))

        can_presize = len(launchers) <= 16
        if edit is not None:
            parts += ['card', str(int(edit.card['id']))]
        elif recipe.get('floating'):
            front_addr = chosen[0] if chosen else None
            front_win = windows.get(front_addr) if (front_addr and windows) else None
            if front_win and len(front_win.get('size', ())) == 2 and all(v >= 100 for v in front_win['size']):
                parts += ['box', f'{front_win["size"][0]:.12g}', f'{front_win["size"][1]:.12g}']
            else:
                # A floating card with a closed front app takes its size from the front app's natural size.
                can_presize = False
        else:
            anchor = next((addr for addr in chosen if addr and windows and addr in windows
                           and windows[addr]['workspace']['id'] == destination), None)
            if anchor and re.fullmatch(r'0x[0-9a-fA-F]{1,16}', anchor):
                parts += ['anchor', anchor]

        exec_tokens = {}
        if can_presize:
            slot_keys = {}
            class_geoms, webapp_geoms = {}, {}
            for index, entry in sorted(launchers.items()):
                app, axis, count, ratio = slot_meta[index]
                geom = (axis, count, round(ratio, 4))
                cset, wset = set(), set()
                for value in (app.get('class', ''), app.get('initial_class', ''), entry.wm_class, entry.id[:-8]):
                    if value:
                        cset.add(value)
                        class_geoms.setdefault(value, set()).add(geom)
                        if match := WEB_APP_CLASS.fullmatch(value):
                            site = match.group(1)
                            wset.add(site)
                            webapp_geoms.setdefault(site, set()).add(geom)
                slot_keys[index] = (axis, count, ratio, sorted(cset), sorted(wset))
            # Shared classes/webapps across slots of different sizes go in an unsized
            # fallback rule registered first; per-slot exec rules still size fresh launches.
            fallback_classes = sorted(c for c, gs in class_geoms.items() if len(gs) > 1)
            fallback_webapps = sorted(s for s, gs in webapp_geoms.items() if len(gs) > 1)
            budget = 64
            for value in fallback_classes:
                if budget <= 0: break
                parts += ['class', urllib.parse.quote(value, safe='')]
                budget -= 1
            for site in fallback_webapps:
                if budget <= 0: break
                parts += ['webapp', urllib.parse.quote(site, safe='')]
                budget -= 1
            ambiguous_c, ambiguous_w = set(fallback_classes), set(fallback_webapps)
            for index in sorted(launchers):
                axis, count, ratio, cset, wset = slot_keys[index]
                slot_exec = f'{exec_token}-{index}'
                exec_tokens[index] = slot_exec
                parts += ['slot', axis, str(count), f'{ratio:.6g}', 'exec', slot_exec]
                for value in cset:
                    if value not in ambiguous_c and budget > 0:
                        parts += ['class', urllib.parse.quote(value, safe='')]
                        budget -= 1
                for site in wset:
                    if site not in ambiguous_w and budget > 0:
                        parts += ['webapp', urllib.parse.quote(site, safe='')]
                        budget -= 1
        else:
            classes, webapps = set(), set()
            for index, entry in launchers.items():
                exec_tokens[index] = exec_token
                app = slot_meta[index][0]
                for value in (app.get('class', ''), app.get('initial_class', ''), entry.wm_class, entry.id[:-8]):
                    if value:
                        classes.add(value)
                        if match := WEB_APP_CLASS.fullmatch(value):
                            webapps.add(match.group(1))
            parts += ['exec', exec_token]
            for value in sorted(classes)[:32]:
                parts += ['class', urllib.parse.quote(value, safe='')]
            for site in sorted(webapps)[:32]:
                parts += ['webapp', urllib.parse.quote(site, safe='')]

        self.ipc.action(' '.join(parts))
        session = {'token': token, 'workspace': workspace, 'exec_token': exec_token,
                   'exec_tokens': exec_tokens, 'active': True, 'release': True}
        def mark_done():
            session['active'] = False
            session['release'] = False
        def finish(release=False):
            if not session['active']:
                return
            session['active'] = False
            session['release'] = release
            try:
                self.ipc.action(f'stage end {token}' + (' release' if release else ''))
            except (SetupError, OSError, subprocess.TimeoutExpired):
                pass  # The core's TTL timer unregisters rules and releases stranded windows.
        session['mark_done'] = mark_done
        session['finish'] = finish
        try:
            yield session
        finally:
            finish(release=session['release'])

    def tile_selected(self, selected, tiled):
        for window in selected.values():
            if window.get('floating'):
                tiled.append(window)
                self.ipc.tile(window)

    def restore_floats(self, tiled):
        failures = []
        for original in reversed(tiled):
            try:
                # An app that went back to a special workspace floats again there.
                current = self.eligible(self.ipc.windows(), self.ipc.status(), special=True).get(original['address'])
                if current and all(current[k] == original[k] for k in ('pid', 'class')):
                    self.ipc.restore_float(original)
            except (SetupError, OSError, subprocess.TimeoutExpired):
                failures.append(app_name(original))
        if failures:
            raise SetupError('The card could not be created. Restore the floating position of '
                             + ', '.join(failures) + '; the apps are still open.')

    def choose_window(self, prompt, candidates, workspace, prefix='', leading=()):
        """Local apps first; other workspaces are explicit, cancellable submenus."""
        ordered = sorted(candidates, key=lambda w: w['focusHistoryID'] if w.get('focusHistoryID', -1) >= 0 else 1_000_000)
        local = [w for w in ordered if w['workspace']['id'] == workspace]
        groups = {}
        for window in ordered:
            source = window['workspace']['id']
            if source != workspace:
                groups.setdefault(source, []).append(window)
        choices = list(leading) + [replace(c, label=prefix + c.label) for c in window_choices(local, arranging=True)]
        for source, apps in sorted(groups.items()):
            names = ', '.join(dict.fromkeys(app_name(w) for w in apps))
            choices.append(Choice(f'workspace:{source}', f'Add from workspace {workspace_name(apps[0])}',
                                  'Move an app here · ' + clean(names, 85)))
        while True:
            selected = self.menu.choose(prompt, choices)
            group = next((apps for source, apps in groups.items() if selected == f'workspace:{source}'), None)
            if group is None:
                if selected not in {c.value for c in choices}:
                    raise SetupError('That app selection changed. Open the picker again.')
                return selected
            subchoices = window_choices(group, arranging=True) + [Choice('back', 'Back to all apps')]
            selected = self.menu.choose(f'Workspace {workspace_name(group[0])}: move an app here', subchoices)
            if selected == 'back':
                continue
            if selected not in {w['address'] for w in group}:
                raise SetupError('That app selection changed. Open the picker again.')
            return selected

    def import_windows(self, selected, workspace, moved):
        for original in selected.values():
            if original['workspace']['id'] != workspace:
                # Record before IPC so a timeout after a successful move can
                # still be recovered. All menu choices precede the first move.
                moved.append(original)
                self.ipc.move(original['address'], workspace)

    def restore_imports(self, moved, workspace):
        failures = []
        for original in reversed(moved):
            address = original['address']
            try:
                current = self.eligible(self.ipc.windows(), self.ipc.status()).get(address)
                if (current and current['workspace']['id'] == workspace
                        and all(current[k] == original[k] for k in ('pid', 'class'))):
                    origin = original['workspace']
                    # A special workspace is reached by its name.
                    self.ipc.move(address, origin['id'] if origin['id'] > 0 else origin['name'])
            except (SetupError, OSError, subprocess.TimeoutExpired):
                failures.append(workspace_name(original))
        if failures:
            raise SetupError('The edit failed and an app could not return to workspace '
                             + ', '.join(failures) + '. It is still open; move it back manually.')

    def restore_focus(self, original):
        current = self.ipc.windows().get(original['address'])
        if (current and all(current[k] == original[k] for k in ('pid', 'class', 'workspace'))
                and self.ipc.data('-j', 'activeworkspace')['id'] == original['workspace']['id']
                and self.ipc.data('-j', 'activewindow').get('address') != original['address']):
            self.ipc.focus(original['address'])

    def prepare(self, front):
        windows, state = self.ipc.windows(), self.ipc.status()
        source = windows.get(front)
        if not source:
            raise SetupError('Focus the window you want on the front, then press Super+Ctrl+Alt+O.')
        if is_cover_only_window(source):
            if is_main_herdr_window(source):
                raise SetupError('Herdr is shared across all Inapse Spaces and cannot be put in a manual card. '
                                 'Create a space card from Herdr instead.')
            raise SetupError('This host window can only cover a managed card and cannot be put in a manual card.')
        if not state.get('container_provider'):
            raise SetupError('Card support is unavailable. Load the Hyprflip plugin first.')
        workspace = source['workspace']['id']
        layouts = {w['id']: w['tiledLayout'] for w in self.ipc.data('-j', 'workspaces') if 'id' in w}
        if workspace < 1 or not card_layout_available(state, layouts.get(workspace)):
            raise SetupError('Cards open on a normal dwindle workspace. Switch this workspace back to dwindle, then open setup again.')
        eligible = self.eligible(windows, state)
        if front not in eligible:
            if source.get('floating') and not state.get('workspace_protection'):
                raise SetupError('This Hyprflip version cannot arrange floating apps automatically. '
                                 'Update Hyprflip, then try again.')
            if source.get('fullscreen'):
                raise SetupError('Leave fullscreen, then open setup again.')
            raise SetupError('Choose an app that is not already in a card or group for the front.')
        candidates = [w for a, w in eligible.items() if a != front]
        if not candidates:
            raise SetupError('Open another app that is not already in a card or group, then start again.')
        back = self.choose_window(f'Choose an app for the back · {app_name(source)} stays on the front', candidates, workspace)
        if back not in {w['address'] for w in candidates}:
            raise SetupError('The selected window is no longer available.')
        selected = [front, back]
        # Older installed providers remain usable while the helper is updated.
        for count in range(2, state.get('container_max_panes', 2) + 1):
            remaining = [w for w in candidates if w['address'] not in selected]
            if not remaining:
                break
            names = ', '.join(app_name(windows[a]) for a in selected[1:])
            ordinal = {2: 'second', 3: 'third', 4: 'fourth', 5: 'fifth'}.get(count, f'{count}th')
            extra = self.choose_window(f'Add a {ordinal} app to the back?', remaining, workspace, prefix='Add ',
                                       leading=[Choice('create', 'Create card', clean(names, 90) + ' on the back')])
            if extra == 'create':
                break
            if extra not in {w['address'] for w in remaining}:
                raise SetupError('The selected companion is no longer available.')
            selected.append(extra)
        # All choices are complete before changing a mark, focus or layout.
        selected = deepcopy({a: windows[a] for a in selected})
        return selected

    def apply(self, selected):
        with self.reserve(selected, self.ipc.status()):
            self.apply_reserved(selected)

    def apply_reserved(self, selected, arrangement=None, destination=None, stage_workspace=None, stage_token=None):
        front, back, *extra = selected
        workspace = destination if destination is not None else selected[front]['workspace']['id']
        now, state = self.ipc.windows(), self.ipc.status()
        eligible = self.eligible(now, state, stage_workspace=stage_workspace)
        for address, original in selected.items():
            if address not in eligible or any(now[address][key] != original[key] for key in ('pid', 'class', 'workspace', 'floating')):
                raise SetupError('A selected window closed, moved or joined a group. Open setup again.')
        if self.ipc.data('-j', 'activeworkspace')['id'] != workspace:
            raise SetupError('The workspace changed. Return to the front window and open setup again.')
        if any(w.get('fullscreen') and w['workspace']['id'] == workspace for w in now.values()):
            raise SetupError('Close the fullscreen overlay on this workspace, then open setup again.')
        layouts = {w['id']: w['tiledLayout'] for w in self.ipc.data('-j', 'workspaces') if 'id' in w}
        if not card_layout_available(state, layouts.get(workspace)):
            raise SetupError('The card layout changed. Open setup again on a supported workspace.')
        created = None
        moved = []
        tiled = []
        try:
            # Creating a floating card directly via `restore quiet floating` preserves the front window's
            # exact position/size and aspect ratio with zero tile-then-refloat flash.
            direct_floating = (
                not arrangement
                and selected[front].get('floating', False)
                and state.get('native_cards')
                and state.get('floating_cards')
                and state.get('card_ungroup')
            )
            if direct_floating:
                at = selected[front].get('at') or [0, 0]
                sz = selected[front].get('size') or [640, 480]
                if not (isinstance(at, list) and len(at) == 2 and isinstance(sz, list) and len(sz) == 2):
                    raise SetupError('Could not read the front window position. Open setup again.')
                self.import_windows(selected, workspace, moved)
                x, y = int(round(at[0])), int(round(at[1]))
                width, height = max(40, int(round(sz[0]))), max(40, int(round(sz[1])))
                axis = 'horizontal' if width >= height else 'vertical'
                back_members = [back, *extra]
                direct = {
                    'faces': [
                        {'windows': [front], 'axis': 'horizontal', 'ratios': [1.0], 'focus': 0},
                        {'windows': back_members, 'axis': axis, 'ratios': [1.0 / len(back_members)] * len(back_members), 'focus': 0},
                    ],
                    'active': 0,
                    'floating': True,
                }
                line = self.restore_line(direct, [x, y, width, height], True)
                self.ipc.action(line)
                expected = [[front], back_members]
                created = next((c for c in self.ipc.status().get('containers', []) if c['faces'] == expected), None)
                if not created:
                    raise SetupError('The floating card could not be created. Open setup again.')
                self.ipc.focus(front)
                return False
            staged_restore = bool(arrangement and state.get('native_cards') and state.get('card_ungroup') and state.get('stage'))
            to_tile = ({a: w for a, w in selected.items() if w['workspace'].get('name') != stage_workspace}
                       if staged_restore and stage_workspace else selected)
            self.tile_selected(to_tile, tiled)
            if arrangement and state.get('native_cards') and state.get('card_ungroup'):
                if state.get('stage'):
                    created = self.restore_whole(selected, arrangement, workspace, on_workspace=workspace, reveal=True,
                                                 stage_token=stage_token)
                else:
                    self.import_windows(selected, workspace, moved)
                    created = self.restore_whole(selected, arrangement, workspace)
                face = arrangement['faces'][arrangement['active']]
                self.ipc.focus(face['windows'][face['focus']])
                return bool(state.get('stage') and stage_token)
            self.import_windows(selected, workspace, moved)
            self.ipc.focused((front, 'mark'), (back, 'card' if state.get('native_cards') else 'pair'))
            created = next((c for c in self.ipc.status()['containers'] if c['faces'] == [[front], [back]]), None)
            if not created:
                raise SetupError('The card could not be created. Open setup again.')
            floating = arrangement.get('floating', False) if arrangement else selected[front].get('floating', False)
            if floating and state.get('floating_cards'):
                self.ipc.focused((front, 'floating'))
                if not arrangement:
                    x, y = map(int, selected[front]['at'])
                    width, height = map(int, selected[front]['size'])
                    self.ipc.call('eval', f'hl.dispatch(hl.dsp.window.resize({{window="address:{front}",x={width},y={height}}})); '
                                  f'hl.dispatch(hl.dsp.window.move({{window="address:{front}",x={x},y={y}}}))')
            if arrangement:
                for side, face in enumerate(arrangement['faces']):
                    first = face['windows'][0]
                    if side >= 2:
                        # A third face, and each one after it, joins the card as a face of its own,
                        # attached from the face just built, which is the one shown.
                        shown = arrangement['faces'][side - 1]
                        self.ipc.focused((first, 'mark'), (shown['windows'][shown['focus']], 'attach face'))
                    for companion in face['windows'][1:]:
                        self.ipc.focused((companion, 'mark'), (first, 'attach ' + face['axis']))
                    self.restore_ratios(face)
                    self.ipc.focus(face['windows'][face['focus']])
                face = arrangement['faces'][arrangement['active']]
                self.ipc.focus(face['windows'][face['focus']])
                restored = next((c for c in self.ipc.status()['containers'] if c['id'] == created['id']), None)
                if not restored or restored['faces'] != [f['windows'] for f in arrangement['faces']]:
                    raise SetupError('The saved card could not be rebuilt. Its apps are still open.')
            elif extra:
                # Prefer the longer axis, as temporary unfolding does. The
                # explicit H/V shortcuts remain available for other arrangements.
                axis = 'horizontal' if created['box'][2] >= created['box'][3] else 'vertical'
                for companion in extra:
                    self.ipc.focused((companion, 'mark'), (back, 'attach ' + axis))
            if not arrangement: self.ipc.focus(front)
        except Exception:
            # Remove only the card created here, never a pre-existing or edited
            # card. Do not close applications or try to replay a stale layout.
            try:
                current = self.ipc.status()
                previous_ids = {c['id'] for c in state.get('containers', [])}
                card = next((c for c in current.get('containers', []) if
                             (created and c['id'] == created['id']) or
                             (not created and c['id'] not in previous_ids and
                              c['faces'] in ([[front], [back]], [[front], [back, *extra]]))), None)
                if card and all(a in selected for face in card['faces'] for a in face):
                    if state.get('card_ungroup'):
                        try:
                            self.ipc.action(f'card {int(card["id"])} ungroup')
                        except (SetupError, OSError, subprocess.TimeoutExpired):
                            self.ipc.focused((card['current'], 'unpair'))
                    else:
                        self.ipc.focused((card['current'], 'unpair'))
                if current.get('marked') in selected:
                    self.ipc.action('cancel')
            except (SetupError, OSError, subprocess.TimeoutExpired):
                pass
            try:
                self.restore_imports(moved, workspace)
            finally:
                try:
                    self.restore_floats(tiled)
                finally:
                    try:
                        self.restore_focus(selected[front])
                    except (SetupError, OSError, subprocess.TimeoutExpired):
                        pass
            raise

    @staticmethod
    def restore_line(arrangement, box, floating, cover=None, owner=None, on_workspace=None, reveal=False, stage_token=None):
        """The core's quiet restore of an arrangement, as card_restore.describe words a card's.

        With cover, the card is built under that window, tiled, and may have one face of its own; cover also accepts
        stage_token (cores with stage_cover) to pull staged apps directly under the cover. With owner, the card is
        marked for that program from its first frame (cores with card_owner). With on_workspace and reveal, the core
        assembles cross-workspace/staged members atomically onto that workspace and reveals the finished card once
        its visible panes have painted at their final size (cores with stage).
        """
        if owner is not None and not (isinstance(owner, str) and re.fullmatch(r'[A-Za-z0-9._-]{1,32}', owner)):
            raise SetupError('The card action is unavailable.')
        if not all(type(v) in (int, float) and math.isfinite(v) for v in box):
            raise SetupError('The card action is unavailable.')
        if cover is not None and (floating or not isinstance(cover, str) or not re.fullmatch(r'0x[0-9a-fA-F]{1,16}', cover)):
            raise SetupError('The card action is unavailable.')
        if (on_workspace is not None or reveal) and cover is not None:
            raise SetupError('The card action is unavailable.')
        if on_workspace is not None and (type(on_workspace) is not int or not 1 <= on_workspace <= 2147483647):
            raise SetupError('The card action is unavailable.')
        if stage_token is not None and not (isinstance(stage_token, str) and re.fullmatch(r'[A-Za-z0-9_-]{1,64}', stage_token)):
            raise SetupError('The card action is unavailable.')
        line = (f'restore quiet {"floating" if floating else "tiled"} {arrangement["active"]} 0 ' +
                ' '.join(f'{v:.12g}' for v in box))
        # The core refuses more faces than it holds itself.
        fewest = 1 if cover is not None else 2
        if not fewest <= len(arrangement['faces']) <= RECIPE_MAX_FACES or not 0 <= arrangement['active'] < len(arrangement['faces']):
            raise SetupError('The card action is unavailable.')
        for side, face in zip(restore_words(len(arrangement['faces'])), arrangement['faces']):
            if not all(re.fullmatch(r'0x[0-9a-fA-F]{1,16}', a) for a in face['windows']):
                raise SetupError('The card action is unavailable.')
            line += (f' {side} {face["axis"]} {face["windows"][face["focus"]]}' +
                     ''.join(f' {a}:{r:.12g}' for a, r in zip(face['windows'], face['ratios'])))
        names = name_words([face.get('name', '') for face in arrangement['faces']])
        return (line + (' ' + ' '.join(names) if names else '') + (f' owner {owner}' if owner is not None else '') +
                (f' cover {cover}' if cover is not None else '') +
                (f' on {on_workspace}' if on_workspace is not None else '') + (' reveal' if reveal else '') +
                (f' stage {stage_token}' if stage_token is not None else ''))

    def box(self, arrangement, floating, workspace, windows):
        """A tiled card's box is its front app's tile there, or else the screen's free area; a floating
        card keeps its front app's size, centred on that screen."""
        front = windows[arrangement['faces'][0]['windows'][0]]
        if not floating and front['workspace']['id'] == workspace: return [*front['at'], *front['size']]
        monitors = {w['id']: w.get('monitorID') for w in self.ipc.data('-j', 'workspaces') if 'id' in w}
        monitor = next((m for m in self.ipc.data('-j', 'monitors') if m['id'] == monitors.get(workspace)), None)
        if monitor is None: return [*front['at'], *front['size']]
        width, height = monitor['width'] / monitor['scale'], monitor['height'] / monitor['scale']
        if monitor.get('transform', 0) % 2: width, height = height, width
        left, top, right, bottom = monitor.get('reserved', [0, 0, 0, 0])
        x, y, width, height = monitor['x'] + left, monitor['y'] + top, width - left - right, height - top - bottom
        if not floating: return [x, y, width, height]
        return [x + (width - front['size'][0]) / 2, y + (height - front['size'][1]) / 2, *front['size']]

    def restore_whole(self, selected, arrangement, workspace, on_workspace=None, reveal=False, stage_token=None):
        """Builds a saved card in one step, at a size its apps fit, and returns it.

        Assembling a saved card pane by pane inside the front app's tile fails
        whenever that tile is narrower than one app's minimum size, however big
        the finished card would be: a terminal squeezed to a third of the screen
        cannot take ChatGPT, which needs 480 px. The core's restore sizes a
        floating card to fit every app, keeps it on screen, and names the app
        that cannot fit when no card would.
        """
        floating = bool(arrangement.get('floating'))
        windows = self.ipc.windows()
        # A floating card keeps its front app's size from before setup tiled it.
        front = arrangement['faces'][0]['windows'][0]
        if floating and front in selected: windows = {**windows, front: selected[front]}
        box = self.box(arrangement, floating, workspace, windows)
        replies = self.ipc.batch(['hyprflip ' + self.restore_line(arrangement, box, floating,
                                                                  on_workspace=on_workspace, reveal=reveal,
                                                                  stage_token=stage_token)])
        expected = [face['windows'] for face in arrangement['faces']]
        card = next((c for c in self.ipc.status().get('containers', []) if c['faces'] == expected), None)
        if card: return card
        reply = replies[-1] if replies else ''
        reason = reply[len('error: '):] if reply.startswith('error: ') else ''
        raise SetupError(clean(reason, 240) if reason else 'The saved card could not be rebuilt. Its apps are still open.')

    def bring_here(self, plan, card, windows, state):
        """Opens a saved card that is already open: on the workspace you are on, as it was saved.

        Opening a saved card means having it here, so one open on another
        workspace comes to this one instead of sending you there. One saved
        floating that has since become a tile, often too narrow for its apps,
        is rebuilt floating at a size they fit. A card saved for a workspace of
        its own is handled by the caller and still goes there.
        """
        here, name = plan.workspace, plan.name
        where = windows[card['current']]['workspace']['id']
        if card.get('fullscreen'):
            self.ipc.focus(card['current'])
            return None
        moved = where != here
        if moved:
            reply = self.ipc.batch([f'hyprflip card {card["id"]} workspace {here} silent'])[-1]
            if not reply.startswith('ok'):
                raise SetupError(clean(reply.removeprefix('error: '), 240) or 'The card could not be moved here.')
        floated = bool(plan.recipe.get('floating')) and not card.get('floating') and bool(state.get('card_ungroup'))
        if floated:
            arrangement = {'active': card['active'], 'floating': True, 'faces': []}
            layouts = card.get('layouts') or [{}] * len(card['faces'])
            for members, saved, layout in zip(card['faces'], plan.recipe['faces'], layouts):
                ratios = next((list(r) for r in (layout.get('ratios'), saved.get('ratios'))
                               if r and len(r) == len(members)), [1 / len(members)] * len(members))
                focus = members.index(layout['focused']) if layout.get('focused') in members else 0
                arrangement['faces'].append({'windows': list(members), 'ratios': ratios,
                                             'axis': saved.get('axis') or layout.get('axis', 'horizontal'), 'focus': focus,
                                             'name': saved.get('name', '')})
            reply = self.ipc.batch([f'hyprflip card {card["id"]} ungroup'])[-1]
            if not reply.startswith('ok'):
                raise SetupError(clean(reply.removeprefix('error: '), 240) or 'The card could not be floated again.')
            self.restore_whole({}, arrangement, here)
            face = arrangement['faces'][arrangement['active']]
            self.ipc.focus(face['windows'][face['focus']])
        else:
            self.ipc.focus(card['current'])
        if moved and floated: return f'Brought “{name}” here and floated it again.'
        if moved: return f'Brought “{name}” here.'
        if floated: return f'Floated “{name}” again.'
        return None

    def restore_ratios(self, face):
        panes = face['windows']
        if len(panes) == 1: return
        state = self.ipc.status()
        if state.get('native_cards') and any(
                card.get('native_group') and any(set(members) == set(panes) for members in card['faces'])
                for card in state.get('containers', [])):
            # Native groups expose one outer resize target to the compositor.
            # Restore their inner proportions through the card API instead.
            arguments = ' '.join(f'{address}:{ratio:.12g}' for address, ratio in zip(panes, face['ratios']))
            self.ipc.focused((panes[0], 'arrange ' + face['axis'] + ' ' + arguments))
            return
        axis = int(face['axis'] == 'vertical')
        for _ in range(2):
            # Move split boundaries, not individual target widths. First pass
            # spare space rightward, then leftward. A large pane can otherwise
            # try to take more than its immediate neighbour has and get refused.
            for sign, indices in ((-1, range(len(panes)-1)), (1, reversed(range(len(panes)-1)))):
                for index in indices:
                    time.sleep(.08)
                    windows = self.ipc.windows()
                    total = sum(windows[a]['size'][axis] for a in panes)
                    delta = round(sum(face['ratios'][:index+1]) * total -
                                  sum(windows[a]['size'][axis] for a in panes[:index+1]))
                    if sign * delta > 1:
                        pane = panes[index]
                        self.ipc.focus(pane)
                        x, y = (0, delta) if axis else (delta, 0)
                        self.ipc.call('dispatch', f'hl.dsp.window.resize({{window="address:{pane}",x={x},y={y},relative=true}})')
        time.sleep(.1)
        windows = self.ipc.windows()
        total = sum(windows[a]['size'][axis] for a in panes)
        if any(abs(windows[a]['size'][axis] / total - r) > .035 for a, r in zip(panes, face['ratios'])):
            raise SetupError('The saved split does not fit here. Make more room on this workspace, then restore again.')


@dataclass(frozen=True)
class EditPlan:
    anchor: str
    card: dict
    windows: dict
    action: str = ''
    candidate: str | None = None
    removal: str | None = None
    transition: str | None = None
    order: tuple[str, ...] | None = None
    name: str | None = None


class Edit(Setup):
    """Choose first, then revalidate the exact card and face before editing it."""
    def choose_transition(self, plan):
        while True:
            _, state = self.validate(plan)
            available = state.get('transition_modes', [])
            choices = [Choice(mode, label, ('Current · ' if state.get('transition') == mode else '') + detail)
                       for mode, (label, detail) in TRANSITIONS.items() if mode in available]
            mode = self.menu.choose('Transition for all cards', choices)
            if mode not in {c.value for c in choices}:
                raise SetupError('That transition is unavailable. Open Edit card again.')
            label = TRANSITIONS[mode][0]
            while True:
                options = [Choice('use', f'Use {label}', 'Apply to all cards'),
                           Choice('back', 'Back to transitions')]
                if mode != 'instant' and not plan.card['unfolded']:
                    options.insert(0, Choice('preview', f'Preview {label}', 'Turn over and back · Keep current preference'))
                answer = self.menu.choose(label, options)
                if answer == 'use': return mode
                if answer == 'back': break
                if answer != 'preview' or mode == 'instant' or plan.card['unfolded']:
                    raise SetupError('Choose a transition action from the menu.')
                self.validate(plan)
                self.ipc.focused((plan.anchor, 'preview ' + mode))
                deadline = time.monotonic() + 8
                while self.ipc.status().get('animating'):
                    if hasattr(self.menu, 'request'): self.menu.request.check()
                    if time.monotonic() >= deadline:
                        raise SetupError('The preview did not finish. Open Edit card again.')
                    time.sleep(.04)
                self.validate(plan)
    def validate(self, plan, focus=True):
        windows, state = self.ipc.windows(), self.ipc.status()
        card = next((c for c in state.get('containers', []) if c['id'] == plan.card['id']), None)
        if (not state.get('container_provider') or state.get('animating') or not card
                or any(card[k] != plan.card[k] for k in ('faces', 'active', 'current', 'unfolded'))):
            raise SetupError('The card changed. Focus the side you want and open Edit card again.')
        if plan.action in ('reorder', 'replace') and card.get('layouts') != plan.card.get('layouts'):
            raise SetupError('The split changed. Open Edit card again to use its current layout.')
        workspace = plan.windows[plan.anchor]['workspace']['id']
        layouts = {w['id']: w['tiledLayout'] for w in self.ipc.data('-j', 'workspaces') if 'id' in w}
        if workspace < 1 or not card_layout_available(state, layouts.get(workspace)):
            raise SetupError('Edit card needs a normal workspace with a supported card layout.')
        for address, original in plan.windows.items():
            current = windows.get(address)
            if (not current or not current.get('mapped', True)
                    or any(current[k] != original[k] for k in ('pid', 'class', 'workspace'))
                    or current.get('pinned')
                    or (current.get('grouped') and not (card.get('native_group') and current.get('grouped') == original.get('grouped')))
                    or current.get('floating') != original.get('floating')
                    or (current.get('floating') and address != plan.candidate and not card.get('floating'))):
                raise SetupError('An app closed, moved or joined another group. Open Edit card again.')
        if focus and (self.ipc.data('-j', 'activeworkspace')['id'] != workspace
                or self.ipc.data('-j', 'activewindow').get('address') not in (None, plan.anchor)):
            raise SetupError('Focus changed. Return to the side you want and open Edit card again.')
        if any(w.get('fullscreen') and w['workspace']['id'] == workspace for w in windows.values()):
            if not fullscreen_card_only(card, windows, workspace):
                raise SetupError('Leave fullscreen on this workspace, then open Edit card again.')
            if plan.action in ('unpair', 'repair'):
                raise SetupError('Leave card fullscreen, then open Edit card again.')
        if plan.candidate and plan.candidate not in self.eligible(windows, state):
            raise SetupError('That app is no longer available. Open Edit card and choose another app.')
        return windows, state

    def prepare(self, anchor):
        windows, state = self.ipc.windows(), self.ipc.status()
        card = next((c for c in state.get('containers', []) if any(anchor in f for f in c['faces'])), None)
        if not card:
            if any(anchor in (p['front'], p['back']) for p in state.get('pairs', [])):
                raise SetupError('This is a native window group. Use Super+Ctrl+Alt+U to ungroup it, '
                                 'then create a card with O to edit its apps.')
            raise SetupError('Focus an app in a Hyprflip card first. Use Super+Ctrl+Alt+O to create one.')
        members = {a: windows[a] for face in card['faces'] for a in face if a in windows}
        if anchor not in members or len(members) != sum(map(len, card['faces'])):
            raise SetupError('An app closed. Focus the card and open Edit card again.')
        plan = EditPlan(anchor, deepcopy(card), deepcopy(members))
        self.validate(plan)
        side = next(i for i, f in enumerate(card['faces']) if anchor in f)
        face = card['faces'][side]
        count = len(card['faces'])
        # A pane moves on to the next face; on a two-face card that is the other side.
        following = (side + 1) % count
        name = app_name(windows[anchor])
        limit = state.get('container_max_panes', 2)
        # A fullscreen card keeps its apps; ungrouping or reopening waits until it leaves.
        whole = bool(card.get('fullscreen'))
        choices = ([Choice('add', 'Add an app to this side', 'Choose an open app from any workspace')]
                   if len(face) < limit else [])
        # A cover takes a face of its own, though status leaves it out.
        if 'container_max_faces' in state and count + bool(card.get('cover')) < max_faces(state) and not whole:
            choices.append(Choice('add_face', 'Add an app as a new face',
                                  f'Becomes {face_name(count)} · Choose an open app from any workspace'))
        if state.get('pane_replacement'):
            choices.append(Choice('replace', f'Replace {name}…' if len(face) == 1 else 'Replace an app…',
                                  'Keep its position · Previous app stays open'))
        if len(face) == 1:
            if count > 2:
                # The only app of a third or later face leaves with its face.
                choices.append(Choice('release:' + anchor, f'Remove {name} from card',
                                      'Removes this face · Keep open'))
            if not whole:
                choices.append(Choice('unpair', 'Ungroup card', 'All apps stay open as separate windows'))
            prompt = f'Edit card: {name}'
        else:
            if state.get('layout_controls'):
                choices.append(Choice('layout', 'Layout of this side…', 'Beside · Stacked · Equal sizes' +
                                      (' · App order' if state.get('repair_cards') and card.get('layouts') else '')))
                other = card['faces'][following]
                # A covered card with one face of its own has no other face to move an app to.
                if count > 1 and len(other) < limit:
                    choices.append(Choice('other_side', 'Move an app to the other side…' if count == 2 else
                                          f'Move an app to {face_name(following)}…',
                                          clean('Join ' + ', '.join(app_name(windows[a]) for a in other), 100)))
            choices += [Choice('release:' + c.value, f'Remove {c.label} from card',
                              joined('Focused app' if c.value == anchor else '', 'Keep open', c.detail), c.title)
                       for c in window_choices([windows[anchor]] + [windows[a] for a in face if a != anchor])]
            # Ungrouping works from any side, as the direct shortcut does.
            if not whole:
                choices.append(Choice('unpair', 'Ungroup card', 'All apps stay open as separate windows'))
            prompt = (f'Edit card: this side is full ({limit} apps)' if len(face) >= limit
                      else f'Edit card: {len(face)} apps on this side')
        if 'names' in card:
            own = (card['names'] + [''] * count)[side]
            choices.append(Choice('name_face', 'Name this face…',
                                  f'Now “{own}”' if own else f'Instead of {face_name(side)} · Shown in the header and switcher'))
        if state.get('transition_modes'):
            label = TRANSITIONS.get(state.get('transition'), ('Flip', ''))[0]
            choices.append(Choice('transition', 'Transition', label + ' · All cards'))
        choices.extend([Choice('save', 'Save card…', 'Reuse this arrangement after restarting'),
                        Choice('manage', 'Manage card…', 'Update saved card · Rename · Duplicate'),
                        Choice('saved', 'Open saved card…', 'Reuse open apps · Launch missing apps')])
        if state.get('repair_cards') and not whole:
            choices.insert(0, Choice('repair', 'Reopen missing apps', 'Restore closed apps from this card’s saved setup'))
        action = self.menu.choose(prompt, choices)
        if action not in {c.value for c in choices}:
            raise SetupError('That action is no longer available. Open Edit card again.')
        removal, order = None, None
        if action.startswith('release:'):
            removal, action = action.removeprefix('release:'), 'release'
        if action == 'layout':
            first, second = (windows[a] for a in face[:2])
            vertical = abs(first['at'][1] - second['at'][1]) > abs(first['at'][0] - second['at'][0])
            if card.get('layouts') and side < len(card['layouts']):
                vertical = card['layouts'][side]['axis'] == 'vertical'
            choices = [
                Choice('layout horizontal', 'Beside', 'Current layout' if not vertical else 'Arrange apps in a row'),
                Choice('layout vertical', 'Stacked', 'Current layout' if vertical else 'Arrange apps in a column'),
                Choice('layout balance', 'Equal sizes', 'Keep the current direction')]
            if state.get('repair_cards') and card.get('layouts'):
                choices.append(Choice('reorder', 'Swap app positions' if len(face) == 2 else 'Reorder apps…',
                                      'Keep the current split sizes'))
            action = self.menu.choose('Layout of this side', choices)
            if action not in {c.value for c in choices}:
                raise SetupError('Choose a layout from the card menu.')
            if action == 'reorder':
                order = list(face)
                if len(face) == 2:
                    order.reverse()
                else:
                    choices = []
                    for index, choice in enumerate(window_choices([windows[a] for a in face])):
                        for step, direction in ((-1, 'up' if vertical else 'left'), (1, 'down' if vertical else 'right')):
                            destination = index + step
                            if 0 <= destination < len(face):
                                neighbor = app_name(windows[face[destination]])
                                choices.append(Choice(f'{index}:{destination}', f'Move {choice.label} {direction}',
                                    joined(('Before ' if step < 0 else 'After ') + neighbor, choice.detail), choice.title))
                    selected = self.menu.choose('Reorder apps on this side', choices)
                    if selected not in {c.value for c in choices}: raise SetupError('Choose a move from the card menu.')
                    index, destination = map(int, selected.split(':'))
                    order[index], order[destination] = order[destination], order[index]
                order = tuple(order)
        if action == 'other_side':
            removal = self.menu.choose('Move to the other side' if count == 2 else f'Move to {face_name(following)}',
                [replace(c, detail=joined('Focused app' if c.value == anchor else '', c.detail))
                 for c in window_choices([windows[anchor]] + [windows[a] for a in face if a != anchor])])
            if removal not in face: raise SetupError('That app is no longer on this side. Open the card menu again.')
        candidate = None
        if action == 'repair': return Saved(self.ipc, self.menu).prepare_repair(plan)
        if action == 'save': return Saved(self.ipc, self.menu).prepare_save(plan)
        if action == 'manage':
            result = Saved(self.ipc, self.menu).prepare_manage(plan)
            if result is None: raise Cancelled()
            return result
        if action == 'saved': return Saved(self.ipc, self.menu).prepare_restore()
        if action == 'name_face':
            text = self.menu.input(f'Name {face_name(side)} (leave empty for {face_name(side)})')
            text = clean((text or '').replace(';', ','), 48)
            if len(text.encode('utf-8')) > 47: raise SetupError('Use a face name of at most 47 characters.')
            return EditPlan(anchor, plan.card, deepcopy(members), action, name=text)
        if action == 'transition':
            mode = self.choose_transition(plan)
            return EditPlan(anchor, plan.card, deepcopy(members), action, transition=mode)
        if action in ('add', 'add_face', 'replace'):
            windows, state = self.validate(plan)
            workspace = members[anchor]['workspace']['id']
            if action == 'replace':
                removal = face[0] if len(face) == 1 else self.menu.choose('App to replace', [
                    replace(c, detail=joined('Focused app' if c.value == anchor else '', c.detail))
                    for c in window_choices([windows[anchor]] + [windows[a] for a in face if a != anchor])])
                if removal not in face: raise SetupError('That app is no longer on this side. Open Edit card again.')
            candidates = list(self.eligible(windows, state).values())
            if not candidates:
                if action == 'replace': raise SetupError('Open an ungrouped app to use as the replacement, then open Edit card again.')
                raise SetupError('Open another app that is not already in a card or group, then choose ' +
                                 ('Add an app as a new face.' if action == 'add_face' else 'Add an app to this side.'))
            prompt = ('Replace ' + app_name(windows[removal]) + ' with' if action == 'replace' else
                      'Add an app as a new face' if action == 'add_face' else 'Add an app to this side')
            candidate = self.choose_window(prompt, candidates, workspace)
            if candidate not in {w['address'] for w in candidates}:
                raise SetupError('That app is no longer available. Open Edit card again.')
            members[candidate] = windows[candidate]
        return EditPlan(anchor, plan.card, deepcopy(members), action, candidate, removal, order=order)

    def apply(self, plan):
        if isinstance(plan, SavedPlan): return Saved(self.ipc, self.menu).apply(plan)
        with self.reserve(plan.windows, self.ipc.status()):
            return self.apply_reserved(plan)

    def apply_reserved(self, plan):
        windows, state = self.validate(plan)
        if plan.action not in ('add', 'add_face', 'replace', 'reorder', 'release', 'unpair', 'transition', 'name_face',
                               'other_side', 'layout horizontal', 'layout vertical', 'layout balance'):
            raise SetupError('Choose an action in Edit card first.')
        if plan.action == 'replace':
            if not state.get('pane_replacement'):
                raise SetupError('Update the container plugins before replacing an app.')
            return self.replace_reserved(plan)
        if plan.action == 'reorder':
            side = next((i for i, f in enumerate(plan.card['faces']) if plan.anchor in f), None)
            if (side is None or not state.get('repair_cards') or not plan.card.get('layouts')
                    or side >= len(plan.card['layouts']) or not plan.order
                    or len(plan.order) != len(plan.card['faces'][side])
                    or set(plan.order) != set(plan.card['faces'][side])):
                raise SetupError('The app order changed. Open Edit card again.')
            layout = plan.card['layouts'][side]
            argument = layout['axis'] + ''.join(f' {a}:{r:.12g}' for a, r in zip(plan.order, layout['ratios']))
            self.ipc.focused((plan.anchor, 'arrange ' + argument))
            return
        if (plan.action == 'other_side' or plan.action.startswith('layout ')) and not state.get('layout_controls'):
            raise SetupError('Update the container plugins before changing the layout.')
        if plan.action == 'transition':
            self.ipc.save_transition(plan.transition)
            return
        if plan.action == 'name_face':
            side = next((i for i, f in enumerate(plan.card['faces']) if plan.anchor in f), None)
            if side is None: raise SetupError('The card changed. Open Edit card again.')
            reply = self.ipc.action(f'card {plan.card["id"]} name {side + 1} {plan.name or ""}'.rstrip())
            if not reply.startswith('ok'): raise SetupError(clean(reply.removeprefix('error: '), 240))
            return
        if plan.action == 'add_face':
            if 'container_max_faces' not in state:
                raise SetupError('Update Hyprflip to add faces to a card.')
            # A cover takes a face of its own, though status leaves it out; one may have come since the menu.
            cover = next(c for c in state['containers'] if c['id'] == plan.card['id']).get('cover')
            if len(plan.card['faces']) + bool(cover) >= max_faces(state):
                raise SetupError(f'This card already has {len(plan.card["faces"])} faces' +
                                 (' and a cover' if cover else '') + ', the most it can hold.')
            if plan.card.get('fullscreen'):
                raise SetupError('Leave card fullscreen, then add the face.')
        if plan.action not in ('add', 'add_face'):
            try:
                if plan.action == 'other_side':
                    self.ipc.focused((plan.anchor, 'other_side ' + plan.removal))
                else:
                    self.ipc.focused((plan.removal or plan.anchor, plan.action))
            finally:
                if plan.action == 'release' and plan.removal and plan.removal != plan.anchor:
                    self.restore_focus(windows[plan.anchor])
            return
        # A temporary mark uses the same attach action as the direct shortcut.
        # A failed edit must never dissolve the existing card.
        marked = state.get('marked')
        workspace = windows[plan.anchor]['workspace']['id']
        card = next(c for c in state.get('containers', []) if c['id'] == plan.card['id'])
        # Focusing an app outside a fullscreen card would end its fullscreen,
        # so mark the new app by address and focus only card members.
        whole = bool(card.get('fullscreen')) and fullscreen_card_only(card, windows, workspace)
        moved = []
        tiled = []
        try:
            self.tile_selected({plan.candidate: plan.windows[plan.candidate]}, tiled)
            self.import_windows({plan.candidate: plan.windows[plan.candidate]}, workspace, moved)
            self.ipc.focus(plan.anchor)
            width, height = self.ipc.windows()[plan.anchor]['size']
            attach = 'attach ' + ('face' if plan.action == 'add_face' else 'horizontal' if width >= height else 'vertical')
            if whole:
                mark_address(self.ipc, plan.candidate)
                self.ipc.focused((plan.anchor, attach))
            else:
                self.ipc.focused((plan.candidate, 'mark'), (plan.anchor, attach))
        except Exception:
            recovery_error = None
            try:
                self.restore_imports(moved, workspace)
            except SetupError as error:
                recovery_error = error
            try:
                self.restore_floats(tiled)
            except SetupError as error:
                recovery_error = error
            try:
                if self.ipc.status().get('marked') == plan.candidate:
                    self.ipc.action('cancel')
                current = self.ipc.windows()
                if self.ipc.data('-j', 'activeworkspace')['id'] == workspace:
                    try:
                        if (marked in self.eligible(current, self.ipc.status(), workspace) and marked in windows
                                and all(current[marked][k] == windows[marked][k] for k in ('pid', 'class', 'workspace'))):
                            if whole: mark_address(self.ipc, marked)
                            else: self.ipc.focused((marked, 'mark'))
                    finally:
                        if (plan.anchor in current and all(current[plan.anchor][k] == windows[plan.anchor][k]
                                                           for k in ('pid', 'class', 'workspace'))):
                            self.ipc.focus(plan.anchor)
            except (SetupError, OSError, subprocess.TimeoutExpired):
                pass
            if recovery_error:
                raise recovery_error
            raise
        self.ipc.focus(plan.candidate)
        if plan.action == 'add_face': return f'Added as {face_name(len(plan.card["faces"]))}.'

    def replace_reserved(self, plan):
        side = next((i for i, f in enumerate(plan.card['faces']) if plan.anchor in f), None)
        if side is None or plan.removal not in plan.card['faces'][side] or not plan.candidate:
            raise SetupError('Choose an app to replace and its replacement first.')
        incoming = plan.windows[plan.candidate]
        workspace = plan.windows[plan.anchor]['workspace']['id']
        moved, tiled = [], []
        expected = [[plan.candidate if a == plan.removal else a for a in face] for face in plan.card['faces']]
        focus = plan.candidate if plan.removal == plan.anchor else plan.anchor

        def committed():
            # A lost IPC reply after the atomic exchange must not pull the new
            # member back out of its card or float it during import recovery.
            try:
                live, state = self.ipc.windows(), self.ipc.status()
                card = next((c for c in state.get('containers', []) if c['id'] == plan.card['id']), None)
                return (card and card['faces'] == expected and card['current'] == focus and
                        card['active'] == plan.card['active'] and card['unfolded'] == plan.card['unfolded'] and
                        all(a in live and all(live[a][k] == w[k] for k in ('pid', 'class')) for a, w in plan.windows.items()))
            except (SetupError, OSError, subprocess.TimeoutExpired): return False

        try:
            self.tile_selected({plan.candidate: incoming}, tiled)
            self.import_windows({plan.candidate: incoming}, workspace, moved)
            self.ipc.focus(plan.anchor)
            live = self.ipc.windows()
            current = live.get(plan.candidate)
            if (not current or any(current[k] != incoming[k] for k in ('pid', 'class')) or
                    current['workspace']['id'] != workspace or current.get('floating')):
                raise SetupError('The replacement app changed. Open Edit card again.')
            ready = EditPlan(plan.anchor, plan.card, plan.windows | {plan.candidate: deepcopy(current)},
                             'replace', plan.candidate, plan.removal)
            self.validate(ready)
            self.ipc.focused((plan.anchor, f'replace {plan.removal} {plan.candidate}'))
        except Exception as error:
            if committed(): return
            recovery = []
            for restore, arguments in ((self.restore_imports, (moved, workspace)), (self.restore_floats, (tiled,))):
                try: restore(*arguments)
                except (SetupError, OSError, subprocess.TimeoutExpired) as failure: recovery.append(str(failure))
            self.restore_focus(plan.windows[plan.anchor])
            if recovery: raise SetupError(str(error) + ' Recovery: ' + ' '.join(recovery)) from error
            raise


@dataclass(frozen=True)
class DesktopApp:
    id: str
    path: Path
    name: str
    wm_class: str
    digest: str
    visible: bool = True
    icon: str = ''


_DESKTOP_KEYS = frozenset(('Type', 'Hidden', 'Name', 'Exec', 'DBusActivatable', 'TryExec',
                           'StartupWMClass', 'NoDisplay', 'Icon'))


def _parse_desktop_entry(text):
    in_entry = False
    entry = None
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped[0] == '#':
            continue
        if stripped[0] == '[' and stripped[-1] == ']':
            if in_entry:
                break
            if stripped == '[Desktop Entry]':
                in_entry = True
                entry = {}
            continue
        if in_entry:
            key, sep, value = line.partition('=')
            if not sep:
                continue
            key = key.strip()
            if key in _DESKTOP_KEYS:
                entry[key] = value.strip()
    return entry


@contextmanager
def hyprland_events(env=None):
    """Stream Hyprland's event socket so launch waits wake immediately instead of polling."""
    env = os.environ if env is None else env
    runtime = env.get('XDG_RUNTIME_DIR')
    signature = env.get('HYPRLAND_INSTANCE_SIGNATURE')
    sock = None
    if runtime and signature and time.sleep is _TIME_SLEEP:
        path = Path(runtime) / 'hypr' / signature / '.socket2.sock'
        try:
            if stat.S_ISSOCK(path.stat().st_mode):
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                try:
                    s.settimeout(2)
                    s.connect(str(path))
                    s.setblocking(False)
                    sock = s
                except OSError:
                    s.close()
        except OSError:
            pass
    buf = b''

    def wait(timeout, extra_fds=()):
        nonlocal sock, buf
        if timeout <= 0:
            return
        if sock is None:
            time.sleep(timeout)
            return
        end = time.monotonic() + timeout
        watch_extra = []
        for item in extra_fds:
            try:
                if item is not None and item.fileno() >= 0:
                    watch_extra.append(item)
            except (AttributeError, OSError, ValueError):
                pass
        while True:
            remaining = end - time.monotonic()
            if remaining <= 0:
                return
            try:
                ready, _, _ = select.select([sock, *watch_extra], [], [], remaining)
            except (OSError, ValueError):
                time.sleep(remaining)
                return
            if not ready:
                return
            if any(fd is not sock for fd in ready):
                return
            try:
                chunk = sock.recv(16384)
            except BlockingIOError:
                continue
            except OSError:
                try:
                    sock.close()
                except OSError:
                    pass
                sock = None
                return
            if not chunk:
                try:
                    sock.close()
                except OSError:
                    pass
                sock = None
                return
            buf += chunk
            if b'\n' in buf:
                lines = buf.split(b'\n')
                buf = lines.pop()
                if any(line.startswith(_WAKE_EVENTS) for line in lines):
                    return
            if len(buf) > 65536:
                buf = b''
                return

    try:
        yield wait
    finally:
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass


class DesktopApps:
    """Read launcher metadata; GIO handles Exec, field codes and D-Bus activation."""
    def __init__(self, env=None, only=None, hash_files=True):
        self.env = os.environ if env is None else env
        self.apps = {}
        self._hash_files = hash_files
        self._by_key = {}
        self._by_name = {}
        home = Path(self.env.get('HOME') or Path.home())
        paths = [self.env.get('XDG_DATA_HOME') or str(home / '.local/share')]
        paths += (self.env.get('XDG_DATA_DIRS') or '/usr/local/share:/usr/share').split(':')
        directories = []
        for path in paths:
            if not path or not Path(path).is_absolute(): continue
            directory = Path(path) / 'applications'
            if directory.is_dir():
                directories.append(directory)
        seen = set()
        wanted = {item for item in only if self.valid_id(item)} if only else None
        if wanted:
            subdir_prefixes = []
            for directory in directories:
                try:
                    with os.scandir(directory) as entries:
                        for entry in entries:
                            if entry.is_dir():
                                subdir_prefixes.append(entry.name + '-')
                except OSError:
                    continue
            prefixes = tuple(subdir_prefixes)
            if not any(item.startswith(prefixes) for item in wanted):
                for directory in directories:
                    for identifier in sorted(wanted):
                        if identifier in seen: continue
                        candidate = directory / identifier
                        if candidate.is_file():
                            self._load_entry(candidate, identifier, seen)
                    if seen >= wanted:
                        break
                return
        for directory in directories:
            for desktop in sorted(directory.rglob('*.desktop')):
                identifier = '-'.join(desktop.relative_to(directory).parts)
                if wanted is not None and identifier not in wanted: continue
                self._load_entry(desktop, identifier, seen)

    def _load_entry(self, desktop, identifier, seen):
        if identifier in seen: return
        seen.add(identifier)  # Hidden entries mask lower-priority copies too.
        try:
            content = desktop.read_bytes()
            entry = _parse_desktop_entry(content.decode('utf-8'))
            if (not entry or entry.get('Type') != 'Application' or entry.get('Hidden') == 'true' or
                    not entry.get('Name') or not (entry.get('Exec') or entry.get('DBusActivatable') == 'true')):
                return
            executable = entry.get('TryExec')
            if executable and not shutil.which(executable, path=self.env.get('PATH', os.defpath)): return
            icon = entry.get('Icon', '')
            app = DesktopApp(identifier, desktop, clean(entry['Name'], 100),
                entry.get('StartupWMClass', ''),
                hashlib.sha256(content).hexdigest() if self._hash_files else '',
                entry.get('NoDisplay') != 'true',
                icon if '://' not in icon else '')
            self.apps[identifier] = app
            stem = identifier[:-8].casefold()
            self._by_key.setdefault(stem, []).append(app)
            if app.wm_class:
                wm_key = app.wm_class.casefold()
                if wm_key != stem:
                    self._by_key.setdefault(wm_key, []).append(app)
            self._by_name.setdefault(app.name.casefold(), []).append(app)
        except (OSError, UnicodeError):
            return

    @staticmethod
    def valid_id(value):
        return (isinstance(value, str) and 8 < len(value) <= 512 and value.endswith('.desktop') and
                '/' not in value and '\\' not in value and clean(value, 512) == value)

    def infer(self, app, by_label=True):
        if entry := self.apps.get(app.get('desktop_id')): return entry
        classes = {c.casefold() for c in (app['class'], app['initial_class']) if c}
        matched = {}
        for cls in classes:
            for entry in self._by_key.get(cls, ()):
                matched[entry.id] = entry
        if len(matched) == 1: return next(iter(matched.values()))
        # A label can name an unrelated launcher, so programs that launch
        # without asking anyone never guess by it.
        if matched or not by_label: return None
        entries = self._by_name.get(app['label'].casefold(), ())
        return entries[0] if len(entries) == 1 else None

    def launch(self, entry, extra_env=None):
        current = self.apps.get(entry.id)
        if not entry.digest or current != entry or hashlib.sha256(entry.path.read_bytes()).hexdigest() != entry.digest:
            raise SetupError('An app launcher changed. Open Saved cards again.')
        env = self.env if not extra_env else {**(os.environ if self.env is None else self.env), **extra_env}
        return subprocess.Popen(['gio', 'launch', str(entry.path)], env=env, start_new_session=True,
                                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


class Opening:
    """Cancellable native notification, closed by ID without touching another menu."""
    def __init__(self, name, labels, env, app_name='Hyprflip'):
        self.name, self.labels, self.env = name, labels, env
        self.app_name = app_name

    def __enter__(self):
        self.directory = tempfile.TemporaryDirectory(prefix='hyprflip-opening-')
        try:
            root = Path(self.directory.name)
            self.answer = root / 'answer'
            with self.answer.open('w') as answer:
                # Omarchy uses this sender for feedback to an explicit user action,
                # so its cancel control stays visible even while chat alerts are silenced.
                self.process = subprocess.Popen(['notify-send', '--app-name=' + self.app_name, '--transient',
                    '--expire-time=22000', '--wait', '--print-id', '--action=default=Cancel', '--',
                    f'Opening “{self.name}”…',
                    'Waiting for ' + html.escape(', '.join(self.labels)) + '. Click to cancel; opened apps stay open.'],
                    env=self.env, stdout=answer, stderr=subprocess.DEVNULL)
        except BaseException:
            self.directory.cleanup()
            raise
        return self

    def check(self):
        if 'default' in self.answer.read_text().splitlines(): raise Cancelled()

    def __exit__(self, *_):
        try:
            lines = self.answer.read_text().splitlines()
            identifier = lines[0] if lines else ''
            if identifier.isdecimal():
                subprocess.run(['gdbus', 'call', '--session', '--dest', 'org.freedesktop.Notifications',
                    '--object-path', '/org/freedesktop/Notifications', '--method',
                    'org.freedesktop.Notifications.CloseNotification', identifier], env=self.env,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=3)
        except (OSError, subprocess.TimeoutExpired):
            pass
        finally:
            if self.process.poll() is None: self.process.terminate()
            try: self.process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.process.kill(); self.process.wait(timeout=3)
            self.directory.cleanup()


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':'),
                                     ensure_ascii=True, allow_nan=False).encode()).hexdigest()


class RecipeStore:
    """Small, versioned data file. Names and window titles are never commands.

    The user's library is the default. Another program can keep a separate
    store at a path valid_path accepts; it never mixes with the library, and
    with titles=False it never keeps a window title.

    A store without titles may also keep definitions of one face, for cards
    under a cover, in a second map beside cards: {"version": 1, "cards": {...},
    "one_face": {...}}. Helpers before 0.3.0-rc.25 read only cards and write
    back only cards, so they never see a definition of one face. A store opened
    with one_face=True reads both maps as one, a definition of one face in
    place of the same name's in cards; otherwise it reads cards alone, as
    before. The library never reads or writes one_face.
    """
    def __init__(self, env=None, path=None, titles=True, one_face=False):
        if path is None:
            env = os.environ if env is None else env
            home = Path(env.get('HOME') or Path.home())
            self.root = Path(env.get('XDG_STATE_HOME') or str(home / '.local/state')) / 'hyprflip'
            self.path = self.root / 'cards.json'
        else:
            self.path = Path(path)
            self.root = self.path.parent
        # The lock and temporary files sit beside the file, named after it:
        # cards.lock and cards-<uuid> for the library.
        self.separate, self.titles = path is not None, titles
        self.one_face = bool(one_face) and not titles

    @staticmethod
    def valid_path(path, env=None):
        """Whether another program may keep a separate store at this path.

        It must be a plain absolute path to a .json file, in a real directory
        of the caller's own that nobody else can write, and neither the user's
        library nor a file beside it.
        """
        if not isinstance(path, str) or not os.path.isabs(path) or os.path.normpath(path) != path: return False
        if not re.fullmatch(r'[A-Za-z0-9_.-]{1,64}\.json', os.path.basename(path)): return False
        try:
            directory = os.lstat(os.path.dirname(path))
            if not stat.S_ISDIR(directory.st_mode) or directory.st_uid != os.getuid() or directory.st_mode & 0o022:
                return False
            try:
                existing = os.lstat(path)
            except FileNotFoundError:
                pass
            else:
                if not stat.S_ISREG(existing.st_mode) or existing.st_nlink != 1 or existing.st_uid != os.getuid():
                    return False
            library = RecipeStore(env)
            return (Path(path).resolve() != library.path.resolve() and
                    Path(path).parent.resolve() != library.root.resolve())
        except (OSError, ValueError, RuntimeError):
            return False  # Includes a NUL byte, an unencodable name and a symlink loop.

    @staticmethod
    def valid_name(name):
        return isinstance(name, str) and bool(name) and len(name) <= 64 and clean(name, 65) == name

    @staticmethod
    def untitled(recipe):
        """A copy of the recipe in which no app keeps its window title."""
        try:
            recipe = deepcopy(recipe)
            for face in recipe['faces']:
                for app in face['apps']: app['title'] = ''
        except (KeyError, TypeError) as error:
            raise ValueError() from error  # Malformed, as validate() would report it.
        return recipe

    @staticmethod
    def validate(recipe, fewest=2):
        if not isinstance(recipe, dict) or set(recipe) - {'faces', 'active', 'workspace', 'floating'}:
            raise ValueError()
        if type(recipe.get('active')) is not int: raise ValueError()
        if 'workspace' in recipe and (type(recipe['workspace']) is not int or not 1 <= recipe['workspace'] <= 2147483647): raise ValueError()
        if 'floating' in recipe and type(recipe['floating']) is not bool: raise ValueError()
        # Two faces, front and back, or more with cores that hold more; the core's own cap,
        # container_max_faces, decides what opens. With fewest=1, one face, for a card under a cover.
        if not isinstance(recipe.get('faces'), list) or not fewest <= len(recipe['faces']) <= RECIPE_MAX_FACES: raise ValueError()
        if not 0 <= recipe['active'] < len(recipe['faces']): raise ValueError()
        for face in recipe['faces']:
            if not isinstance(face, dict) or set(face) - {'apps', 'ratios', 'axis', 'focus', 'name'}:
                raise ValueError()
            apps, ratios = face['apps'], face['ratios']
            if not isinstance(apps, list) or not isinstance(ratios, list) or not 1 <= len(apps) <= 5 or len(ratios) != len(apps): raise ValueError()
            if face['axis'] not in ('horizontal', 'vertical') or type(face['focus']) is not int or not 0 <= face['focus'] < len(apps):
                raise ValueError()
            if any(type(r) not in (float, int) or not math.isfinite(r) or not 0 < r <= 1 for r in ratios): raise ValueError()
            if abs(sum(ratios) - 1) > .001: raise ValueError()
            if 'name' in face and (not isinstance(face['name'], str) or len(face['name']) > 47): raise ValueError()
            for app in apps:
                if not isinstance(app, dict) or set(app) - {'class', 'initial_class', 'title', 'label', 'desktop_id'}:
                    raise ValueError()
                for key in ('class', 'initial_class', 'title', 'label'):
                    if not isinstance(app[key], str) or len(app[key]) > 512: raise ValueError()
                if not app['label']: raise ValueError()
                if 'desktop_id' in app and not DesktopApps.valid_id(app['desktop_id']): raise ValueError()

    def read(self):
        """The definitions this store's view sees: cards, and with one_face its definitions of one face over them."""
        cards, one_face = self.read_both()
        return {**cards, **one_face} if self.one_face else cards

    def read_both(self):
        """Both maps, cards and one_face, whatever the view. An invalid entry in either makes the store unreadable."""
        try:
            st = os.lstat(self.path)
        except FileNotFoundError:
            return {}, {}
        except OSError as error:
            raise SetupError(f'Saved cards could not be read. Check {self.path}; it has not been overwritten.') from error
        try:
            if not stat.S_ISREG(st.st_mode) or (self.separate and (st.st_nlink != 1 or st.st_uid != os.getuid())):
                raise ValueError()
            with self.path.open('rb') as handle:
                fst = os.fstat(handle.fileno())
                if (not stat.S_ISREG(fst.st_mode) or (fst.st_dev, fst.st_ino) != (st.st_dev, st.st_ino)
                        or fst.st_size > 1024 * 1024):
                    raise ValueError()
                raw = handle.read(1024 * 1024 + 1)
            if len(raw) > 1024 * 1024:
                raise ValueError()
            data = json.loads(raw.decode('utf-8'))
            if type(data['version']) is not int or data['version'] != 1 or not isinstance(data['cards'], dict) or len(data['cards']) > 100: raise ValueError()
            for name, recipe in data['cards'].items():
                if not self.valid_name(name): raise ValueError()
                self.validate(recipe)
            one_face = {}
            if not self.titles and 'one_face' in data:
                one_face = data['one_face']
                if not isinstance(one_face, dict) or len(data['cards'].keys() | one_face.keys()) > 100: raise ValueError()
                for name, recipe in one_face.items():
                    if not self.valid_name(name): raise ValueError()
                    self.validate(recipe, fewest=1)
                    if len(recipe['faces']) != 1: raise ValueError()
            return data['cards'], one_face
        except (OSError, ValueError, KeyError, TypeError, UnicodeError, RecursionError) as error:
            # RecursionError: JSON nested deeper than the parser goes.
            raise SetupError(f'Saved cards could not be read. Check {self.path}; it has not been overwritten.') from error

    def update(self, name, recipe, previous):
        self.change({name: previous}, {name: recipe})

    def change(self, expected, replacements):
        # Rename removes the source and creates the destination in one locked,
        # atomic write. Concurrent changes to either name must not be lost.
        for name in expected.keys() | replacements.keys():
            if not self.valid_name(name): raise SetupError('Use a card name between 1 and 64 characters.')
        if not self.titles:
            # A safety net: callers blank titles first, but none is ever written.
            replacements = {name: None if recipe is None else self.untitled(recipe) for name, recipe in replacements.items()}
        for recipe in replacements.values():
            # One face only where the view keeps definitions of one face.
            if recipe is not None: self.validate(recipe, fewest=1 if self.one_face else 2)
        # A separate store's directory is its program's own; only the library makes one.
        if not self.separate: self.root.mkdir(parents=True, exist_ok=True, mode=0o700)
        lock_path = self.root / (self.path.stem + '.lock')
        try:
            lst = os.lstat(lock_path)
        except FileNotFoundError:
            lst = None
        if lst is not None and (not stat.S_ISREG(lst.st_mode) or lst.st_nlink != 1 or lst.st_uid != os.getuid()):
            raise SetupError(f'Saved cards could not be locked. Check {lock_path}.')
        with lock_path.open('a') as lock:
            fst = os.fstat(lock.fileno())
            if not stat.S_ISREG(fst.st_mode) or (lst is not None and (fst.st_dev, fst.st_ino) != (lst.st_dev, lst.st_ino)):
                raise SetupError(f'Saved cards could not be locked. Check {lock_path}.')
            try:
                os.fchmod(lock.fileno(), 0o600)
            except OSError:
                pass
            fcntl.flock(lock, fcntl.LOCK_EX)
            cards, one_face = self.read_both()
            view = {**cards, **one_face} if self.one_face else cards
            if any(view.get(name) != previous for name, previous in expected.items()):
                raise SetupError('That saved card changed in another menu. Open Saved cards again.')
            for name, recipe in replacements.items():
                if recipe is None:
                    # Gone from both maps: a definition of one face never comes back after a delete.
                    cards.pop(name, None); one_face.pop(name, None)
                elif len(recipe['faces']) == 1:
                    # cards keeps the name's earlier definition, for helpers that read cards alone.
                    one_face[name] = recipe
                else:
                    cards[name] = recipe; one_face.pop(name, None)
            if len(cards.keys() | one_face.keys()) > 100:
                raise SetupError('You have 100 saved cards. Delete an unused one before saving another.')
            data = {'version': 1, 'cards': cards}
            # Written only when it holds something, so that a store without it reads as it always did.
            if one_face: data['one_face'] = one_face
            encoded = (json.dumps(data, ensure_ascii=False, indent=2, allow_nan=False) + '\n').encode('utf-8')
            if len(encoded) > 1024 * 1024:
                raise SetupError('Saved cards are too large to write. Delete an unused card before saving another.')
            temporary = self.root / (self.path.stem + '-' + uuid.uuid4().hex)
            try:
                descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
                with os.fdopen(descriptor, 'wb') as handle:
                    handle.write(encoded)
                    handle.flush(); os.fsync(handle.fileno())
                temporary.replace(self.path)
            finally:
                temporary.unlink(missing_ok=True)


@dataclass(frozen=True)
class SavedPlan:
    action: str
    name: str
    recipe: dict
    previous: dict | None = None
    edit: EditPlan | None = None
    windows: dict | None = None
    arrangement: dict | None = None
    workspace: int | None = None
    focus: str | None = None
    launchers: dict | None = None
    chosen: list | None = None
    card: dict | None = None
    new_name: str | None = None


class Saved(Setup):
    @property
    def store(self): return RecipeStore(getattr(self.ipc, 'env', None))

    @staticmethod
    def describe(recipe):
        return clean(' ↔ '.join(' + '.join(app['label'] for app in face['apps']) for face in recipe['faces']))

    @staticmethod
    def capture(card, windows):
        faces = []
        for side, members in enumerate(card['faces']):
            axis = 0
            if len(members) > 1:
                first, second = (windows[a] for a in members[:2])
                axis = int(abs(first['at'][1] - second['at'][1]) > abs(first['at'][0] - second['at'][0]))
            total = sum(windows[a]['size'][axis] for a in members)
            apps = [{'class': w.get('class', '')[:512], 'initial_class': w.get('initialClass', '')[:512],
                     'title': clean(w.get('title', ''), 512), 'label': app_name(w)} for w in (windows[a] for a in members)]
            remembered = min(members, key=lambda a: windows[a].get('focusHistoryID', -1)
                             if windows[a].get('focusHistoryID', -1) >= 0 else float('inf'))
            faces.append({'apps': apps, 'axis': 'vertical' if axis else 'horizontal',
                          'ratios': ([windows[a]['size'][axis] / total for a in members] if total > 0
                                     else [1 / len(members)] * len(members)),
                          'focus': members.index(remembered)})
            layouts = card.get('layouts') or []
            if layout := (layouts[side] if side < len(layouts) else None):
                faces[-1].update(axis=layout['axis'], ratios=list(layout['ratios']), focus=members.index(layout['focused']))
            names = card.get('names') or []
            if side < len(names) and names[side]: faces[-1]['name'] = names[side]
        recipe = {'faces': faces, 'active': card['active']}
        if card.get('floating'): recipe['floating'] = True
        return recipe

    ONE_FACE = 'Saved cards keep two faces or more; this card has one of its own.'

    def prepare_save(self, edit):
        windows, _ = Edit(self.ipc, self.menu).validate(edit)
        recipe = self.capture(edit.card, windows)
        # A covered card with one face of its own: status leaves the cover out, and the library keeps two faces.
        if len(recipe['faces']) < 2: raise SetupError(self.ONE_FACE)
        name = self.menu.input('Name this card (e.g. Communications)').strip()
        if not self.store.valid_name(name): raise SetupError('Use a card name between 1 and 64 characters.')
        previous = self.store.read().get(name)
        if previous is not None and self.menu.choose(f'Replace saved card “{name}”?', [
                Choice('replace', 'Replace saved card', self.describe(recipe)),
                Choice('cancel', 'Cancel', 'Keep the previously saved arrangement')]) != 'replace': raise Cancelled()
        return SavedPlan('save', name, recipe, previous, edit=edit)

    @staticmethod
    def matches(app, candidates):
        same = [w for w in candidates if Saved.same_app(app, w)]
        exact = [w for w in same if clean(w.get('title', ''), 512) == app['title']]
        return exact[0]['address'] if len(exact) == 1 else (same[0]['address'] if len(same) == 1 else None)

    @staticmethod
    def same_app(app, window):
        if ((app['class'] and window.get('class') == app['class']) or
                (app['initial_class'] and window.get('initialClass') == app['initial_class'])):
            return True
        def sites(*classes):
            return {m.group(1) for c in classes if c and (m := WEB_APP_CLASS.fullmatch(c))}
        return bool(sites(app['class'], app['initial_class']) &
                    sites(window.get('class'), window.get('initialClass')))

    @staticmethod
    def parked(card):
        # A hidden card waits on a special workspace for the program that
        # parked it; the menus never offer, complete or reveal it.
        return bool(card.get('workspace', {}).get('special'))

    @staticmethod
    def hidden(state):
        """The apps hidden cards hold."""
        return {a for card in state.get('containers', []) if Saved.parked(card) for face in card['faces'] for a in face}

    @staticmethod
    def free_apps(recipe, windows, state):
        """The open windows a saved card could bring in. An app a hidden card holds is named on opening, not brought."""
        hidden = Saved.hidden(state)
        covers = {c['cover'] for c in state.get('containers', []) if c.get('cover')}
        return [w for a, w in windows.items() if a not in hidden and a not in covers
                and not is_cover_only_window(w)
                and any(Saved.same_app(app, w) for face in recipe['faces'] for app in face['apps'])]

    @staticmethod
    def open_cards(recipe, windows, state):
        result = []
        for card in state.get('containers', []):
            if Saved.parked(card): continue
            if len(card['faces']) != len(recipe['faces']): continue
            matched = []
            for face, members in zip(recipe['faces'], card['faces']):
                if len(face['apps']) != len(members): break
                chosen = []
                for app in face['apps']:
                    match = Saved.matches(app, [windows[a] for a in members if a in windows and a not in chosen])
                    if not match: break
                    chosen.append(match)
                if len(chosen) != len(members): break
                matched.append(chosen)
            if len(matched) == len(recipe['faces']): result.append(card)
        return result

    @staticmethod
    def surviving_slots(recipe, card, windows):
        """An unambiguous, order-preserving subset on each of the same faces."""
        # A card that lost a face, or gained one, is not this setup.
        if len(card['faces']) != len(recipe['faces']): return None
        chosen = []
        for face, members in zip(recipe['faces'], card['faces']):
            apps = face['apps']
            if not members or len(members) > len(apps) or any(a not in windows for a in members): return None
            matches = []
            for slots in combinations(range(len(apps)), len(members)):
                if all(Saved.same_app(apps[i], windows[a]) for i, a in zip(slots, members)):
                    score = sum(apps[i]['title'] == clean(windows[a].get('title', ''), 512) for i, a in zip(slots, members))
                    matches.append((score, slots))
            if not matches: return None
            best = max(score for score, _ in matches)
            matches = [slots for score, slots in matches if score == best]
            if len(matches) != 1: return None  # Never guess between indistinguishable slots.
            side = [None] * len(apps)
            for slot, address in zip(matches[0], members): side[slot] = address
            chosen.extend(side)
        return chosen if None in chosen else None

    def prepare_repair(self, edit):
        windows, state = Edit(self.ipc, self.menu).validate(edit)
        if not state.get('repair_cards'):
            raise SetupError('Update the container plugins before reopening missing apps.')
        recipes = self.store.read()
        matches = [(name, recipe, chosen) for name, recipe in sorted(recipes.items(), key=lambda item: item[0].casefold())
                   if (chosen := self.surviving_slots(recipe, edit.card, windows))]
        if not matches:
            if any(self.open_cards(recipe, windows, {'containers': [edit.card]}) for recipe in recipes.values()):
                raise SetupError('All apps from this card’s saved setup are already here.')
            raise SetupError('No saved setup uniquely matches this card’s remaining apps. Save the complete card first; '
                             'apps must still be on their original sides and distinguishable by app or title.')
        index = '0' if len(matches) == 1 else self.menu.choose('Which saved setup should fill this card?', [
            Choice(str(i), name, 'Reopen ' + ', '.join(app['label'] for app, address in
                zip((a for f in recipe['faces'] for a in f['apps']), chosen) if not address))
            for i, (name, recipe, chosen) in enumerate(matches)])
        if index not in map(str, range(len(matches))): raise Cancelled()
        name, recipe, chosen = matches[int(index)]
        return self.prepare_open(name, recipe, windows[edit.anchor]['workspace']['id'], edit.anchor, edit=edit, chosen=chosen)

    def validate_repair(self, plan):
        windows, state = Edit(self.ipc, self.menu).validate(plan.edit, focus=False)
        card = next(c for c in state['containers'] if c['id'] == plan.edit.card['id'])
        if not state.get('repair_cards') or card.get('layouts') != plan.edit.card.get('layouts'):
            raise SetupError('The card layout changed. Open Reopen missing apps again.')
        return windows, state

    @staticmethod
    def blend(order, live, inserted, floor=0.0):
        """Shares for a face whose live apps take inserted ones back, in order.

        Inserted apps keep their saved shares and the live apps divide the rest
        in their current proportions. With a floor, the inserted shares first
        shrink together, if needed, so the live apps keep at least floor times
        their number between them. The result sums to 1.
        """
        total = sum(inserted.values())
        room = max(0., 1 - floor * len(live))
        if total > room:
            inserted = {key: share * room / total for key, share in inserted.items()}
            total = room
        ratios = [live[key] * (1 - total) if key in live else inserted[key] for key in order]
        scale = sum(ratios)
        return [ratio / scale for ratio in ratios] if scale > 0 else [1 / len(ratios)] * len(ratios)

    def repair_whole(self, plan, selected, targets, additions, state=None, stage_token=None):
        """Reopens a card's missing apps by rebuilding the whole card in one step.

        Attaching each app inside the card's present box fails when that box is
        too small for the apps it should hold: Claude beside ChatGPT needs about
        1100 px, and a card left in half a 14" screen has 726. The core's restore
        sizes the card to fit, floating when it was saved floating. If the
        rebuild is refused, the apps stay open as separate windows and the
        reason names the app that does not fit.
        """
        card = plan.edit.card
        whole = {'active': card['active'], 'faces': deepcopy(targets),
                 'floating': bool(plan.recipe.get('floating') or card.get('floating'))}
        for face in whole['faces']:
            if not 0 <= face.get('focus', 0) < len(face['windows']): face['focus'] = 0
        windows = self.ipc.windows()
        for face in whole['faces']:
            for address in face['windows']:
                if is_cover_only_window(windows.get(address) or selected.get(address)):
                    raise SetupError('This card holds a protected host window and cannot be rebuilt automatically. '
                                     'Release the host window first.')
        consumed_stage = False
        if state and state.get('stage'):
            floating = bool(whole.get('floating'))
            front = whole['faces'][0]['windows'][0]
            if floating and front in selected: windows = {**windows, front: selected[front]}
            box = self.box(whole, floating, plan.workspace, windows)
            replies = self.ipc.batch([
                f'hyprflip card {card["id"]} ungroup',
                'hyprflip ' + self.restore_line(whole, box, floating, on_workspace=plan.workspace,
                                                reveal=True, stage_token=stage_token),
            ])
            expected = [face['windows'] for face in whole['faces']]
            rebuilt = next((c for c in self.ipc.status().get('containers', []) if c['faces'] == expected), None)
            if not rebuilt:
                reply = replies[-1] if replies else ''
                reason = reply[len('error: '):] if reply.startswith('error: ') else ''
                raise SetupError(clean(reason, 240) if reason else 'The saved card could not be rebuilt. Its apps are still open.')
            consumed_stage = bool(stage_token)
        else:
            reply = self.ipc.batch([f'hyprflip card {card["id"]} ungroup'])[-1]
            if not reply.startswith('ok'):
                raise SetupError(clean(reply.removeprefix('error: '), 240) or 'The card could not be rebuilt.')
            self.import_windows(additions, plan.workspace, [])
            self.restore_whole(selected, whole, plan.workspace)
        face = whole['faces'][whole['active']]
        self.ipc.focus(face['windows'][face['focus']])
        return consumed_stage

    def repair_reserved(self, plan, selected, arrangement, stage_workspace=None, stage_token=None):
        windows, state = self.validate_repair(plan)
        original = plan.edit
        if any(is_cover_only_window(windows.get(address)) for face in original.card['faces'] for address in face):
            raise SetupError('This card holds a protected host window and cannot be repaired automatically. '
                             'Release the host window first.')
        additions = {a: w for a, w in selected.items() if a not in original.windows}
        eligible = self.eligible(windows, state, stage_workspace=stage_workspace)
        for address, previous in additions.items():
            if address not in eligible or any(windows[address][k] != previous[k] for k in ('pid', 'class', 'workspace', 'floating')):
                raise SetupError('An app to reopen changed. Open the card menu again.')
        before = self.capture(original.card, windows)
        targets = deepcopy(arrangement['faces'])
        for side, target in enumerate(targets):
            members = original.card['faces'][side]
            old = before['faces'][side]
            missing = {a: r for a, r in zip(target['windows'], target['ratios']) if a not in members}
            target['ratios'] = self.blend(target['windows'], dict(zip(members, old['ratios'])), missing)
            if len(members) > 1: target['axis'] = old['axis']
        try:
            self.repair_in_place(plan, selected, original, state, targets, additions, before,
                                 stage_workspace=stage_workspace)
            return False
        except SetupError as error:
            # Reopened in place, the card keeps its id for programs that know it.
            # When its box is too small for the apps it should hold, the attempt
            # rolls back and the card is rebuilt whole at a size they fit.
            if not (state.get('native_cards') and state.get('card_ungroup') and
                    re.search(r'too small|more room|needs at least', str(error))):
                raise
        live = next((c for c in self.ipc.status().get('containers', []) if c['id'] == original.card['id']), None)
        if not live or live['faces'] != original.card['faces']:
            raise SetupError('The card changed while reopening apps. Open the card menu again.')
        return self.repair_whole(plan, selected, targets, additions, state=state, stage_token=stage_token)

    def repair_in_place(self, plan, selected, original, state, targets, additions, before, stage_workspace=None):
        expected = deepcopy(original.card['faces'])
        marked, moved, tiled, attempted = state.get('marked'), [], [], []
        direct_attach = bool(state.get('card_attach') and state.get('stage'))

        def current():
            return next((c for c in self.ipc.status().get('containers', []) if c['id'] == original.card['id']), None)

        def guard():
            card = current()
            if (not card or card['faces'] != expected or card['unfolded'] != original.card['unfolded'] or
                    self.ipc.data('-j', 'activeworkspace')['id'] != plan.workspace):
                raise SetupError('The card changed while reopening apps. Open the card menu again.')
            if not attempted and any(card.get(k) != original.card.get(k) for k in ('active', 'current', 'layouts')):
                raise SetupError('The card layout changed. Open Reopen missing apps again.')
            live = self.ipc.windows()
            attached = {a for face in expected for a in face}
            if any(a not in live or live[a]['pid'] != w['pid'] or live[a]['class'] != w['class'] or
                   not live[a].get('mapped', True) or any(live[a].get(k) for k in ('pinned','fullscreen')) or
                   (live[a].get('floating') and not (card.get('floating') and a in attached) and
                    not (direct_attach and stage_workspace is not None and a not in attached
                         and live[a]['workspace'].get('name') == stage_workspace)) or
                   (live[a].get('grouped') and not (card.get('native_group') and a in attached)) or
                   (live[a]['workspace']['id'] != plan.workspace if (not direct_attach or a in attached)
                    else live[a]['workspace'] != w['workspace']) for a, w in selected.items()):
                raise SetupError('An app changed while reopening apps.')

        def arrange(side, members, layout):
            argument = layout['axis'] + ''.join(f' {a}:{r:.12g}' for a, r in zip(members, layout['ratios']))
            self.ipc.focused((members[0], 'arrange ' + argument))

        def selection():
            for side, face in enumerate(before['faces']):
                self.ipc.focus(original.card['faces'][side][face['focus']])
            self.ipc.focus(original.anchor)

        try:
            to_tile = ({a: w for a, w in additions.items() if w['workspace'].get('name') != stage_workspace}
                       if direct_attach and stage_workspace else additions)
            self.tile_selected(to_tile, tiled)
            if not direct_attach:
                self.import_windows(additions, plan.workspace, moved)
            for side, target in enumerate(targets):
                for address in target['windows']:
                    if address in original.windows: continue
                    guard()
                    if direct_attach:
                        origin = additions[address]
                        if origin['workspace']['id'] != plan.workspace and origin['workspace'].get('name') != stage_workspace:
                            moved.append(origin)
                        attempted.append((side, address))
                        axis_flag = ' vertical' if target['axis'] == 'vertical' else ''
                        self.ipc.action(f'card {original.card["id"]} attach {address} face {side + 1}{axis_flag}')
                    else:
                        attempted.append((side, address))
                        self.ipc.focused((address, 'mark'), (original.card['faces'][side][0], 'attach ' + target['axis']))
                    expected[side].append(address)
                if any(a in additions for a in target['windows']):
                    guard()
                    arrange(side, target['windows'], target)
                    expected[side] = list(target['windows'])
            guard()
            selection()
        except Exception as error:
            recovery = []
            # Only undo our own attachments, and only while every original
            # member still belongs to the same face of the same card.
            try:
                card = current()
                intact = card and all(set(members) <= set(card['faces'][s]) for s, members in enumerate(original.card['faces']))
                if intact and attempted:
                    for side, address in reversed(attempted):
                        card = current()
                        if card and address in card['faces'][side]: self.ipc.focused((address, 'release'))
                    card = current()
                    if card and card['faces'] == original.card['faces']:
                        for side in sorted({s for s, _ in attempted}): arrange(side, card['faces'][side], before['faces'][side])
                        selection()
                elif attempted:
                    recovery.append('The original card changed; its remaining apps were left in place.')
            except (SetupError, OSError, subprocess.TimeoutExpired) as failure: recovery.append(str(failure))
            for restore, args in ((self.restore_imports, (moved, plan.workspace)), (self.restore_floats, (tiled,))):
                try: restore(*args)
                except (SetupError, OSError, subprocess.TimeoutExpired) as failure: recovery.append(str(failure))
            if recovery: raise SetupError(str(error) + ' Recovery: ' + ' '.join(recovery)) from error
            raise
        finally:
            if attempted and not direct_attach:
                active = self.ipc.data('-j', 'activewindow').get('address')
                try:
                    live, state = self.ipc.windows(), self.ipc.status()
                    if marked and marked in self.eligible(live, state): self.ipc.focused((marked, 'mark'))
                    else: self.ipc.action('cancel')
                finally:
                    if active and active in self.ipc.windows(): self.ipc.focus(active)

    def check_workspace(self, recipe, workspace):
        state = self.ipc.status()
        layouts = {w['id']: w['tiledLayout'] for w in self.ipc.data('-j', 'workspaces') if 'id' in w}
        destination = recipe.get('workspace', workspace)
        layout = layouts.get(destination)
        if (not state.get('container_provider') or destination < 1 or
                (not card_layout_available(state, layout) and not (layout is None and recipe.get('workspace') == destination))):
            raise SetupError('Cards open on a normal dwindle workspace. Switch this workspace back to dwindle, then try again.')
        if any(len(face['apps']) > state.get('container_max_panes', 2) for face in recipe['faces']):
            raise SetupError('Update the container plugins before opening this card; it needs more apps per side.')
        if len(recipe['faces']) > max_faces(state):
            raise SetupError(f'Update Hyprflip before opening this card; it has {len(recipe["faces"])} faces.')

    def prepare_restore(self):
        workspace = self.ipc.data('-j', 'activeworkspace')['id']
        focus = self.ipc.data('-j', 'activewindow').get('address')
        while True:
            cards = self.store.read()
            windows, state = self.ipc.windows(), self.ipc.status()
            if not cards:
                card = next((c for c in state.get('containers', []) if any(focus in f for f in c['faces'])), None)
                choices = ([Choice('save', 'Save this card…', 'Give the current arrangement a name')]
                           if card else [Choice('close', 'Close', 'Create a card with Super+Ctrl+Alt+O, then save it from C')])
                if self.menu.choose('No saved cards yet', choices) == 'save' and card:
                    members = {a: windows[a] for face in card['faces'] for a in face}
                    return self.prepare_save(EditPlan(focus, deepcopy(card), deepcopy(members)))
                raise Cancelled()
            names = sorted(cards, key=str.casefold)
            choices = []
            for index, name in enumerate(names):
                recipe = cards[name]
                opened = self.open_cards(recipe, windows, state)
                if opened:
                    elsewhere = sorted({workspace_name(windows[c['current']]) for c in opened
                                        if windows[c['current']]['workspace']['id'] != workspace})
                    detail = 'Bring here from workspace ' + ', '.join(elsewhere) if elsewhere else 'Open on this workspace'
                else:
                    matches = self.free_apps(recipe, windows, state)
                    remote = sorted({workspace_name(w) for w in matches if w['workspace']['id'] != workspace})
                    detail = 'Open here'
                    if remote: detail += ' · Bring apps from ' + ', '.join(remote)
                    if any(w.get('floating') for w in matches): detail += ' · Resize apps to fit'
                if recipe.get('workspace'): detail = 'Open on workspace ' + str(recipe['workspace'])
                choices.append(Choice(str(index), name, detail + ' · ' + self.describe(recipe)))
            choices.append(Choice('manage', 'Manage saved cards…', 'Rename · Duplicate · Review apps'))
            selected = self.menu.choose('Open saved card', choices)
            if selected == 'manage':
                result = self.prepare_manage()
                if result is not None: return result
                continue
            if selected not in map(str, range(len(names))): raise SetupError('Choose a saved card from the menu.')
            name = names[int(selected)]; recipe = cards[name]
            return self.prepare_named(name, recipe, workspace, focus)

    def prepare_named(self, name, recipe, workspace, focus):
        windows, state = self.ipc.windows(), self.ipc.status()
        opened = self.open_cards(recipe, windows, state)
        if opened:
            index = '0' if len(opened) == 1 else self.menu.choose('Choose an open card', [
                Choice(str(i), 'Workspace ' + workspace_name(windows[c['current']]), self.describe(recipe))
                for i, c in enumerate(opened)])
            if index not in map(str, range(len(opened))): raise Cancelled()
            card = opened[int(index)]
            members = {a: windows[a] for face in card['faces'] for a in face}
            return SavedPlan('goto', name, recipe, workspace=workspace, focus=focus,
                             card=deepcopy(card), windows=deepcopy(members))
        # An open card that still holds part of this setup is completed in
        # place, as Reopen missing apps would, instead of competing for apps.
        partial = [(c, chosen) for c in state.get('containers', []) if state.get('repair_cards')
                   and not c.get('fullscreen') and not self.parked(c)
                   and (chosen := self.surviving_slots(recipe, c, windows))]
        if partial:
            index = '0' if len(partial) == 1 else self.menu.choose('Which open card should get the missing apps?', [
                Choice(str(i), 'Workspace ' + workspace_name(windows[c['current']]), self.describe(recipe))
                for i, (c, _) in enumerate(partial)])
            if index not in map(str, range(len(partial))): raise Cancelled()
            card, chosen = partial[int(index)]
            anchor = card['current']
            if self.ipc.data('-j', 'activewindow').get('address') != anchor: self.ipc.focus(anchor)
            members = {a: windows[a] for face in card['faces'] for a in face}
            edit = EditPlan(anchor, deepcopy(card), deepcopy(members), action='repair')
            Edit(self.ipc, self.menu).validate(edit)
            return self.prepare_open(name, recipe, windows[anchor]['workspace']['id'], anchor, edit=edit, chosen=chosen)
        return self.prepare_open(name, recipe, workspace, focus)

    def prepare_manage(self, edit=None):
        cards = self.store.read()
        if not cards: raise SetupError('No saved cards yet. Choose Save card in the card menu first.')
        names = sorted(cards, key=str.casefold)
        related = []
        if edit:
            windows, _ = Edit(self.ipc, self.menu).validate(edit)
            # Layout and face transfers should not force retyping the name.
            # Two matching saved variants still require an explicit choice.
            for name, recipe in cards.items():
                remaining = [windows[a] for face in edit.card['faces'] for a in face]
                apps = [app for face in recipe['faces'] for app in face['apps']]
                if len(remaining) != len(apps): continue
                for app in apps:
                    address = self.matches(app, remaining)
                    if address is None: break
                    remaining = [w for w in remaining if w['address'] != address]
                else: related.append(name)
        if len(related) == 1:
            name = related[0]
        else:
            selected = self.menu.choose('Manage saved cards', [
                Choice(str(i), name, self.describe(cards[name])) for i, name in enumerate(names)])
            if selected not in map(str, range(len(names))): raise Cancelled()
            name = names[int(selected)]
        recipe = cards[name]
        workspace = self.ipc.data('-j', 'activeworkspace')['id']
        focus = self.ipc.data('-j', 'activewindow').get('address')
        opened = self.open_cards(recipe, self.ipc.windows(), self.ipc.status())
        choices = [Choice('open', 'Open on workspace ' + str(recipe['workspace']) if recipe.get('workspace') else
                          'Bring open card here' if opened else 'Open here', self.describe(recipe))]
        if edit:
            choices.insert(0, Choice('update', 'Update saved card', 'Save the current apps, split sizes and visible side'))
        if not opened:
            choices += [Choice('review', 'Review apps and launchers…', 'Choose which apps to open'),
                        Choice('restore', 'Restore from open apps…', 'Choose windows yourself')]
        choices += [Choice('workspace', 'Workspace…', 'Always open on workspace ' + str(recipe['workspace']) if recipe.get('workspace') else 'Open on the current workspace'),
                    Choice('rename', 'Rename…', 'Change the saved name'),
                    Choice('duplicate', 'Duplicate…', 'Copy this saved setup under a new name'),
                    Choice('delete', 'Delete saved card', 'Keep all running apps and cards'),
                    Choice('back', 'Cancel' if edit else 'Back to saved cards')]
        action = self.menu.choose('Manage “' + name + '”', choices)
        if action not in {c.value for c in choices}: raise Cancelled()
        if action == 'back': return None
        if action == 'open': return self.prepare_named(name, recipe, workspace, focus)
        if action == 'review': return self.prepare_open(name, recipe, workspace, focus, review=True)
        if action == 'restore': return self.prepare_manual(name, recipe, workspace, focus)
        if action == 'update':
            return SavedPlan('update', name, recipe, recipe, edit=edit)
        if action == 'workspace':
            choice = self.menu.choose(f'Workspace for “{name}”', [
                Choice('current', 'Current workspace', 'Open where you are'),
                Choice('number', 'Always use a workspace…', 'Open or bring this card there')])
            updated = deepcopy(recipe)
            if choice == 'current': updated.pop('workspace', None)
            elif choice == 'number':
                number = self.menu.input('Workspace number (e.g. 3)').strip()
                if not re.fullmatch(r'[1-9][0-9]{0,9}', number) or int(number) > 2147483647:
                    raise SetupError('Enter a workspace number between 1 and 2147483647.')
                updated['workspace'] = int(number)
            else: raise Cancelled()
            return SavedPlan('settings', name, updated, previous=recipe)
        if action in ('rename', 'duplicate'):
            prompt = f'Rename “{name}” to' if action == 'rename' else f'Name the copy of “{name}”'
            new_name = self.menu.input(prompt).strip()
            if not self.store.valid_name(new_name): raise SetupError('Use a card name between 1 and 64 characters.')
            if new_name in cards: raise SetupError('That saved name already exists. Choose a different name.')
            return SavedPlan(action, name, recipe, new_name=new_name)
        if self.menu.choose(f'Delete saved card “{name}”?', [Choice('delete', 'Delete saved card'),
                                                         Choice('cancel', 'Cancel')]) != 'delete': raise Cancelled()
        return SavedPlan('delete', name, recipe, recipe)

    def prepare_manual(self, name, recipe, workspace, focus):
        windows, state = self.ipc.windows(), self.ipc.status()
        self.check_workspace(recipe, workspace)
        eligible = self.eligible(windows, state)
        chosen = []
        slots = [(side, i, app) for side, face in enumerate(recipe['faces']) for i, app in enumerate(face['apps'])]
        for side, _, app in slots:
            candidates = [w for a, w in eligible.items() if a not in chosen]
            match = self.matches(app, candidates)
            if match is None:
                if not candidates: raise SetupError(f'Open an ungrouped app for {app["label"]}, then restore “{name}” again.')
                match = self.choose_window(f'{face_name(side)}: choose {app["label"]}', candidates, workspace)
            if match not in eligible or match in chosen: raise SetupError('That window selection changed. Restore the card again.')
            chosen.append(match)
        while True:
            choices = [Choice('restore', 'Restore card here', f'Workspace {workspace} · {len(chosen)} apps')]
            for index, ((side, _, _), address) in enumerate(zip(slots, chosen)):
                w = windows[address]
                choices.append(Choice(str(index), f'{face_name(side)} · {app_name(w)}',
                                      f'Workspace {workspace_name(w)}', clean(w.get('title', ''), 85)))
            choices.append(Choice('cancel', 'Cancel', 'Keep the current arrangement'))
            answer = self.menu.choose(f'Restore “{name}”: review apps', choices)
            if answer == 'restore': break
            if answer == 'cancel': raise Cancelled()
            if answer not in map(str, range(len(chosen))): raise SetupError('Choose an app from the review menu.')
            index = int(answer)
            candidates = [w for a, w in eligible.items() if a not in chosen or a == chosen[index]]
            chosen[index] = self.choose_window('Choose a different app', candidates, workspace)
        selected, arrangement = self.arrange(recipe, chosen, windows)
        return SavedPlan('restore', name, recipe, recipe, windows=selected, arrangement=arrangement, workspace=workspace, focus=focus)

    @staticmethod
    def arrange(recipe, chosen, windows):
        arrangement = deepcopy(recipe)
        offset = 0
        for face in arrangement['faces']:
            count = len(face.pop('apps'))
            face['windows'] = chosen[offset:offset + count]; offset += count
        # The front and back apps lead, as Setup creates the card from them.
        leading = [face['windows'][0] for face in arrangement['faces'][:2]]
        order = leading + [a for a in chosen if a not in leading]
        selected = deepcopy({a: windows[a] for a in order})
        return selected, arrangement

    def choose_launcher(self, app, catalog):
        entries = sorted((e for e in catalog.apps.values() if e.visible), key=lambda e: (e.name.casefold(), e.id))
        if not entries: raise SetupError('No installed app launchers found. Open your apps, then choose Restore from open apps.')
        selected = self.menu.choose('Launcher for ' + app['label'], [Choice(e.id, e.name, e.id) for e in entries])
        if selected not in {e.id for e in entries}: raise SetupError('That app launcher is no longer available.')
        return catalog.apps[selected]

    def prepare_open(self, name, recipe, workspace, focus, review=False, edit=None, chosen=None):
        self.check_workspace(recipe, workspace)
        windows, state = self.ipc.windows(), self.ipc.status()
        eligible = self.eligible(windows, state)
        env = getattr(self.ipc, 'env', None)
        catalog = DesktopApps(env) if review else None
        quick = None
        apps = [app for face in recipe['faces'] for app in face['apps']]
        chosen, launchers = list(chosen) if chosen is not None else [None] * len(apps), {}
        for index, app in enumerate(apps):
            if chosen[index]: continue
            candidates = [w for a, w in eligible.items() if a not in chosen and self.same_app(app, w)]
            match = self.matches(app, candidates)
            if candidates and match is None:
                match = self.choose_window('Choose ' + app['label'], candidates, workspace)
                if match not in {w['address'] for w in candidates}: raise Cancelled()
            if not candidates:
                held = {a for a, w in windows.items() if a not in chosen and self.same_app(app, w)}
                if held & self.hidden(state):
                    raise SetupError(app['label'] + ' is held by a hidden card. Close it or bring that card back, then try again.')
                if held:
                    raise SetupError(app['label'] + ' is already open but unavailable. Leave fullscreen or release it from its card, then try again.')
                entry = None
                if catalog is None and DesktopApps.valid_id(app.get('desktop_id')):
                    if quick is None:
                        wanted = {a['desktop_id'] for a in apps if DesktopApps.valid_id(a.get('desktop_id'))}
                        quick = DesktopApps(env, only=wanted)
                    entry = quick.apps.get(app['desktop_id'])
                if entry is None:
                    if catalog is None:
                        catalog = DesktopApps(env)
                    entry = catalog.infer(app) or self.choose_launcher(app, catalog)
                launchers[index] = entry
            chosen[index] = match
        sides = [side for side, face in enumerate(recipe['faces']) for _ in face['apps']]
        while review:
            detail = f'Workspace {workspace} · {len(chosen) - len(launchers)} open · {len(launchers)} to launch'
            choices = [Choice('open', 'Open card here', detail)]
            for index, app in enumerate(apps):
                side = face_name(sides[index])
                detail = ('Launch ' + launchers[index].name if index in launchers else
                          'Already open · Workspace ' + workspace_name(windows[chosen[index]]))
                choices.append(Choice(str(index), side + ' · ' + app['label'], detail))
            choices.append(Choice('cancel', 'Cancel', 'Keep the current arrangement'))
            answer = self.menu.choose(f'Open “{name}”', choices)
            if answer == 'open': break
            if answer == 'cancel': raise Cancelled()
            if answer not in map(str, range(len(apps))): raise SetupError('Choose an app from the review menu.')
            index = int(answer)
            if index in launchers: launchers[index] = self.choose_launcher(apps[index], catalog)
            else:
                candidates = [w for a, w in eligible.items() if a not in chosen or a == chosen[index]]
                chosen[index] = self.choose_window('Choose a different app', candidates, workspace)
                if chosen[index] not in {w['address'] for w in candidates}: raise Cancelled()
        selected = deepcopy({a: windows[a] for a in chosen if a})
        # Choosing an app or confirming the arrangement authorizes fitting its
        # windows into the card; conversion and rollback happen during apply.
        return SavedPlan('repair' if edit else 'open', name, recipe, windows=selected, workspace=workspace, focus=focus,
                         launchers=launchers, chosen=chosen, edit=edit)

    def check_plan(self, plan, focus=True):
        if self.store.read().get(plan.name) != plan.recipe:
            raise SetupError('That saved card changed. Open Saved cards again.')
        if focus and (self.ipc.data('-j', 'activeworkspace')['id'] != plan.workspace or
                      self.ipc.data('-j', 'activewindow').get('address') not in (None, plan.focus)):
            raise SetupError('Focus changed. Open Saved cards again on the workspace you want.')

    @staticmethod
    def identify_launched(apps, launchers, processes, chosen, eligible, baseline):
        """Give each launched slot the new window that is unmistakably its own.

        chosen is filled in place, from eligible windows absent from baseline.
        Returns the slots whose launch exited with an error before a window of
        theirs appeared.
        """
        failed = []
        for index, entry in launchers.items():
            if chosen[index]: continue
            keys = {entry.wm_class, entry.id[:-8]} - {''}
            candidates = [w for a, w in eligible.items() if a not in baseline and a not in chosen and
                (Saved.same_app(apps[index], w) or w.get('class') in keys or w.get('initialClass') in keys)]
            exact = [w for w in candidates if clean(w.get('title', ''), 512) == apps[index]['title']]
            # Two windows from the same app may start in either
            # order. A lone early window is not proof of its slot.
            classes = {apps[index]['class'], apps[index]['initial_class']} - {''}
            ambiguous_slots = any(i != index and not chosen[i] and
                (classes & {apps[i]['class'], apps[i]['initial_class']} or entry.id == other.id)
                for i, other in launchers.items())
            match = exact[0]['address'] if len(exact) == 1 else None
            if match is None and len(candidates) == 1 and not ambiguous_slots:
                match = candidates[0]['address']
            if match:
                chosen[index] = match
            elif processes[index].poll() not in (None, 0):
                failed.append(index)
        return failed

    @staticmethod
    def remember_opened(recipe, launchers, chosen, windows):
        """The recipe with each launched app's launcher and its new window's identity."""
        remembered = deepcopy(recipe)
        saved_apps = [app for face in remembered['faces'] for app in face['apps']]
        for index, entry in launchers.items():
            w = windows[chosen[index]]
            saved_apps[index].update(desktop_id=entry.id, **{'class': w.get('class', '')[:512],
                'initial_class': w.get('initialClass', '')[:512], 'title': clean(w.get('title', ''), 512),
                'label': app_name(w)})
        return remembered

    def apply_open(self, plan, timeout=20):
        request = getattr(self.menu, 'request', None)
        exclusive = request.exclusive if request else nullcontext
        check = request.check if request else lambda: None
        apps = [app for face in plan.recipe['faces'] for app in face['apps']]
        chosen, selected = list(plan.chosen), deepcopy(plan.windows)
        with exclusive():
            check(); self.check_plan(plan); self.check_workspace(plan.recipe, plan.workspace)
            windows, state = self.ipc.windows(), self.ipc.status()
            if plan.action == 'repair': windows, state = self.validate_repair(plan)
            eligible = self.eligible(windows, state)
            for address, original in selected.items():
                if plan.edit and address in plan.edit.windows: continue
                if address not in eligible or any(windows[address][k] != original[k] for k in ('pid', 'class', 'workspace', 'floating')):
                    raise SetupError('A selected app changed. Open Saved cards again.')
            for index in plan.launchers:
                if any(self.same_app(apps[index], w) for a, w in windows.items() if a not in chosen):
                    raise SetupError(apps[index]['label'] + ' just opened. Open Saved cards again to reuse it.')
            if plan.action != 'repair': plan = self.destination(plan)
        baseline = set(windows)
        env = getattr(self.ipc, 'env', None)
        catalog = DesktopApps(env, only={e.id for e in plan.launchers.values()}) if plan.launchers else None
        labels = [apps[i]['label'] for i in plan.launchers]
        progress = (self.menu.opening(plan.name, labels) if hasattr(self.menu, 'opening')
                    else Opening(plan.name, labels, env))
        channel = getattr(request, 'channel', None)
        extra_fds = (channel.source,) if channel and getattr(channel, 'source', None) is not None else ()
        reserved_workspaces = {w['workspace']['id'] for w in selected.values() if w['workspace']['id'] > 0}
        if plan.workspace > 0:
            reserved_workspaces.add(plan.workspace)
        # A workspace lease stops Chill from floating existing panes while apps
        # start. When the core supports staging, launched apps map silently on a
        # private special workspace at their predicted pane size and only appear
        # once the card is assembled.
        with self.reserve(selected, state, plan.workspace):
            with self.stage(state, plan.workspace, plan.recipe, chosen, plan.launchers, timeout,
                            windows=windows, edit=plan.edit) as staged:
                stage_ws = staged['workspace'] if staged else None
                stage_tok = staged['token'] if staged else None
                with progress if plan.launchers else nullcontext(), \
                        hyprland_events(env) if plan.launchers else nullcontext() as wait_event:
                    processes = {}
                    with exclusive():
                        check(); self.check_plan(plan)
                        for index, entry in plan.launchers.items():
                            slot_exec = staged['exec_tokens'].get(index) if staged else None
                            processes[index] = (catalog.launch(entry, {'HL_EXEC_RULE_TOKEN': slot_exec})
                                                if slot_exec else catalog.launch(entry))
                    deadline = time.monotonic() + timeout
                    while True:
                        check()
                        if plan.launchers: progress.check()
                        if plan.action == 'repair': self.validate_repair(plan)
                        # Observe focus before clients: an app can map and focus
                        # between IPC replies. The later client list can identify
                        # it instead of mistaking our own launch for navigation.
                        active_window = self.ipc.data('-j', 'activewindow')
                        active = active_window.get('address')
                        workspace = self.ipc.data('-j', 'activeworkspace')['id']
                        windows, state = self.ipc.windows(), self.ipc.status()
                        eligible = self.eligible(windows, state, stage_workspace=stage_ws)
                        failed = self.identify_launched(apps, plan.launchers, processes, chosen, eligible, baseline)
                        for index in plan.launchers:
                            if chosen[index] and chosen[index] not in selected:
                                selected[chosen[index]] = deepcopy(windows[chosen[index]])
                        if failed:
                            raise SetupError('Could not launch ' + apps[failed[0]]['label'] + '. Open it yourself, then try the saved card again.')
                        if hasattr(progress, 'update'):
                            progress.update([app['label'] for app, address in zip(apps, chosen) if not address])
                        allowed_focus = active in (None, plan.focus, *chosen)
                        # A new app may focus before its startup class is ready.
                        # Wait for identification, but never group that window or
                        # take focus from it unless it uniquely matches a slot.
                        if not allowed_focus and (not plan.launchers or active in baseline):
                            raise Cancelled()
                        focused = windows.get(active, active_window)
                        if workspace != plan.workspace and focused.get('workspace', {}).get('id') != workspace:
                            raise Cancelled()  # Includes navigating to an empty workspace.
                        if all(chosen):
                            if not allowed_focus: raise Cancelled()
                            break
                        if time.monotonic() >= deadline:
                            missing = ', '.join(app['label'] for app, address in zip(apps, chosen) if not address)
                            next_step = ('Open the card menu again to reuse them.' if plan.action == 'repair' else
                                         'Choose Restore from open apps to select them yourself.')
                            raise SetupError('Still waiting for ' + missing + '. Apps were left open. ' + next_step)
                        if wait_event is not None:
                            wait_event(.12, extra_fds)
                        else:
                            time.sleep(.12)
                with exclusive():
                    check(); self.check_plan(plan, focus=False)
                    active = self.ipc.data('-j', 'activewindow').get('address')
                    workspace = self.ipc.data('-j', 'activeworkspace')['id']
                    allowed = (None, plan.focus, *chosen) if plan.launchers else (None, plan.focus)
                    if (active not in allowed or (workspace != plan.workspace and
                            (active not in selected or selected[active]['workspace']['id'] != workspace))):
                        raise Cancelled()
                    # Original windows retain their snapshots so a move/close/group
                    # while launching still fails the normal restore validation.
                    selected, arrangement = self.arrange(plan.recipe, chosen, selected)
                    if self.ipc.data('-j', 'activeworkspace')['id'] != plan.workspace:
                        self.ipc.call('dispatch', f'hl.dsp.focus({{workspace={plan.workspace}}})')
                    extra_selected = {a: w for a, w in selected.items()
                                      if w['workspace']['id'] > 0 and w['workspace']['id'] not in reserved_workspaces}
                    extra_lease = self.reserve(extra_selected, self.ipc.status()) if extra_selected else nullcontext()
                    with extra_lease:
                        try:
                            if plan.action == 'repair':
                                consumed = self.repair_reserved(plan, selected, arrangement,
                                                                stage_workspace=stage_ws, stage_token=stage_tok)
                            else:
                                consumed = self.apply_reserved(selected, arrangement, plan.workspace,
                                                               stage_workspace=stage_ws, stage_token=stage_tok)
                        except Exception:
                            original_focus = self.ipc.windows().get(plan.focus)
                            if original_focus and self.ipc.data('-j', 'activewindow').get('address') != plan.focus:
                                self.restore_focus(original_focus)
                            raise
                    if staged:
                        if consumed is True:
                            staged['mark_done']()
                        else:
                            staged['finish'](release=False)
                    remembered = self.remember_opened(plan.recipe, plan.launchers, chosen, selected)
                    if remembered != plan.recipe:
                        try: self.store.update(plan.name, remembered, plan.recipe)
                        except (SetupError, OSError):
                            return ('Reopened missing apps' if plan.action == 'repair' else 'Opened') + f' for “{plan.name}”. Launcher choices could not be saved; save the card again to remember them.'
        return f'Reopened missing apps in “{plan.name}”.' if plan.action == 'repair' else f'Opened “{plan.name}”.'

    def destination(self, plan):
        """Navigate only after selections and stale-context checks have completed."""
        destination = plan.recipe.get('workspace', plan.workspace)
        if destination == plan.workspace: return plan
        self.ipc.call('dispatch', f'hl.dsp.focus({{workspace={destination}}})')
        layouts = {w['id']: w['tiledLayout'] for w in self.ipc.data('-j', 'workspaces') if 'id' in w}
        if not card_layout_available(self.ipc.status(), layouts.get(destination)):
            raise SetupError(f'Workspace {destination} needs the dwindle layout for cards.')
        return replace(plan, workspace=destination, focus=self.ipc.data('-j', 'activewindow').get('address'))

    @staticmethod
    def remember_launchers(recipe, reference, catalog, by_label=True, owned=()):
        """Give each app of a captured recipe its launcher, in place.

        The one the reference remembered for that app wins, then one inferred
        from the catalog. An app whose class is owned by the caller, which
        opens it itself, never gets one.
        """
        old_apps = [app for face in (reference or {}).get('faces', []) for app in face['apps']]
        for face in recipe['faces']:
            for app in face['apps']:
                if {app['class'], app['initial_class']} & set(owned) - {''}:
                    app.pop('desktop_id', None)
                    continue
                previous = [old for old in old_apps if Saved.same_app(old,
                            {'class': app['class'], 'initialClass': app['initial_class']})]
                exact = [old for old in previous if old['title'] == app['title']]
                identifiers = {old.get('desktop_id') for old in (exact or previous)} - {None}
                if len(identifiers) == 1: app['desktop_id'] = identifiers.pop()
                elif entry := catalog.infer(app, by_label): app['desktop_id'] = entry.id

    def apply(self, plan):
        if plan.action == 'settings':
            self.store.update(plan.name, plan.recipe, plan.previous)
            return (f'“{plan.name}” will open on workspace {plan.recipe["workspace"]}.' if plan.recipe.get('workspace')
                    else f'“{plan.name}” will open on the current workspace.')
        if plan.action in ('save', 'update'):
            windows, _ = Edit(self.ipc, self.menu).validate(plan.edit)
            # A resize while naming the card must not save stale proportions.
            recipe = self.capture(plan.edit.card, windows)
            if len(recipe['faces']) < 2: raise SetupError(self.ONE_FACE)
            if (plan.previous or {}).get('workspace'): recipe['workspace'] = plan.previous['workspace']
            self.remember_launchers(recipe, plan.previous, DesktopApps(getattr(self.ipc, 'env', None)))
            self.store.update(plan.name, recipe, plan.previous)
            if plan.action == 'update': return f'Updated “{plan.name}”.'
            return f'Saved “{plan.name}”. Open it from the card menu whenever you need it.'
        if plan.action in ('rename', 'duplicate'):
            replacements = {plan.new_name: plan.recipe}
            if plan.action == 'rename': replacements[plan.name] = None
            self.store.change({plan.name: plan.recipe, plan.new_name: None}, replacements)
            return (f'Renamed to “{plan.new_name}”.' if plan.action == 'rename' else f'Saved a copy as “{plan.new_name}”.')
        if plan.action == 'delete':
            self.store.update(plan.name, None, plan.previous)
            return f'Deleted saved card “{plan.name}”.'
        if plan.action in ('open', 'repair'): return self.apply_open(plan)
        if plan.action == 'goto':
            self.check_plan(plan)
            windows, state = self.ipc.windows(), self.ipc.status()
            card = next((c for c in self.open_cards(plan.recipe, windows, state) if c['id'] == plan.card['id']), None)
            if not card or card['faces'] != plan.card['faces'] or any(
                    a not in windows or windows[a]['pid'] != w['pid'] for a, w in plan.windows.items()):
                raise SetupError('That open card changed. Open Saved cards again.')
            if plan.recipe.get('workspace'):
                self.ipc.focus(card['current'])
                if windows[card['current']]['workspace']['id'] != plan.recipe['workspace']:
                    self.ipc.focused((card['current'], 'workspace ' + str(plan.recipe['workspace'])))
                return
            return self.bring_here(plan, card, windows, state)
        if plan.action != 'restore': raise SetupError('Choose a saved card action first.')
        self.check_plan(plan)
        plan = self.destination(plan)
        original_focus = self.ipc.windows().get(plan.focus)
        with self.reserve(plan.windows, self.ipc.status(), plan.workspace):
            try:
                self.apply_reserved(plan.windows, plan.arrangement, plan.workspace)
            except Exception:
                if original_focus: self.restore_focus(original_focus)
                raise
        return f'Restored “{plan.name}”.'


class Unfinished(Exception):
    """An unattended action that stopped short, with a stable code for the program that asked.

    The message is fixed for each code, and labels names apps by their labels:
    neither ever carries a window title or an exception's text. details go into
    the reply as they are, such as launched, stranded or slots.
    """
    MESSAGES = {
        'invalid_request': 'Hyprflip cannot read that request.',
        'invalid_store': 'Keep cards in a private folder of your own, outside the Hyprflip library.',
        'store_unreadable': 'The saved cards could not be read. The file has not been overwritten.',
        'not_found': 'No card is saved under that name.',
        'invalid_name': 'Use a card name between 1 and 64 characters.',
        'unavailable': 'Cards cannot open here. Load a Hyprflip core with native cards and card ungroup.',
        'unsupported_workspace': 'Cards open on numbered dwindle workspaces only.',
        'too_many_faces': 'This card has more faces than the loaded Hyprflip core can hold.',
        'needs_cover': 'A card of one face opens only under a cover window.',
        'one_face_store': 'This store keeps cards of two faces or more.',
        'fullscreen': 'Leave fullscreen, then try again.',
        'incomplete': 'A side of the card has no app to show.',
        'in_card': 'That app already belongs to a card or group.',
        'busy': 'Another card change is still in progress. Try again in a moment.',
        'changed': 'An app closed, moved or changed. Try again.',
        'conflict': 'That saved card changed. Read it again.',
        'refused': 'Hyprflip could not make the card. Its apps went back where they were.',
        'rollback_failed': 'Hyprflip could not make the card, and some of its apps could not go back where they were.',
        'not_native': 'Only native cards can be saved this way.',
        'no_card': 'No card has that id.',
        'limit': 'There are 100 saved cards. Delete one before saving another.',
        'cancelled': 'Cancelled before any app moved. Launched apps stay open.',
        'hyprland': 'Hyprland is not responding.',
        'internal': 'The card action failed unexpectedly.',
    }

    def __init__(self, code, labels=(), **details):
        super().__init__(self.MESSAGES[code])
        self.code, self.labels, self.details = code, list(labels), details


class NoMenu:
    """The menu of an action nobody watches: asking anything is a mistake in the code."""
    def choose(self, prompt, choices): raise RuntimeError('An unattended action asked a question.')
    def input(self, prompt): raise RuntimeError('An unattended action asked a question.')
    def opening(self, name, labels): raise RuntimeError('An unattended action showed its progress.')


class Unattended(Saved):
    """Cards another program opens and saves by itself, with nobody at a menu.

    control.run_unattended checks each request first. An open takes only the
    windows its caller binds, launches an app only from a stored launcher or one
    its class names, and builds the card in one batch that leaves the keyboard,
    the workspace and the pointer where they are. The store is the caller's own
    file, which never keeps a window title.
    """
    def __init__(self, ipc, store_path, one_face=False):
        super().__init__(ipc, NoMenu())
        self.store_path = store_path
        # A caller that knows definitions of one face sees them; any other sees cards alone, as before.
        self.one_face = one_face is True
        self.env = ipc.env if getattr(ipc, 'env', None) is not None else os.environ

    @property
    def store(self):
        # Never the user's library: the caller's own file, which run_unattended
        # accepted with valid_path, or none at all.
        if self.store_path is None: raise Unfinished('invalid_store')
        return RecipeStore(path=self.store_path, titles=False, one_face=self.one_face)

    @staticmethod
    def token(recipe):
        # A definition stays the same whatever its windows were called.
        return digest(RecipeStore.untitled(recipe))

    @staticmethod
    def capture(card, windows):
        """Saved.capture, with every title blank before anything compares or digests it."""
        return RecipeStore.untitled(Saved.capture(card, windows))

    def bindable(self, windows, state):
        """Windows a caller may bind: loose and usable, on a numbered or a special workspace.

        Only where an app can go back if the core refuses the card: a named
        workspace, or a special one whose name move() cannot reach, is not.
        """
        return {a: w for a, w in self.eligible(windows, state, special=True).items()
                if w['workspace'].get('id', 0) > 0 or SPECIAL_NAME.fullmatch(w['workspace'].get('name', ''))}

    @staticmethod
    def held(state):
        """Windows in a card, as an app or its cover, or in a pair."""
        held = {a for card in state.get('containers', []) for face in card['faces'] for a in face}
        held.update(card['cover'] for card in state.get('containers', []) if card.get('cover'))
        held.update(a for pair in state.get('pairs', []) for a in (pair['front'], pair['back']))
        return held

    @staticmethod
    def no_warp(focus):
        """A focus dispatcher that leaves the pointer where it is, as one function Hyprland runs whole.

        Hyprland's focus puts the pointer in the middle of the window it focuses,
        even one that already has the keyboard, unless cursor:no_warps is on. This
        turns it on for this focus alone and back to the boolean it was, under
        pcall, so a failed focus never leaves it on. It has no ';', '[' or ']', so
        a batch could carry it too.
        """
        return ('function() local focus = ' + focus + ' '
                'local was = hl.get_config("cursor.no_warps") == true hl.config({ cursor = { no_warps = true } }) '
                'local ok, err = pcall(hl.dispatch, focus) hl.config({ cursor = { no_warps = was } }) '
                'if not ok then error(err) end end')

    @staticmethod
    def focus_command(address):
        """Gives a window the keyboard, showing its workspace if that is hidden."""
        return Unattended.no_warp('hl.dsp.focus({ window = "address:' + address + '" })')

    @staticmethod
    def workspace_command(number):
        """Shows a numbered workspace on its monitor, which takes the focus.

        Only a positive integer gets through. Hyprland reads a negative number as
        an offset from the focused workspace and anything below 1 as workspace 1,
        so a named workspace's id would land on another workspace.
        """
        if type(number) is not int or not 0 < number < 2 ** 31:
            raise ValueError('Not a numbered workspace.')
        return Unattended.no_warp('hl.dsp.focus({ workspace = ' + str(number) + ' })')

    @staticmethod
    def special_command(name):
        """Opens a special workspace on the focused monitor. One that is open there stays open: it is no toggle."""
        if not isinstance(name, str) or not SPECIAL_NAME.fullmatch(name):
            raise ValueError('Not a special workspace.')
        return Unattended.no_warp('hl.dsp.focus({ workspace = "' + name + '" })')

    @staticmethod
    def monitor_command(name):
        """Moves the focus to a monitor, whatever it shows. An open special workspace stays open."""
        if not isinstance(name, str) or not MONITOR_NAME.fullmatch(name):
            raise ValueError('Not a monitor.')
        return Unattended.no_warp('hl.dsp.focus({ monitor = "' + name + '" })')

    def give_back(self, address):
        """Gives the keyboard back to a window without moving the pointer, and never raises.

        The window that already has the keyboard gets nothing: any focus would
        put the pointer in its middle. Any other gets one no-warp focus, then up
        to 300 ms for the keyboard to arrive. Returns whether it did.
        """
        try:
            if not isinstance(address, str) or not re.fullmatch(r'0x[0-9a-fA-F]{1,16}', address): return False
            if self.ipc.data('-j', 'activewindow').get('address') == address: return True
            try: self.ipc.call('dispatch', self.focus_command(address))
            except (SetupError, OSError, subprocess.TimeoutExpired): pass  # Where the keyboard is decides.
            deadline = time.monotonic() + .3
            while self.ipc.data('-j', 'activewindow').get('address') != address:
                if time.monotonic() >= deadline: return False
                time.sleep(.03)
            return True
        except Exception:
            return False

    def keep_keyboard(self, focus, ours):
        """Gives the keyboard back to focus when one of the card's apps took it and focus is still in view.

        Returns whether the keyboard is where the caller left it, or at least on
        none of the card's apps. A member of the card never gets it back: that
        would turn the card.
        """
        try:
            active = self.ipc.data('-j', 'activewindow').get('address')
            if active == focus or active not in ours: return True
            windows, current = self.ipc.windows(), self.ipc.data('-j', 'activeworkspace')['id']
            if focus in ours or focus not in windows or windows[focus]['workspace']['id'] != current: return False
            return self.give_back(focus)
        except (SetupError, OSError, subprocess.TimeoutExpired, KeyError, TypeError, AttributeError):
            return False

    @contextmanager
    def locked(self, lock_ms, cancelled):
        """The menus' request lock, waited for lock_ms at most. A menu waiting for an answer keeps its turn."""
        request = Request(Path(self.env['XDG_RUNTIME_DIR']), self.env['HYPRLAND_INSTANCE_SIGNATURE'])
        try:
            with request.exclusive(lock_ms / 1000, cancelled):
                yield
        except Busy as error:
            raise Unfinished('busy') from error
        except Cancelled as error:
            raise Unfinished('cancelled') from error

    def cards(self):
        try:
            return self.store.read()
        except (SetupError, OSError) as error:
            raise Unfinished('store_unreadable') from error

    def names(self):
        """Every name the store keeps, in either map, whatever the view: the limit of 100 counts them all."""
        try:
            cards, one_face = self.store.read_both()
        except (SetupError, OSError) as error:
            raise Unfinished('store_unreadable') from error
        return cards.keys() | one_face.keys()

    def write(self, name, stored, recipe):
        """Replaces the definition that was read as stored, or removes it with None."""
        try:
            self.store.change({name: stored}, {name: recipe})
        except (SetupError, ValueError, OSError) as error:
            # The store says why only in words; reading it again gives the caller a code.
            try:
                current = self.store.read()
                cards, one_face = self.store.read_both()
            except (SetupError, OSError):
                raise Unfinished('store_unreadable') from error
            if current.get(name) != stored: raise Unfinished('conflict') from error
            names = cards.keys() | one_face.keys()
            if recipe is not None and name not in names and len(names) >= 100: raise Unfinished('limit') from error
            raise Unfinished('store_unreadable') from error

    @staticmethod
    def slot(app, **details):
        # An app of a definition as a caller sees it: never its title.
        return {'class': app['class'], 'initial_class': app['initial_class'], 'label': app['label'],
                'launcher': 'desktop_id' in app, **details}

    @staticmethod
    def places(recipe):
        """The slot numbers of each face, counted front face first."""
        places, offset = [], 0
        for face in recipe['faces']:
            places.append(list(range(offset, offset + len(face['apps']))))
            offset += len(face['apps'])
        return places

    def slots(self, recipe, chosen, missing):
        """Each slot of the definition: the window in it, or why there is none."""
        return [[self.slot(recipe['faces'][side]['apps'][j], address=chosen[i],
                           **({'missing': missing[i]} if i in missing else {})) for j, i in enumerate(indexes)]
                for side, indexes in enumerate(self.places(recipe))]

    @staticmethod
    def launches(apps, launchers, processes, chosen):
        """The apps this request started, so that the caller knows their windows when they come late."""
        return [{'class': apps[i]['class'], 'initial_class': apps[i]['initial_class'], 'wm_class': launchers[i].wm_class,
                 'desktop_id': launchers[i].id, 'address': chosen[i]} for i in sorted(processes)]

    def capabilities(self):
        try:
            state = self.ipc.status()
        except CoreUnavailable:
            state = {}  # No core loaded is an answer too: no cards. Not reaching Hyprland is not.
        state = state if isinstance(state, dict) else {}
        panes = state.get('container_max_panes')
        return {'result': 'capabilities', 'actions': ['capabilities', 'list', 'delete', 'open', 'save', 'put'],
                'core': state.get('native_cards') is True and state.get('card_ungroup') is True,
                'max_panes': panes if type(panes) is int else 0,
                # The most faces a card may have, a cover included: 2 on cores that do not say.
                'max_faces': max_faces(state),
                # Definitions of one face: the one_face view, open with cover or tiles, needs_cover,
                # saving a card of one face of its own, and put. A cover needs a core that restores under one.
                'one_face': state.get('restore_cover') is True,
                # open marks the card for the program named in owner, which the panel shows.
                'card_owner': state.get('card_owner') is True,
                # open accepts stage_token (and reveal without a cover) to assemble staged apps atomically.
                'stage': state.get('stage') is True,
                # open accepts stage_token together with cover to pull staged apps directly under the cover.
                'stage_cover': state.get('stage_cover') is True}

    def listing(self, name=None):
        cards = self.cards()
        if name is not None: cards = {name: cards[name]} if name in cards else {}
        return {'result': 'list', 'cards': {name: {
            'token': self.token(recipe), 'active': recipe['active'], 'floating': bool(recipe.get('floating')),
            'faces': [[self.slot(app) for app in face['apps']] for face in recipe['faces']]}
            for name, recipe in cards.items()}}

    def delete(self, name, token, lock_ms=5000, cancelled=None):
        with self.locked(lock_ms, cancelled):
            stored = self.cards().get(name)
            if stored is None: return {'result': 'absent'}
            if self.token(stored) != token: raise Unfinished('conflict')
            self.write(name, stored, None)
        return {'result': 'deleted'}

    @staticmethod
    def move_command(address, workspace):
        if not re.fullmatch(r'0x[0-9a-fA-F]{1,16}', address) or type(workspace) is not int or not 0 < workspace < 2**31:
            raise SetupError('The card action is unavailable.')
        return f'dispatch hl.dsp.window.move({{window="address:{address}",workspace="{workspace}",follow=false}})'

    def roll_back(self, moved, workspace, tiled):
        """Sends moved apps back where they came from and floats again those tiled for the card.

        Returns None when every app is back, otherwise the addresses of those
        that are still out of place.
        """
        failed = False
        for undo, arguments in ((self.restore_imports, (moved, workspace)), (self.restore_floats, (tiled,))):
            try:
                undo(*arguments)
            except (SetupError, OSError, subprocess.TimeoutExpired):
                failed = True
        if not failed: return None
        try:
            windows = self.ipc.windows()
        except (SetupError, OSError, subprocess.TimeoutExpired):
            return list(dict.fromkeys(w['address'] for w in moved + tiled))
        stranded = []
        for original in moved + tiled:
            now = windows.get(original['address'])
            if not now or any(now.get(k) != original.get(k) for k in ('pid', 'class')): continue  # Closed meanwhile.
            if (original in moved and now['workspace']['id'] == workspace or
                    original in tiled and not now.get('floating')) and original['address'] not in stranded:
                stranded.append(original['address'])
        # A step that failed after its app was back strands nothing.
        return stranded or None

    def open(self, request, cancelled):
        """Builds a definition's card from the windows the caller binds and the apps it may launch.

        With cover, the card is built under that window, which stays where it is and is never bound, moved or
        counted as an app open elsewhere; the definition may then have one face. With tiles, the windows are
        bound and the missing apps launched, but nothing moves and no card is made: the caller arranges them.
        """
        lock_ms, workspace = request.get('lock_ms', 5000), request['workspace']
        bind, owned = request.get('bind', []), set(request.get('owned', []))
        cover, tiles = request.get('cover'), request.get('tiles') is True
        stage_token, reveal = request.get('stage_token'), request.get('reveal') is True
        if cover is not None and (tiles or cover in bind or reveal): raise Unfinished('invalid_request')
        if stage_token is not None and (tiles or not isinstance(stage_token, str)
                                        or not re.fullmatch(r'[A-Za-z0-9_-]{1,64}', stage_token)):
            raise Unfinished('invalid_request')
        if reveal and tiles: raise Unfinished('invalid_request')
        # The mark is no part of the card: a core without owners opens it unmarked, and the reply says so.
        owner = request.get('owner')
        apps, chosen, missing, launchers, processes = [], [], {}, {}, {}
        try:
            with self.locked(lock_ms, cancelled):
                # 1. Checks, before anything changes.
                start = self.ipc.data('-j', 'activeworkspace')['id']
                focus = request.get('focus') or self.ipc.data('-j', 'activewindow').get('address')
                state = self.ipc.status()
                if not (state.get('native_cards') and state.get('card_ungroup')): raise Unfinished('unavailable')
                if cover is not None and state.get('restore_cover') is not True: raise Unfinished('unavailable')
                layouts = {w['id']: w['tiledLayout'] for w in self.ipc.data('-j', 'workspaces') if 'id' in w}
                if layouts.get(workspace) != 'dwindle' or not card_layout_available(state, 'dwindle'):
                    raise Unfinished('unsupported_workspace')
                windows = self.ipc.windows()
                if any(w.get('fullscreen') and w['workspace']['id'] == workspace for w in windows.values()):
                    raise Unfinished('fullscreen')
                # The cover: on the workspace, in no card, pair or group, and not fullscreen.
                covering = deepcopy(windows.get(cover)) if cover is not None else None
                if cover is not None:
                    if covering is None or covering['workspace']['id'] != workspace: raise Unfinished('changed')
                    if cover in self.held(state) or covering.get('grouped'): raise Unfinished('in_card', [app_name(covering)])
                    if covering.get('fullscreen'): raise Unfinished('fullscreen')
                name, stored, token = request.get('name'), None, None
                if name is not None:
                    stored = self.cards().get(name)
                    if stored is None: raise Unfinished('not_found')
                    token = self.token(stored)
                # A workspace the definition names is ignored: the card opens on the requested one.
                recipe = RecipeStore.untitled(request['recipe'] if name is None else stored)
                # A cover takes a face of the card's.
                if len(recipe['faces']) + (cover is not None) > max_faces(state): raise Unfinished('too_many_faces')
                if len(recipe['faces']) == 1 and cover is None and not tiles: raise Unfinished('needs_cover')
                places = self.places(recipe)
                apps = [app for face in recipe['faces'] for app in face['apps']]
                chosen = [None] * len(apps)
                # 2. Each bound window takes the first open slot of its app, front face first,
                # unless that leaves a face with no app (3). No other window is ever taken.
                members = {a for card in state.get('containers', []) for face in card['faces'] for a in face}
                members.update(a for pair in state.get('pairs', []) for a in (pair['front'], pair['back']))
                available, unused = self.bindable(windows, state), []
                for address in bind:
                    window = windows.get(address)
                    if address in members or window and window.get('grouped'):
                        raise Unfinished('in_card', [app_name(window)] if window else [])
                    if window and window.get('fullscreen'): raise Unfinished('fullscreen')
                    if address not in available: raise Unfinished('changed')
                    index = next((i for i, app in enumerate(apps) if not chosen[i] and self.same_app(app, window)), None)
                    if index is None: unused.append(address)
                    else: chosen[index] = address
                selected = {a: deepcopy(windows[a]) for a in chosen if a}
                # 3. Every other slot is launched, or says why it is not.
                catalog, quick = None, None
                launcher_catalog = {}
                def unfilled(index):
                    nonlocal catalog, quick
                    app = apps[index]
                    if {app['class'], app['initial_class']} & owned: missing[index] = 'owned'
                    elif any(self.same_app(app, w) for a, w in windows.items() if a not in bind and a != cover):
                        missing[index] = 'open_elsewhere'
                    elif not request.get('launch', True): missing[index] = 'not_launched'
                    else:
                        entry, source = None, None
                        if catalog is None and DesktopApps.valid_id(app.get('desktop_id')):
                            if quick is None:
                                wanted = {a['desktop_id'] for a in apps if DesktopApps.valid_id(a.get('desktop_id'))}
                                quick = DesktopApps(self.env, only=wanted)
                            entry = quick.apps.get(app['desktop_id'])
                            source = quick
                        if entry is None:
                            if catalog is None:
                                catalog = DesktopApps(self.env)
                            entry = catalog.infer(app, by_label=False)
                            source = catalog
                        if entry:
                            launchers[index] = entry
                            launcher_catalog[index] = source
                        else:
                            missing[index] = 'no_launcher'
                for index in range(len(apps)):
                    if not chosen[index]: unfilled(index)
                # A face left with no app takes a bound window of one of its apps from a face that keeps
                # another app. A definition can name an app twice, on two faces, while one window of it
                # is bound: front face first, that window would leave the other face empty.
                while empty := next((face for face in places if all(i in missing for i in face)), None):
                    spare = next(((i, j) for i in empty for j, address in enumerate(chosen)
                                  if address and self.same_app(apps[i], windows[address])
                                  and any(k != j and k not in missing for k in next(f for f in places if j in f))), None)
                    if spare is None: break
                    i, j = spare
                    chosen[i], chosen[j] = chosen[j], None
                    del missing[i]
                    unfilled(j)
                # Nothing starts for a card that cannot be made.
                if empty := next((face for face in places if all(i in missing for i in face)), None):
                    raise Unfinished('incomplete', [apps[i]['label'] for i in empty], slots=self.slots(recipe, chosen, missing))
                baseline = set(windows)
            # A request cancelled while it was checked starts nothing.
            if cancelled(): raise Unfinished('cancelled')
            for index, entry in launchers.items():
                try:
                    processes[index] = launcher_catalog[index].launch(entry)
                except (SetupError, OSError):
                    missing[index] = 'launch_failed'

            # 4. Each launched app's window, waited for without the lock. Only a
            # signal ends the wait early; the user moving around does not. A blank
            # title is no proof that a window is a slot's own.
            pending = {i: launchers[i] for i in processes}
            probes = [dict(app, title=None) for app in apps]
            keys = set().union(*({apps[i]['class'], apps[i]['initial_class'], e.wm_class, e.id[:-8]}
                                 for i, e in pending.items())) - {''}
            returned, deadline = set(), time.monotonic() + request.get('timeout_ms', 20000) / 1000
            with hyprland_events(self.env) if pending else nullcontext() as wait_event:
                while pending:
                    if cancelled(): raise Unfinished('cancelled')
                    # The windows first, then the keyboard: a window that took the
                    # keyboard as it mapped still has it when its slot is filled. One
                    # that maps between the two replies waits for the next poll.
                    windows, state = self.ipc.windows(), self.ipc.status()
                    active = self.ipc.data('-j', 'activewindow').get('address')
                    current = self.ipc.data('-j', 'activeworkspace')['id']
                    for index in self.identify_launched(probes, pending, processes, chosen, self.bindable(windows, state), baseline):
                        missing[index] = 'launch_failed'
                        del pending[index]
                    for index in [i for i in pending if chosen[i]]:
                        selected[chosen[index]] = deepcopy(windows[chosen[index]])
                        del pending[index]
                    # The keyboard comes back from this request's own apps, once from each
                    # window, while the user stays where the request started and focus is there.
                    newcomer = windows.get(active, {})
                    ours = active in {chosen[i] for i in processes} or {newcomer.get('class'), newcomer.get('initialClass')} & keys
                    if (active and ours and active != focus and active not in returned and current == start
                            and focus in windows and windows[focus]['workspace']['id'] == current):
                        returned.add(active)
                        self.give_back(focus)
                    if not pending: break
                    if time.monotonic() >= deadline:
                        missing.update((index, 'timeout') for index in pending)
                        break
                    if wait_event is not None:
                        wait_event(.05)
                    else:
                        time.sleep(.05)

            # 5. Missing slots drop out. The rest share their face's room, and its
            # focus goes to the nearest slot left.
            arrangement = {'faces': [], 'active': recipe['active']}
            for face, indexes in zip(recipe['faces'], places):
                present = [j for j, i in enumerate(indexes) if chosen[i]]
                if not present:
                    raise Unfinished('incomplete', [apps[i]['label'] for i in indexes], slots=self.slots(recipe, chosen, missing))
                share = sum(face['ratios'][j] for j in present)
                nearest = min(present, key=lambda j: (abs(j - face['focus']), j))
                arrangement['faces'].append({'windows': [chosen[indexes[j]] for j in present], 'axis': face['axis'],
                                             'ratios': [face['ratios'][j] / share for j in present],
                                             'focus': present.index(nearest), 'name': face.get('name', '')})
            ours = {a for face in arrangement['faces'] for a in face['windows']}

            # 6. The commit, under the lock again. A signal stops it until the batch goes out.
            if cancelled(): raise Unfinished('cancelled')
            card, focus_returned = None, None
            with self.locked(lock_ms, cancelled):
                if cancelled(): raise Unfinished('cancelled')
                if name is not None and ((now := self.cards().get(name)) is None or self.token(now) != token):
                    raise Unfinished('conflict')
                windows, state = self.ipc.windows(), self.ipc.status()
                available = self.bindable(windows, state)
                changed = [app_name(w) for a, w in selected.items() if a not in available or
                           any(windows[a].get(k) != w.get(k) for k in ('pid', 'class', 'workspace', 'floating'))]
                if cover is not None:
                    # The cover is still the window that was checked, where it was, and in no card.
                    now = windows.get(cover)
                    if (now is None or any(now.get(k) != covering.get(k) for k in ('pid', 'class', 'workspace')) or
                            cover in self.held(state) or now.get('grouped') or now.get('fullscreen')):
                        changed.append(app_name(covering))
                if changed: raise Unfinished('changed', changed)
                if not tiles:
                    # A covered card is tiled, in the cover's tile, whatever the definition says.
                    floating = bool(recipe.get('floating')) and cover is None
                    box = ([*windows[cover]['at'], *windows[cover]['size']] if cover is not None else
                           self.box(arrangement, floating, workspace, windows))
                    use_stage_cover = cover is not None and stage_token is not None and state.get('stage_cover') is True
                    use_stage_beside = cover is None and state.get('stage') is True and (stage_token is not None or reveal)
                    use_atomic = use_stage_cover or use_stage_beside
                    stage_workspaces = (set(state['stage_workspaces'])
                                        if isinstance(state.get('stage_workspaces'), list) else None)
                    def is_staged(win):
                        if stage_token is None or win['workspace'].get('id', 0) > 0 or not win['workspace'].get('name', '').startswith('special:'):
                            return False
                        if stage_workspaces is not None:
                            return win['workspace'].get('name') in stage_workspaces
                        return True
                    # Recorded before the batch, so that apps can go back even when its reply is lost.
                    moved = [selected[a] for face in arrangement['faces'] for a in face['windows']
                             if selected[a]['workspace']['id'] != workspace and not (
                                 use_atomic and (selected[a]['workspace'].get('id', 0) > 0 or is_staged(selected[a])))]
                    commands = [self.move_command(w['address'], workspace) for w in moved]
                    marked = owner if state.get('card_owner') is True else None
                    commands.append('hyprflip ' + self.restore_line(
                        arrangement, box, floating, cover=cover, owner=marked,
                        on_workspace=workspace if use_stage_beside else None,
                        reveal=reveal if use_stage_beside else False,
                        stage_token=stage_token if use_atomic else None))
                    to_tile = {a: w for a, w in selected.items() if not (use_atomic and is_staged(w))}
                    tiled = []
                    with self.reserve(selected, state, workspace):
                        try:
                            self.tile_selected(to_tile, tiled)
                            if cancelled(): raise Unfinished('cancelled')
                        except (Unfinished, SetupError, OSError, subprocess.TimeoutExpired):
                            # Nothing moved yet; the apps tiled for the card float again.
                            if (stranded := self.roll_back([], workspace, tiled)) is not None:
                                raise Unfinished('rollback_failed', stranded=stranded)
                            raise
                        # From here on a signal waits for the result: the batch may have moved apps.
                        try:
                            replies = self.ipc.batch(commands)
                        except (SetupError, OSError, subprocess.TimeoutExpired):
                            replies = None
                        # 7. Status tells what happened, whatever the replies said. Status leaves a cover
                        # out of the card's faces.
                        card = next((c for c in self.ipc.status().get('containers', [])
                                     if {a for face in c['faces'] for a in face} == ours), None)
                        if card is None:
                            stranded = self.roll_back(moved, workspace, tiled)
                            self.keep_keyboard(focus, ours)
                            if stranded is not None: raise Unfinished('rollback_failed', stranded=stranded)
                            if replies is None: raise Unfinished('hyprland')
                            busy = len(replies) == len(commands) and replies[-1].startswith('error: Finish the active')
                            raise Unfinished('busy' if busy else 'refused')
                    # 8. If the new card took the keyboard, it goes back. That never undoes the card, nor
                    # turns it from its cover.
                    focus_returned = self.keep_keyboard(focus, ours | ({cover} if cover is not None else set()))
                # 9. The launchers that brought an app are kept with the definition, in the map it came from.
                remembered, opened = {}, {i: launchers[i] for i in processes if chosen[i]}
                if name is not None and opened:
                    update = RecipeStore.untitled(self.remember_opened(recipe, opened, chosen, selected))
                    remembered['remembered'] = True
                    if update != recipe:
                        try:
                            self.write(name, stored, update)
                            recipe, token = update, self.token(update)
                        except Unfinished:
                            remembered['remembered'] = False
        except Unfinished as stop:
            stop.details.setdefault('launched', self.launches(apps, launchers, processes, chosen))
            raise
        except (SetupError, OSError, subprocess.TimeoutExpired) as error:
            # A Hyprland that answers without a core is no failure to reach it.
            code = 'unavailable' if isinstance(error, CoreUnavailable) else 'hyprland'
            raise Unfinished(code, launched=self.launches(apps, launchers, processes, chosen)) from error
        if tiles:
            # Bound and launched, where they are: the caller arranges them.
            return {'result': 'tiles', 'token': token, 'slots': self.slots(recipe, chosen, missing),
                    'launched': self.launches(apps, launchers, processes, chosen), 'unused': unused, **remembered}
        place = card.get('workspace') or {}
        return {'result': 'opened', 'card': card['id'], 'token': token, 'owner': card.get('owner'),
                'workspace': {'id': place.get('id', workspace), 'name': place.get('name', str(workspace)),
                              'special': bool(place.get('special'))},
                'slots': self.slots(recipe, chosen, missing), 'launched': self.launches(apps, launchers, processes, chosen),
                'unused': unused, 'focus_returned': focus_returned, **remembered}

    def merge(self, recipe, card, reference, keep, limit):
        """Puts the closed apps the caller keeps back at their places in the reference, in place.

        Returns each slot's live window, None for a kept app, and the kept apps
        left out for want of room.
        """
        def identity(apps): return [(app['class'], app['initial_class']) for app in apps]
        addresses, dropped = [], []
        for side, face in enumerate(recipe['faces']):
            members, kept = card['faces'][side], sorted(k['index'] for k in keep if k['face'] == side)
            if not kept:
                addresses.append(list(members))
                continue
            old = reference['faces'][side]
            if (identity(face['apps']) == identity(a for j, a in enumerate(old['apps']) if j not in kept)
                    and all(abs(ratio - 1 / len(members)) < .001 for ratio in face['ratios'])):
                # Only the kept apps closed, and hyprflip shared their room out
                # evenly: the face stays as it was defined.
                recipe['faces'][side] = deepcopy(old)
                others = iter(members)
                addresses.append([None if j in kept else next(others) for j in range(len(old['apps']))])
                continue
            # Otherwise each kept app goes back at its place, while there is room.
            room = max(0, limit - len(members))
            dropped += [{'face': side, 'index': j} for j in kept[room:]]
            order = list(range(len(members)))
            for j in kept[:room]: order.insert(min(j, len(order)), ('kept', j))
            ratios = self.blend(order, dict(enumerate(face['ratios'])), {('kept', j): old['ratios'][j] for j in kept[:room]},
                                floor=.1)
            recipe['faces'][side] = {'apps': [face['apps'][k] if type(k) is int else deepcopy(old['apps'][k[1]]) for k in order],
                                     'axis': old['axis'] if len(members) == 1 else face['axis'],
                                     'ratios': ratios, 'focus': order.index(face['focus']),
                                     **({'name': face['name']} if face.get('name') else {})}
            addresses.append([members[k] if type(k) is int else None for k in order])
        # A face the card no longer has keeps none of its apps.
        dropped += sorted(({'face': k['face'], 'index': k['index']} for k in keep if k['face'] >= len(recipe['faces'])),
                          key=lambda k: (k['face'], k['index']))
        return addresses, dropped

    def save(self, request, cancelled):
        """Saves a live card's definition by the card's id, wherever it is. The card itself is never touched."""
        name, owned = request['name'], set(request.get('owned', []))
        with self.locked(request.get('lock_ms', 5000), cancelled):
            # 1. The card, exactly as the caller knows it: native and not fullscreen, parked or not.
            windows, state = self.ipc.windows(), self.ipc.status()
            card = next((c for c in state.get('containers', []) if c['id'] == request['card']), None)
            if card is None and any(pair.get('id') == request['card'] for pair in state.get('pairs', [])):
                raise Unfinished('not_native')
            if card is None: raise Unfinished('no_card')
            if not card.get('native_group'): raise Unfinished('not_native')
            live = [a for face in card['faces'] for a in face]
            if set(live) != set(request['members']) or any(a not in windows for a in live): raise Unfinished('changed')
            if card.get('fullscreen') or any(windows[a].get('fullscreen') for a in live): raise Unfinished('fullscreen')
            # 2. Its shape now, without titles. The caller may know better whether it floats. A covered card
            # with one face of its own captures as one face (status leaves the cover out), which only the
            # one_face view keeps.
            recipe = self.capture(card, windows)
            if len(recipe['faces']) < 2 and not self.one_face: raise Unfinished('one_face_store')
            if request.get('floating') is not None:
                recipe.pop('floating', None)
                if request['floating']: recipe['floating'] = True
            # 3. The definition it replaces, and the closed apps the caller keeps from it.
            cards = self.cards()
            stored = cards.get(name)
            if request['previous'] is None:
                if stored is not None: raise Unfinished('conflict')
                reference = request.get('base')
            elif stored is None or self.token(stored) != request['previous']:
                raise Unfinished('conflict')
            else:
                reference = RecipeStore.untitled(stored)
            keep = request.get('keep', [])
            if any(k['face'] >= len(reference['faces']) or k['index'] >= len(reference['faces'][k['face']]['apps'])
                   for k in keep): raise Unfinished('invalid_request')
            if reference and 'workspace' in reference: recipe['workspace'] = reference['workspace']
            addresses, dropped = self.merge(recipe, card, reference, keep, state.get('container_max_panes', 5))
            # 4. Launchers come from the definition or the app's class, never its
            # label, and an app the caller opens itself never gets one.
            self.remember_launchers(recipe, reference, DesktopApps(self.env), by_label=False, owned=owned)
            # 5. Written only when something changed. A new name always is.
            if stored is not None and recipe == reference:
                result, token = 'unchanged', request['previous']
            else:
                if stored is None and name not in (names := self.names()) and len(names) >= 100: raise Unfinished('limit')
                self.write(name, stored, recipe)
                result, token = 'saved', self.token(recipe)
        return {'result': result, 'name': name, 'token': token, 'dropped': dropped,
                'slots': [[self.slot(app, address=address) for app, address in zip(face['apps'], faces)]
                          for face, faces in zip(recipe['faces'], addresses)]}

    def put(self, request, cancelled):
        """Writes a definition the caller gives, with no card behind it: the apps a caller keeps as tiles beside its
        own window, say. previous is the token of the definition it replaces, or None for a new name."""
        name, previous = request['name'], request['previous']
        with self.locked(request.get('lock_ms', 5000), cancelled):
            stored = self.cards().get(name)
            if previous is None:
                if stored is not None: raise Unfinished('conflict')
            elif stored is None or self.token(stored) != previous:
                raise Unfinished('conflict')
            recipe = RecipeStore.untitled(request['recipe'])
            if len(recipe['faces']) < 2 and not self.one_face: raise Unfinished('one_face_store')
            if stored is not None and recipe == RecipeStore.untitled(stored):
                result, token = 'unchanged', previous
            else:
                if stored is None and name not in (names := self.names()) and len(names) >= 100: raise Unfinished('limit')
                self.write(name, stored, recipe)
                result, token = 'saved', self.token(recipe)
        return {'result': result, 'name': name, 'token': token, 'dropped': [],
                'slots': [[self.slot(app, address=None) for app in face['apps']] for face in recipe['faces']]}


def notify(message):
    """Feedback must not turn a completed card action into a failed operation."""
    try:
        result = subprocess.run(['notify-send', '--app-name=Hyprflip', '--', 'Hyprflip', html.escape(str(message))],
                                capture_output=True, timeout=3, check=False)
        if result.returncode == 0:
            return
    except (OSError, subprocess.TimeoutExpired):
        pass
    try:
        subprocess.run(['hyprctl', 'notify', '-1', '6000', 'rgb(dddddd)', 'Hyprflip: ' + clean(message, 512)],
                       capture_output=True, timeout=3, check=False)
    except (OSError, subprocess.TimeoutExpired):
        pass


def main(omarchy_available=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--front', help='Create a card from this window address')
    mode.add_argument('--edit', help='Edit the side containing this window address')
    mode.add_argument('--cards', action='store_true', help='Open the card menu, including saved cards on an empty workspace')
    mode.add_argument('--launch', action='store_true', help='Search saved cards and open or switch to one directly')
    mode.add_argument('--find', action='store_true', help='Find an open app on either face of any card')
    mode.add_argument('--check-menu', action='store_true', help='Print the detected menu backend without opening it')
    args = parser.parse_args()
    request = None
    try:
        if args.check_menu:
            print(select_menu_backend(omarchy_available=omarchy_available))
            return 0
        ipc = Hyprctl()
        front = args.front or args.edit or ipc.data('-j', 'activewindow').get('address')
        runtime = Path(os.environ['XDG_RUNTIME_DIR'])
        request = Request(runtime, os.environ['HYPRLAND_INSTANCE_SIGNATURE'])
        request.start()
        if not args.find and not args.launch and not args.cards and not args.edit and front:
            windows = ipc.windows()
            source = windows.get(front)
            if is_main_herdr_window(source):
                space_create = inapse_space_create_command()
                if space_create:
                    with request.exclusive():
                        request.check()
                        subprocess.Popen(space_create, stdin=subprocess.DEVNULL,
                                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    return 0
        with tempfile.TemporaryDirectory(prefix='hyprflip-setup-', dir=runtime) as directory:
            menu = AutoMenu(Path(directory), request, omarchy_available=omarchy_available)
            if args.find:
                flow = Find(ipc, menu)
                selected = flow.prepare()
            elif args.launch:
                flow = Saved(ipc, menu)
                selected = flow.prepare_restore()
            elif args.cards:
                state = ipc.status()
                containers = state.get('containers', [])
                if any(front in f for c in containers for f in c['faces']):
                    flow = Edit(ipc, menu)
                    selected = flow.prepare(front)
                else:
                    source = ipc.windows().get(front) if front else None
                    cover_only = is_cover_only_window(source)
                    is_cover = bool(front and any(c.get('cover') == front for c in containers))
                    space_create = inapse_space_create_command() if is_main_herdr_window(source) else None
                    choices = [Choice('saved', 'Open saved card…', 'Reuse open apps · Launch missing apps')]
                    if front and not cover_only:
                        choices.insert(0, Choice('create', 'Create a card', 'Choose another app for the back'))
                    elif space_create:
                        choices.insert(0, Choice(
                            'space_card',
                            'Manage space card…' if is_cover else 'Create space card…',
                            'Open, recover or switch this space’s card' if is_cover else 'Choose a template or app for this space',
                        ))
                    action = menu.choose('Hyprflip cards', choices)
                    if action == 'space_card':
                        with request.exclusive():
                            request.check()
                            subprocess.Popen(space_create, stdin=subprocess.DEVNULL,
                                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                        return 0
                    flow = Saved(ipc, menu) if action == 'saved' else Setup(ipc, menu)
                    selected = flow.prepare_restore() if action == 'saved' else flow.prepare(front)
            else:
                flow = (Edit if args.edit else Setup)(ipc, menu)
                selected = flow.prepare(args.edit or front)
            # Launch waits must not hold the request lock: opening C again can
            # supersede them. apply_open locks only launch and commit sections.
            opening = isinstance(flow, Find) or isinstance(selected, SavedPlan) and selected.action in ('open', 'repair')
            with nullcontext() if opening else request.exclusive():
                request.check()
                message = flow.apply(selected)
                if message:
                    notify(message)
        return 0
    except Cancelled:
        return 0
    except (SetupError, OSError, KeyError, subprocess.TimeoutExpired) as error:
        message = str(error)
        if not args.check_menu:
            notify(message)
        print(message, file=sys.stderr)
        return 1
    finally:
        if request:
            request.finish()


if __name__ == '__main__':
    raise SystemExit(main())
