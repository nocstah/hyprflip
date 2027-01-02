"""Check selection, cancellation and stale-window protection without a desktop."""
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('hyprflip_setup', Path(__file__).resolve().parent.parent / 'scripts/workflow.py')
setup = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = setup
spec.loader.exec_module(setup)


def window(address, **overrides):
    return dict(address=address, pid=int(address, 16), **({'class': 'foot', 'title': 'Terminal',
                'workspace': {'id': 2, 'name': '2'}, 'floating': False, 'grouped': [],
                'fullscreen': 0, 'mapped': True, 'hidden': False, 'focusHistoryID': 1} | overrides))


class IPC:
    def __init__(self):
        self.clients = {a: window(a) for a in ('0xa', '0xb', '0xc')}
        self.snapshot = dict(containers=[], pairs=[], marked='0xc', container_provider=True, native_cards=True, container_max_panes=3)
        self.mutations = []

    def windows(self): return self.clients
    def status(self): return self.snapshot
    def data(self, *args):
        if args == ('-j', 'workspaces'): return [{'id': 2, 'tiledLayout': 'dwindle'}]
        if args == ('-j', 'activeworkspace'): return {'id': 2}
        raise AssertionError(args)
    def focus(self, address): self.mutations.append(('focus', address))
    def action(self, action): self.mutations.append(('action', action))
    def focused(self, *operations):
        for address, action in operations:
            self.focus(address); self.action(action)


class Picker:
    def __init__(self, *answers): self.answers, self.prompts = iter(answers), []
    def choose(self, prompt, choices):
        self.prompts.append((prompt, choices))
        answer = next(self.answers)
        if answer is None: raise setup.Cancelled()
        return answer


class SetupTest(unittest.TestCase):
    def test_invalid_target_or_action_is_rejected_before_any_focused_mutation(self):
        ipc = setup.Hyprctl()
        with patch.object(ipc, 'call') as call:
            for address, action in (('0xa"', 'mark'), ('0xb', 'attach sideways'),
                                    ('0xb', 'unpair(); os.execute("bad")')):
                with self.assertRaises(setup.SetupError):
                    ipc.focused(('0xa', 'mark'), (address, action))
            call.assert_not_called()

    def test_cancel_at_either_picker_does_not_touch_marks_focus_or_layout(self):
        for answers in ((None,), ('0xb', None)):
            ipc = IPC()
            with self.assertRaises(setup.Cancelled):
                setup.Setup(ipc, Picker(*answers)).prepare('0xa')
            self.assertEqual(ipc.mutations, [])
            self.assertEqual(ipc.snapshot['marked'], '0xc')

    def test_choose_one_or_two_reverse_windows_without_mutation(self):
        for last, expected in (('create', ['0xa', '0xb']), ('0xc', ['0xa', '0xb', '0xc'])):
            ipc, picker = IPC(), Picker('0xb', last)
            self.assertEqual(list(setup.Setup(ipc, picker).prepare('0xa')), expected)
            self.assertEqual(ipc.mutations, [])
            self.assertEqual(picker.prompts[1][1][0].value, 'create')

    def test_only_one_candidate_needs_one_choice(self):
        ipc = IPC()
        del ipc.clients['0xc']
        picker = Picker('0xb')
        self.assertEqual(list(setup.Setup(ipc, picker).prepare('0xa')), ['0xa', '0xb'])
        self.assertEqual(len(picker.prompts), 1)

    def test_third_app_is_optional_and_cancellable_before_any_mutation(self):
        for last, expected in (('create', ['0xa', '0xb', '0xc']), ('0xd', ['0xa', '0xb', '0xc', '0xd']),
                               (None, None)):
            ipc, picker = IPC(), Picker('0xb', '0xc', last)
            ipc.clients['0xd'] = window('0xd')
            flow = setup.Setup(ipc, picker)
            if expected is None:
                with self.assertRaises(setup.Cancelled): flow.prepare('0xa')
            else:
                self.assertEqual(list(flow.prepare('0xa')), expected)
            self.assertIn('third app', picker.prompts[2][0])
            self.assertEqual([c.value for c in picker.prompts[2][1]], ['create', '0xd'])
            self.assertEqual(ipc.mutations, [])

    def test_owned_floating_and_special_workspace_windows_are_excluded(self):
        ipc = IPC()
        ipc.clients.update({'0xd': window('0xd', floating=True),
                            '0xe': window('0xe', workspace={'id': -98, 'name': 'special:scratch'}),
                            '0xf': window('0xf', grouped=['0xf', '0x10']),
                            '0x11': window('0x11', fullscreen=2)})
        ipc.snapshot['containers'] = [{'faces': [['0xb'], ['0xc']]}]
        with self.assertRaisesRegex(setup.SetupError, 'Open another app that is not already in a card or group'):
            setup.Setup(ipc, Picker()).prepare('0xa')
        self.assertEqual(ipc.mutations, [])

    def test_remote_workspaces_follow_local_apps_in_numeric_order(self):
        ipc = IPC()
        ipc.clients.update({'0xd': window('0xd', workspace={'id': 10, 'name': '10'}),
                            '0xe': window('0xe', workspace={'id': 3, 'name': '3'})})
        picker = Picker('workspace:3', '0xe', 'create')
        selected = setup.Setup(ipc, picker).prepare('0xa')
        self.assertEqual(list(selected), ['0xa', '0xe'])
        self.assertEqual([c.value for c in picker.prompts[0][1]], ['0xb', '0xc', 'workspace:3', 'workspace:10'])
        self.assertEqual(picker.prompts[0][1][-2].label, 'Add from workspace 3')
        self.assertIn('move an app here', picker.prompts[1][0])
        self.assertEqual(ipc.mutations, [])

    def test_back_from_workspace_menu_and_escape_never_move_apps(self):
        for answers in (('workspace:3', None), ('workspace:3', 'back', None),
                        ('0xb', 'workspace:3', None)):
            ipc = IPC()
            ipc.clients['0xd'] = window('0xd', workspace={'id': 3, 'name': '3'})
            with self.assertRaises(setup.Cancelled):
                setup.Setup(ipc, Picker(*answers)).prepare('0xa')
            self.assertEqual(ipc.mutations, [])
            self.assertEqual(ipc.clients['0xd']['workspace']['id'], 3)

    def test_stale_selection_is_rejected_before_mutation(self):
        for change in ('close', 'move', 'reuse', 'group'):
            ipc = IPC()
            flow = setup.Setup(ipc, Picker('0xb', 'create'))
            chosen = flow.prepare('0xa')
            ipc.clients = {k: dict(v) for k, v in ipc.clients.items()}
            if change == 'close': del ipc.clients['0xb']
            if change == 'move': ipc.clients['0xb']['workspace'] = {'id': 7, 'name': '7'}
            if change == 'reuse': ipc.clients['0xb']['pid'] = 100
            if change == 'group': ipc.clients['0xb']['grouped'] = ['0xb', '0xc']
            with self.assertRaisesRegex(setup.SetupError, 'closed, moved or joined'):
                flow.apply(chosen)
            self.assertEqual(ipc.mutations, [])

    def test_duplicate_titles_stay_distinguishable_and_control_text_is_plain(self):
        choices = setup.window_choices([window('0xa'), window('0xb')])
        self.assertNotEqual(choices[0].label, choices[1].label)
        self.assertEqual(setup.clean('one\ttwo\nthree\u202efour'), 'one two three four')

    def test_new_request_supersedes_waiting_request(self):
        with tempfile.TemporaryDirectory() as directory:
            first = setup.Request(Path(directory), 'instance')
            second = setup.Request(Path(directory), 'instance')
            first.start(); second.start()
            with self.assertRaises(setup.Cancelled): first.check()
            first.finish(); second.check(); second.finish()
            self.assertFalse(second.current.exists())

    def omarchy_choose(self, choices, pick, env=None):
        """Run OmarchyMenu.choose against a fake shell that selects row `pick`; return (value, argv)."""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            request = setup.Request(root, 'instance'); request.start()
            commands = []
            def run(command, **kwargs):
                self.assertEqual(command[:4], ['omarchy-shell', 'shell', 'summon', 'omarchy.menu'])
                commands.append(command)
                payload = json.loads(command[4])
                Path(payload['selectionFile']).write_text(payload['options'][pick].removeprefix('\t') + '\n')
                Path(payload['doneFile']).touch()
                return subprocess.CompletedProcess(command, 0, 'ok\n', '')
            with patch('subprocess.run', side_effect=run):
                value = setup.OmarchyMenu(root, request, env).choose('Choose', choices)
            request.finish()
            return value, commands[0]

    def test_menu_round_trip_keeps_details_out_of_shell_code(self):
        detail = 'Backticks `touch nope` and $(touch nope)'
        value, command = self.omarchy_choose([setup.Choice('0xb', 'Brave', detail)], 0)
        self.assertEqual(value, '0xb')
        self.assertEqual(json.loads(command[4])['options'], ['\tBrave\t' + detail])

    def test_window_titles_never_reach_a_command_line(self):
        # Another local user can read every process's argv from /proc.
        windows = [{'address': '0xa', 'class': 'brave-browser', 'title': 'Q3 salaries.xlsx', 'floating': True},
                   {'address': '0xb', 'class': 'brave-browser', 'title': 'Inbox (3) – private@example.com'},
                   {'address': '0xc', 'class': 'foot', 'title': 'ssh secret-host'}]
        choices = setup.window_choices(windows, arranging=True)
        for pick, expected in enumerate(('0xa', '0xb', '0xc')):
            value, command = self.omarchy_choose(choices, pick)
            self.assertEqual(value, expected)
            argv = '\0'.join(command)
            for window in windows:
                self.assertNotIn(window['title'], argv)
        self.assertEqual(json.loads(command[4])['options'],
                         ['\tBrave\tResizes to fit card', '\tBrave', '\tTerminal'])
        same = [setup.Choice('0xa', 'Brave', title='One'), setup.Choice('0xb', 'Brave', title='Two')]
        value, command = self.omarchy_choose(same, 1)
        self.assertEqual(json.loads(command[4])['options'], ['\tBrave', '\tBrave (2)'])
        self.assertEqual(value, '0xb')

    def test_window_titles_in_the_omarchy_menu_are_opt_in(self):
        choices = setup.window_choices([{'address': '0xa', 'class': 'foot', 'title': 'One', 'floating': True},
                                        {'address': '0xb', 'class': 'foot', 'title': 'Two'}], arranging=True)
        for value in ('', '0', 'off'):
            _, command = self.omarchy_choose(choices, 0, {'HYPRFLIP_MENU_TITLES': value})
            self.assertNotIn('One', command[4])
        value, command = self.omarchy_choose(choices, 1, {'HYPRFLIP_MENU_TITLES': '1'})
        self.assertEqual(json.loads(command[4])['options'],
                         ['\tTerminal\tResizes to fit card · One', '\tTerminal\tTwo'])
        self.assertEqual(value, '0xb')

    def test_cover_only_and_main_herdr_are_excluded_from_manual_cards(self):
        ipc = IPC()
        ipc.clients = {
            '0xa': window('0xa', **{'class': 'herdr-app', 'initialClass': 'herdr-app', 'title': 'Herdr'}),
            '0xaa': window('0xaa', **{'class': 'herdr-app', 'initialClass': 'herdr-app', 'title': 'Herdr · Spaceship', 'tags': None}),
            '0xab': window('0xab', **{'class': 'herdr-app', 'initialClass': 'herdr-app', 'title': 'Herdr · Recap2026'}),
            '0xac': window('0xac', **{'class': 'herdr-app', 'initialClass': 'herdr-app', 'title': 'Chat · User Space', 'tags': ['hyprflip-cover-only*']}),
            '0xb': window('0xb', **{'class': 'foot', 'title': 'Terminal'}),
            '0xc': window('0xc', **{'class': 'brave-browser', 'title': 'Browser'}),
            '0xd': window('0xd', **{'class': 'custom-host', 'tags': ['hyprflip-cover-only*']}),
            '0xe': window('0xe', **{'class': 'herdr-app', 'initialClass': 'herdr-app', 'title': 'Herdr · Team Chat', 'tags': ['omarelay-popout*']}),
            '0xf': window('0xf', **{'class': 'foot', 'title': 'Covered host'}),
        }
        ipc.snapshot['containers'] = [{'id': 1, 'faces': [['0x99'], ['0x98']], 'cover': '0xf'}]
        eligible = setup.Setup(ipc, Picker()).eligible(ipc.clients, ipc.snapshot)
        self.assertEqual(set(eligible), {'0xb', '0xc', '0xe'})
        with self.assertRaises(setup.SetupError) as herdr_err:
            setup.Setup(ipc, Picker()).prepare('0xa')
        self.assertIn('Herdr is shared across all Inapse Spaces', str(herdr_err.exception))
        # Workspace titles like "Herdr · Spaceship", "Herdr · Recap2026", or tagged Main Herdr with "Chat · ..." stay protected.
        for addr in ('0xaa', '0xab', '0xac'):
            with self.assertRaises(setup.SetupError):
                setup.Setup(ipc, Picker()).prepare(addr)
        with self.assertRaises(setup.SetupError) as tag_err:
            setup.Setup(ipc, Picker()).prepare('0xd')
        self.assertIn('only cover a managed card', str(tag_err.exception))
        # Pop-out Herdr windows remain normal manual-card candidates.
        selected = setup.Setup(ipc, Picker('0xb', 'create')).prepare('0xe')
        self.assertEqual(list(selected), ['0xe', '0xb'])

    def test_inapse_space_create_command_rejects_relative_root_and_uses_separator(self):
        with tempfile.TemporaryDirectory(prefix='hyprflip-herdr-route-') as tmp:
            ovis = Path(tmp) / 'scripts/ovis.py'
            ovis.parent.mkdir(parents=True)
            ovis.write_text('# stub\n')
            with patch.dict('os.environ', {'OMARELAY_ROOT': '.', 'XDG_DATA_HOME': '', 'HOME': tmp}, clear=False):
                self.assertIsNone(setup.inapse_space_create_command())
            with patch.dict('os.environ', {'OMARELAY_ROOT': tmp, 'XDG_DATA_HOME': '', 'HOME': tmp}, clear=False):
                self.assertEqual(
                    setup.inapse_space_create_command(),
                    [sys.executable, '--', str(ovis.resolve()), 'workspace-browsers', 'cards', 'key', 'create', '--app'],
                )
            xdg_ovis = Path(tmp) / 'xdg/omarelay/current/scripts/ovis.py'
            xdg_ovis.parent.mkdir(parents=True)
            xdg_ovis.write_text('# stub\n')
            with patch.dict('os.environ', {'OMARELAY_ROOT': '', 'XDG_DATA_HOME': str(Path(tmp) / 'xdg'), 'HOME': tmp}, clear=False):
                self.assertEqual(
                    setup.inapse_space_create_command(),
                    [sys.executable, '--', str(xdg_ovis.resolve()), 'workspace-browsers', 'cards', 'key', 'create', '--app'],
                )

    def test_main_delegates_herdr_front_to_inapse_space_card_creator(self):
        with tempfile.TemporaryDirectory(prefix='hyprflip-herdr-route-') as tmp:
            ovis = Path(tmp) / 'scripts/ovis.py'
            ovis.parent.mkdir(parents=True)
            ovis.write_text('# stub\n')
            ipc = IPC()
            ipc.clients = {'0xa': window('0xa', **{'class': 'herdr-app', 'initialClass': 'herdr-app', 'title': 'Herdr'})}
            with patch.dict('os.environ', {'OMARELAY_ROOT': tmp, 'XDG_RUNTIME_DIR': tmp, 'HYPRLAND_INSTANCE_SIGNATURE': 'test'}, clear=False), \
                    patch.object(setup, 'Hyprctl', return_value=ipc), \
                    patch.object(setup.subprocess, 'Popen') as popen, \
                    patch.object(sys, 'argv', ['workflow.py', '--front', '0xa']):
                code = setup.main(omarchy_available=False)
            self.assertEqual(code, 0)
            popen.assert_called_once()
            self.assertEqual(popen.call_args.args[0], [sys.executable, '--', str(ovis.resolve()), 'workspace-browsers', 'cards', 'key', 'create', '--app'])


if __name__ == '__main__': unittest.main()
