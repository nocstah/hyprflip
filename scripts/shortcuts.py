"""Hyprflip shortcut preferences. Values are data, never shell/Lua programs."""
import ctypes
import json
import os
from pathlib import Path
import re
import uuid

from workflow import SetupError

# Stable IDs are shared with examples/shortcuts.lua.
DEFINITIONS = (
    ('flip', 'Change face', 'Tab', 'change face'),
    ('create', 'Create, unfold or fold', 'O', 'unfold, fold or create a card'),
    ('edit', 'Edit card', 'C', 'edit card'),
    ('library', 'Open saved cards', 'L', 'open saved card'),
    ('find', 'Find an app in cards', 'K', 'find an app in cards'),
    ('peek', 'Hold to peek', 'space', 'hold to peek at the other side'),
    ('unpair', 'Ungroup card', 'U', 'separate windows'),
    ('mark', 'Mark first app', 'M', 'mark first side'),
    ('pair', 'Pair with marked app', 'P', 'attach second side'),
    ('attach_h', 'Add app beside', 'H', 'attach pane beside'),
    ('attach_v', 'Add app below', 'V', 'attach pane below'),
    ('release', 'Remove focused app', 'E', 'release focused pane'),
    ('attach_face', 'Add app as new face', 'N', 'attach app as a new face'),
    ('face_1', 'Go to face 1', '1', 'go to face 1'),
    ('face_2', 'Go to face 2', '2', 'go to face 2'),
    ('face_3', 'Go to face 3', '3', 'go to face 3'),
    ('face_4', 'Go to face 4', '4', 'go to face 4'),
    ('fullscreen', 'Fullscreen whole card', 'Return', 'fullscreen the whole card'),
    ('cancel', 'Cancel pairing', 'Escape', 'cancel pairing'),
)
BY_ID = {row[0]: row for row in DEFINITIONS}
DESCRIPTIONS = {'Hyprflip: ' + row[3]: row[0] for row in DEFINITIONS}
DESCRIPTIONS['Hyprflip: unfold or fold both faces'] = 'create'
# The face key's earlier name, in configs installed before it moved to Tab.
DESCRIPTIONS['Hyprflip: turn window over'] = 'flip'
MODS = ((64, 'Super'), (4, 'Ctrl'), (8, 'Alt'), (1, 'Shift'))
MOD_NAMES = {'SUPER': 64, 'WIN': 64, 'LOGO': 64, 'MOD4': 64, 'CTRL': 4, 'CONTROL': 4, 'ALT': 8, 'MOD1': 8, 'SHIFT': 1}
# A module that binds one of Hyprflip's keys itself claims it in the global table hyprflip_claimed_keys, chord to
# owner, so guided setup and the shortcut editor leave that key to it (docs/INSTALL.md, Leave a Hyprflip key to
# another module).
# Hyprland makes a new Lua state at each reload, so a claim lasts exactly as long as its module is loaded.
CLAIMS_QUERY = ('local c, out = rawget(_G, "hyprflip_claimed_keys"), {"claims"} '
                'if type(c) == "table" then for chord, owner in pairs(c) do '
                'if type(chord) == "string" and type(owner) == "string" then '
                'out[#out + 1] = (chord:gsub("%c", " ")) .. "\\t" .. (owner:gsub("%c", " ")) end end end '
                'return table.concat(out, "\\n")')


_XKB = None


def _xkb():
    global _XKB
    if _XKB is None:
        lib = ctypes.CDLL('libxkbcommon.so.0')
        lib.xkb_keysym_from_name.argtypes = [ctypes.c_char_p, ctypes.c_int]
        lib.xkb_keysym_from_name.restype = ctypes.c_uint32
        _XKB = lib
    return _XKB


def normalize(mask, key):
    if type(mask) is not int or mask & ~77 or not mask & 76:
        raise SetupError('Include Super, Ctrl or Alt in the shortcut.')
    if not isinstance(key, str) or not re.fullmatch(r'[A-Za-z0-9_]{1,40}', key):
        raise SetupError('Press a letter, number, function key or navigation key.')
    symbol = _xkb().xkb_keysym_from_name(key.encode(), 1)
    if not symbol or key.lower() in ('shift_l', 'shift_r', 'control_l', 'control_r',
                                    'alt_l', 'alt_r', 'super_l', 'super_r', 'meta_l', 'meta_r'):
        raise SetupError('Choose a key together with its modifiers.')
    return mask, key.upper() if len(key) == 1 else key


def label(mask, key):
    return '+'.join([name for bit, name in MODS if mask & bit] + [key.capitalize() if key.lower() == 'space' else key])


def parse_chord(text):
    """(mask, key) for a chord written as hl.bind takes it, such as "SUPER + CTRL + ALT + O", or None."""
    parts = [part.strip() for part in text.split('+')]
    if len(parts) < 2 or not all(parts): return None
    mask = 0
    for name in parts[:-1]:
        bit = MOD_NAMES.get(name.upper())
        if bit is None or mask & bit: return None
        mask |= bit
    key = parts[-1]
    if not re.fullmatch(r'[A-Za-z0-9_:]{1,40}', key): return None
    return mask, key.upper() if len(key) == 1 else key


def claims(call):
    """The keys other modules claim, {(mask, lowercase key): owner}. call(lua) evaluates Lua in the compositor and
    returns its reply. A reply without the header, from a compositor that cannot answer, means no claims."""
    try:
        reply = call(CLAIMS_QUERY)
    except Exception:
        return {}
    lines = (reply or '').splitlines()
    if not lines or lines[0].strip() != 'claims': return {}
    result = {}
    for line in lines[1:]:
        chord, _, owner = line.partition('\t')
        parsed, owner = parse_chord(chord), ' '.join(owner.split())[:40]
        if parsed and owner: result[(parsed[0], parsed[1].lower())] = owner
    return result


def path(ipc):
    env = ipc.env if ipc.env is not None else os.environ
    home = Path(env.get('HOME') or Path.home())
    return Path(env.get('XDG_STATE_HOME') or str(home / '.local/state')) / 'hyprflip/shortcuts'


def read(ipc):
    location = path(ipc)
    result = {}
    if not location.exists(): return result
    try:
        content = location.read_text()
    except UnicodeError as error:
        raise SetupError('The saved shortcuts file is invalid. Restore it from a backup.') from error
    for line in content.splitlines():
        fields = line.split('\t')
        if len(fields) != 3 or fields[0] not in BY_ID:
            raise SetupError('The saved shortcuts file is invalid. Restore it from a backup.')
        try: result[fields[0]] = normalize(int(fields[1]), fields[2])
        except (ValueError, SetupError) as error:
            raise SetupError('The saved shortcuts file is invalid. Restore it from a backup.') from error
    return result


def chords(bind):
    return int(bind.get('modmask', 0)), str(bind.get('key', '')).lower()


def snapshot(ipc):
    binds = ipc.data('-j', 'binds')
    # All binds are returned for local conflict checks; never expose command arguments.
    occupied = [{'mask': b.get('modmask', 0), 'key': b.get('key', ''), 'keycode': b.get('keycode', 0),
                 'submap': b.get('submap', ''), 'universal': b.get('submap_universal') in (True, 'true'),
                 'id': DESCRIPTIONS.get(b.get('description')), 'label': b.get('description') or 'Another desktop action'}
                for b in binds]
    available = ipc.call('repl', 'local m=package.loaded["hypr.hyprflip-shortcuts"]; return m and m.version == 1 or false') == 'true'
    claimed = claims(lambda source: ipc.call('repl', source))
    try: preferences = read(ipc)
    except SetupError: preferences = {}
    rows = []
    for ident, title, default, description in DEFINITIONS:
        matches = [b for b in binds if DESCRIPTIONS.get(b.get('description')) == ident and not b.get('submap')]
        current = matches[0] if len(matches) == 1 else None
        row = {'id': ident, 'label': title, 'mask': current['modmask'] if current else 76,
               'key': current['key'] if current else '', 'default_mask': 76, 'default_key': default,
               'shortcut': label(current['modmask'], current['key']) if current else 'Not assigned' if not matches else 'Multiple bindings',
               'editable': available and current is not None and bool(current.get('key')) and not current.get('keycode')}
        # A key another module claims: that module binds it, so it is shown with its owner and is not edited here.
        mask, key = preferences.get(ident, (76, default))
        owner = claimed.get((mask, key.lower()))
        if owner and not matches:
            row.update(mask=mask, key=key, shortcut=label(mask, key), owner=owner, editable=False)
        rows.append(row)
    return {'available': available, 'rows': rows, 'occupied': occupied}


def save(ipc, ident, mask, key):
    if ident not in BY_ID: raise SetupError('Choose a Hyprflip action.')
    mask, key = normalize(mask, key)
    state = snapshot(ipc)
    row = next(r for r in state['rows'] if r['id'] == ident)
    if row.get('owner'):
        raise SetupError(row['owner'] + ' sets this shortcut; change it there.')
    if not row['editable']:
        raise SetupError('Update the guided setup to enable shortcut editing.')
    # Refuse ambiguous source chords too: unbind must never remove somebody else's binding.
    old = (row['mask'], row['key'].lower())
    for bind in state['occupied']:
        chord = (bind['mask'], bind['key'].lower())
        if bind['id'] == ident and not bind['submap']: continue
        if chord == old or (chord == (mask, key.lower()) and (not bind['submap'] or bind['universal'])):
            raise SetupError(label(*chord) + ' is used by ' + bind['label'] + '. Choose another shortcut.')
        # Numeric physical bindings cannot reliably be compared with layout-dependent symbols.
        if bind['keycode'] and bind['mask'] == mask and (not bind['submap'] or bind['universal']):
            raise SetupError('A physical-key binding uses these modifiers. Choose different modifiers or edit that binding first.')
        # Some Hyprland builds omit both the symbol and code for configured
        # physical bindings. An empty key is unknown, not a free combination.
        if not bind['key'] and bind['mask'] == mask and (not bind['submap'] or bind['universal']):
            raise SetupError('Cannot check against “' + bind['label'] + '”: Hyprland did not report its key. Choose different modifiers.')
    preferences = read(ipc)
    location = path(ipc)
    previous = location.read_bytes() if location.exists() else None
    preferences[ident] = (mask, key)
    location.parent.mkdir(parents=True, exist_ok=True)
    def write_atomic(data):
        temporary = location.with_name('.shortcuts-' + uuid.uuid4().hex)
        try:
            descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(descriptor, 'wb') as handle:
                handle.write(data)
                handle.flush()
                os.fsync(handle.fileno())
            temporary.replace(location)
        finally:
            temporary.unlink(missing_ok=True)
    def apply(m, k):
        # ID, mask and keysym have a strict grammar, and JSON string escaping is valid here.
        reply = ipc.call('repl', 'return require("hypr.hyprflip-shortcuts").configure(' +
                         json.dumps(ident) + ',' + str(m) + ',' + json.dumps(k) + ')')
        if reply != 'true': raise SetupError('The shortcut could not be applied. Reopen Settings and try again.')
    try:
        write_atomic(''.join(f'{i}\t{m}\t{k}\n' for i, (m, k) in sorted(preferences.items())).encode('utf-8'))
        apply(mask, key)
        actual = next(r for r in snapshot(ipc)['rows'] if r['id'] == ident)
        if (actual['mask'], actual['key'].lower()) != (mask, key.lower()):
            raise SetupError('The shortcut did not register. Its previous setting was restored.')
    except Exception:
        if previous is None: location.unlink(missing_ok=True)
        else: write_atomic(previous)
        try:
            apply(row['mask'], row['key'])
        except Exception:
            pass
        raise
    return BY_ID[ident][1] + ': ' + label(mask, key)
