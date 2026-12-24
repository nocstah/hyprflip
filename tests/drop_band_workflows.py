#!/usr/bin/env python3
"""The drop band (dropzone set … screen): one wide target that stays put while a tiled window is dragged.

Runs in a disposable nested Hyprland session (tests/nested_session.py) with
--protocol (wlr-virtual-pointer-unstable-v1.xml). It uses the session's own output,
so it also runs where headless outputs do not (NVIDIA, see TESTING.md). That output
changes size when another nested session opens or closes beside it: start none meanwhile.
"""
import argparse
from pathlib import Path
import shlex
import shutil
import socket
import subprocess
import threading
import time

from control import environment, session_windows
from setup_test import setup

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('session', type=Path)
parser.add_argument('--protocol', type=Path, required=True)
args = parser.parse_args()

project = Path(__file__).resolve().parents[1]
root = args.session.parent
env = environment(args.session)
ipc = setup.Hyprctl(env)
config = root / 'hyprland.lua'
original = config.read_text()
processes, loaded, events = [], [], []
pointer = held = None
stopping = threading.Event()


def wait(fn, what='', timeout=7):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if value := fn():
            return value
        time.sleep(.025)
    raise AssertionError(f'Timed out: {what}; status={ipc.status()}')


def passed(name):
    print('PASS', name, flush=True)


def spawn(name):
    app = 'hyprflip-band-' + name
    processes.append(subprocess.Popen(
        ['foot', '--config', '/dev/null', '--app-id', app, '--title', name, 'sh', '-c', 'exec cat'],
        env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    return wait(lambda: next((a for a, w in ipc.windows().items() if w['class'] == app), None), name)


def send(command):
    pointer.stdin.write(command + '\n')
    pointer.stdin.flush()
    assert pointer.stdout.readline().strip() == 'ok'


def begin(app):
    """Super and the left button on the middle of the window, then a few steps: a real move."""
    global pointer, held
    ipc.focus(app)
    wait(lambda: ipc.data('-j', 'activewindow').get('address') == app, 'focus')
    w = ipc.windows()[app]
    ipc.call('dispatch', 'hl.dsp.cursor.move({x=%d,y=%d})' % tuple(w['at'][i] + w['size'][i] // 2 for i in (0, 1)))
    held = subprocess.Popen(['wtype', '-M', 'logo', '-s', '20000', '-m', 'logo'], env=env)
    wait(lambda: ipc.data('hf-motion-probe', 'input')['mods'] == 64, 'Super')
    pointer = subprocess.Popen([str(root / 'band-pointer'), '--stream'], env=env, stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, text=True)
    assert pointer.stdout.readline().strip() == 'ready'
    send('down 272')
    for _ in range(3):
        send('move 8 4')
        time.sleep(.02)
    assert ipc.data('hf-motion-probe', 'input')['drag'], 'The drag did not start'


def move_to(x, y):
    for _ in range(5):
        at = ipc.data('-j', 'cursorpos')
        if abs(x - at['x']) < 1 and abs(y - at['y']) < 1:
            return
        send(f'move {x - at["x"]} {y - at["y"]}')
        time.sleep(.03)


def end():
    global pointer, held
    if pointer:
        send('up 272')
        pointer.communicate('quit\n', timeout=3)
        pointer = None
    if held:
        held.terminate()
        held.wait(timeout=3)
        held = None
        subprocess.run(['wtype', '-m', 'logo'], env=env, check=False)
    time.sleep(.15)


def listen():
    path = Path(env['XDG_RUNTIME_DIR']) / 'hypr' / env['HYPRLAND_INSTANCE_SIGNATURE'] / '.socket2.sock'
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.connect(str(path))
        sock.settimeout(.2)
        text = ''
        while not stopping.is_set():
            try:
                text += sock.recv(4096).decode('latin1')
            except TimeoutError:
                continue
            *lines, text = text.split('\n')
            events.extend(line for line in lines if line.startswith('hyprflip>>dropzone,'))


def targets():
    return ipc.status()['drop_targets']


def target(name):
    return next((t for t in targets() if t.get('dropzone') == name), None)


def width(app):
    return ipc.windows()[app]['size'][0]


def drop_on_band(app, across=.5, down=.5):
    x, y, w, h = target('band')['zone']
    move_to(x + w * across, y + h * down)
    wait(lambda: target('band')['hovered'], 'hover')
    events.clear()
    end()
    wait(lambda: events, 'dropzone event')
    time.sleep(.1)
    assert events == [f'hyprflip>>dropzone,band,{app}'], events


try:
    session_windows(env)
    for kind, name in (('client-header', 'frame-pointer-protocol.h'), ('private-code', 'frame-pointer-protocol.c')):
        subprocess.run(['wayland-scanner', kind, str(args.protocol), str(root / name)], check=True)
    flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-client'], text=True))
    subprocess.run(['cc', '-o', str(root / 'band-pointer'), '-I' + str(root), str(project / 'tests/frame_pointer.c'),
                    str(root / 'frame-pointer-protocol.c'), *flags], check=True)
    for source, name in (('hyprflip.so', 'band-hyprflip.so'), ('motion_probe.so', 'band-probe.so')):
        shutil.copy2(project / 'build' / source, root / name)
        ipc.call('plugin', 'load', str(root / name))
        loaded.append(root / name)
    # Hyprland's animations stay on: the windows really travel while the band must not.
    config.write_text(original + '''
hl.device({name="wl_keyboard",enabled=false})
hl.bind("SUPER + mouse:272", hl.dsp.window.drag(), {mouse=true})
if hl.plugin.hyprflip then hl.config({plugin={hyprflip={duration_ms=0,notifications=false}}}) end
''')
    ipc.call('reload')
    assert not ipc.call('configerrors')
    threading.Thread(target=listen, daemon=True).start()

    ipc.call('dispatch', 'hl.dsp.focus({workspace=91})')
    monitor = next(m for m in ipc.data('-j', 'monitors') if m['focused'])
    mw, mh = monitor['width'] / monitor['scale'], monitor['height'] / monitor['scale']
    herdr, back = spawn('herdr'), spawn('back')
    made = ipc.action(f'restore quiet tiled 0 0 {monitor["x"] + 12} {monitor["y"] + 12} {round(mw) - 24} {round(mh) - 24} '
                      f'front horizontal {back} {back}:1 owner OmaRelay cover {herdr}')
    assert made == 'ok: ok', made
    card = ipc.status()['containers'][0]['id']
    browser = spawn('browser')
    wait(lambda: width(herdr) < mw * .6 and width(browser) < mw * .6, 'side by side')
    time.sleep(.6)

    assert ipc.status()['dropzone_screen'] is True
    assert ipc.action(f'dropzone set band {herdr} screen Drop to add to card behind Herdr') == 'ok: ok'
    # An old zone of the same window, near its right edge as the panel's card icon is.
    old_x = width(herdr) - 60
    assert ipc.action(f'dropzone set old {herdr} {old_x} 200 48 28 Card') == 'ok: ok'
    zones = {z['id']: z for z in ipc.status()['registered_dropzones']}
    assert zones['band'] == {'id': 'band', 'window': herdr, 'screen': True, 'label': 'Drop to add to card behind Herdr'}, zones
    assert zones['old']['box'] == [old_x, 200, 48, 28], zones
    for bad in (f'dropzone set band {herdr}', f'dropzone set band {herdr} screens 1 2 3', 'dropzone set band 0x1 screen'):
        try:
            ipc.action(bad)
        except Exception as error:  # the helper raises what the plugin refused
            assert 'dropzone' in str(error) or 'No window' in str(error), error
        else:
            raise AssertionError(f'Taken: {bad}')
    passed('a screen drop zone is registered beside one with a box, and bad ones are refused')

    # The reported case: a tiled browser beside Herdr is picked up, and Herdr takes the whole screen under the pointer.
    before = width(herdr)
    begin(browser)
    seen, widths, deadline = set(), set(), time.monotonic() + 1.2
    while time.monotonic() < deadline:
        if t := target('band'):
            seen.add(tuple(t['zone']))
        widths.add(width(herdr))
        time.sleep(.02)
    now = next(m for m in ipc.data('-j', 'monitors') if m['id'] == monitor['id'])
    assert (now['width'], now['height']) == (monitor['width'], monitor['height']), \
        'The output changed size: another nested session opened or closed. Run this suite again without one.'
    assert max(widths) > before * 1.7, f'Herdr did not widen: {before} -> {widths}'
    assert len(seen) == 1, f'The band moved: {seen}'
    x, y, w, h = seen.pop()
    assert abs(x + w / 2 - (monitor['x'] + mw / 2)) <= 1 and y == monitor['y'] + 10, (x, y, w, h)
    assert abs(w - max(480, mw * .4)) <= 1 and abs(h - min(120, mh / 6)) <= 1, (x, y, w, h)
    passed(f'the band stays put while Herdr widens from {before} to {max(widths)}')
    # Its far corner takes the drop too.
    drop_on_band(browser, .02, .95)
    assert ipc.action(f'card {card} attach {browser} face 1') == 'ok: ok'
    state = ipc.status()['containers'][0]
    assert state['covered'] and browser in state['faces'][0], state
    passed('a tiled window dropped on the edge of the band is reported once and joins behind the cover')

    # With the card's own side up the band is still the one target.
    assert ipc.action(f'card {card} show 1') == 'ok: ok'
    wait(lambda: not ipc.status()['containers'][0]['covered'], 'uncovered')
    assert ipc.action('dropzone clear old') == 'ok: ok'
    notes = spawn('notes')
    time.sleep(.6)
    begin(notes)
    wait(lambda: target('band'), 'band on the card side')
    assert len(targets()) == 1, targets()
    drop_on_band(notes)
    passed('with the card turned over, the band is the only target')

    # A window floating over the middle of the band does not hide it.
    assert ipc.action(f'card {card} show cover') == 'ok: ok'
    pet = spawn('pet')
    ipc.focus(pet)
    ipc.call('dispatch', 'hl.dsp.window.float({action="enable"})')
    ipc.call('dispatch', f'hl.dsp.window.resize({{x={round(w)},y={round(h)},exact=true}})')
    ipc.call('dispatch', f'hl.dsp.window.move({{x={round(x)},y={round(y)}}})')
    time.sleep(.6)
    begin(notes)
    wait(lambda: target('band'), 'band under a floating window')
    drop_on_band(notes)
    passed('a floating window over the band does not hide it')

    # Escape puts the band away for the rest of the drag.
    begin(notes)
    wait(lambda: target('band'), 'band')
    subprocess.run(['wtype', '-k', 'Escape'], env=env, check=True)
    wait(lambda: not targets(), 'Escape')
    x, y, w, h = map(round, (x, y, w, h))
    events.clear()
    move_to(x + w / 2, y + h / 2)
    end()
    time.sleep(.2)
    assert not events, events
    passed('Escape cancels the drop')
finally:
    stopping.set()
    end()
    for p in reversed(processes):
        p.terminate()
    config.write_text(original)
    for plugin in reversed(loaded):
        try:
            ipc.call('plugin', 'unload', str(plugin))
        except Exception:
            pass
