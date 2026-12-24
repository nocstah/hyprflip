#!/usr/bin/env python3
"""Regression tests for security, hardening, lifecycle bugs, and efficiency fixes."""
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
import card_restore
import control
import release
import shortcuts
import showcase
import showcase_panes
import workflow as w

LUA = shutil.which('lua') or shutil.which('lua5.4')


def _load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class EmptyXdgFallbackTest(unittest.TestCase):
    def test_empty_xdg_env_vars_fall_back_to_home(self):
        with tempfile.TemporaryDirectory() as tmp:
            home = Path(tmp) / 'home'
            home.mkdir()
            env = {
                'HOME': str(home),
                'XDG_STATE_HOME': '',
                'XDG_CONFIG_HOME': '',
                'XDG_DATA_HOME': '',
                'XDG_DATA_DIRS': '',
            }
            store = w.RecipeStore(env)
            self.assertEqual(store.root, home / '.local/state/hyprflip')
            self.assertEqual(store.path, home / '.local/state/hyprflip/cards.json')

            ipc = w.Hyprctl(env)
            self.assertEqual(ipc._state_root(), home / '.local/state/hyprflip')
            self.assertEqual(shortcuts.path(ipc), home / '.local/state/hyprflip/shortcuts')

            # RecipeStore.valid_path must still protect the real library when XDG_STATE_HOME="".
            store.root.mkdir(parents=True, exist_ok=True, mode=0o700)
            self.assertFalse(w.RecipeStore.valid_path(str(store.path), env))
            self.assertFalse(w.RecipeStore.valid_path(str(store.root / 'other.json'), env))

            # DesktopApps falls back to $HOME/.local/share when XDG_DATA_HOME is empty.
            app_dir = home / '.local/share/applications'
            app_dir.mkdir(parents=True)
            (app_dir / 'demo.desktop').write_text(
                '[Desktop Entry]\nType=Application\nName=Demo\nExec=/usr/bin/true\nStartupWMClass=demo-cls\n'
            )
            apps = w.DesktopApps(env)
            self.assertIn('demo.desktop', apps.apps)


class SocketAndBatchHardeningTest(unittest.TestCase):
    def _serve_once(self, sock_path, payload_bytes):
        ready = threading.Event()

        def server():
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as srv:
                srv.bind(str(sock_path))
                srv.listen(1)
                ready.set()
                conn, _ = srv.accept()
                with conn:
                    conn.recv(4096)
                    if payload_bytes:
                        conn.sendall(payload_bytes)

        thread = threading.Thread(target=server, daemon=True)
        thread.start()
        ready.wait(timeout=3)
        return thread

    def test_send_socket_rejects_empty_eof(self):
        with tempfile.TemporaryDirectory(dir='/tmp', prefix='hfs-') as tmp:
            sock = Path(tmp) / 's.sock'
            t = self._serve_once(sock, b'')
            with self.assertRaises(w.SetupError):
                w.Hyprctl._send_socket(str(sock), '/hyprflip status', timeout=2)
            t.join(timeout=2)

    def test_call_rejects_unknown_request_and_invalid_dispatcher(self):
        ipc = w.Hyprctl({'PATH': '/usr/bin:/bin'})
        with patch.object(w.subprocess, 'run',
                          return_value=subprocess.CompletedProcess([], 0, 'unknown request\n', '')):
            with self.assertRaises(w.CoreUnavailable):
                ipc.action('flip')
            with self.assertRaises(w.SetupError):
                ipc.call('dispatch', 'bogus')
        with patch.object(w.subprocess, 'run',
                          return_value=subprocess.CompletedProcess([], 0, 'Invalid dispatcher\n', '')):
            with self.assertRaises(w.SetupError):
                ipc.call('dispatch', 'bogus')

    def test_batch_rejects_control_chars_and_empty_output(self):
        ipc = w.Hyprctl({'PATH': '/usr/bin:/bin'})
        for bad in (['hyprflip flip\x00extra'], ['hyprflip flip\nhyprflip unpair'], ['hyprflip flip\rfoo']):
            with self.subTest(bad=bad), self.assertRaises(w.SetupError):
                ipc.batch(bad)
        with patch.object(w.subprocess, 'run', return_value=subprocess.CompletedProcess([], 0, '', '')):
            with self.assertRaises(w.SetupError):
                ipc.batch(['hyprflip status'])


class RecipeStoreHardeningTest(unittest.TestCase):
    def _recipe(self):
        return {
            'faces': [
                {'apps': [{'class': 'a', 'initial_class': 'a', 'title': '', 'label': 'A'}],
                 'axis': 'horizontal', 'ratios': [1.0], 'focus': 0},
                {'apps': [{'class': 'b', 'initial_class': 'b', 'title': '', 'label': 'B'}],
                 'axis': 'horizontal', 'ratios': [1.0], 'focus': 0},
            ],
            'active': 0,
        }

    def test_validate_rejects_unknown_keys(self):
        bad_top = self._recipe() | {'extra': 1}
        bad_face = self._recipe()
        bad_face['faces'][0]['extra'] = 'x'
        bad_app = self._recipe()
        bad_app['faces'][0]['apps'][0]['extra'] = 'x'
        for candidate in (bad_top, bad_face, bad_app):
            with self.assertRaises(ValueError):
                w.RecipeStore.validate(candidate)

    def test_change_refuses_symlink_lock_and_symlink_store(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            root.chmod(0o700)
            target = root / 'victim'
            target.write_text('keep')
            store_path = root / 'cards.json'
            (root / 'cards.lock').symlink_to(target)
            store = w.RecipeStore(path=str(store_path), titles=False)
            with self.assertRaises(w.SetupError):
                store.change({'Test': None}, {'Test': self._recipe()})
            self.assertEqual(target.read_text(), 'keep')

            (root / 'cards.lock').unlink()
            store_path.symlink_to(target)
            with self.assertRaises(w.SetupError):
                store.read()

    def test_change_refuses_oversized_write(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            root.chmod(0o700)
            store = w.RecipeStore(path=str(root / 'cards.json'), titles=False)
            store.change({'Small': None}, {'Small': self._recipe()})
            before = store.path.read_bytes()
            big = self._recipe()
            # 2 faces * 5 apps * 3 fields * 512 bytes = ~15 KB per card -> 80 cards > 1 MiB.
            pad = 'x' * 500
            big_app = {'class': pad, 'initial_class': pad, 'title': '', 'label': pad}
            big['faces'] = [
                {'apps': [dict(big_app) for _ in range(5)], 'axis': 'horizontal', 'ratios': [0.2] * 5, 'focus': 0}
                for _ in range(8)
            ]
            # 16 cards * ~65 KB > 1 MiB.
            expected = {f'Card{i}': None for i in range(25)}
            replacements = {f'Card{i}': big for i in range(25)}
            with self.assertRaises(w.SetupError):
                store.change(expected, replacements)
            self.assertEqual(store.path.read_bytes(), before)


class RequestAndDesktopAppsTest(unittest.TestCase):
    def test_request_check_treats_missing_file_as_cancelled(self):
        with tempfile.TemporaryDirectory() as tmp:
            req = w.Request(Path(tmp), 'inst')
            req.start()
            req.current.unlink()
            with self.assertRaises(w.Cancelled):
                req.check()

    def test_desktop_apps_unhashed_refuses_launch_and_indexed_infer(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            apps_dir = root / 'data/applications'
            apps_dir.mkdir(parents=True)
            (apps_dir / 'foo.desktop').write_text(
                '[Desktop Entry]\nType=Application\nName=Foo App\nExec=/usr/bin/true\nStartupWMClass=FooWM\nIcon=foo-icon\n'
            )
            env = {'HOME': str(root), 'XDG_DATA_HOME': str(root / 'data'), 'XDG_DATA_DIRS': '/nonexistent'}
            fast = w.DesktopApps(env, hash_files=False)
            entry = fast.infer({'class': 'FooWM', 'initial_class': '', 'label': 'Other'})
            self.assertIsNotNone(entry)
            self.assertEqual(entry.icon, 'foo-icon')
            self.assertEqual(entry.digest, '')
            with self.assertRaises(w.SetupError):
                fast.launch(entry)


class Hyprland057StagingTest(unittest.TestCase):
    """H1: Hyprland 0.57 omits workspace.id on special workspaces, so windows() sets id=0."""

    def test_unattended_open_recognizes_staged_window_with_id_zero(self):
        from unattended_test import QuietIPC

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            store_dir = root / 'caller'
            store_dir.mkdir(mode=0o700)
            runtime = root / 'runtime'
            runtime.mkdir(mode=0o700)
            env = {
                'HOME': str(root),
                'XDG_RUNTIME_DIR': str(runtime),
                'XDG_STATE_HOME': str(root / 'state'),
                'XDG_DATA_HOME': str(root / 'data'),
                'XDG_DATA_DIRS': '/nonexistent',
                'HYPRLAND_INSTANCE_SIGNATURE': 'stage-057-test',
            }
            ipc = QuietIPC()
            ipc.env = env
            ipc.snapshot.update(stage=True, stage_workspaces=['special:hyprflip-stage-abc'])
            # Put 0xb on the special staging workspace with id=0 (Hyprland 0.57) and floating=True.
            ipc.clients['0xb']['workspace'] = {'id': 0, 'name': 'special:hyprflip-stage-abc'}
            ipc.clients['0xb']['floating'] = True
            ipc.clients['0xc']['workspace'] = {'id': 2, 'name': '2'}
            ipc.clients['0xc']['floating'] = False

            recipe = {
                'faces': [
                    {'apps': [{'class': ipc.clients['0xb']['class'],
                               'initial_class': ipc.clients['0xb'].get('initialClass', ipc.clients['0xb']['class']),
                               'title': '', 'label': 'B'}], 'axis': 'horizontal', 'ratios': [1.0], 'focus': 0},
                    {'apps': [{'class': ipc.clients['0xc']['class'],
                               'initial_class': ipc.clients['0xc'].get('initialClass', ipc.clients['0xc']['class']),
                               'title': '', 'label': 'C'}], 'axis': 'horizontal', 'ratios': [1.0], 'focus': 0},
                ],
                'active': 0,
            }
            seen_batches = []
            orig_batch = ipc.batch

            def capture_batch(commands):
                seen_batches.append(list(commands))
                # Pretend core assembled staged window atomically.
                ipc.clients['0xb']['workspace'] = {'id': 2, 'name': '2'}
                ipc.clients['0xb']['floating'] = False
                ipc.add_card([['0xb'], ['0xc']], active=0)
                return ['ok: ok']

            ipc.batch = capture_batch
            flow = w.Unattended(ipc, None)
            result = flow.open(
                {'recipe': recipe, 'workspace': 2, 'bind': ['0xb', '0xc'],
                 'stage_token': 'abc123', 'focus': '0xa', 'launch': False},
                cancelled=lambda: False,
            )
            self.assertEqual(result['result'], 'opened')
            # 0xb must NOT have been tiled or moved via separate move_command before restore_line.
            self.assertFalse(any(entry[0] == 'tile' and entry[1] == '0xb' for entry in ipc.log))
            self.assertEqual(len(seen_batches), 1)
            self.assertEqual(len(seen_batches[0]), 1)
            self.assertIn('stage abc123', seen_batches[0][0])


class ControlHardeningTest(unittest.TestCase):
    def test_channel_pump_catches_recursion_error(self):
        r_fd, w_fd = os.pipe()
        try:
            nested = b'[' * 2000 + b']' * 2000 + b'\n'
            os.write(w_fd, nested)
            with os.fdopen(r_fd, 'rb', buffering=0) as reader:
                ch = control.Channel(source=reader, output=io.StringIO())
                with self.assertRaises(w.SetupError):
                    ch.pump(timeout=1)
        finally:
            os.close(w_fd)

    def test_accent_validates_bool_before_color_and_rolls_back_color(self):
        from panel_control_test import PanelControlTest
        # Minimal fake IPC to verify validation order and rollback.
        saved = []

        class FakeIPC:
            env = {'HYPRLAND_INSTANCE_SIGNATURE': 'sig'}
            accent_color = '#112233'
            fail_ring = False

            def windows(self):
                return {'0xa': {'address': '0xa', 'pid': 1, 'class': 'foot', 'initialClass': 'foot',
                                'title': 't', 'workspace': {'id': 1, 'name': '1'}, 'floating': False,
                                'mapped': True, 'grouped': [], 'fullscreen': False, 'hidden': False}}

            def data(self, *args):
                if args == ('-j', 'activewindow'): return {'address': '0xa'}
                if args == ('-j', 'activeworkspace'): return {'id': 1}
                return {}

            def status(self):
                return {'accent_color': self.accent_color, 'accent_ring': False}

            def save_accent_color(self, color):
                saved.append(('color', color))
                self.accent_color = color

            def save_accent_ring(self, enabled):
                saved.append(('ring', enabled))
                if self.fail_ring:
                    raise w.SetupError('ring failed')

        class DummyChannel:
            def handoff(self): pass

        class DummyReq:
            def exclusive(self): return control.nullcontext()
            def check(self): pass

        ipc = FakeIPC()
        ctx = control.context(ipc)
        menu = control.PanelMenu(DummyChannel(), DummyReq())
        # Non-bool enabled must fail BEFORE save_accent_color is called.
        with self.assertRaises(w.SetupError):
            control.run_operation(ipc, {'protocol': 1, 'action': 'accent', 'context': ctx,
                                        'enabled': 'yes', 'color': '#AABBCC'}, menu)
        self.assertEqual(saved, [])

        # If save_accent_ring fails, accent_color must roll back to #112233.
        ipc.fail_ring = True
        with self.assertRaises(w.SetupError):
            control.run_operation(ipc, {'protocol': 1, 'action': 'accent', 'context': ctx,
                                        'enabled': True, 'color': '#AABBCC'}, menu)
        self.assertEqual(saved, [('color', '#AABBCC'), ('ring', True), ('color', '#112233')])
        self.assertEqual(ipc.accent_color, '#112233')

    def test_shortcuts_read_catches_invalid_utf8(self):
        with tempfile.TemporaryDirectory() as tmp:
            env = {'XDG_STATE_HOME': tmp}
            loc = Path(tmp) / 'hyprflip/shortcuts'
            loc.parent.mkdir(parents=True)
            loc.write_bytes(b'\xff\xfe\xfd')
            with self.assertRaises(w.SetupError):
                shortcuts.read(w.Hyprctl(env))


class ShowcaseHardeningTest(unittest.TestCase):
    def test_strip_hash_and_border_reject_injection(self):
        self.assertEqual(showcase.strip_hash('#aabbcc'), 'aabbcc')
        self.assertEqual(showcase.strip_hash('zzzzzz'), '161925')
        self.assertEqual(showcase.strip_hash('112233"); os.execute("id'), '161925')
        border = showcase.parse_hypr_border_lua('rgba(11223344)");os.execute("pwn") 45deg', 'rgba(7aa2f7ee)')
        self.assertEqual(border, '"rgba(7aa2f7ee)"')
        self.assertEqual(
            showcase.parse_hypr_border_lua('rgba(11223344) rgb(aabbcc) 45deg', 'rgba(7aa2f7ee)'),
            '{ colors = { "rgba(11223344)", "rgb(aabbcc)" }, angle = 45 }',
        )

    def test_qml_and_foot_escape_malicious_inputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            wp = root / 'bg" ; Qt.quit() ; ".png'
            wp.write_bytes(b'png')
            qml = root / 'wallpaper.qml'
            showcase.write_wallpaper_qml(qml, wp, '#112233"; Qt.quit(); //')
            text = qml.read_text()
            self.assertIn('color: "#161925"', text)
            self.assertNotIn('Qt.quit()', text)

            foot = root / 'foot.ini'
            theme = {
                'palette': dict(showcase.DEFAULT_PALETTE, background='nothex\n[evil]\ncmd=1'),
                'foot_theme': None,
                'font_family': 'Mono\n[evil]\nshell=/bin/sh',
            }
            showcase.write_foot_config(foot, theme, 12.0, (8, 8), 0.8)
            ini = foot.read_text()
            self.assertNotIn('\n[evil]\n', ini)
            self.assertIn('background=161925', ini)

    def test_fastfetch_handles_null_memory_and_uptime(self):
        fake_json = json.dumps([
            {'type': 'Memory', 'result': {'used': None, 'total': None}},
            {'type': 'Uptime', 'result': {'uptime': None}},
        ])
        with patch.object(showcase_panes.subprocess, 'run',
                          return_value=subprocess.CompletedProcess([], 0, fake_json, '')):
            info = showcase_panes.probe_fastfetch('Test')
            self.assertEqual(info['theme'], 'Test')


class CardRestoreAndReleaseTest(unittest.TestCase):
    def test_setup_apply_reserved_rollback_survives_status_failure(self):
        from unattended_test import QuietIPC
        ipc = QuietIPC()
        # Move 0xb from workspace 3 and float it; make focused() fail and then fail status() in rollback.
        ipc.clients['0xb']['workspace'] = {'id': 3, 'name': '3'}
        ipc.clients['0xb']['floating'] = True
        ipc.snapshot['workspace_protection'] = True
        ipc.snapshot['native_cards'] = True
        ipc.snapshot['card_ungroup'] = False
        orig_status = ipc.status
        state = {'fail_next_status': False}

        def failing_focused(*ops):
            state['fail_next_status'] = True
            raise w.SetupError('card refused')

        def flaky_status():
            if state['fail_next_status']:
                state['fail_next_status'] = False
                raise w.SetupError('status hiccup')
            return orig_status()

        ipc.focused = failing_focused
        ipc.status = flaky_status
        flow = w.Setup(ipc, w.NoMenu())
        selected = {'0xa': dict(ipc.clients['0xa']), '0xb': dict(ipc.clients['0xb'])}
        with self.assertRaises(w.SetupError):
            flow.apply_reserved(selected)
        # Even though status() failed during rollback, 0xb was still moved back to workspace 3 and re-floated.
        self.assertEqual(ipc.clients['0xb']['workspace']['id'], 3)
        self.assertTrue(ipc.clients['0xb']['floating'])

    def test_install_rollback_reloads_old_plugin_even_if_unload_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            home = root / 'home'
            cfg = home / '.config/hypr'
            lib = home / '.local/lib/hyprflip'
            cfg.mkdir(parents=True)
            lib.mkdir(parents=True)
            (cfg / 'hyprland.lua').write_text('-- base\n')
            (lib / 'hyprflip.so').write_bytes(b'old-plugin')
            bin_dir = root / 'bin'
            bin_dir.mkdir()
            log = root / 'calls.log'
            # Fake hyprctl: already installed, unload succeeds on forward path, load fails on forward path,
            # then unload fails on rollback (because plugin is not loaded), and reload/load succeeds on rollback!
            (bin_dir / 'hyprctl').write_text(f'''#!{sys.executable} -I
import json, sys
args = sys.argv[1:]
with open({str(log)!r}, 'a') as f:
    f.write(' '.join(args) + '\\n')
if args == ['-j', 'binds']:
    print('[]')
elif args == ['-j', 'plugin', 'list']:
    lines = open({str(log)!r}).read().splitlines()
    unloaded = any(l.startswith('plugin unload') for l in lines)
    reloaded_back = sum(1 for l in lines[:-1] if l.startswith('plugin load')) >= 2
    print(json.dumps([] if (unloaded and not reloaded_back) else [{{"name": "hyprflip"}}]))
elif args == ['hyprflip', 'status']:
    print(json.dumps({{"version": "0.3.0", "pairs": [], "containers": []}}))
elif args == ['hyprflip', 'finish']:
    print('ok')
elif args == ['-j', 'activewindow']:
    print('{{}}')
elif args == ['-j', 'monitors']:
    print('[]')
elif args == ['-j', 'clients']:
    print('[]')
elif args[:2] == ['plugin', 'unload']:
    lines = open({str(log)!r}).read().splitlines()
    if sum(1 for l in lines if l.startswith('plugin unload')) == 1:
        print('ok')
    else:
        print('error: plugin not loaded')
        sys.exit(7)
elif args[:2] == ['plugin', 'load']:
    lines = open({str(log)!r}).read().splitlines()
    if sum(1 for l in lines if l.startswith('plugin load')) == 1:
        print('error: load failed')
        sys.exit(1)
    print('ok')
elif args == ['reload']:
    print('ok')
elif args == ['configerrors']:
    print('')
else:
    print('ok')
''')
            (bin_dir / 'hyprctl').chmod(0o755)
            env = {
                'HOME': str(home),
                'XDG_CONFIG_HOME': str(home / '.config'),
                'XDG_STATE_HOME': str(home / '.local/state'),
                'PATH': f'{bin_dir}:/usr/bin:/bin',
            }
            proc = subprocess.run([sys.executable, str(ROOT / 'scripts/install.py')],
                                  env=env, capture_output=True, text=True, timeout=15)
            self.assertNotEqual(proc.returncode, 0)
            calls = log.read_text().splitlines()
            # Rollback must have restored the old plugin file AND called reload + plugin load even though second unload failed!
            self.assertEqual((lib / 'hyprflip.so').read_bytes(), b'old-plugin')
            self.assertGreaterEqual(sum(1 for c in calls if c == 'reload'), 2, calls)
            self.assertGreaterEqual(sum(1 for c in calls if c.startswith('plugin load ')), 2, calls)

    def test_settle_raises_runtime_error_when_card_disappears(self):
        line = 'tiled 0 0 100 100 800 600 front horizontal 0xa 0xa:1 back horizontal 0xb 0xb:1'
        calls = {'status': 0}

        def fake_ctl(*args):
            if args == ('hyprflip', 'status'):
                calls['status'] += 1
                if calls['status'] == 1:
                    return json.dumps({'containers': [{'id': 1, 'faces': [['0xa'], ['0xb']], 'current': '0xa',
                                                       'box': [0, 0, 400, 600], 'workspace': {'id': 1, 'special': False}}]})
                return json.dumps({'containers': []})
            if args == ('-j', 'activewindow'):
                return json.dumps({'address': '0xa'})
            if args == ('-j', 'monitors'):
                return json.dumps([{'name': 'DP-1', 'focused': True,
                                    'activeWorkspace': {'id': 1, 'name': '1'}, 'specialWorkspace': {'name': ''}}])
            if args == ('-j', 'workspaces'):
                return json.dumps([{'id': 1, 'hasfullscreen': False}])
            return 'ok'

        with self.assertRaises(RuntimeError):
            card_restore.settle(line, ctl=fake_ctl)

    def test_release_beta_regex_respects_version_boundaries(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'CHANGELOG.md').write_text('## Unreleased\n\n- Change.\n')
            (root / 'TESTING.md').write_text('## 0.3.0-rc.3 checks\n\n- Tested.\n')
            (root / 'README.md').write_text('Try **0.3.0-rc.2 preview**.\n')
            (root / 'docs').mkdir()
            (root / 'docs/BETA.md').write_text(
                'Try [Hyprflip 0.3.0-rc.2](https://example/tag/v0.3.0-rc.2) not v0.3.0-rc.20.\n'
            )
            with patch.object(release, 'ROOT', root):
                edits = release.release_edits('0.3.0-rc.3', '0.3.0-rc.2', '2026-12-24', 'abc1234')
            beta_new = edits['docs/BETA.md'][1]
            self.assertIn('Hyprflip 0.3.0-rc.3', beta_new)
            self.assertIn('tag/v0.3.0-rc.3', beta_new)
            self.assertIn('v0.3.0-rc.20', beta_new)


@unittest.skipUnless(LUA, 'a Lua interpreter is needed')
class LuaHardeningTest(unittest.TestCase):
    def test_shortcuts_lua_handles_nil_bind_and_restores_on_configure_failure(self):
        driver = f'''
local fail_chord = "SUPER + CTRL + ALT + Z"
local active = {{}}
hl = {{bind = function(chord, cb, opts)
    if chord == fail_chord then return nil end
    local h = {{chord = chord, removed = false}}
    function h:remove() self.removed = true; active[self.chord] = nil end
    active[chord] = h
    return h
end}}
local M = dofile({str(ROOT / 'examples/shortcuts.lua')!r})
-- Bind when hl.bind returns nil must not crash on later unbind or rebind.
local h1 = M.bind(fail_chord, function() end, {{description = "Hyprflip: cancel pairing"}})
assert(h1 == nil)
M.unbind(fail_chord)
-- Configure onto a failing chord must restore previous chord and return false.
local h2 = M.bind("SUPER + CTRL + ALT + C", function() end, {{description = "Hyprflip: edit card"}})
assert(h2 ~= nil)
assert(M.configure("edit", 76, "Z") == false)
assert(active["SUPER + CTRL + ALT + C"] ~= nil, "previous binding not restored")
print("OK")
'''
        result = subprocess.run([LUA, '-'], input=driver, capture_output=True, text=True, timeout=10,
                                env={'XDG_STATE_HOME': '', 'HOME': '', 'PATH': '/usr/bin:/bin'})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), 'OK')

    def test_omachill_adapter_lua_handles_missing_runtime_dir_and_bad_hold_args(self):
        prep = _load_module('omachill_prepare', ROOT / 'integrations/omachill/prepare-source.py')
        # Minimal Omachill stub containing all anchor patterns expected by prepare().
        stub = '''
local TAG = "chillmode"
local AUTO, CONVERT, unloaded, in_auto = false, false, false, false
local function xy(v) return v[1] or 0, v[2] or 0 end
local function on_window() end
local function guarded(fn) fn() end
local function windows_on() return {} end
local function tile_members() return {} end
local function tile_out() end
local function any_chilled() return false end
local function chill_globals_push() end
local function chill_globals_pop() end
local function notify() end
local function focus_addr() end
local function tiled(w)
  if false then
    on_window(hl.dsp.window.resize, w, { x = g.w, y = g.h })
    on_window(hl.dsp.window.move, w, { x = g.x, y = g.y })
    local x, y = xy(w.at)
    local sw, sh = xy(w.size)
    local ix, iy = 0, 0
    local sw, sh = xy(o.size)
    tw, th = sw, sh
    local ox, oy = xy(o.at)
    local ow, oh = xy(o.size)
    cx, cy = ox, oy
        local ox, oy = xy(o.at)
        local ow, oh = xy(o.size)
      local x, y = xy(all[i].at)
      local w, h = xy(all[i].size)
  end
end
local function target_rect(w)
  local x, y = xy(w.at)
  local sw, sh = xy(w.size)
end
local function float_into(w, ws)
  on_window(hl.dsp.window.resize, w, { x = fw, y = fh })
  on_window(hl.dsp.window.move, w, { x = x, y = y })
end
local function adopt_dropped(w, geo)
end
local function place_chilled(w, ws)
    focus_addr(keep)
    hl.dispatch(hl.dsp.window.resize({
      window = "address:" .. keep,
      x = node.axis == "x" and px or gk.w,
      y = node.axis == "y" and px or gk.h,
    }))
end
local function chill(ws)
  if not win or not win.workspace or win.workspace.id ~= wsid then return end
end
local function toggle(selector)
  local off = #windows_on(ws, chilled) > 0
  if not AUTO or unloaded or in_auto or not ws or ws.special then return end
  if not CONVERT then return end
end
_G.chillmode = { toggle = toggle, state = state, hide = hide, restore = restore, }
'''
        generated = prep.prepare(stub)
        self.assertIn('math.max(1,', generated)
        test_lua = 'hl = { plugin = {} }\n' + generated + '''
assert(_G.chillmode.hold_workspace(0/0, 10) == false, "NaN workspace")
assert(_G.chillmode.hold_workspace(1.5, 10) == false, "fractional workspace")
assert(_G.chillmode.hold_workspace(2147483648, 10) == false, "overflow workspace")
assert(_G.chillmode.hold_workspace(1, 0/0) == false, "NaN seconds")
assert(_G.chillmode.hold_workspace(1, math.huge) == false, "Inf seconds")
assert(_G.chillmode.hold_workspace(1, 10) == true, "valid hold without XDG_RUNTIME_DIR")
print("OK")
'''
        result = subprocess.run([LUA, '-'], input=test_lua, capture_output=True, text=True, timeout=10,
                                env={'PATH': '/usr/bin:/bin'})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), 'OK')


if __name__ == '__main__':
    unittest.main()
