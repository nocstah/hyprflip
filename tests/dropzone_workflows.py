#!/usr/bin/env python3
"""Real external dropzone, non-left drag button (mouse:264), occlusion and cross-monitor card drops.

Runs in a disposable nested Hyprland session (tests/nested_session.py) with
--protocol (wlr-virtual-pointer-unstable-v1.xml).
"""
import argparse
import json
import os
from pathlib import Path
import shlex
import shutil
import socket
import subprocess
import threading
import time

from control import environment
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

processes, loaded, checks = [], [], []
pointer = held = None
outputs = []
s2_events = []
s2_lock = threading.Lock()
s2_stop = threading.Event()


def wait(fn, timeout=7):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if fn():
            return
        time.sleep(.025)
    raise AssertionError(f'Timed out; status={ipc.status()}')


def lua(value):
    return ipc.call('eval', value)


def passed(name):
    checks.append(name)
    print('PASS', name, flush=True)


def spawn(name):
    app = 'hyprflip-dz-' + name
    cmd = ['foot', '--config', '/dev/null', '--app-id', app, '--title', name,
           'sh', '-c', 'printf "\\n  %s\\n" "$1"; exec cat', 'fixture', name]
    proc = subprocess.Popen(cmd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    processes.append(proc)
    wait(lambda: any(w['class'] == app for w in ipc.windows().values()))
    return next(a for a, w in ipc.windows().items() if w['class'] == app)


def make_float(app, x, y, w=380, h=240):
    ipc.focus(app)
    ipc.call('dispatch', 'hl.dsp.window.float({action="enable"})')
    wait(lambda: ipc.windows()[app]['floating'])
    ipc.call('dispatch', f'hl.dsp.window.resize({{x={w},y={h},exact=true}})')
    ipc.call('dispatch', f'hl.dsp.window.move({{x={x},y={y}}})')
    wait(lambda: abs(ipc.windows()[app]['at'][0] - x) <= 4 and abs(ipc.windows()[app]['at'][1] - y) <= 4)
    ipc.focus(app)
    wait(lambda: ipc.data('-j', 'activewindow').get('address') == app)
    time.sleep(.1)


def send(command):
    pointer.stdin.write(command + '\n')
    pointer.stdin.flush()
    assert pointer.stdout.readline().strip() == 'ok'


def begin(app, button=272, super_key=True):
    global pointer, held
    ipc.focus(app)
    wait(lambda: ipc.data('-j', 'activewindow').get('address') == app)
    w = ipc.windows()[app]
    x, y = round(w['at'][0] + w['size'][0] / 2), round(w['at'][1] + w['size'][1] / 2)
    ipc.call('dispatch', f'hl.dsp.cursor.move({{x={x},y={y}}})')
    wait(lambda: abs(ipc.data('-j', 'cursorpos')['x'] - x) <= 2 and abs(ipc.data('-j', 'cursorpos')['y'] - y) <= 2)
    if super_key:
        held = subprocess.Popen(['wtype', '-M', 'logo', '-s', '20000', '-m', 'logo'], env=env)
        wait(lambda: ipc.data('hf-motion-probe', 'input')['mods'] == 64)
    pointer = subprocess.Popen([str(root / 'dz-pointer'), '--stream'], env=env,
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    assert pointer.stdout.readline().strip() == 'ready'
    send(f'down {button}')
    for _ in range(3):
        send('move 12 0')
        time.sleep(.025)
    assert ipc.data('hf-motion-probe', 'input')['drag'], f'Drag did not start for button {button}'


def move_to(x, y):
    for _ in range(4):
        pos = ipc.data('-j', 'cursorpos')
        dx, dy = x - pos['x'], y - pos['y']
        if abs(dx) < 1 and abs(dy) < 1:
            break
        send(f'move {dx} {dy}')
        time.sleep(.04)


def end(button=272):
    global pointer, held
    if pointer:
        send(f'up {button}')
        pointer.communicate('quit\n', timeout=3)
        pointer = None
    if held:
        held.terminate()
        held.wait(timeout=3)
        held = None
        subprocess.run(['wtype', '-m', 'logo'], env=env, check=False)
        wait(lambda: ipc.data('hf-motion-probe', 'input')['mods'] == 0)
    time.sleep(.18)


def listen_socket2():
    path = Path(env['XDG_RUNTIME_DIR']) / 'hypr' / env['HYPRLAND_INSTANCE_SIGNATURE'] / '.socket2.sock'
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(str(path))
    sock.settimeout(0.2)
    buf = ''
    try:
        while not s2_stop.is_set():
            try:
                chunk = sock.recv(4096)
                if not chunk:
                    break
                buf += chunk.decode('latin1')
                while '\n' in buf:
                    line, buf = buf.split('\n', 1)
                    if line.startswith('hyprflip>>dropzone,'):
                        with s2_lock:
                            s2_events.append(line)
            except TimeoutError:
                continue
    finally:
        sock.close()


def pop_drop_events():
    with s2_lock:
        out = list(s2_events)
        s2_events.clear()
        return out


def card_by_id(cid):
    return next(c for c in ipc.status()['containers'] if c['id'] == cid)


probe = None
s2_thread = None
try:
    assert not ipc.data('-j', 'plugin', 'list'), 'Use a fresh disposable session'
    for kind, filename in (('client-header', 'frame-pointer-protocol.h'), ('private-code', 'frame-pointer-protocol.c')):
        subprocess.run(['wayland-scanner', kind, str(args.protocol), str(root / filename)], check=True)
    flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-client'], text=True))
    subprocess.run(['cc', '-o', str(root / 'dz-pointer'), '-I' + str(root),
                    str(project / 'tests/frame_pointer.c'), str(root / 'frame-pointer-protocol.c'), *flags], check=True)

    core_so = root / 'dz-hyprflip.so'
    shutil.copy2(project / 'build/hyprflip.so', core_so)
    ipc.call('plugin', 'load', str(core_so))
    loaded.append(core_so)

    probe = root / 'dz-probe.so'
    shutil.copy2(project / 'build/motion_probe.so', probe)
    ipc.call('plugin', 'load', str(probe))

    extra = '''
hl.config({animations={enabled=false},general={gaps_in=8,gaps_out=16}})
hl.device({name="wl_keyboard",enabled=false})
hl.bind("SUPER + mouse:272", hl.dsp.window.drag(), {mouse=true})
hl.bind("mouse:264", hl.dsp.window.drag(), {mouse=true})
if hl.plugin.hyprflip then hl.config({plugin={hyprflip={duration_ms=0,notifications=false}}}) end
'''
    config.write_text(original + extra)
    ipc.call('reload')
    assert not ipc.call('configerrors')

    s2_thread = threading.Thread(target=listen_socket2, daemon=True)
    s2_thread.start()

    # Create two adjacent headless monitors so we can also test cross-monitor dragging.
    for pos in ('2000x0', '3920x0'):
        before_names = {m['name'] for m in ipc.data('-j', 'monitors')}
        ipc.call('output', 'create', 'headless')
        out = next(m['name'] for m in ipc.data('-j', 'monitors') if m['name'] not in before_names)
        outputs.append(out)
        lua(f'hl.monitor({{output="{out}",mode="1920x1080@60",position="{pos}",scale=1}})')

    ipc.call('dispatch', f'hl.dsp.focus({{monitor="{outputs[0]}"}})')
    ipc.call('dispatch', 'hl.dsp.focus({workspace=91})')

    herdr = spawn('herdr')
    back = spawn('back')
    # Build a 1-face card behind Herdr.
    r = ipc.action(f'restore quiet tiled 0 0 2016 16 1888 1048 front horizontal {back} {back}:1 owner OmaRelay cover {herdr}')
    assert r == 'ok: ok', r
    cid = ipc.status()['containers'][0]['id']
    assert card_by_id(cid)['covered'] is True and card_by_id(cid)['cover'] == herdr

    # 1. Register dropzone and verify registered_dropzones status exposure.
    r = ipc.action(f'dropzone set inapse-card {herdr} 1520 320 320 52 Drop window to add to card')
    assert r == 'ok: ok', r
    reg = ipc.status()['registered_dropzones']
    assert len(reg) == 1 and reg[0]['id'] == 'inapse-card' and reg[0]['window'] == herdr and reg[0]['box'] == [1520, 320, 320, 52], reg
    passed('dropzone set registers target and exposes it in registered_dropzones status')

    # 2. MX thumb button (mouse:264, no Super) drag onto external dropzone on front space -> socket2 event + attach behind cover!
    pop_drop_events()
    app1 = spawn('thumb-drop')
    make_float(app1, 2200, 300)
    begin(app1, button=264, super_key=False)
    wait(lambda: any(t.get('dropzone') == 'inapse-card' for t in ipc.status()['drop_targets']))
    dz = next(t for t in ipc.status()['drop_targets'] if t.get('dropzone') == 'inapse-card')
    x, y, w, h = dz['zone']
    move_to(x + w / 2, y + h / 2)
    wait(lambda: any(t.get('dropzone') == 'inapse-card' and t['hovered'] for t in ipc.status()['drop_targets']))
    end(button=264)
    wait(lambda: len(s2_events) > 0)
    events = pop_drop_events()
    assert events == [f'hyprflip>>dropzone,inapse-card,{app1}'], events
    r = ipc.action(f'card {cid} attach {app1} face 1')
    assert r == 'ok: ok', r
    c = card_by_id(cid)
    assert c['covered'] is True and app1 in c['faces'][0] and not ipc.windows()[app1]['floating'], c
    passed('mouse:264 (MX thumb button) drag onto front-space dropzone emits dropzone event and attaches behind cover')

    # 3. Super+Left (272) drag of a TILED window onto front-space dropzone emits event and attaches cleanly behind cover.
    pop_drop_events()
    app2 = spawn('tiled-drop')
    wait(lambda: not ipc.windows()[app2]['floating'])
    begin(app2, button=272, super_key=True)
    wait(lambda: any(t.get('dropzone') == 'inapse-card' for t in ipc.status()['drop_targets']))
    dz = next(t for t in ipc.status()['drop_targets'] if t.get('dropzone') == 'inapse-card')
    x, y, w, h = dz['zone']
    move_to(x + w / 2, y + h / 2)
    wait(lambda: any(t.get('dropzone') == 'inapse-card' and t['hovered'] for t in ipc.status()['drop_targets']))
    end(button=272)
    wait(lambda: len(s2_events) > 0)
    assert pop_drop_events() == [f'hyprflip>>dropzone,inapse-card,{app2}']
    assert ipc.action(f'card {cid} attach {app2} face 1') == 'ok: ok'
    assert card_by_id(cid)['covered'] is True and app2 in card_by_id(cid)['faces'][0]
    passed('Super+Left drag of a tiled window onto front-space dropzone attaches behind cover')

    # 4. Partial occlusion over center pixel (e.g. floating pet) does NOT erase the dropzone.
    pop_drop_events()
    pet = spawn('mini-pet')
    make_float(pet, round(x + w / 2 - 20), round(y + h / 2 - 20), 40, 40)
    app3 = spawn('occluded-drop')
    make_float(app3, 2200, 520)
    begin(app3, button=272, super_key=True)
    wait(lambda: any(t.get('dropzone') == 'inapse-card' for t in ipc.status()['drop_targets']))
    # Hover the uncovered left quarter of the dropzone
    move_to(x + w * 0.2, y + h / 2)
    wait(lambda: any(t.get('dropzone') == 'inapse-card' and t['hovered'] for t in ipc.status()['drop_targets']))
    end(button=272)
    wait(lambda: len(s2_events) > 0)
    assert pop_drop_events() == [f'hyprflip>>dropzone,inapse-card,{app3}']
    assert ipc.action(f'card {cid} attach {app3} face 1') == 'ok: ok'
    assert app3 in card_by_id(cid)['faces'][0]
    ipc.call('dispatch', f'hl.dsp.window.close({{window="address:{pet}"}})')
    wait(lambda: pet not in ipc.windows())
    passed('floating overlay covering only center pixel does not hide dropzone')

    # 5. Cross-monitor drag from monitor 2 onto front-space dropzone AND onto uncovered back face with mouse:264!
    mon1 = next(m for m in ipc.data('-j', 'monitors') if m['name'] == outputs[0])
    mon2 = next(m for m in ipc.data('-j', 'monitors') if m['name'] == outputs[1])
    ipc.call('dispatch', f'hl.dsp.focus({{monitor="{outputs[1]}"}})')
    ipc.call('dispatch', 'hl.dsp.focus({workspace=92})')
    app4 = spawn('cross-mon-front')
    make_float(app4, mon2['x'] + 180, mon2['y'] + 220)
    pop_drop_events()
    begin(app4, button=264, super_key=False)
    wait(lambda: any(t.get('dropzone') == 'inapse-card' for t in ipc.status()['drop_targets']))
    dz = next(t for t in ipc.status()['drop_targets'] if t.get('dropzone') == 'inapse-card')
    x, y, w, h = dz['zone']
    move_to(x + w / 2, y + h / 2)
    wait(lambda: any(t.get('dropzone') == 'inapse-card' and t['hovered'] for t in ipc.status()['drop_targets']))
    end(button=264)
    wait(lambda: len(s2_events) > 0)
    assert pop_drop_events() == [f'hyprflip>>dropzone,inapse-card,{app4}']
    assert ipc.action(f'card {cid} attach {app4} face 1') == 'ok: ok'
    assert card_by_id(cid)['covered'] is True and app4 in card_by_id(cid)['faces'][0]
    passed('cross-monitor mouse:264 drag onto front-space dropzone attaches behind cover')

    # Flip behind Herdr and verify mouse:264 cross-monitor drag onto back face (native CardDrop -> dropAttach)!
    assert ipc.action(f'card {cid} show 1') == 'ok: ok'
    wait(lambda: not card_by_id(cid)['covered'])
    # Release app4 so face 1 has 4 apps, then drag app5 onto face 1 with mouse:264 from monitor 2!
    ipc.focus(app4)
    wait(lambda: ipc.data('-j', 'activewindow').get('address') == app4)
    assert ipc.action('release').startswith('ok: ')
    wait(lambda: app4 not in card_by_id(cid)['faces'][0])
    ipc.call('dispatch', f'hl.dsp.focus({{monitor="{outputs[1]}"}})')
    ipc.call('dispatch', 'hl.dsp.focus({workspace=92})')
    app5 = spawn('cross-mon-back')
    make_float(app5, mon2['x'] + 180, mon2['y'] + 280)
    begin(app5, button=264, super_key=False)
    wait(lambda: any(t.get('id') == cid and t.get('allowed') for t in ipc.status()['drop_targets']))
    face_target = next(t for t in ipc.status()['drop_targets'] if t.get('id') == cid)
    fx, fy, fw, fh = face_target['zone']
    assert fh >= 44, f'Expected larger drop bar (>=44px), got {fh}'
    move_to(fx + fw / 2, fy + fh / 2)
    wait(lambda: any(t.get('id') == cid and t['hovered'] for t in ipc.status()['drop_targets']))
    end(button=264)
    wait(lambda: app5 in card_by_id(cid)['faces'][0])
    passed('cross-monitor mouse:264 drag onto uncovered back face attaches natively with enlarged drop bar')

    assert ipc.action('dropzone clear inapse-card') == 'ok: ok'
    assert ipc.status()['registered_dropzones'] == []
    passed('dropzone clear removes registered dropzone')

finally:
    s2_stop.set()
    if s2_thread:
        s2_thread.join(timeout=2)
    end()
    for p in reversed(processes):
        if p.poll() is None:
            p.terminate()
            try:
                p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                p.kill()
    config.write_text(original)
    try:
        ipc.call('reload')
    except Exception:
        pass
    if probe:
        try:
            ipc.call('plugin', 'unload', str(probe))
        except Exception:
            pass
    for target in reversed(loaded):
        try:
            ipc.call('plugin', 'unload', str(target))
        except Exception:
            pass
    for out in outputs:
        try:
            ipc.call('output', 'remove', out)
        except Exception:
            pass
    (root / 'dropzone-results.json').write_text(json.dumps(checks, indent=2) + '\n')
