"""Hidden card assembly: staging rules lifecycle, cross-workspace restore and repair."""
from copy import deepcopy
import json
import os
from pathlib import Path
import shutil
import socket
import tempfile
import threading
import time
import unittest
from unittest.mock import Mock, patch

from edit_test import CardIPC
from panel_control_test import control
from repair_test import RepairIPC
from saved_test import Menu
from setup_test import setup, window
from unattended_test import QuietIPC


class StageIPC(CardIPC):
    def __init__(self):
        super().__init__(full=True)
        self.snapshot.update(native_cards=True, card_ungroup=True, stage=True, card_attach=True,
                             workspace_protection=True)
        self.batches = []
        self.stage_actions = []

    def data(self, *args):
        if args == ('-j', 'workspaces'):
            return [{'id': 2, 'tiledLayout': 'dwindle', 'monitorID': 0},
                    {'id': 8, 'tiledLayout': 'dwindle', 'monitorID': 0}]
        if args == ('-j', 'monitors'):
            return [{'id': 0, 'x': 0, 'y': 0, 'width': 2560, 'height': 1440, 'scale': 1, 'reserved': [0, 0, 0, 0]}]
        return super().data(*args)

    def action(self, action):
        if action.startswith('stage '):
            self.stage_actions.append(action)
            self.mutations.append(('action', action))
            return 'ok: ok'
        return super().action(action)

    def batch(self, commands):
        self.batches.append(list(commands))
        self.mutations.append(('batch', list(commands)))
        for command in commands:
            if ' restore quiet ' in command:
                words = command.split()
                faces, side = [], None
                i = 0
                while i < len(words):
                    if words[i] in ('front', 'back', 'face'):
                        faces.append([])
                        side = len(faces) - 1
                        i += 3
                        continue
                    if words[i] in ('name', 'owner', 'cover', 'on', 'stage'):
                        side = None
                        i += 3 if words[i] == 'name' else 2
                        continue
                    if words[i] == 'reveal':
                        side = None
                        i += 1
                        continue
                    if side is not None and ':' in words[i]:
                        faces[side].append(words[i].split(':')[0])
                    i += 1
                self.snapshot['containers'] = [dict(id=9, faces=faces, current=faces[0][0], active=0,
                                                    unfolded=False, box=[0, 0, 1200, 700])]
                for face in faces:
                    for addr in face:
                        if addr in self.clients:
                            self.clients[addr]['workspace'] = {'id': 2, 'name': '2'}
        return ['ok: ok'] * len(commands)


class StageTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(); self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.ipc = StageIPC()
        self.ipc.env = {'XDG_STATE_HOME': str(self.root / 'state'), 'XDG_DATA_HOME': str(self.root / 'data'),
                        'XDG_DATA_DIRS': str(self.root / 'system')}
        for index, (address, w) in enumerate(self.ipc.clients.items()):
            w.update({'class': 'app-' + address, 'initialClass': 'app-' + address,
                      'title': 'Title ' + address, 'size': [600, 700], 'at': [index * 610, 0]})
        self.original = deepcopy(self.ipc.clients)
        self.recipe = setup.Saved.capture(self.ipc.snapshot['containers'][0], self.ipc.windows())
        self.store = setup.RecipeStore(self.ipc.env); self.store.update('Comms', self.recipe, None)
        self.ipc.snapshot['containers'] = []
        self.ipc.active = '0xd'
        for a in ('a', 'b', 'c'):
            path = self.root / 'data/applications' / f'{a}.desktop'
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f'[Desktop Entry]\nType=Application\nName=App {a}\nStartupWMClass=app-0x{a}\nExec=example\n')

    def flow(self):
        flow = setup.Saved(self.ipc, Menu('0'))
        return flow, flow.prepare_restore()

    def test_stage_starts_passes_exec_token_assembles_with_on_reveal_and_ends_without_release(self):
        del self.ipc.clients['0xc']
        flow, plan = self.flow()
        seen_envs = []

        def launch(entry, extra_env=None):
            seen_envs.append((entry.id, extra_env))
            start_cmd = self.ipc.stage_actions[0].split()
            stage_ws = start_cmd[3]
            self.ipc.clients['0xe'] = self.original['0xc'] | {
                'address': '0xe', 'pid': 22, 'floating': True, 'workspace': {'id': 0, 'name': stage_ws}}
            # Unrelated parked app on another special workspace must stay ignored.
            self.ipc.clients['0x99'] = self.original['0xc'] | {
                'address': '0x99', 'pid': 99, 'workspace': {'id': -98, 'name': 'special:park'}}
            return Mock(poll=lambda: 0)

        with patch.object(setup.DesktopApps, 'launch', side_effect=launch), patch.object(setup, 'Opening'):
            flow.apply(plan)

        self.assertEqual(len(seen_envs), 1)
        self.assertEqual(seen_envs[0][0], 'c.desktop')
        self.assertIn('HL_EXEC_RULE_TOKEN', seen_envs[0][1])
        # stage end is consumed atomically inside restore quiet ... stage <token> (only 1 stage IPC).
        self.assertEqual(len(self.ipc.stage_actions), 1)
        start = self.ipc.stage_actions[0]
        token = start.split()[2]
        self.assertTrue(start.startswith('stage start '))
        self.assertIn('anchor 0xa', start)
        self.assertIn('slot h 2 0.5 exec ' + seen_envs[0][1]['HL_EXEC_RULE_TOKEN'], start)
        self.assertIn('class app-0xc', start)
        # Never calls separate move/import_windows or tile on staged pre-sized floats.
        self.assertFalse(any(m[0] in ('move', 'tile') for m in self.ipc.mutations))
        self.assertEqual(len(self.ipc.batches), 1)
        self.assertTrue(self.ipc.batches[0][0].endswith(f' on 2 reveal stage {token}'), self.ipc.batches)
        self.assertEqual(self.ipc.snapshot['containers'][0]['faces'], [['0xa'], ['0xb', '0xe']])

    def test_webapp_class_adds_webapp_matcher_to_stage_start(self):
        self.ipc.clients['0xc'].update({'class': 'chrome-web.whatsapp.com__-Default',
                                        'initialClass': 'chrome-web.whatsapp.com__-Default'})
        recipe = setup.Saved.capture(
            {'faces': [['0xa'], ['0xb', '0xc']], 'active': 0, 'current': '0xa'}, self.ipc.windows())
        self.store.update('Comms', recipe, self.recipe)
        (self.root / 'data/applications/c.desktop').write_text(
            '[Desktop Entry]\nType=Application\nName=WhatsApp\n'
            'StartupWMClass=chrome-web.whatsapp.com__-Default\nExec=example\n')
        del self.ipc.clients['0xc']
        flow, plan = self.flow()

        def launch(entry, extra_env=None):
            stage_ws = self.ipc.stage_actions[0].split()[3]
            self.ipc.clients['0xe'] = window('0xe', **{'class': 'helium-web.whatsapp.com__-Default',
                                                      'initialClass': 'helium-web.whatsapp.com__-Default',
                                                      'workspace': {'id': 0, 'name': stage_ws}})
            return Mock(poll=lambda: 0)

        with patch.object(setup.DesktopApps, 'launch', side_effect=launch), patch.object(setup, 'Opening'):
            flow.apply(plan)

        self.assertIn('webapp web.whatsapp.com__-Default', self.ipc.stage_actions[0])

    def test_cancel_timeout_and_failure_end_stage_with_release(self):
        del self.ipc.clients['0xc']
        for mode in ('cancel', 'timeout', 'failure'):
            with self.subTest(mode=mode):
                self.ipc.stage_actions.clear()
                self.ipc.active = '0xd'
                flow, plan = self.flow()

                def launch(entry, extra_env=None):
                    return Mock(poll=lambda: 1 if mode == 'failure' else 0)

                with patch.object(setup.DesktopApps, 'launch', side_effect=launch), \
                        patch.object(setup, 'Opening') as progress:
                    if mode == 'cancel':
                        progress.return_value.check.side_effect = setup.Cancelled()
                    with self.assertRaises((setup.Cancelled, setup.SetupError)):
                        flow.apply_open(plan, timeout=0)

                self.assertEqual(len(self.ipc.stage_actions), 2)
                self.assertTrue(self.ipc.stage_actions[1].endswith(' release'), self.ipc.stage_actions)

    def test_remote_open_apps_assemble_atomically_without_staging_rules_or_import_moves(self):
        self.ipc.clients['0xa']['workspace'] = {'id': 8, 'name': '8'}
        flow, plan = self.flow()
        with patch.object(setup.DesktopApps, 'launch') as launch:
            flow.apply(plan)
        launch.assert_not_called()
        self.assertEqual(self.ipc.stage_actions, [])
        self.assertFalse(any(m[0] == 'move' for m in self.ipc.mutations))
        self.assertTrue(self.ipc.batches[0][0].endswith(' on 2 reveal'), self.ipc.batches)

    def test_restore_line_validates_on_workspace_and_reveal(self):
        arrangement = {'active': 0, 'faces': [
            {'windows': ['0xa'], 'axis': 'horizontal', 'ratios': [1.], 'focus': 0},
            {'windows': ['0xb'], 'axis': 'horizontal', 'ratios': [1.], 'focus': 0},
        ]}
        line = setup.Setup.restore_line(arrangement, [0, 0, 800, 600], False, on_workspace=3, reveal=True,
                                        stage_token='tok_123')
        self.assertTrue(line.endswith(' on 3 reveal stage tok_123'), line)
        # cover allows stage_token (for stage_cover), while on_workspace and reveal stay rejected with cover.
        covered = setup.Setup.restore_line(arrangement, [0, 0, 800, 600], False, cover='0xc', stage_token='tok_123')
        self.assertTrue(covered.endswith(' cover 0xc stage tok_123'), covered)
        one_face = {'active': 0, 'faces': [
            {'windows': ['0xa'], 'axis': 'horizontal', 'ratios': [1.], 'focus': 0},
        ]}
        covered_one = setup.Setup.restore_line(one_face, [0, 0, 800, 600], False, cover='0xc', stage_token='tok_one')
        self.assertTrue(covered_one.endswith(' cover 0xc stage tok_one'), covered_one)
        with self.assertRaises(setup.SetupError):
            setup.Setup.restore_line(arrangement, [0, 0, 800, 600], False, cover='0xc', on_workspace=3)
        with self.assertRaises(setup.SetupError):
            setup.Setup.restore_line(arrangement, [0, 0, 800, 600], False, cover='0xc', reveal=True)
        with self.assertRaises(setup.SetupError):
            setup.Setup.restore_line(arrangement, [0, 0, 800, 600], False, stage_token='bad token!')
        with self.assertRaises(setup.SetupError):
            setup.Setup.restore_line(arrangement, [0, 0, 800, 600], False, on_workspace=0)

    def test_repair_uses_direct_card_attach_from_stage_without_import_moves(self):
        ipc = RepairIPC()
        ipc.snapshot.update(stage=True, card_attach=True)
        ipc.env = dict(XDG_STATE_HOME=str(self.root / 'r-state'), XDG_DATA_HOME=str(self.root / 'r-data'),
                       XDG_DATA_DIRS=str(self.root / 'r-empty'))
        apps = self.root / 'r-data/applications'; apps.mkdir(parents=True)
        for i, (a, w) in enumerate(ipc.clients.items()):
            w.update({'class': 'app-' + a, 'initialClass': 'app-' + a, 'title': 'Title ' + a,
                      'at': [i * 500, 0], 'size': [500, 700]})
            (apps / (a + '.desktop')).write_text(
                f'[Desktop Entry]\nType=Application\nName=App {a}\nStartupWMClass=app-{a}\nExec=/usr/bin/true\n')
        original = deepcopy(ipc.clients)
        recipe = setup.Saved.capture(ipc.card, ipc.windows())
        setup.RecipeStore(ipc.env).update('Comms', recipe, None)
        ipc.remove('0xc')
        stage_actions = []
        base_action = ipc.action

        def action(cmd):
            if cmd.startswith('stage '):
                stage_actions.append(cmd)
                ipc.mutations.append(('action', cmd))
                return 'ok: ok'
            if cmd.startswith('card ') and ' attach ' in cmd:
                parts = cmd.split()
                addr = parts[3]
                side = int(parts[5]) - 1
                ipc.clients[addr]['workspace'] = {'id': 2, 'name': '2'}
                ipc.clients[addr]['floating'] = bool(ipc.card.get('floating'))
                ipc.card['faces'][side].append(addr)
                ipc.card['layouts'][side]['ratios'].append(.1)
                ipc.mutations.append(('action', cmd))
                return 'ok: ok'
            return base_action(cmd)

        ipc.action = action
        flow = setup.Edit(ipc, Menu('repair'))
        plan = flow.prepare(ipc.active)

        def launch(entry, extra_env=None):
            stage_ws = stage_actions[0].split()[3]
            ipc.clients['0x2c'] = original['0xc'] | {'address': '0x2c', 'pid': 199, 'floating': True,
                                                     'workspace': {'id': 0, 'name': stage_ws}}
            return Mock(poll=lambda: 0)

        with patch.object(setup.DesktopApps, 'launch', side_effect=launch), patch.object(setup, 'Opening'):
            flow.apply(plan)

        self.assertEqual(ipc.card['faces'], [['0xa'], ['0xb', '0x2c', '0xd']])
        self.assertFalse(any(m[0] in ('move', 'tile') for m in ipc.mutations))
        self.assertIn(f'card {ipc.card["id"]}', stage_actions[0])
        self.assertTrue(any(m == ('action', f'card {ipc.card["id"]} attach 0x2c face 2 vertical') for m in ipc.mutations))
        self.assertEqual(len(stage_actions), 2)
        self.assertNotIn('release', stage_actions[1])

    def test_duplicate_class_slots_put_shared_class_in_unsized_fallback_before_sized_exec_slots(self):
        recipe = deepcopy(self.recipe)
        recipe['faces'][0]['apps'][0].update({'class': 'foot', 'initial_class': 'foot', 'title': 'A', 'desktop_id': 'foot.desktop'})
        recipe['faces'][1]['apps'][0].update({'class': 'foot', 'initial_class': 'foot', 'title': 'B', 'desktop_id': 'foot.desktop'})
        recipe['faces'][1]['ratios'] = [0.3, 0.7]
        self.store.update('Comms', recipe, self.recipe)
        (self.root / 'data/applications/foot.desktop').write_text(
            '[Desktop Entry]\nType=Application\nName=Foot\nStartupWMClass=foot\nExec=foot\n')
        for addr in ('0xa', '0xb', '0xc'):
            del self.ipc.clients[addr]
        flow, plan = self.flow()
        seen_envs = []

        def launch(entry, extra_env=None):
            seen_envs.append((entry.id, extra_env['HL_EXEC_RULE_TOKEN']))
            stage_ws = self.ipc.stage_actions[0].split()[3]
            idx = len(seen_envs)
            if idx == 1:
                self.ipc.clients['0x10'] = window('0x10', **{'class': 'foot', 'initialClass': 'foot', 'title': 'A',
                                                             'floating': True, 'workspace': {'id': 0, 'name': stage_ws}})
            elif idx == 2:
                self.ipc.clients['0x11'] = window('0x11', **{'class': 'foot', 'initialClass': 'foot', 'title': 'B',
                                                             'floating': True, 'workspace': {'id': 0, 'name': stage_ws}})
            else:
                self.ipc.clients['0x12'] = self.original['0xc'] | {'address': '0x12', 'pid': 33, 'floating': True,
                                                                   'workspace': {'id': 0, 'name': stage_ws}}
            return Mock(poll=lambda: 0)

        with patch.object(setup.DesktopApps, 'launch', side_effect=launch), patch.object(setup, 'Opening'):
            flow.apply(plan)

        start = self.ipc.stage_actions[0]
        # Distinct exec tokens for each launching slot, and shared class 'foot' appears BEFORE the first 'slot'.
        self.assertEqual(len({tok for _, tok in seen_envs}), 3)
        self.assertLess(start.index('class foot'), start.index(' slot '))
        self.assertIn('slot h 1 1 exec ' + seen_envs[0][1], start)
        self.assertIn('slot h 2 0.3 exec ' + seen_envs[1][1], start)
        self.assertIn('slot h 2 0.7 exec ' + seen_envs[2][1], start)

    def test_floating_recipe_with_closed_front_uses_unsized_staging(self):
        recipe = deepcopy(self.recipe)
        recipe['floating'] = True
        self.store.update('Comms', recipe, self.recipe)
        del self.ipc.clients['0xa']
        flow, plan = self.flow()

        def launch(entry, extra_env=None):
            stage_ws = self.ipc.stage_actions[0].split()[3]
            self.ipc.clients['0xe'] = self.original['0xa'] | {'address': '0xe', 'pid': 44,
                                                              'workspace': {'id': 0, 'name': stage_ws}}
            return Mock(poll=lambda: 0)

        with patch.object(setup.DesktopApps, 'launch', side_effect=launch), patch.object(setup, 'Opening'):
            flow.apply(plan)

        start = self.ipc.stage_actions[0]
        self.assertNotIn(' slot ', start)
        self.assertNotIn(' box ', start)
        self.assertIn(' class app-0xa', start)

    def test_desktop_apps_only_fast_path_preserves_precedence_hidden_mask_and_subdirs(self):
        sys_dir = self.root / 'system/applications'
        sys_dir.mkdir(parents=True, exist_ok=True)
        (sys_dir / 'a.desktop').write_text('[Desktop Entry]\nType=Application\nName=System A\nExec=sys\n')
        (sys_dir / 'hide.desktop').write_text('[Desktop Entry]\nType=Application\nName=Visible\nExec=sys\n')
        (self.root / 'data/applications/hide.desktop').write_text(
            '[Desktop Entry]\nType=Application\nName=Hidden\nHidden=true\nExec=user\n')
        nested = self.root / 'data/applications/sub/tool.desktop'
        nested.parent.mkdir(parents=True, exist_ok=True)
        nested.write_text('[Desktop Entry]\nType=Application\nName=Nested Tool\nExec=tool\n')
        fast = setup.DesktopApps(self.ipc.env, only={'a.desktop', 'hide.desktop'})
        self.assertEqual(set(fast.apps), {'a.desktop'})
        self.assertEqual(fast.apps['a.desktop'].name, 'App a')
        nested_fast = setup.DesktopApps(self.ipc.env, only={'sub-tool.desktop', 'a.desktop'})
        self.assertEqual(set(nested_fast.apps), {'a.desktop', 'sub-tool.desktop'})
        self.assertEqual(nested_fast.apps['sub-tool.desktop'].name, 'Nested Tool')

    def test_hyprctl_direct_socket_and_hyprland_events_wakeup(self):
        sig = 'unit-sock-test'
        sock_dir = self.root / 'hypr' / sig
        sock_dir.mkdir(parents=True)
        cmd_sock = sock_dir / '.socket.sock'
        evt_sock = sock_dir / '.socket2.sock'
        received = []
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(str(cmd_sock))
        srv.listen(8)
        self.addCleanup(srv.close)

        def serve_cmd():
            for reply in (b'{"stage":true}', b'ok: one\n\n\nok: two', b'error: nope'):
                conn, _ = srv.accept()
                received.append(conn.recv(4096))
                conn.sendall(reply)
                conn.close()

        thread = threading.Thread(target=serve_cmd, daemon=True)
        thread.start()
        env = {'PATH': '/usr/bin:/bin', 'XDG_RUNTIME_DIR': str(self.root), 'HYPRLAND_INSTANCE_SIGNATURE': sig}
        # The socket is used only when hyprctl is the system binary. CI runners have
        # no Hyprland, so the test names it there instead of finding it on PATH.
        real_which = shutil.which
        which = patch('shutil.which', side_effect=lambda name, *args, **kwargs:
                      '/usr/bin/hyprctl' if name == 'hyprctl' else real_which(name, *args, **kwargs))
        which.start()
        self.addCleanup(which.stop)
        ipc = setup.Hyprctl(env)
        self.assertEqual(ipc.status(), {'stage': True})
        self.assertEqual(ipc.batch(['hyprflip status', 'dispatch pass']), ['ok: one', 'ok: two'])
        with self.assertRaisesRegex(setup.SetupError, 'nope'):
            ipc.action('flip')
        thread.join(timeout=2)
        self.assertEqual(received, [
            b'/hyprflip status',
            b'[[BATCH]]hyprflip status ; dispatch pass',
            b'/hyprflip flip',
        ])

        # Event socket wakes select() in milliseconds instead of sleeping the full timeout.
        esrv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        esrv.bind(str(evt_sock))
        esrv.listen(2)
        self.addCleanup(esrv.close)

        def send_event():
            conn, _ = esrv.accept()
            time.sleep(0.02)
            conn.sendall(b'openwindow>>abc,special:stage,foot,Foot\n')
            conn.close()

        ethread = threading.Thread(target=send_event, daemon=True)
        ethread.start()
        t0 = time.monotonic()
        with setup.hyprland_events(env) as wait_event:
            wait_event(1.0)
        elapsed = time.monotonic() - t0
        ethread.join(timeout=2)
        self.assertLess(elapsed, 0.35)


class StageQuietIPC(QuietIPC):
    """QuietIPC extended with stage, stage_cover, on <ws>, reveal and stage <token>."""
    def __init__(self):
        super().__init__()
        self.stages = {}
        self.ended_stages = []
        self.snapshot.update(restore_cover=True, card_owner=True, container_max_faces=6,
                             stage=True, stage_cover=True, reveal_ready=True, stage_workspaces=[])

    def start_stage(self, token, workspace):
        self.stages[token] = workspace
        self.snapshot['stage_workspaces'] = list(dict.fromkeys(self.stages.values()))

    def end_stage(self, token):
        self.stages.pop(token, None)
        self.ended_stages.append(token)
        self.snapshot['stage_workspaces'] = list(dict.fromkeys(self.stages.values()))

    def restore(self, words):
        if self.refuse: return False, self.refuse
        usage = 'Use restore [quiet] <tiled|floating> <active> <unfolded> <x> <y> <w> <h> front ... back ...'
        faces, layouts, side = [], [], None
        cover, owner, on_ws, reveal, stage_token = None, None, None, False, None
        try:
            mode, active, unfolded = words[0], int(words[1]), int(words[2])
            rest = iter(words[7:])
            for token in rest:
                if token in ('front', 'back', 'face'):
                    faces.append([]); layouts.append(dict(axis=next(rest), focused=next(rest), ratios=[]))
                    side = len(faces) - 1
                    continue
                if token == 'name':
                    next(rest); next(rest)
                    continue
                if token == 'cover':
                    cover, side = next(rest), None
                    continue
                if token == 'owner':
                    if self.snapshot.get('card_owner') is not True: return False, usage
                    owner, side = next(rest), None
                    continue
                if token == 'on':
                    on_ws, side = int(next(rest)), None
                    continue
                if token == 'reveal':
                    reveal, side = True, None
                    continue
                if token == 'stage':
                    stage_token, side = next(rest), None
                    continue
                address, ratio = token.split(':')
                faces[side].append(address); layouts[side]['ratios'].append(float(ratio))
        except (IndexError, StopIteration, TypeError, ValueError):
            return False, usage
        if mode not in ('tiled', 'floating') or not 0 <= active < max(len(faces), 2): return False, usage
        if cover is not None:
            if reveal: return False, 'A covered card does not take reveal.'
            if mode != 'tiled': return False, 'A covered card is restored tiled.'
        if len(faces) < (1 if cover else 2) or not all(faces): return False, 'A card needs apps on both faces.'
        members = [a for face in faces for a in face]
        if any(a not in self.clients or self.clients[a]['fullscreen'] for a in members):
            return False, 'Those apps are gone or no longer fit; they stay open as separate windows.'
        stage_ws_names = set(self.stages.values())
        if cover is not None:
            if cover not in self.clients: return False, f'No window has address {cover}.'
            if self.clients[cover]['workspace']['id'] < 0:
                return False, 'Bring the card back from its special workspace before covering it.'
            cover_ws = self.clients[cover]['workspace']
            if on_ws is not None and cover_ws['id'] != on_ws:
                return False, "Move the window to the card's workspace before covering the card with it."
            if stage_token is not None or on_ws is not None:
                for addr in members:
                    ws = self.clients[addr]['workspace']
                    if ws['id'] < 0 and ws['name'] not in stage_ws_names:
                        return False, 'Unhide the parked app before assembling this card.'
                for addr in members:
                    self.clients[addr]['workspace'] = deepcopy(cover_ws)
            else:
                if any(self.clients[a]['workspace']['id'] != cover_ws['id'] for a in members):
                    return False, "Move the window to the card's workspace before covering the card with it."
        elif on_ws is not None:
            for addr in members:
                ws = self.clients[addr]['workspace']
                if ws['id'] < 0 and ws['name'] not in stage_ws_names:
                    return False, 'Unhide the parked app before assembling this card.'
            for addr in members:
                self.clients[addr]['workspace'] = {'id': on_ws, 'name': str(on_ws)}
        elif len({self.clients[a]['workspace']['id'] for a in members}) > 1:
            return False, 'Those apps are gone or no longer fit; they stay open as separate windows.'
        self.add_card(faces, active, layouts, unfolded=bool(unfolded), floating=mode == 'floating', cover=cover, owner=owner)
        if stage_token is not None:
            self.end_stage(stage_token)
        return True, 'ok'


class UnattendedStageTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(); self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        runtime = self.root / 'runtime'; runtime.mkdir(mode=0o700)
        self.env = dict(HYPRLAND_INSTANCE_SIGNATURE='stage-unattended', XDG_RUNTIME_DIR=str(runtime),
                        XDG_STATE_HOME=str(self.root / 'state'), XDG_DATA_HOME=str(self.root / 'data'),
                        XDG_DATA_DIRS=str(self.root / 'system'), HOME=str(self.root / 'home'))
        self.ipc = StageQuietIPC()
        self.ipc.env = self.env
        for addr, cls in (('0xa', 'herdr'), ('0xb', 'app-b'), ('0xc', 'app-c'), ('0xd', 'app-d')):
            self.ipc.clients[addr].update({'class': cls, 'initialClass': cls})

    def send(self, action, **fields):
        reply, _ = control.run_unattended(json.dumps({'protocol': 1, 'action': action, **fields}), self.ipc, self.env)
        return reply

    def recipe_one(self):
        return {'active': 0, 'faces': [{'axis': 'vertical', 'ratios': [0.5, 0.5], 'focus': 0, 'apps': [
            {'class': 'app-b', 'initial_class': 'app-b', 'title': '', 'label': 'App B'},
            {'class': 'app-c', 'initial_class': 'app-c', 'title': '', 'label': 'App C'},
        ]}]}

    def recipe_two(self):
        return {'active': 0, 'faces': [
            {'axis': 'horizontal', 'ratios': [1.0], 'focus': 0, 'apps': [
                {'class': 'app-b', 'initial_class': 'app-b', 'title': '', 'label': 'App B'},
            ]},
            {'axis': 'horizontal', 'ratios': [1.0], 'focus': 0, 'apps': [
                {'class': 'app-c', 'initial_class': 'app-c', 'title': '', 'label': 'App C'},
            ]},
        ]}

    def test_capabilities_advertises_stage_and_stage_cover(self):
        reply = self.send('capabilities')
        self.assertTrue(reply['ok'])
        self.assertTrue(reply['stage'])
        self.assertTrue(reply['stage_cover'])
        self.ipc.snapshot['stage_cover'] = False
        reply = self.send('capabilities')
        self.assertTrue(reply['stage'])
        self.assertFalse(reply['stage_cover'])

    def test_unattended_open_behind_cover_with_stage_token_pulls_staged_apps_atomically(self):
        stage_ws = 'special:omarelay-stage-1'
        self.ipc.start_stage('tok_behind_1', stage_ws)
        for addr in ('0xb', '0xc'):
            self.ipc.clients[addr].update(floating=True, workspace={'id': -99, 'name': stage_ws})
        # 1-face behind cover: no moves, no tile calls on staged floats, stage ended atomically.
        reply = self.send('open', recipe=self.recipe_one(), workspace=2, bind=['0xb', '0xc'],
                          cover='0xa', launch=False, owner='OmaRelay', stage_token='tok_behind_1')
        self.assertTrue(reply['ok'], reply)
        self.assertEqual(reply['result'], 'opened')
        batches = [m[1] for m in self.ipc.mutations if m[0] == 'batch']
        self.assertEqual(len(batches), 1)
        self.assertEqual(len(batches[0]), 1)
        self.assertTrue(batches[0][0].endswith(' owner OmaRelay cover 0xa stage tok_behind_1'), batches[0])
        self.assertFalse(any(m[0] in ('move', 'tile') for m in self.ipc.mutations), self.ipc.mutations)
        self.assertEqual(self.ipc.ended_stages, ['tok_behind_1'])
        card = self.ipc.snapshot['containers'][0]
        self.assertEqual((card['faces'], card['cover'], card['covered'], card['owner']),
                         ([['0xb', '0xc']], '0xa', True, 'OmaRelay'))

    def test_unattended_open_behind_cover_two_faces_and_mixed_parked_and_staged(self):
        stage_ws = 'special:omarelay-stage-2'
        self.ipc.start_stage('tok_behind_2', stage_ws)
        # 0xb is parked on a non-stage special workspace; 0xc is staged floating on stage_ws.
        self.ipc.clients['0xb'].update(floating=False, workspace={'id': -98, 'name': 'special:park'})
        self.ipc.clients['0xc'].update(floating=True, workspace={'id': -99, 'name': stage_ws})
        reply = self.send('open', recipe=self.recipe_two(), workspace=2, bind=['0xb', '0xc'],
                          cover='0xa', launch=False, stage_token='tok_behind_2')
        self.assertTrue(reply['ok'], reply)
        batches = [m[1] for m in self.ipc.mutations if m[0] == 'batch']
        self.assertEqual(len(batches), 1)
        # Only non-stage parked 0xb moves beforehand; staged 0xc is pulled atomically without move or tile.
        self.assertEqual(len(batches[0]), 2, batches[0])
        self.assertIn('address:0xb', batches[0][0])
        self.assertTrue(batches[0][1].endswith(' cover 0xa stage tok_behind_2'), batches[0][1])
        self.assertFalse(any(m[0] == 'tile' for m in self.ipc.mutations), self.ipc.mutations)
        self.assertEqual(self.ipc.ended_stages, ['tok_behind_2'])
        card = self.ipc.snapshot['containers'][0]
        self.assertEqual((card['faces'], card['cover'], card['covered']), ([['0xb'], ['0xc']], '0xa', True))

    def test_unattended_open_behind_cover_falls_back_without_stage_cover_capability(self):
        del self.ipc.snapshot['stage_cover']
        stage_ws = 'special:omarelay-stage-old'
        self.ipc.start_stage('tok_old', stage_ws)
        for addr in ('0xb', '0xc'):
            self.ipc.clients[addr].update(floating=False, workspace={'id': -99, 'name': stage_ws})
        reply = self.send('open', recipe=self.recipe_one(), workspace=2, bind=['0xb', '0xc'],
                          cover='0xa', launch=False, stage_token='tok_old')
        self.assertTrue(reply['ok'], reply)
        batches = [m[1] for m in self.ipc.mutations if m[0] == 'batch']
        self.assertEqual(len(batches[0]), 3, batches[0])
        self.assertTrue(batches[0][-1].endswith(' cover 0xa'), batches[0][-1])
        self.assertNotIn(' stage ', batches[0][-1])
        self.assertEqual(self.ipc.ended_stages, [])

    def test_unattended_open_beside_with_stage_token_and_reveal(self):
        stage_ws = 'special:omarelay-stage-beside'
        self.ipc.start_stage('tok_beside', stage_ws)
        for addr in ('0xb', '0xc'):
            self.ipc.clients[addr].update(floating=True, workspace={'id': -99, 'name': stage_ws})
        reply = self.send('open', recipe=self.recipe_two(), workspace=2, bind=['0xb', '0xc'],
                          launch=False, stage_token='tok_beside', reveal=True)
        self.assertTrue(reply['ok'], reply)
        self.assertEqual(reply['result'], 'opened')
        batches = [m[1] for m in self.ipc.mutations if m[0] == 'batch']
        self.assertEqual(len(batches), 1)
        self.assertEqual(len(batches[0]), 1)
        self.assertTrue(batches[0][0].endswith(' on 2 reveal stage tok_beside'), batches[0][0])
        self.assertFalse(any(m[0] in ('move', 'tile') for m in self.ipc.mutations), self.ipc.mutations)
        self.assertEqual(self.ipc.ended_stages, ['tok_beside'])
        card = self.ipc.snapshot['containers'][0]
        self.assertEqual((card['faces'], card['workspace']['id']), ([['0xb'], ['0xc']], 2))

    def test_unattended_open_beside_with_stage_token_without_reveal(self):
        stage_ws = 'special:omarelay-stage-quiet'
        self.ipc.start_stage('tok_quiet', stage_ws)
        for addr in ('0xb', '0xc'):
            self.ipc.clients[addr].update(floating=True, workspace={'id': -99, 'name': stage_ws})
        reply = self.send('open', recipe=self.recipe_two(), workspace=2, bind=['0xb', '0xc'],
                          launch=False, stage_token='tok_quiet')
        self.assertTrue(reply['ok'], reply)
        batches = [m[1] for m in self.ipc.mutations if m[0] == 'batch']
        self.assertEqual(len(batches[0]), 1)
        self.assertTrue(batches[0][0].endswith(' on 2 stage tok_quiet'), batches[0][0])
        self.assertNotIn(' reveal', batches[0][0])

    def test_unattended_open_rejects_invalid_stage_token_and_reveal_combinations(self):
        for bad in (
            dict(cover='0xa', reveal=True),
            dict(tiles=True, stage_token='tok_1'),
            dict(tiles=True, reveal=True),
            dict(stage_token='bad token'),
            dict(stage_token=''),
            dict(reveal='yes'),
        ):
            with self.subTest(bad=bad):
                reply = self.send('open', recipe=self.recipe_two(), workspace=2, bind=['0xb', '0xc'],
                                  launch=False, **bad)
                self.assertEqual((reply['ok'], reply['code']), (False, 'invalid_request'))
        self.assertEqual(self.ipc.mutations, [])


if __name__ == '__main__':
    unittest.main()
