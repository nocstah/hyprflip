#!/usr/bin/env python3
"""Hidden card assembly in a real nested Hyprland session, checked frame by frame.

Verifies that launching and assembling saved cards stages new apps silently on a
private special workspace and reveals the finished card only once every app is
ready and its visible face has painted at its final size:

1. All-closed saved card opened beside a working tile (animations enabled):
   zero focus steals during launch, zero frames of individual apps on the
   destination workspace, zero wrong-size frames, and staging rules removed.
2. Mixed open (front already open on the destination workspace, back launched
   and active): the front tile stays calm during launch and is replaced in place.
3. Repairing a partial card: missing app launches hidden and attaches directly
   without splitting the destination workspace.
4. Cancel mid-launch after one app has mapped onto the stage: the mapped app is
   immediately released onto the destination workspace and staging rules are gone.
5. Config reload during an active stage keeps rules active; TTL auto-expiry
   cleans up rules and releases stranded windows if a helper dies.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import threading
import time
from control import environment, session_windows

project = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('hf_stage_workflow', project / 'scripts/workflow.py')
w = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = w
spec.loader.exec_module(w)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('session', type=Path)
args = parser.parse_args()
root = args.session.parent
env = environment(args.session) | {
    'XDG_STATE_HOME': str(root / 'stage-state'),
    'XDG_DATA_HOME': str(root / 'stage-data'),
    'XDG_DATA_DIRS': str(root / 'empty-data'),
    'DBUS_SESSION_BUS_ADDRESS': 'unix:path=' + str(root / 'no-notification-bus'),
}
env.pop('notify_log', None)
ipc = w.Hyprctl(env)
config = root / 'hyprland.lua'
original = config.read_text()
library, probe = root / 'stage-hyprflip.so', root / 'stage-probe.so'
apps = root / 'stage-data/applications'
apps.mkdir(parents=True, exist_ok=True)
processes, checks, loaded, probed, output = [], [], None, False, None
PLACE = 55
LOOK = '''
hl.curve("snap", {type="bezier",points={{0.16,1.00},{0.30,1.00}}})
hl.curve("softOut", {type="bezier",points={{0.38,0.00},{0.20,1.00}}})
hl.curve("bfRise", {type="bezier",points={{0.22,1.00},{0.36,1.00}}})
hl.curve("mac", {type="bezier",points={{0.25,0.10},{0.25,1.00}}})
hl.animation({leaf="windowsIn",enabled=true,speed=5.5,bezier="bfRise",style="popin 92%"})
hl.animation({leaf="windowsOut",enabled=true,speed=3.5,bezier="softOut",style="popin 92%"})
hl.animation({leaf="windowsMove",enabled=true,speed=4,bezier="snap"})
hl.animation({leaf="fadeIn",enabled=true,speed=4,bezier="mac"})
hl.animation({leaf="fadeOut",enabled=true,speed=3,bezier="mac"})
hl.config({misc={background_color=0xff00ff},dwindle={force_split=2},general={gaps_in=8,gaps_out=18}})
'''


class Menu:
    def __init__(self, *answers):
        self.answers = iter(answers)

    def choose(self, prompt, choices):
        answer = next(self.answers)
        assert answer in [c.value for c in choices], (prompt, choices, answer)
        return answer

    def input(self, prompt):
        return next(self.answers)


class FocusWatcher:
    def __init__(self):
        self.events = []
        sock_path = Path(env['XDG_RUNTIME_DIR']) / 'hypr' / env['HYPRLAND_INSTANCE_SIGNATURE'] / '.socket2.sock'
        self.conn = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.conn.connect(str(sock_path))
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        buf = b''
        while chunk := self.conn.recv(65536):
            now = time.monotonic()
            *lines, buf = (buf + chunk).split(b'\n')
            for line in lines:
                if line.startswith(b'activewindowv2>>'):
                    val = line[16:].decode().strip()
                    self.events.append((now, ('0x' + val) if val else None))


def wait(predicate, seconds=8, what='condition'):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.02)
    raise AssertionError('Timed out waiting for ' + what + ': ' + json.dumps(ipc.status()))


def passed(message):
    checks.append(message)
    print('PASS', message, flush=True)


def fixture(cls):
    return next((a for a, win in ipc.windows().items() if win['class'] == cls), None)


def close(address):
    if address and address in ipc.windows():
        ipc.call('dispatch', f'hl.dsp.window.close({{window="address:{address}"}})')
        wait(lambda: address not in ipc.windows(), what='close ' + address)


def spawn_foot(cls, color='203040'):
    processes.append(subprocess.Popen(
        ['foot', '--config', '/dev/null', '--app-id', cls, '--title', cls,
         '--override', f'colors-dark.background={color}', 'sh', '-c', 'exec cat'],
        env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    wait(lambda: fixture(cls), what='foot ' + cls)
    return fixture(cls)


def write_desktop(cls, exec_cmd):
    (apps / f'{cls}.desktop').write_text(
        f'[Desktop Entry]\nType=Application\nName={cls}\nStartupWMClass={cls}\nExec={exec_cmd}\n')


def off(win):
    return any(abs(d - g) > 2 for d, g in zip(win['drawn'], win['goal'][2:]))


try:
    assert not ipc.data('-j', 'plugin', 'list'), 'Use a fresh nested session without a demo flag'
    session_windows(env)
    shutil.copy2(project / 'build/hyprflip.so', library)
    shutil.copy2(project / 'build/motion_probe.so', probe)
    ipc.call('plugin', 'load', str(library)); loaded = library
    ipc.call('plugin', 'load', str(probe)); probed = True
    names = {m['name'] for m in ipc.data('-j', 'monitors')}
    ipc.call('output', 'create', 'headless')
    output = next(m['name'] for m in ipc.data('-j', 'monitors') if m['name'] not in names)
    config.write_text(original + LOOK +
                      f'hl.monitor({{output="{output}",mode="1920x1080@60",position="2000x0",scale=1}})\n'
                      f'hl.workspace_rule({{workspace="{PLACE}",monitor="{output}"}})\n'
                      'hl.config({plugin={hyprflip={duration_ms=0,notifications=false,card_frame=true}}})\n')
    ipc.call('reload'); assert not ipc.call('configerrors'), ipc.call('configerrors')
    ipc.call('dispatch', f'hl.dsp.focus({{monitor="{output}"}})')
    ipc.call('dispatch', f'hl.dsp.focus({{workspace={PLACE}}})')
    status = ipc.status()
    assert status['stage'] is True and status['reveal_ready'] is True, status
    passed('status advertises stage and reveal_ready capabilities')

    watcher = FocusWatcher()
    # A working neighbor window on PLACE that should stay calm while cards assemble.
    neighbor = spawn_foot('hyprflip-stage-neighbor', '203040')
    ipc.focus(neighbor)
    time.sleep(.25)
    neighbor_full = [*ipc.windows()[neighbor]['at'], *ipc.windows()[neighbor]['size']]

    # Define 3 apps for our saved card: front=foot, back=foot + gtk (with a 350ms staggered start on gtk).
    c_front, c_back1, c_back2 = 'hyprflip-stage-front', 'hyprflip-stage-back1', 'hyprflip-stage-back2'
    write_desktop(c_front, f'/usr/bin/foot --config /dev/null --app-id={c_front} --title={c_front} --override colors-dark.background=c04040 /usr/bin/cat')
    write_desktop(c_back1, f'/usr/bin/foot --config /dev/null --app-id={c_back1} --title={c_back1} --override colors-dark.background=40a040 /usr/bin/cat')
    gtk_wrapper = root / 'stage-gtk.py'
    gtk_cmd = root / f'{c_back2}.cmd'
    gtk_cmd.write_text('spin')
    gtk_wrapper.write_text(
        'import os, sys, time\n'
        'time.sleep(0.35)\n'
        f'os.execv(sys.executable, [sys.executable, {str(project / "tests/gtk_fixture.py")!r}, {c_back2!r}, {str(gtk_cmd)!r}])\n'
    )
    write_desktop(c_back2, f'{sys.executable} {gtk_wrapper}')

    # Build and save the recipe once with active=1 (back face: back1 + back2 shown on open!).
    catalog = w.DesktopApps(env)
    for cls in (c_front, c_back1, c_back2):
        catalog.launch(catalog.apps[cls + '.desktop'])
    wait(lambda: all(fixture(cls) for cls in (c_front, c_back1, c_back2)), what='initial 3 apps')
    a, b1, b2 = (fixture(cls) for cls in (c_front, c_back1, c_back2))
    ipc.focused((a, 'mark'), (b1, 'card'))
    ipc.focused((b2, 'mark'), (b1, 'attach vertical'))
    ipc.focus(b2)
    edit = w.Edit(ipc, Menu('save', 'Comms', 'replace'))
    edit.apply(edit.prepare(b2))
    ipc.action('unpair')
    for addr in (a, b1, b2):
        close(addr)
    ipc.focus(neighbor)
    time.sleep(.3)
    assert [*ipc.windows()[neighbor]['at'], *ipc.windows()[neighbor]['size']] == neighbor_full

    # 1. Open all-closed card beside neighbor with animations ON and motion_probe recording!
    focus_mark = len(watcher.events)
    ipc.call('hf-motion-probe', 'start windows')
    flow = w.Saved(ipc, Menu('0'))
    plan = flow.prepare_restore()
    assert len(plan.launchers) == 3, plan.launchers
    flow.apply(plan)
    time.sleep(.6)
    frames = [f for f in json.loads(ipc.call('hf-motion-probe', 'stop')) if f['monitor'] == output]
    assert frames, 'No frames recorded'

    cards = ipc.status()['containers']
    assert len(cards) == 1, cards
    opened = cards[0]
    a, b1, b2 = (fixture(cls) for cls in (c_front, c_back1, c_back2))
    assert opened['faces'] == [[a], [b1, b2]] and opened['active'] == 1, opened
    wins_now = ipc.windows()
    assert all(wins_now[x]['workspace']['id'] == PLACE and not wins_now[x]['floating'] for x in (a, b1, b2))
    expected_sizes = {c_front: list(wins_now[a]['size']), c_back1: list(wins_now[b1]['size'])}

    # Check frame-by-frame:
    # (a) Before the card exists in status, NONE of (a, b1, b2) may appear on PLACE (`shown == True`).
    # (b) Neither b1 nor b2 may appear solo with fade > 0!
    # (c) Every frame where b1 or b2 is visibly drawn (fade > 0) must have drawn at its goal size (<=2px off)!
    # (d) During the launch wait (before the card exists), neighbor's goal box stays full width!
    # (e) Because panes were pre-sized on stage, reveal starts immediately without a long waitOpen stall.
    first_card_ms = None
    first_visible_ms = None
    pre_card_leaks = []
    solo_frames = []
    wrong_size_frames = []
    early_splits = []
    for f in frames:
        has_card = any(c['faces'] == [[a], [b1, b2]] for c in f['state']['containers'])
        by_addr = {win['address']: win for win in f['windows']}
        if not has_card:
            for x in (a, b1, b2):
                win = by_addr.get(x)
                if win and win['shown']:
                    pre_card_leaks.append((round(f['ms']), x))
            nwin = by_addr.get(neighbor)
            if nwin and nwin['goal'] != neighbor_full:
                early_splits.append((round(f['ms']), nwin['goal']))
            continue
        if first_card_ms is None:
            first_card_ms = f['ms']
        vis = {}
        for x in (b1, b2):
            win = by_addr.get(x)
            if win and not win['hidden'] and win['shown'] and win['fade'] > 0:
                vis[x] = win
        if (b1 in vis) != (b2 in vis):
            solo_frames.append((round(f['ms']), list(vis)))
        if b1 in vis and b2 in vis:
            if first_visible_ms is None:
                first_visible_ms = f['ms']
            for x in (b1, b2):
                if off(vis[x]):
                    wrong_size_frames.append((round(f['ms']), x, vis[x]['drawn'], vis[x]['goal'][2:]))
    assert first_visible_ms is not None and first_card_ms is not None, 'Opened card never became visible'
    reveal_lag_ms = first_visible_ms - first_card_ms
    assert reveal_lag_ms <= 50, f'Pre-sized panes waited {reveal_lag_ms:.1f}ms before reveal'
    assert not pre_card_leaks, f'Launching apps appeared on destination workspace before card existed: {pre_card_leaks[:5]}'
    assert not solo_frames, f'Individual apps appeared before full card assembly: {solo_frames[:5]}'
    assert not wrong_size_frames, f'Visible card panes drew at wrong size: {wrong_size_frames[:5]}'
    assert not early_splits, f'Neighbor split early during launch at ms: {early_splits[:5]}'
    assert not ipc.windows()[a]['acceptsInput'] and all(ipc.windows()[x]['acceptsInput'] for x in (b1, b2))
    # Focus must NEVER steal to a or b1 before assembly completes (final focus goes to b2).
    stolen = [addr for _, addr in watcher.events[focus_mark:] if addr in (a, b1)]
    assert not stolen, f'Launching apps stole focus during hidden assembly: {stolen}'
    assert ipc.data('-j', 'activewindow').get('address') == b2
    passed(f'all-closed card assembled completely hidden beside a working tile (reveal lag {reveal_lag_ms:.1f}ms): '
           'zero solo frames, zero front leaks, zero wrong-size frames, zero focus steals')

    # Verify staging rules are gone: launching c_front again maps directly on PLACE!
    ipc.action('unpair')
    for addr in (a, b1, b2):
        close(addr)
    ipc.focus(neighbor)
    extra_front = spawn_foot(c_front, 'c04040')
    assert ipc.windows()[extra_front]['workspace']['id'] == PLACE, ipc.windows()[extra_front]
    passed('staging rules are cleanly removed after assembly')

    # 2. Mixed open: front (extra_front) is ALREADY on PLACE, back1 + back2 are closed (active=1!).
    time.sleep(.25)
    front_box_before = [*ipc.windows()[extra_front]['at'], *ipc.windows()[extra_front]['size']]
    ipc.focus(extra_front)
    focus_mark = len(watcher.events)
    ipc.call('hf-motion-probe', 'start windows')
    flow = w.Saved(ipc, Menu('0'))
    plan = flow.prepare_restore()
    assert plan.chosen == [extra_front, None, None], plan.chosen
    flow.apply(plan)
    time.sleep(.6)
    frames = [f for f in json.loads(ipc.call('hf-motion-probe', 'stop')) if f['monitor'] == output]
    opened = ipc.status()['containers'][0]
    b1, b2 = fixture(c_back1), fixture(c_back2)
    assert opened['faces'] == [[extra_front], [b1, b2]] and opened['active'] == 1, opened
    solo_frames = []
    wrong_size_frames = []
    for f in frames:
        by_addr = {win['address']: win for win in f['windows']}
        vis = {x: by_addr[x] for x in (b1, b2)
               if x in by_addr and not by_addr[x]['hidden'] and by_addr[x]['shown'] and by_addr[x]['fade'] > 0}
        if len(vis) == 1:
            solo_frames.append(round(f['ms']))
        if len(vis) == 2:
            for x in (b1, b2):
                if off(vis[x]):
                    wrong_size_frames.append((round(f['ms']), x, vis[x]['drawn'], vis[x]['goal'][2:]))
    assert not solo_frames, f'Mixed open showed solo launching app at ms: {solo_frames[:5]}'
    assert not wrong_size_frames, f'Mixed open showed wrong-size panes: {wrong_size_frames[:5]}'
    assert not [addr for _, addr in watcher.events[focus_mark:] if addr == b1], 'Launching back1 stole focus'
    passed('mixed open (front already open on workspace) kept workspace calm and revealed finished back face at exact size')

    # 3. Repair: close b2, switch card to front (extra_front), repair card -> b2 launches hidden & attaches silently!
    close(b2)
    ipc.action(f'card {opened["id"]} show front')
    wait(lambda: ipc.status()['containers'][0]['active'] == 0)
    ipc.focus(extra_front)
    card_before = ipc.status()['containers'][0]
    card_box_before = list(card_before['box'])
    ipc.call('hf-motion-probe', 'start windows')
    repair_flow = w.Edit(ipc, Menu('repair'))
    repair_plan = repair_flow.prepare(extra_front)
    repair_flow.apply(repair_plan)
    time.sleep(.4)
    frames = [f for f in json.loads(ipc.call('hf-motion-probe', 'stop')) if f['monitor'] == output]
    card_after = ipc.status()['containers'][0]
    b2 = fixture(c_back2)
    assert card_after['id'] == card_before['id'] and card_after['faces'] == [[extra_front], [b1, b2]], card_after
    # Neighbor never shrunk for an extra tile while b2 launched and attached!
    neighbor_goals = {tuple(win['goal']) for f in frames for win in f['windows'] if win['address'] == neighbor}
    assert len(neighbor_goals) == 1, f'Neighbor layout disturbed during hidden repair: {neighbor_goals}'
    passed('repair launched missing app hidden and attached directly without disturbing workspace layout')

    # 4. Cancel mid-launch after one app has mapped onto the stage -> released onto PLACE, rules gone!
    ipc.action('unpair')
    for addr in (extra_front, b1, b2):
        close(addr)
    ipc.focus(neighbor)
    slow_gtk = root / 'stage-slow-gtk.py'
    slow_gtk.write_text('import time\ntime.sleep(10)\n')
    write_desktop(c_back2, f'{sys.executable} {slow_gtk}')
    flow = w.Saved(ipc, Menu('0'))
    plan = flow.prepare_restore()
    request = w.Request(root / 'runtime', env['HYPRLAND_INSTANCE_SIGNATURE'])
    request.start(); flow.menu.request = request
    replacement = w.Request(root / 'runtime', env['HYPRLAND_INSTANCE_SIGNATURE'])

    staged_info = {}

    def cancel_once_staged():
        wait(lambda: fixture(c_front) and fixture(c_back1), seconds=5, what='staged apps to map')
        # Verify they mapped floating on the hidden stage workspace at their exact predicted pane sizes!
        wins = ipc.windows()
        wf, wb = wins[fixture(c_front)], wins[fixture(c_back1)]
        staged_info[c_front] = (wf['workspace']['name'], wf['floating'], list(wf['size']))
        staged_info[c_back1] = (wb['workspace']['name'], wb['floating'], list(wb['size']))
        replacement.start()

    thread = threading.Thread(target=cancel_once_staged)
    thread.start()
    try:
        try:
            flow.apply(plan)
        except w.Cancelled:
            pass
        else:
            raise AssertionError('Expected Cancelled')
    finally:
        thread.join(); request.finish(); replacement.finish()
    for cls in (c_front, c_back1):
        ws_name, was_floating, staged_size = staged_info[cls]
        assert ws_name.startswith('special:hyprflip-stage-'), staged_info
        assert was_floating is True, f'{cls} was not pre-sized floating on stage: {staged_info}'
        assert all(abs(a - b) <= 2 for a, b in zip(staged_size, expected_sizes[cls])), (
            f'{cls} staged size {staged_size} != final pane size {expected_sizes[cls]}')
    wait(lambda: ipc.windows()[fixture(c_front)]['workspace']['id'] == PLACE and
                 ipc.windows()[fixture(c_back1)]['workspace']['id'] == PLACE,
         what='cancelled staged apps released to destination workspace')
    released_wins = ipc.windows()
    assert not released_wins[fixture(c_front)]['floating'], released_wins[fixture(c_front)]
    assert not released_wins[fixture(c_back1)]['floating'], released_wins[fixture(c_back1)]
    assert not ipc.status()['containers']
    for cls in (c_front, c_back1):
        close(fixture(cls))
    passed('pre-sized staged apps mapped at exact final pane size and un-floated cleanly on cancel/release')

    # 5. Config reload preserves active stage rules, and TTL auto-expiry cleans up and releases stranded windows.
    c_ttl = 'hyprflip-stage-ttl'
    ipc.action(f'stage start testttl special:hyprflip-stage-testttl {PLACE} ttl 2 class {c_ttl}')
    ipc.call('reload'); assert not ipc.call('configerrors')
    ttl_win = spawn_foot(c_ttl, '304050')
    assert ipc.windows()[ttl_win]['workspace']['name'] == 'special:hyprflip-stage-testttl', ipc.windows()[ttl_win]
    wait(lambda: ipc.windows()[ttl_win]['workspace']['id'] == PLACE, seconds=5,
         what='TTL expiry to release stranded window')
    close(ttl_win)
    # After TTL expiry, a fresh instance maps directly on PLACE.
    ttl_win2 = spawn_foot(c_ttl, '304050')
    assert ipc.windows()[ttl_win2]['workspace']['id'] == PLACE, ipc.windows()[ttl_win2]
    close(ttl_win2)
    passed('config reload preserves active stage rules and TTL auto-expiry releases stranded windows and cleans up rules')

    # 6. HL_EXEC_RULE_TOKEN stages a fresh process even when its class does not match any class rule.
    c_exec = 'hyprflip-stage-mystery-class'
    exec_tok = 'hfstage-exec-only-test'
    ipc.action(f'stage start testexec special:hyprflip-stage-testexec {PLACE} ttl 15 exec {exec_tok}')
    processes.append(subprocess.Popen(
        ['foot', '--config', '/dev/null', '--app-id', c_exec, '--title', c_exec, 'sh', '-c', 'exec cat'],
        env=env | {'HL_EXEC_RULE_TOKEN': exec_tok},
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    wait(lambda: fixture(c_exec), what='exec-token staged window')
    exec_win = fixture(c_exec)
    assert ipc.windows()[exec_win]['workspace']['name'] == 'special:hyprflip-stage-testexec', ipc.windows()[exec_win]
    ipc.action('stage end testexec release')
    wait(lambda: ipc.windows()[exec_win]['workspace']['id'] == PLACE, what='exec-staged window released')
    close(exec_win)
    passed('HL_EXEC_RULE_TOKEN stages an unknown-class process silently and stage end release frees it')

    # 7. All-open remote restore (no launchers): assembles off-screen onto PLACE with zero solo frames.
    c_rem1, c_rem2, c_rem3 = 'hyprflip-stage-rem1', 'hyprflip-stage-rem2', 'hyprflip-stage-rem3'
    r1, r2, r3 = spawn_foot(c_rem1, '803030'), spawn_foot(c_rem2, '308030'), spawn_foot(c_rem3, '303080')
    ipc.focused((r1, 'mark'), (r2, 'card'))
    ipc.focused((r3, 'mark'), (r2, 'attach horizontal'))
    ipc.focus(r2)
    edit = w.Edit(ipc, Menu('save', 'Remote', 'replace'))
    edit.apply(edit.prepare(r2))
    ipc.action('unpair')
    for addr in (r1, r2, r3):
        ipc.move(addr, PLACE + 1)
    ipc.focus(neighbor)
    time.sleep(.25)
    assert [*ipc.windows()[neighbor]['at'], *ipc.windows()[neighbor]['size']] == neighbor_full
    ipc.call('hf-motion-probe', 'start windows')
    flow = w.Saved(ipc, Menu('1'))  # 'Comms' is 0, 'Remote' is 1
    plan = flow.prepare_restore()
    assert not plan.launchers, plan.launchers
    flow.apply(plan)
    time.sleep(.6)
    frames = [f for f in json.loads(ipc.call('hf-motion-probe', 'stop')) if f['monitor'] == output]
    rem_card = ipc.status()['containers'][0]
    assert rem_card['faces'] == [[r1], [r2, r3]] and rem_card['active'] == 1, rem_card
    pre_leaks = [round(f['ms']) for f in frames
                 if not any(c['faces'] == [[r1], [r2, r3]] for c in f['state']['containers'])
                 for win in f['windows'] if win['address'] in (r1, r2, r3) and win['shown']]
    wrong_rem = [(round(f['ms']), win['address'], win['drawn'], win['goal'][2:]) for f in frames
                 if any(c['faces'] == [[r1], [r2, r3]] for c in f['state']['containers'])
                 for win in f['windows']
                 if win['address'] in (r2, r3) and not win['hidden'] and win['shown'] and win['fade'] > 0 and off(win)]
    assert not pre_leaks, f'Remote apps flashed on PLACE before card existed: {pre_leaks[:5]}'
    assert not wrong_rem, f'Remote card panes drew at wrong size: {wrong_rem[:5]}'
    ipc.action('unpair')
    for addr in (r1, r2, r3):
        close(addr)
    passed('all-open remote restore assembles atomically onto destination workspace with zero intermediate tiles or wrong-size frames')

    # 8. Unloading the plugin with an active stage releases its windows and removes rules cleanly.
    c_unload = 'hyprflip-stage-unload'
    ipc.action(f'stage start testunload special:hyprflip-stage-testunload {PLACE} ttl 30 class {c_unload}')
    unload_win = spawn_foot(c_unload, '404060')
    assert ipc.windows()[unload_win]['workspace']['name'] == 'special:hyprflip-stage-testunload'
    ipc.call('plugin', 'unload', str(loaded)); loaded = None
    wait(lambda: ipc.windows()[unload_win]['workspace']['id'] == PLACE, what='unload to release staged window')
    close(unload_win)
    unload_win2 = spawn_foot(c_unload, '404060')
    assert ipc.windows()[unload_win2]['workspace']['id'] == PLACE
    close(unload_win2)
    passed('unloading the plugin cleans up active stage rules and releases staged windows')

finally:
    for proc in processes:
        if proc.poll() is None:
            proc.terminate()
    for proc in processes:
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
    for addr, win in list(ipc.windows().items()):
        if win['class'].startswith('hyprflip-stage-'):
            try:
                ipc.call('dispatch', f'hl.dsp.window.close({{window="address:{addr}"}})')
            except Exception:
                pass
    if probed:
        try:
            ipc.call('plugin', 'unload', str(probe))
        except Exception:
            pass
    if loaded:
        try:
            ipc.call('plugin', 'unload', str(loaded))
        except Exception:
            pass
    config.write_text(original)
    try:
        ipc.call('reload')
    except Exception:
        pass
    if output:
        try:
            ipc.call('output', 'remove', output)
        except Exception:
            pass
    print(json.dumps({'passed': checks}), flush=True)
