"""Exercise the panel protocol at its trust and cancellation boundaries."""
from contextlib import nullcontext
from copy import deepcopy
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

from edit_test import CardIPC
from setup_test import setup

sys.modules['workflow'] = setup
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
spec = importlib.util.spec_from_file_location('hyprflip_panel_control', Path(__file__).resolve().parents[1] / 'scripts/control.py')
control = importlib.util.module_from_spec(spec)
spec.loader.exec_module(control)


class Request:
    def check(self): pass
    def exclusive(self): return nullcontext()


class Channel:
    def __init__(self, callback=lambda: None): self.callback, self.handoffs = callback, 0
    def handoff(self): self.handoffs += 1; self.callback()


class PanelControlTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.ipc = CardIPC(full=True)
        settings = patch.object(control.shortcuts, 'snapshot', return_value={'available': False, 'rows': [], 'occupied': []})
        settings.start()
        self.addCleanup(settings.stop)
        self.ipc.env = {'HYPRLAND_INSTANCE_SIGNATURE': 'test-instance', 'XDG_STATE_HOME': self.directory.name,
                        'XDG_CONFIG_HOME': self.directory.name}
        original = self.ipc.data
        self.ipc.data = lambda *args: {'int': 420 if args[-1].endswith('duration_ms') else 1} if 'getoption' in args else original(*args)
        self.ipc.snapshot.update(transition='flip', transition_modes=['flip', 'instant'], layout_controls=True)
        self.ctx = control.context(self.ipc)
        card = self.ipc.snapshot['containers'][0]
        self.target = dict(id=1, kind='container', token=control.card_token(card, 'container', self.ipc.windows(), self.ctx['instance']))

    def payload(self, action='flip', **extra):
        return dict(protocol=1, action=action, context=self.ctx, target=self.target, **extra)

    def run_action(self, payload, callback=lambda: None):
        channel = Channel(callback)
        return control.run_operation(self.ipc, payload, control.PanelMenu(channel, Request()))

    def test_snapshot_is_read_only_and_normalizes_both_faces(self):
        result = control.snapshot(self.ipc)
        self.assertTrue(result['available'])
        self.assertEqual(result['cards'][0]['faces'][1]['panes'][1]['address'], '0xc')
        self.assertEqual(result['cards'][0]['token'], self.target['token'])
        self.assertEqual(result['duration_ms'], 420)
        self.assertTrue(result['motion_enabled'])
        self.assertFalse(result['capabilities']['appearance'])
        self.assertEqual(result['appearance'], 'classic')
        self.assertEqual(result['context']['anchor_label'], 'Terminal')
        self.assertEqual(self.ipc.mutations, [])

    def test_snapshot_reports_the_installed_commit(self):
        self.assertIsNone(control.snapshot(self.ipc)['installed_commit'])
        recorded = Path(self.directory.name) / 'hyprflip/installed-commit'
        recorded.parent.mkdir(parents=True, exist_ok=True)
        recorded.write_text('2d80550226dcdb05d7895ca73a8124578a3623fe\n')
        self.assertEqual(control.snapshot(self.ipc)['installed_commit'], '2d80550226dcdb05d7895ca73a8124578a3623fe')
        recorded.write_text('not a commit\n')
        self.assertIsNone(control.snapshot(self.ipc)['installed_commit'])

    def test_snapshot_reports_the_installed_release(self):
        self.assertIsNone(control.snapshot(self.ipc)['installed_release'])
        recorded = Path(self.directory.name) / 'hyprflip/installed-release'
        recorded.parent.mkdir(parents=True, exist_ok=True)
        for text, expected in (('0.3.0-rc.16\n', '0.3.0-rc.16'), ('0.3.0\n', '0.3.0'), ('v0.3.0\n', None), ('0.3.0-beta\n', None)):
            with self.subTest(text=text):
                recorded.write_text(text)
                self.assertEqual(control.snapshot(self.ipc)['installed_release'], expected)

    def test_context_rejects_navigation_restart_and_reused_address(self):
        for mutation in ('workspace', 'focus', 'restart', 'pid'):
            with self.subTest(mutation=mutation):
                saved = deepcopy((self.ipc.clients, self.ipc.env))
                if mutation == 'workspace': self.ipc.workspace = 9
                if mutation == 'focus': self.ipc.active = '0xd'
                if mutation == 'restart': self.ipc.env['HYPRLAND_INSTANCE_SIGNATURE'] = 'new'
                if mutation == 'pid': self.ipc.clients['0xb']['pid'] += 1
                with self.assertRaises(setup.SetupError): self.run_action(self.payload())
                self.assertEqual(self.ipc.mutations, [])
                self.ipc.clients, self.ipc.env = saved
                self.ipc.workspace, self.ipc.active = 2, '0xb'

    def test_native_boolean_animation_setting_is_reported(self):
        original = self.ipc.data
        self.ipc.data = lambda *args: {'bool': False} if args[-1] == 'animations:enabled' else original(*args)
        self.assertFalse(control.snapshot(self.ipc)['motion_enabled'])

    def test_layer_surface_can_release_focus_without_retargeting(self):
        self.ipc.active = None
        self.run_action(self.payload())
        self.assertIn(('action', 'flip'), self.ipc.mutations)
        self.assertEqual(self.ipc.active, '0xb')

    def test_handoff_revalidates_card_before_mutation(self):
        def change(): self.ipc.snapshot['containers'][0]['faces'][1].pop()
        with self.assertRaisesRegex(setup.SetupError, 'card changed'):
            self.run_action(self.payload(), change)
        self.assertEqual(self.ipc.mutations, [])

    def test_invalid_choices_never_move_focus(self):
        invalid = [self.payload('preview', mode='flip; bad'), self.payload('edit', face=True),
                   self.payload('edit', face=0, intent='remove', pane='0xb'),
                   self.payload('edit', face=0, intent='remove', pane='0xa'),
                   self.payload() | {'protocol': True}]
        for payload in invalid:
            with self.assertRaises(setup.SetupError): self.run_action(payload)
        self.assertEqual(self.ipc.mutations, [])

    def test_native_pair_edits_explain_card_requirement(self):
        pair = dict(id=3, front='0xa', back='0xb', current='0xb')
        self.ipc.snapshot['pairs'] = [pair]
        target = dict(id=3, kind='pair', token=control.card_token(pair, 'pair', self.ipc.windows(), self.ctx['instance']))
        with self.assertRaisesRegex(setup.SetupError, 'multi-app card'):
            self.run_action(self.payload('edit') | {'target': target})
        self.assertEqual(self.ipc.mutations, [])

    def test_pane_actions_route_by_ids_and_keep_unfocused_pane(self):
        card = self.ipc.snapshot['containers'][0]
        self.assertEqual(control.edit_prefix('remove', '0xc', 1, card, {}), ['release:0xc'])
        self.assertEqual(control.edit_prefix('replace', '0xc', 1, card, {}), ['replace', '0xc'])
        self.assertEqual(control.edit_prefix('previous', '0xc', 1, card, {}), ['layout', 'reorder'])
        card['faces'][1].append('0xd')
        self.assertEqual(control.edit_prefix('next', '0xc', 1, card, {}), ['layout', 'reorder', '1:2'])

    def test_hidden_face_is_shown_before_focusing_its_app(self):
        def flip(*operations):
            self.assertEqual(operations, (('0xb', 'flip'),))
            card = self.ipc.snapshot['containers'][0]
            card['active'], card['current'] = 0, '0xa'
        with patch.object(self.ipc, 'focused', side_effect=flip), \
             patch.object(setup.Edit, 'prepare', side_effect=setup.Cancelled) as prepare:
            with self.assertRaises(setup.Cancelled): self.run_action(self.payload('edit', face=0))
            prepare.assert_called_once_with('0xa')
            self.assertEqual(self.ipc.active, '0xa')

    def three_faces(self):
        """The card gains Face 3 on a core that holds four, and the panel's target follows it."""
        card = self.ipc.snapshot['containers'][0]
        card['faces'].append(['0xd'])
        self.ipc.snapshot['container_max_faces'] = 4
        self.target['token'] = control.card_token(card, 'container', self.ipc.windows(), self.ctx['instance'])
        return card

    def test_snapshot_names_each_face_and_reports_the_most_faces(self):
        result = control.snapshot(self.ipc)
        self.assertEqual([f['name'] for f in result['cards'][0]['faces']], ['Front', 'Back'])
        self.assertEqual(result['capabilities']['faces'], 2)
        self.three_faces()
        result = control.snapshot(self.ipc)
        self.assertEqual([(f['index'], f['name']) for f in result['cards'][0]['faces']],
                         [(0, 'Front'), (1, 'Back'), (2, 'Face 3')])
        self.assertEqual(result['capabilities']['faces'], 4)

    def test_snapshot_says_ungroup_works_from_any_face(self):
        self.assertIs(control.snapshot(self.ipc)['capabilities']['ungroup_any_face'], True)

    def test_snapshot_offers_the_face_action(self):
        self.assertIs(control.snapshot(self.ipc)['capabilities']['show_face'], True)

    def test_face_shows_a_hidden_third_face_without_the_edit_chooser(self):
        card = self.three_faces()
        def show(action):
            self.assertEqual(action, 'card 1 show 3')
            card['active'], card['current'] = 2, '0xd'
        with patch.object(self.ipc, 'action', side_effect=show) as shown, \
             patch.object(setup.Edit, 'prepare', side_effect=AssertionError('no edit chooser')):
            self.assertEqual(self.run_action(self.payload('face', face=2, pane='0xd')), '')
        shown.assert_called_once()
        self.assertEqual(self.ipc.active, '0xd')

    def test_face_focuses_the_app_the_panel_chose(self):
        self.retarget(active=0, current='0xa')
        card = self.ipc.snapshot['containers'][0]
        self.ipc.snapshot['container_max_faces'] = 4
        def show(action):
            self.assertEqual(action, 'card 1 show 2')
            card['active'], card['current'] = 1, '0xb'
        with patch.object(self.ipc, 'action', side_effect=show):
            self.run_action(self.payload('face', face=1, pane='0xc'))
        self.assertEqual(self.ipc.active, '0xc')

    def test_face_on_a_core_without_numbered_faces_turns_once(self):
        self.retarget(active=0, current='0xa')
        card = self.ipc.snapshot['containers'][0]
        def flip(*steps):
            self.assertEqual(steps, (('0xa', 'flip'),))
            card['active'], card['current'] = 1, '0xb'
        with patch.object(self.ipc, 'focused', side_effect=flip) as turned:
            self.run_action(self.payload('face', face=1))
        turned.assert_called_once()
        self.assertEqual(self.ipc.active, '0xb')

    def test_face_already_shown_only_focuses_the_app(self):
        with patch.object(self.ipc, 'action', side_effect=AssertionError('no turn')), \
             patch.object(self.ipc, 'focused', side_effect=AssertionError('no turn')):
            self.run_action(self.payload('face', face=1, pane='0xc'))
        self.assertEqual(self.ipc.mutations, [('focus', '0xc')])

    def test_face_refuses_a_missing_face_or_an_app_elsewhere(self):
        for extra, message in (({'face': 2}, 'Choose Front or Back'), ({'face': '1'}, 'Choose Front or Back'),
                               ({'face': 0, 'pane': '0xc'}, 'no longer on this side'),
                               ({'face': 1, 'pane': 7}, 'no longer on this side')):
            with self.subTest(extra=extra), self.assertRaisesRegex(setup.SetupError, message):
                self.run_action(self.payload('face', **extra))
        self.assertEqual(self.ipc.mutations, [])

    def test_edit_takes_any_face_the_card_has(self):
        for face in (-1, 2, True, '1'):
            with self.subTest(face=face), self.assertRaisesRegex(setup.SetupError, 'Choose Front or Back'):
                self.run_action(self.payload('edit', face=face))
        self.three_faces()
        for face in (-1, 3):
            with self.subTest(face=face), self.assertRaisesRegex(setup.SetupError, 'Choose a face of this card'):
                self.run_action(self.payload('edit', face=face))
        self.assertEqual(self.ipc.mutations, [])

    def test_a_hidden_third_face_is_shown_by_number(self):
        self.three_faces()
        def show(action):
            self.assertEqual(action, 'card 1 show 3')
            card = self.ipc.snapshot['containers'][0]
            card['active'], card['current'] = 2, '0xd'
        with patch.object(self.ipc, 'action', side_effect=show), \
             patch.object(setup.Edit, 'prepare', side_effect=setup.Cancelled) as prepare:
            with self.assertRaises(setup.Cancelled): self.run_action(self.payload('edit', face=2))
            prepare.assert_called_once_with('0xd')

    def test_add_face_routes_to_the_editor_only_with_room_for_a_face(self):
        card = self.ipc.snapshot['containers'][0]
        with self.assertRaisesRegex(setup.SetupError, 'Update Hyprflip'):
            control.edit_prefix('add_face', None, 1, card, {})
        self.assertEqual(control.edit_prefix('add_face', None, 1, card, {'container_max_faces': 4}), ['add_face'])
        card['faces'] += [['0xd'], ['0xe']]
        with self.assertRaisesRegex(setup.SetupError, 'already has 4 faces'):
            control.edit_prefix('add_face', None, 1, card, {'container_max_faces': 4})

    def covered(self):
        """A window covers the card: status lists its own faces, with active the face it returns to."""
        self.ipc.windows()['0xf'] = dict(self.ipc.windows()['0xa'], address='0xf', title='Cover')
        self.ipc.snapshot['container_max_faces'] = 4
        self.retarget(active=1, current='0xb', cover='0xf', covered=True)
        return self.ipc.snapshot['containers'][0]

    def test_snapshot_leaves_a_cover_out_of_the_faces_and_says_the_card_is_covered(self):
        self.covered()
        card = control.snapshot(self.ipc)['cards'][0]
        self.assertEqual([f['name'] for f in card['faces']], ['Front', 'Back'])
        self.assertEqual((card['active'], card['covered']), (1, True))
        self.assertNotIn('0xf', [p['address'] for f in card['faces'] for p in f['panes']])

    def test_snapshot_says_which_program_manages_a_card(self):
        snapshot = control.snapshot(self.ipc)
        self.assertEqual((snapshot['cards'][0]['owner'], snapshot['capabilities']['card_owner']), (None, False))
        self.ipc.snapshot['card_owner'] = True
        self.retarget(owner='OmaRelay')
        snapshot = control.snapshot(self.ipc)
        self.assertEqual((snapshot['cards'][0]['owner'], snapshot['capabilities']['card_owner']), ('OmaRelay', True))

    def test_snapshot_says_a_card_has_a_cover_also_while_it_shows_its_own_face(self):
        # The cover takes one of the card's faces, shown or not: a panel counts it before offering another face.
        self.assertFalse(control.snapshot(self.ipc)['cards'][0]['has_cover'])
        self.covered()
        self.assertTrue(control.snapshot(self.ipc)['cards'][0]['has_cover'])
        self.retarget(covered=False)
        card = control.snapshot(self.ipc)['cards'][0]
        self.assertEqual((card['covered'], card['has_cover']), (False, True))

    def test_snapshot_says_whether_the_core_and_helpers_are_those_installed(self):
        self.assertIsNone(control.snapshot(self.ipc)['install_check'])
        home = Path(self.directory.name) / 'home'
        lib = home / '.local/lib/hyprflip'
        lib.mkdir(parents=True)
        (lib / 'hyprflip.so').write_bytes(b'core')
        (lib / 'control.py').write_bytes(b'helper')
        state = Path(self.directory.name) / 'hyprflip'
        state.mkdir(exist_ok=True)
        setup.record_installed_files(lib, state, 'c' * 40)
        self.ipc.env = dict(self.ipc.env, HOME=str(home))
        info = (lib / 'hyprflip.so').stat()
        self.ipc.snapshot['loaded_file'] = {'path': str(lib / 'hyprflip.so'), 'inode': info.st_ino, 'size': info.st_size,
                                            'mtime_ns': info.st_mtime_ns}
        self.assertEqual(control.snapshot(self.ipc)['install_check'], {'loaded': 'same', 'changed': []})
        (lib / 'control.py').write_bytes(b'hand-copied helper')
        self.assertEqual(control.snapshot(self.ipc)['install_check'], {'loaded': 'same', 'changed': ['control.py']})

    def test_face_on_a_covered_card_turns_to_the_face_it_returns_to(self):
        card = self.covered()
        def show(action):
            self.assertEqual(action, 'card 1 show 2')
            card['covered'] = False
        with patch.object(self.ipc, 'action', side_effect=show) as shown:
            self.run_action(self.payload('face', face=1, pane='0xc'))
        shown.assert_called_once()
        self.assertEqual(self.ipc.active, '0xc')

    def test_a_turn_that_leaves_the_cover_shown_is_reported(self):
        self.covered()
        with patch.object(self.ipc, 'action'), self.assertRaisesRegex(setup.SetupError, 'could not be shown'):
            self.run_action(self.payload('face', face=1))

    def test_flip_on_a_covered_card_turns_from_the_cover(self):
        self.covered()
        with patch.object(self.ipc, 'focused') as turned:
            self.run_action(self.payload('flip'))
        turned.assert_called_once_with(('0xf', 'flip'))

    def test_add_face_counts_the_cover(self):
        card = self.covered()
        card['faces'].append(['0xd'])
        with self.assertRaisesRegex(setup.SetupError, 'already has 3 faces and a cover'):
            control.edit_prefix('add_face', None, 1, card, {'container_max_faces': 4})
        card['faces'].pop()
        self.assertEqual(control.edit_prefix('add_face', None, 1, card, {'container_max_faces': 4}), ['add_face'])

    def test_a_card_with_one_face_of_its_own_has_no_other_side(self):
        card = self.covered()
        card['faces'] = [['0xb', '0xc']]
        with self.assertRaisesRegex(setup.SetupError, r'^This card has one face of its own\.$'):
            control.edit_prefix('other_side', '0xc', 0, card, {})
        # Its other edits route as on any card.
        self.assertEqual(control.edit_prefix('remove', '0xc', 0, card, {}), ['release:0xc'])
        self.assertEqual(control.edit_prefix('horizontal', None, 0, card, {}), ['layout', 'layout horizontal'])

    def test_named_open_has_no_extra_confirmation(self):
        recipe = {'example': 'definition'}
        plan = setup.SavedPlan('goto', 'Mail', recipe, None)
        with patch.object(setup.RecipeStore, 'read', return_value={'Mail': recipe}), \
             patch.object(setup.Saved, 'prepare_named', return_value=plan) as prepare, \
             patch.object(setup.Saved, 'apply', return_value='Opened') as apply:
            result = self.run_action(self.payload('open', name='Mail', recipe_token=control.digest(recipe)))
            self.assertEqual(result, 'Opened')
            prepare.assert_called_once_with('Mail', recipe, 2, '0xb')
            apply.assert_called_once_with(plan)

    def test_changed_saved_definition_is_rejected(self):
        with patch.object(setup.RecipeStore, 'read', return_value={'Mail': {'new': True}}):
            with self.assertRaisesRegex(setup.SetupError, 'saved card changed'):
                self.run_action(self.payload('open', name='Mail', recipe_token=control.digest({'old': True})))

    def test_fullscreen_and_divider_are_reported_only_by_new_cores(self):
        result = control.snapshot(self.ipc)
        self.assertFalse(result['capabilities']['fullscreen'])
        self.assertFalse(result['capabilities']['divider'])
        self.assertFalse(result['cards'][0]['fullscreen'])
        self.assertFalse(result['cards'][0]['native'])
        self.ipc.snapshot.update(fullscreen_divider=2, divider_color='')
        self.ipc.snapshot['containers'][0].update(fullscreen=True, native_group=True)
        result = control.snapshot(self.ipc)
        self.assertTrue(result['cards'][0]['native'])
        self.assertTrue(result['capabilities']['fullscreen'])
        self.assertTrue(result['capabilities']['divider'])
        self.assertEqual((result['fullscreen_divider'], result['divider_color']), (2, ''))
        self.assertTrue(result['cards'][0]['fullscreen'])
        self.assertEqual(self.ipc.mutations, [])

    def retarget(self, **card):
        # Tokens cover the whole card, so reissue it like a fresh snapshot.
        container = self.ipc.snapshot['containers'][0]
        container.update(card)
        self.target['token'] = control.card_token(container, 'container', self.ipc.windows(), self.ctx['instance'])

    def test_fullscreen_targets_the_card_like_floating(self):
        self.ipc.snapshot['fullscreen_divider'] = 2
        self.retarget(native_group=True)
        self.assertEqual(self.run_action(self.payload('fullscreen')), '')
        self.assertEqual(self.ipc.mutations[-2:], [('focus', '0xb'), ('action', 'fullscreen')])

    def test_fullscreen_refuses_older_cores_hy3_and_native_pairs(self):
        self.retarget(native_group=True)
        with self.assertRaisesRegex(setup.SetupError, 'Update Hyprflip'): self.run_action(self.payload('fullscreen'))
        self.ipc.snapshot['fullscreen_divider'] = 2
        self.retarget(native_group=False)
        with self.assertRaisesRegex(setup.SetupError, 'dwindle and floating'): self.run_action(self.payload('fullscreen'))
        pair = dict(id=3, front='0xa', back='0xb', current='0xb')
        self.ipc.snapshot['pairs'] = [pair]
        target = dict(id=3, kind='pair', token=control.card_token(pair, 'pair', self.ipc.windows(), self.ctx['instance']))
        with self.assertRaisesRegex(setup.SetupError, 'multi-app card'):
            self.run_action(self.payload('fullscreen') | {'target': target})
        self.assertEqual(self.ipc.mutations, [])

    def test_divider_action_validates_before_saving(self):
        calls = []
        self.ipc.save_divider_color = lambda color: calls.append(('color', color))
        self.ipc.save_fullscreen_divider = lambda width: calls.append(('width', width))
        for width in (-1, 17, True, '2', None):
            with self.assertRaises(setup.SetupError): self.run_action(self.payload('divider', width=width, color='#89B4FA'))
        self.assertEqual(calls, [])
        self.assertEqual(self.run_action(self.payload('divider', width=3, color='')), 'Fullscreen divider updated for all cards.')
        self.assertEqual(self.run_action(self.payload('divider', width=0)), 'Fullscreen divider off.')
        self.assertEqual(calls, [('color', ''), ('width', 3), ('width', 0)])
        self.assertEqual(self.ipc.mutations, [])

    def test_fullscreen_card_keeps_ungroup_and_reopen_for_later(self):
        card = self.ipc.snapshot['containers'][0] | {'fullscreen': True}
        for intent in ('unpair', 'repair'):
            with self.assertRaisesRegex(setup.SetupError, 'Leave card fullscreen'):
                control.edit_prefix(intent, None, 1, card, {})
        self.assertEqual(control.edit_prefix('add', None, 1, card, {}), ['add'])

    def test_picker_capability_and_pick_action(self):
        self.ipc.snapshot['card_picker'] = True
        self.ipc.clients['0xb']['class'] = 'herdr-app'
        self.ipc.clients['0xb']['title'] = 'Chat · π - noc'
        self.ctx = control.context(self.ipc)
        self.retarget(native_group=True)
        snap = control.snapshot(self.ipc)
        self.assertTrue(snap['capabilities']['picker'])
        self.assertEqual(snap['context']['anchor_label'], 'Herdr')
        self.assertEqual(snap['context']['anchor_title'], 'Chat · π - noc')
        self.assertEqual(self.run_action(dict(protocol=1, action='pick', context=self.ctx)), '')
        self.assertIn(('action', 'pick new 0xb'), self.ipc.mutations)
        self.ipc.mutations.clear()
        self.assertEqual(self.run_action(self.payload('pick', face=1)), '')
        self.assertEqual(self.ipc.mutations, [('action', 'pick card 1 face 2')])
        self.ipc.mutations.clear()
        self.assertEqual(self.run_action(self.payload('pick', new_face=True)), '')
        self.assertEqual(self.ipc.mutations, [('action', 'pick card 1 new')])
        for bad_face in (-1, 9, True, '1; bad'):
            with self.assertRaises(setup.SetupError):
                self.run_action(self.payload('pick', face=bad_face))


class NavigationTest(unittest.TestCase):
    """The movement-shortcut switch: reported by the snapshot, switched quietly by its action."""
    run_action = PanelControlTest.run_action

    def setUp(self):
        PanelControlTest.setUp(self)
        self.ipc.call = lambda *args: ''  # hyprctl, which the switch is given
        self.paths = control.navigation.Paths(self.ipc.env)
        self.paths.main.parent.mkdir(parents=True)
        self.paths.main.write_text('require("hypr.hyprflip-setup")\n')
        self.shipped = Path(self.directory.name) / 'lib/navigation.lua'
        self.shipped.parent.mkdir()
        self.shipped.write_bytes(b'-- the shipped movement module\n')
        beside = patch.object(control, 'SHIPPED_NAVIGATION', self.shipped)
        beside.start()
        self.addCleanup(beside.stop)
        self.switched = []
        def switch(enabled, call, paths, shipped):
            self.switched.append((enabled, call, paths.main, paths.state, shipped))
            if self.refuse: raise control.navigation.Refused(self.refuse)
            return self.kept
        self.refuse, self.kept = None, None
        stub = patch.object(control.navigation, 'switch', switch)
        stub.start()
        self.addCleanup(stub.stop)

    def test_snapshot_reports_the_state_the_choice_and_the_capability(self):
        result = control.snapshot(self.ipc)
        self.assertTrue(result['capabilities']['navigation'])
        self.assertEqual((result['navigation'], result['navigation_choice']), ('off', None))
        self.paths.module.write_bytes(self.shipped.read_bytes())
        self.paths.main.write_text(control.navigation.with_statement(self.paths.main.read_text()))
        control.navigation.choose(self.paths, True)
        result = control.snapshot(self.ipc)
        self.assertEqual((result['navigation'], result['navigation_choice']), ('on', 'on'))
        self.paths.module.write_bytes(b'-- changed\n')
        self.assertEqual(control.snapshot(self.ipc)['navigation'], 'edited')
        self.shipped.unlink()
        self.assertFalse(control.snapshot(self.ipc)['capabilities']['navigation'])
        self.assertEqual(self.ipc.mutations, [])

    def test_the_files_answer_even_when_hyprland_does_not(self):
        self.ipc.windows = lambda: (_ for _ in ()).throw(setup.SetupError('Hyprland is not responding.'))
        control.navigation.choose(self.paths, False)
        result = control.snapshot(self.ipc)
        self.assertEqual((result['available'], result['navigation'], result['navigation_choice']), (False, 'off', 'off'))

    def test_the_action_switches_quietly_without_a_handoff(self):
        channel = Channel()
        message = control.run_operation(self.ipc, dict(protocol=1, action='navigation', enabled=True, context=self.ctx),
                                        control.PanelMenu(channel, Request()))
        self.assertEqual(message, 'Movement shortcuts on: Super+Shift moves a whole card.')
        self.assertEqual(channel.handoffs, 0)
        [(enabled, call, main, state, shipped)] = self.switched
        self.assertEqual((enabled, main, state, shipped), (True, self.paths.main, self.paths.state, self.shipped.read_bytes()))
        self.assertEqual(call, self.ipc.call)
        self.kept = Path(self.directory.name) / 'hyprflip/navigation-20261114-150000-000000'
        message = self.run_action(dict(protocol=1, action='navigation', enabled=False, context=self.ctx))
        self.assertEqual(message, 'Movement shortcuts off: Super+Shift keys work as your desktop sets them. '
                                  f'Your changed copy of the module is kept in {self.kept}.')
        self.assertEqual(self.ipc.mutations, [])

    def test_the_action_refuses_before_switching(self):
        for enabled in (None, 1, 'true'):
            with self.subTest(enabled=enabled), self.assertRaisesRegex(setup.SetupError, 'Choose whether'):
                self.run_action(dict(protocol=1, action='navigation', enabled=enabled, context=self.ctx))
        with self.assertRaisesRegex(setup.SetupError, 'Open Cards again'):
            self.run_action(dict(protocol=1, action='navigation', enabled=True))
        self.shipped.unlink()
        with self.assertRaisesRegex(setup.SetupError, 'Update Hyprflip'):
            self.run_action(dict(protocol=1, action='navigation', enabled=True, context=self.ctx))
        self.assertEqual(self.switched, [])

    def test_a_refused_switch_is_the_panels_error(self):
        self.refuse = 'Hyprland reported: x. The shortcuts are as they were.'
        with self.assertRaisesRegex(setup.SetupError, '^Hyprland reported: x. The shortcuts are as they were.$'):
            self.run_action(dict(protocol=1, action='navigation', enabled=True, context=self.ctx))


class ChannelTest(unittest.TestCase):
    def setUp(self):
        read, write = os.pipe()
        self.source, self.writer = os.fdopen(read, 'r'), os.fdopen(write, 'w')
        self.addCleanup(self.source.close)
        self.addCleanup(self.writer.close)
        self.out = io.StringIO()
        self.channel = control.Channel(self.source, self.out)

    def send(self, value):
        self.writer.write(json.dumps(value) + '\n'); self.writer.flush()

    def test_choice_round_trip_does_not_evaluate_labels(self):
        label = '<b>$(touch nope)</b>'
        self.send({'reply': 1, 'value': 'pane:2'})
        self.send({'resume': 2})
        menu = control.PanelMenu(self.channel, Request())
        self.assertEqual(menu.choose('Choose', [setup.Choice('pane:2', label)]), 'pane:2')
        self.assertEqual(json.loads(self.out.getvalue().splitlines()[0])['choices'][0]['label'], label)

    def test_cancel_interrupts_even_when_a_reply_is_already_buffered(self):
        self.send({'reply': 1, 'value': 'ok'})
        self.send({'cancel': True})
        with self.assertRaises(setup.Cancelled): self.channel.pump()

    def test_closed_panel_cancels_pending_open(self):
        self.writer.close()
        with self.assertRaises(setup.Cancelled): self.channel.wait('resume', 1)

    def test_expired_or_unbounded_responses_are_rejected(self):
        self.send({'reply': 0, 'value': 'wrong'})
        with self.assertRaisesRegex(setup.SetupError, 'expired'): self.channel.wait('reply', 1)
        self.channel.buffer = b'x' * control.MAX_MESSAGE
        self.send({})
        with self.assertRaisesRegex(setup.SetupError, 'large'): self.channel.pump()


class DurationTest(unittest.TestCase):
    def test_persistence_and_failed_config_rollback(self):
        with tempfile.TemporaryDirectory() as directory:
            ipc = setup.Hyprctl({'XDG_STATE_HOME': directory})
            pref = Path(directory) / 'hyprflip/duration_ms'
            with patch.object(ipc, 'data', side_effect=[{'int': 420}, {'int': 280}]), patch.object(ipc, 'call'):
                ipc.save_duration(280)
            self.assertEqual(pref.read_text(), '280\n')
            with patch.object(ipc, 'data', side_effect=[{'int': 280}, {'int': 280}]), patch.object(ipc, 'call') as call:
                with self.assertRaises(setup.SetupError): ipc.save_duration(600)
                self.assertIn('duration_ms=280', call.call_args.args[1])
            self.assertEqual(pref.read_text(), '280\n')
            for bad in (True, -1, 2001, '500; bad'):
                with self.assertRaises(setup.SetupError): ipc.save_duration(bad)


if __name__ == '__main__': unittest.main()
