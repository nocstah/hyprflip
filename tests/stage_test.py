"""Hidden card assembly: staging rules lifecycle, cross-workspace restore and repair."""
from copy import deepcopy
import os
from pathlib import Path
import socket
import tempfile
import threading
import time
import unittest
from unittest.mock import Mock, patch

from edit_test import CardIPC
from repair_test import RepairIPC
from saved_test import Menu
from setup_test import setup, window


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
        with self.assertRaises(setup.SetupError):
            setup.Setup.restore_line(arrangement, [0, 0, 800, 600], False, cover='0xc', on_workspace=3)
        with self.assertRaises(setup.SetupError):
            setup.Setup.restore_line(arrangement, [0, 0, 800, 600], False, cover='0xc', reveal=True)
        with self.assertRaises(setup.SetupError):
            setup.Setup.restore_line(arrangement, [0, 0, 800, 600], False, cover='0xc', stage_token='tok')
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


if __name__ == '__main__':
    unittest.main()
