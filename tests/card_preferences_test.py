"""Card presentation preferences are bounded data, reversible and independent."""
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from copy import deepcopy
from setup_test import setup
import saved_test


class PreferencesTest(unittest.TestCase):
    def test_persistent_preference_and_failed_apply_rollback(self):
        for method, field, filename, initial, value in (
            ('save_spacing', 'card_gap', 'card_gap', -1, 12),
        ):
            with self.subTest(method=method), tempfile.TemporaryDirectory() as directory:
                ipc = setup.Hyprctl({'XDG_STATE_HOME': directory})
                state = {field: initial}
                ipc.status = lambda: state.copy()
                ipc.call = lambda *args: None
                path = Path(directory) / 'hyprflip' / filename
                with self.assertRaises(setup.SetupError): getattr(ipc, method)(value)
                self.assertFalse(path.exists())
                def apply(*args): state[field] = 12
                ipc.call = apply
                getattr(ipc, method)(value)
                self.assertEqual(path.read_text(), str(value) + '\n')
                ipc.call = lambda *args: None
                with self.assertRaises(setup.SetupError):
                    getattr(ipc, method)(-1)
                self.assertEqual(path.read_text(), str(value) + '\n')
                self.assertEqual(list(path.parent.iterdir()), [path])

    def test_card_frame_appearance_is_disabled(self):
        with tempfile.TemporaryDirectory() as directory:
            ipc = setup.Hyprctl({'XDG_STATE_HOME': directory})
            path = Path(directory) / 'hyprflip' / 'appearance'
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('frame\n')
            with patch.object(ipc, 'call') as call, patch.object(ipc, 'status', return_value={'card_frame': False}):
                with self.assertRaises(setup.SetupError):
                    ipc.save_appearance('frame')
                self.assertEqual(path.read_text(), 'frame\n')
                ipc.save_appearance('classic')
                self.assertFalse(path.exists())
                call.assert_not_called()

    def test_invalid_or_unsupported_options_do_not_write_or_dispatch(self):
        ipc = setup.Hyprctl()
        for method, values in (('save_appearance', ('classic";oops', None, 1, 'frame')),
                               ('save_spacing', (-2, 129, True, '12', 1.5))):
            with patch.object(ipc, 'call') as call, patch.object(ipc, 'status', return_value={}):
                for value in values:
                    with self.assertRaises(setup.SetupError): getattr(ipc, method)(value)
                call.assert_not_called()
        with patch.object(ipc, 'status', return_value={}):
            with self.assertRaises(setup.SetupError): ipc.save_appearance('classic')
            with self.assertRaises(setup.SetupError): ipc.save_spacing(12)

    def test_accent_ring_and_color_persist_and_roll_back(self):
        with tempfile.TemporaryDirectory() as directory:
            ipc = setup.Hyprctl({'XDG_STATE_HOME': directory})
            state = {'accent_ring': False, 'accent_color': ''}
            calls = []
            ipc.status = lambda: state.copy()
            def apply(*args):
                calls.append(args[1])
                key, value = args[1].split('hyprflip={')[1].rstrip('}})').split('=')
                state[key] = value == 'true' if key == 'accent_ring' else value.strip('"')
            ipc.call = apply
            root = Path(directory) / 'hyprflip'
            ipc.save_accent_color('#f78dbb')
            ipc.save_accent_ring(True)
            self.assertEqual(state, {'accent_ring': True, 'accent_color': '#F78DBB'})
            self.assertEqual((root / 'accent_ring').read_text(), 'on\n')
            self.assertEqual((root / 'accent_color').read_text(), '#F78DBB\n')
            ipc.save_accent_color('#F78DBB')
            self.assertEqual(len(calls), 2, 'an unchanged theme accent is not dispatched again')
            ipc.call = lambda *args: None
            with self.assertRaises(setup.SetupError): ipc.save_accent_color('#123456')
            self.assertEqual((root / 'accent_color').read_text(), '#F78DBB\n')
            self.assertEqual(sorted(p.name for p in root.iterdir()), ['accent_color', 'accent_ring'])

    def test_nearby_card_persists_applies_and_refuses_older_cores(self):
        with tempfile.TemporaryDirectory() as directory:
            ipc = setup.Hyprctl({'XDG_STATE_HOME': directory})
            state, calls = {'nearby_card': True}, []
            ipc.status = lambda: state.copy()
            def apply(*args):
                calls.append(args[1])
                state['nearby_card'] = 'nearby_card=true' in args[1]
            ipc.call = apply
            ipc.save_nearby_card(False)
            self.assertEqual(state, {'nearby_card': False})
            self.assertEqual((Path(directory) / 'hyprflip' / 'nearby_card').read_text(), 'off\n')
            ipc.save_nearby_card(True)
            self.assertEqual((Path(directory) / 'hyprflip' / 'nearby_card').read_text(), 'on\n')
        ipc = setup.Hyprctl()
        with patch.object(ipc, 'call') as call, patch.object(ipc, 'status', return_value={'nearby_card': True}):
            for value in (None, 1, 'on'):
                with self.assertRaises(setup.SetupError): ipc.save_nearby_card(value)
            call.assert_not_called()
        with patch.object(ipc, 'call') as call, patch.object(ipc, 'status', return_value={}):
            with self.assertRaises(setup.SetupError): ipc.save_nearby_card(False)
            call.assert_not_called()

    def test_invalid_accent_or_older_core_does_not_write_or_dispatch(self):
        ipc = setup.Hyprctl()
        with patch.object(ipc, 'call') as call, patch.object(ipc, 'status', return_value={'accent_ring': False, 'accent_color': ''}):
            for value in ('F78DBB', '#F78DB', '#F78DBBAA', '"#F78DBB"', '#F78DBG', None, 0xF78DBB):
                with self.assertRaises(setup.SetupError): ipc.save_accent_color(value)
            for value in (None, 1, 'on'):
                with self.assertRaises(setup.SetupError): ipc.save_accent_ring(value)
            call.assert_not_called()
        with patch.object(ipc, 'call') as call, patch.object(ipc, 'status', return_value={}):
            with self.assertRaises(setup.SetupError): ipc.save_accent_ring(True)
            with self.assertRaises(setup.SetupError): ipc.save_accent_color('#F78DBB')
            call.assert_not_called()

    def test_fullscreen_divider_and_color_persist_and_roll_back(self):
        with tempfile.TemporaryDirectory() as directory:
            ipc = setup.Hyprctl({'XDG_STATE_HOME': directory})
            state = {'fullscreen_divider': 2, 'divider_color': ''}
            calls = []
            ipc.status = lambda: state.copy()
            def apply(*args):
                calls.append(args[1])
                key, value = args[1].split('hyprflip={')[1].rstrip('}})').split('=')
                state[key] = int(value) if key == 'fullscreen_divider' else value.strip('"')
            ipc.call = apply
            root = Path(directory) / 'hyprflip'
            ipc.save_divider_color('#89b4fa')
            ipc.save_fullscreen_divider(0)
            self.assertEqual(state, {'fullscreen_divider': 0, 'divider_color': '#89B4FA'})
            self.assertEqual((root / 'fullscreen_divider').read_text(), '0\n')
            self.assertEqual((root / 'divider_color').read_text(), '#89B4FA\n')
            ipc.save_divider_color('')
            self.assertEqual(state['divider_color'], '', 'empty follows the accent again')
            self.assertEqual((root / 'divider_color').read_text(), '\n')
            self.assertIn('divider_color=""', calls[-1])
            ipc.save_divider_color('')
            self.assertEqual(len(calls), 3, 'an unchanged color is not dispatched again')
            ipc.call = lambda *args: None
            with self.assertRaises(setup.SetupError): ipc.save_fullscreen_divider(4)
            self.assertEqual((root / 'fullscreen_divider').read_text(), '0\n')
            with self.assertRaises(setup.SetupError): ipc.save_divider_color('#123456')
            self.assertEqual((root / 'divider_color').read_text(), '\n')
            self.assertEqual(sorted(p.name for p in root.iterdir()), ['divider_color', 'fullscreen_divider'])

    def test_invalid_divider_or_older_core_does_not_write_or_dispatch(self):
        ipc = setup.Hyprctl()
        with patch.object(ipc, 'call') as call, patch.object(ipc, 'status', return_value={'fullscreen_divider': 2, 'divider_color': ''}):
            for value in (-1, 17, True, '2', 2.0, None):
                with self.assertRaises(setup.SetupError): ipc.save_fullscreen_divider(value)
            for value in ('89B4FA', '#89B4F', '"#89B4FA"', '#89B4FG', None, 0x89B4FA):
                with self.assertRaises(setup.SetupError): ipc.save_divider_color(value)
            call.assert_not_called()
        with patch.object(ipc, 'call') as call, patch.object(ipc, 'status', return_value={'accent_ring': False}):
            with self.assertRaises(setup.SetupError): ipc.save_fullscreen_divider(2)
            with self.assertRaises(setup.SetupError): ipc.save_divider_color('')
            call.assert_not_called()


class FivePaneRecipesTest(unittest.TestCase):
    setUp = saved_test.SavedTest.setUp

    def test_five_apps_round_trip_and_six_are_rejected(self):
        recipe = deepcopy(self.recipe)
        for face in recipe['faces']:
            face['apps'] = [deepcopy(face['apps'][0]) for _ in range(5)]
            face['ratios'] = [.1, .15, .2, .25, .3]
            face['focus'] = 4
        self.store.update('Five', recipe, None)
        self.assertEqual(self.store.read()['Five'], recipe)
        recipe['faces'][0]['apps'].append(deepcopy(recipe['faces'][0]['apps'][0]))
        recipe['faces'][0]['ratios'] = [1/6]*6
        with self.assertRaises(ValueError): self.store.validate(recipe)

    def test_five_app_recipe_explains_need_for_newer_core(self):
        recipe = deepcopy(self.recipe)
        recipe['faces'][1]['apps'] = [deepcopy(recipe['faces'][1]['apps'][0]) for _ in range(5)]
        recipe['faces'][1]['ratios'] = [.2]*5
        with self.assertRaises(setup.SetupError):
            setup.Saved(self.ipc, None).prepare_open('Five', recipe, 2, '0xb')
