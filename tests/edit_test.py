"""Check edit decisions and stale-card guards without changing a desktop."""
from copy import deepcopy
import unittest

from setup_test import IPC, Picker, setup, window


class CardIPC(IPC):
    def __init__(self, full=False):
        super().__init__()
        self.clients['0xd'] = window('0xd')
        self.clients['0xb']['size'] = [1000, 700]
        self.snapshot.update(containers=[dict(id=1, faces=[['0xa'], ['0xb', '0xc'] if full else ['0xb']],
                                             current='0xb', active=1, unfolded=False, box=[0, 0, 1000, 700])])
        self.active, self.workspace = '0xb', 2
        self.refuse_attach = False

    def data(self, *args):
        if args == ('-j', 'activewindow'): return {'address': self.active}
        if args == ('-j', 'activeworkspace'): return {'id': self.workspace}
        return super().data(*args)

    def focus(self, address):
        super().focus(address)
        self.active = address

    def action(self, action):
        super().action(action)
        if action == 'mark': self.snapshot['marked'] = self.active
        if action.startswith('mark 0x'): self.snapshot['marked'] = action.split()[1]
        if action == 'cancel': self.snapshot['marked'] = None
        if action.startswith('other_side '): self.active = action.split()[1]
        if action.startswith('attach ') and self.refuse_attach:
            raise setup.SetupError('This split is too small for the applications.')

    def move(self, address, workspace):
        self.mutations.append(('move', address, workspace))
        self.clients[address]['workspace'] = {'id': workspace, 'name': str(workspace)}


class EditTest(unittest.TestCase):
    def test_layout_and_transfer_choices_are_capability_gated_and_target_the_chosen_pane(self):
        ipc = CardIPC(full=True)
        for index, w in enumerate(ipc.clients.values()): w['at'] = [index * 600, 0]
        ipc.snapshot['layout_controls'] = True
        for answers, target, action in ((('layout', 'layout vertical'), '0xb', 'layout vertical'),
                                         (('other_side', '0xc'), '0xc', 'other_side 0xc')):
            ipc.active = '0xb'; ipc.mutations.clear()
            flow = setup.Edit(ipc, Picker(*answers)); plan = flow.prepare('0xb'); flow.apply(plan)
            self.assertEqual(ipc.mutations, [('focus','0xb'), ('action',action)])
            self.assertEqual(ipc.active, target)
        ipc.snapshot['containers'][0]['faces'][0] = ['0xa','0xd','0xe']
        ipc.clients['0xe'] = window('0xe')
        ipc.active = '0xb'
        picker = Picker(None)
        with self.assertRaises(setup.Cancelled): setup.Edit(ipc, picker).prepare('0xb')
        self.assertNotIn('other_side', [c.value for c in picker.prompts[0][1]])

    def test_native_pair_explains_the_supported_layout(self):
        ipc = CardIPC()
        ipc.snapshot.update(containers=[], pairs=[{'front': '0xa', 'back': '0xb'}])
        with self.assertRaisesRegex(setup.SetupError, 'native window group'):
            setup.Edit(ipc, Picker()).prepare('0xb')
        self.assertEqual(ipc.mutations, [])

    def test_cancel_at_either_menu_preserves_card_and_mark(self):
        for answers in ((None,), ('add', None)):
            ipc = CardIPC()
            before = deepcopy(ipc.snapshot)
            with self.assertRaises(setup.Cancelled):
                setup.Edit(ipc, Picker(*answers)).prepare('0xb')
            self.assertEqual(ipc.snapshot, before)
            self.assertEqual(ipc.mutations, [])

    def test_picker_excludes_both_faces_and_unavailable_apps(self):
        ipc = CardIPC()
        ipc.clients['0xd']['floating'] = True
        picker = Picker('add', '0xc')
        plan = setup.Edit(ipc, picker).prepare('0xb')
        self.assertEqual(plan.candidate, '0xc')
        self.assertEqual([c.value for c in picker.prompts[1][1]], ['0xc'])
        self.assertEqual(ipc.mutations, [])

    def test_two_app_side_offers_a_third_app_and_either_removal(self):
        ipc, picker = CardIPC(full=True), Picker('release:0xb')
        setup.Edit(ipc, picker).prepare('0xb')
        prompt, choices = picker.prompts[0]
        self.assertIn('2 apps on this side', prompt)
        self.assertEqual([c.value for c in choices], ['add', 'release:0xb', 'release:0xc', 'unpair', 'save', 'manage', 'saved'])
        self.assertIn('Keep open', choices[1].detail)

    def test_full_side_offers_all_three_removals_and_no_add(self):
        ipc, picker = CardIPC(full=True), Picker('release:0xd')
        ipc.snapshot['containers'][0]['faces'][1].append('0xd')
        flow = setup.Edit(ipc, picker)
        plan = flow.prepare('0xb')
        prompt, choices = picker.prompts[0]
        self.assertIn('full (3 apps)', prompt)
        self.assertEqual([c.value for c in choices], ['release:0xb', 'release:0xc', 'release:0xd', 'unpair', 'save', 'manage', 'saved'])
        flow.apply(plan)
        self.assertEqual(ipc.active, '0xb')

    def test_older_provider_keeps_its_two_app_limit(self):
        ipc, picker = CardIPC(full=True), Picker('release:0xb')
        del ipc.snapshot['container_max_panes']
        setup.Edit(ipc, picker).prepare('0xb')
        self.assertIn('full (2 apps)', picker.prompts[0][0])
        self.assertNotIn('add', [c.value for c in picker.prompts[0][1]])

    def test_last_app_uses_explicit_ungroup_wording(self):
        ipc, picker = CardIPC(), Picker('unpair')
        flow = setup.Edit(ipc, picker)
        plan = flow.prepare('0xb')
        ungroup = next(c for c in picker.prompts[0][1] if c.value == 'unpair')
        self.assertEqual(ungroup.label, 'Ungroup card')
        self.assertIn('All apps stay open', ungroup.detail)
        flow.apply(plan)
        self.assertIn(('action', 'unpair'), ipc.mutations)

    def test_side_with_several_apps_also_offers_ungroup(self):
        ipc, picker = CardIPC(full=True), Picker('unpair')
        flow = setup.Edit(ipc, picker)
        plan = flow.prepare('0xb')
        ungroup = next(c for c in picker.prompts[0][1] if c.value == 'unpair')
        self.assertEqual(ungroup.label, 'Ungroup card')
        self.assertIn('All apps stay open', ungroup.detail)
        flow.apply(plan)
        self.assertIn(('action', 'unpair'), ipc.mutations)
        self.assertIn('0xc', ipc.clients)

    def test_no_candidates_explains_how_to_add_one_without_mutation(self):
        ipc = CardIPC()
        del ipc.clients['0xc'], ipc.clients['0xd']
        with self.assertRaisesRegex(setup.SetupError, 'Open another app that is not already in a card or group'):
            setup.Edit(ipc, Picker('add')).prepare('0xb')
        self.assertEqual(ipc.mutations, [])

    def test_changed_card_or_app_aborts_before_focus_mark_or_layout_mutation(self):
        for change in ('card', 'flip', 'unfold', 'close', 'reuse', 'move', 'candidate_group', 'focus', 'workspace', 'fullscreen'):
            with self.subTest(change=change):
                ipc = CardIPC()
                flow = setup.Edit(ipc, Picker('add', '0xc'))
                plan = flow.prepare('0xb')
                if change == 'card': ipc.snapshot['containers'][0]['faces'][1].append('0xd')
                if change == 'flip': ipc.snapshot['containers'][0]['active'] = 0
                if change == 'unfold': ipc.snapshot['containers'][0]['unfolded'] = True
                if change == 'close': del ipc.clients['0xa']
                if change == 'reuse': ipc.clients['0xc']['pid'] = 100
                if change == 'move': ipc.clients['0xc']['workspace'] = {'id': 7, 'name': '7'}
                if change == 'candidate_group': ipc.clients['0xc']['grouped'] = ['0xc', '0xd']
                if change == 'focus': ipc.active = '0xd'
                if change == 'workspace': ipc.workspace = 7
                if change == 'fullscreen': ipc.clients['0xd']['fullscreen'] = 2
                with self.assertRaises(setup.SetupError): flow.apply(plan)
                self.assertEqual(ipc.mutations, [])

    def test_failed_attach_preserves_existing_card_restores_mark_and_focus(self):
        ipc = CardIPC()
        ipc.snapshot['marked'] = '0xd'
        before = deepcopy(ipc.snapshot)
        flow = setup.Edit(ipc, Picker('add', '0xc'))
        plan = flow.prepare('0xb')
        ipc.refuse_attach = True
        with self.assertRaisesRegex(setup.SetupError, 'too small'): flow.apply(plan)
        self.assertEqual(ipc.snapshot, before)
        self.assertEqual(ipc.active, '0xb')
        self.assertNotIn(('action', 'unpair'), ipc.mutations)

    def test_unfolded_card_targets_the_focused_face_and_its_dimensions(self):
        ipc = CardIPC()
        ipc.snapshot['containers'][0]['unfolded'] = True
        ipc.clients['0xb']['size'] = [500, 900]
        flow = setup.Edit(ipc, Picker('add', '0xc'))
        flow.apply(flow.prepare('0xb'))
        self.assertIn(('action', 'attach vertical'), ipc.mutations)
        self.assertEqual(ipc.active, '0xc')

    def test_remove_other_pane_keeps_focus_on_the_original_app(self):
        ipc = CardIPC(full=True)
        flow = setup.Edit(ipc, Picker('release:0xc'))
        plan = flow.prepare('0xb')
        self.assertEqual(plan.removal, '0xc')
        flow.apply(plan)
        self.assertIn(('focus', '0xc'), ipc.mutations)
        self.assertEqual(ipc.mutations[-1], ('focus', '0xb'))
        self.assertEqual(ipc.active, '0xb')

    def test_cross_workspace_selection_moves_only_after_the_final_choice(self):
        ipc = CardIPC()
        ipc.clients['0xc']['workspace'] = {'id': 7, 'name': '7'}
        flow = setup.Edit(ipc, Picker('add', 'workspace:7', '0xc'))
        selected = flow.prepare('0xb')
        self.assertEqual(ipc.mutations, [])
        flow.apply(selected)
        self.assertIn(('move', '0xc', 2), ipc.mutations)
        self.assertEqual(ipc.clients['0xc']['workspace']['id'], 2)
        self.assertEqual(ipc.active, '0xc')

    def test_failed_import_returns_app_to_its_original_workspace(self):
        ipc = CardIPC()
        ipc.snapshot['marked'] = '0xd'
        ipc.clients['0xc']['workspace'] = {'id': 7, 'name': '7'}
        flow = setup.Edit(ipc, Picker('add', 'workspace:7', '0xc'))
        selected = flow.prepare('0xb')
        before = deepcopy(ipc.snapshot)
        ipc.refuse_attach = True
        with self.assertRaisesRegex(setup.SetupError, 'too small'): flow.apply(selected)
        self.assertEqual(ipc.clients['0xc']['workspace']['id'], 7)
        self.assertEqual(ipc.snapshot, before)
        self.assertEqual(ipc.active, '0xb')

    def test_remote_app_moving_after_selection_invalidates_the_import(self):
        ipc = CardIPC()
        ipc.clients['0xc']['workspace'] = {'id': 7, 'name': '7'}
        flow = setup.Edit(ipc, Picker('add', 'workspace:7', '0xc'))
        selected = flow.prepare('0xb')
        ipc.clients['0xc']['workspace'] = {'id': 8, 'name': '8'}
        with self.assertRaises(setup.SetupError): flow.apply(selected)
        self.assertEqual(ipc.mutations, [])


class MultiFaceEditTest(unittest.TestCase):
    def three_faces(self, max_faces=4):
        """A card with three faces, Back showing two apps; 0xe is free to add."""
        ipc = CardIPC(full=True)
        ipc.clients['0xe'] = window('0xe')
        for index, w in enumerate(ipc.clients.values()): w['at'] = [index * 600, 0]
        ipc.snapshot['containers'][0]['faces'].append(['0xd'])
        ipc.snapshot['layout_controls'] = True
        if max_faces: ipc.snapshot['container_max_faces'] = max_faces
        return ipc

    def test_face_names_follow_the_core(self):
        self.assertEqual([setup.face_name(i) for i in range(6)], ['Front', 'Back', 'Face 3', 'Face 4', 'Face 5', 'Face 6'])

    def test_moving_an_app_goes_to_the_next_face(self):
        ipc = self.three_faces()
        picker = Picker('other_side', '0xc')
        flow = setup.Edit(ipc, picker)
        plan = flow.prepare('0xb')
        move = next(c for c in picker.prompts[0][1] if c.value == 'other_side')
        self.assertEqual(move.label, 'Move an app to Face 3…')
        self.assertIn('Join ', move.detail)
        self.assertEqual(picker.prompts[1][0], 'Move to Face 3')
        flow.apply(plan)
        self.assertEqual(ipc.mutations, [('focus', '0xb'), ('action', 'other_side 0xc')])

    def test_a_card_with_one_face_of_its_own_offers_no_move_to_another_face(self):
        """A covered card with one face of its own: status lists that face alone, and the cover beside."""
        ipc = CardIPC(full=True)
        for index, w in enumerate(ipc.clients.values()): w['at'] = [index * 600, 0]
        ipc.snapshot.update(layout_controls=True, container_max_faces=6)
        ipc.snapshot['containers'][0].update(faces=[['0xb', '0xc']], active=0, cover='0xa', covered=False)
        picker = Picker(None)
        with self.assertRaises(setup.Cancelled): setup.Edit(ipc, picker).prepare('0xb')
        values = [c.value for c in picker.prompts[0][1]]
        self.assertNotIn('other_side', values)
        self.assertIn('layout', values)
        self.assertFalse(any(c.label.startswith('Move an app') for c in picker.prompts[0][1]))
        # Picked all the same, it is no longer available.
        with self.assertRaisesRegex(setup.SetupError, 'no longer available'):
            setup.Edit(ipc, Picker('other_side')).prepare('0xb')
        self.assertEqual(ipc.mutations, [])

    def test_two_face_cards_keep_the_other_side_wording(self):
        ipc = CardIPC(full=True)
        for index, w in enumerate(ipc.clients.values()): w['at'] = [index * 600, 0]
        ipc.snapshot.update(layout_controls=True, container_max_faces=4)
        picker = Picker('other_side', None)
        with self.assertRaises(setup.Cancelled): setup.Edit(ipc, picker).prepare('0xb')
        self.assertIn('Move an app to the other side…', [c.label for c in picker.prompts[0][1]])
        self.assertEqual(picker.prompts[1][0], 'Move to the other side')

    def test_an_app_is_added_as_a_new_face(self):
        ipc = self.three_faces()
        picker = Picker('add_face', '0xe')
        flow = setup.Edit(ipc, picker)
        plan = flow.prepare('0xb')
        add = next(c for c in picker.prompts[0][1] if c.value == 'add_face')
        self.assertEqual(add.label, 'Add an app as a new face')
        self.assertIn('Face 4', add.detail)
        self.assertEqual(picker.prompts[1][0], 'Add an app as a new face')
        self.assertEqual(ipc.mutations, [])
        self.assertEqual(flow.apply(plan), 'Added as Face 4.')
        self.assertEqual(ipc.mutations[-5:], [('focus', '0xe'), ('action', 'mark'),
                                              ('focus', '0xb'), ('action', 'attach face'), ('focus', '0xe')])
        self.assertEqual(ipc.active, '0xe')

    def test_the_only_app_of_a_face_can_leave_with_its_face(self):
        ipc = self.three_faces()
        ipc.snapshot['containers'][0].update(active=2, current='0xd')
        ipc.active = '0xd'
        picker = Picker('release:0xd')
        flow = setup.Edit(ipc, picker)
        plan = flow.prepare('0xd')
        remove = next(c for c in picker.prompts[0][1] if c.value == 'release:0xd')
        self.assertEqual(remove.detail, 'Removes this face · Keep open')
        flow.apply(plan)
        self.assertEqual(ipc.mutations, [('focus', '0xd'), ('action', 'release')])
        # A two-face card still only ungroups.
        picker = Picker(None)
        with self.assertRaises(setup.Cancelled): setup.Edit(CardIPC(), picker).prepare('0xb')
        self.assertNotIn('release:0xb', [c.value for c in picker.prompts[0][1]])

    def five_faces(self, cover):
        """A card with five faces of its own on a core that holds six, Back showing two apps; 0x11 is free to add."""
        ipc = CardIPC(full=True)
        for address in ('0xe', '0xf', '0x10', '0x11'): ipc.clients[address] = window(address)
        for index, w in enumerate(ipc.clients.values()): w['at'] = [index * 600, 0]
        ipc.snapshot['containers'][0]['faces'] += [['0xd'], ['0xe'], ['0xf']]
        ipc.snapshot['containers'][0]['cover'] = '0x10' if cover else None
        ipc.snapshot.update(layout_controls=True, container_max_faces=6)
        return ipc

    def test_a_cover_counts_toward_the_faces_a_card_holds(self):
        for cover, offered in ((False, True), (True, False)):
            with self.subTest(cover=cover):
                ipc, picker = self.five_faces(cover), Picker(None)
                with self.assertRaises(setup.Cancelled): setup.Edit(ipc, picker).prepare('0xb')
                choices = {c.value: c for c in picker.prompts[0][1]}
                self.assertEqual('add_face' in choices, offered)
                if offered: self.assertIn('Face 6', choices['add_face'].detail)
        # A cover that comes while the menu is open still counts.
        ipc = self.five_faces(False)
        flow = setup.Edit(ipc, Picker('add_face', '0x11'))
        plan = flow.prepare('0xb')
        ipc.snapshot['containers'][0]['cover'] = '0x10'
        with self.assertRaisesRegex(setup.SetupError, 'already has 5 faces and a cover, the most it can hold'):
            flow.apply(plan)
        self.assertNotIn(('action', 'attach face'), ipc.mutations)

    def test_a_new_face_is_offered_only_by_cores_with_room_for_one(self):
        for max_faces, offered in ((None, False), (3, False), (4, True)):
            with self.subTest(max_faces=max_faces):
                ipc, picker = self.three_faces(max_faces), Picker(None)
                with self.assertRaises(setup.Cancelled): setup.Edit(ipc, picker).prepare('0xb')
                self.assertEqual('add_face' in [c.value for c in picker.prompts[0][1]], offered)
        # A two-face card on a core that holds more faces may grow.
        ipc, picker = CardIPC(), Picker(None)
        ipc.snapshot['container_max_faces'] = 4
        with self.assertRaises(setup.Cancelled): setup.Edit(ipc, picker).prepare('0xb')
        add = next(c for c in picker.prompts[0][1] if c.value == 'add_face')
        self.assertIn('Face 3', add.detail)


class FullscreenEditTest(unittest.TestCase):
    def fullscreen(self, native=True, full=False):
        ipc = CardIPC(full=full)
        ipc.snapshot['containers'][0].update(native_group=native, fullscreen=True)
        ipc.clients['0xb']['fullscreen'] = 2
        return ipc

    def test_add_marks_by_address_without_focusing_the_new_app(self):
        ipc = self.fullscreen()
        ipc.snapshot['marked'] = None
        flow = setup.Edit(ipc, Picker('add', '0xc'))
        flow.apply(flow.prepare('0xb'))
        self.assertEqual(ipc.mutations, [('focus', '0xb'), ('action', 'mark 0xc'),
                                         ('focus', '0xb'), ('action', 'attach horizontal'), ('focus', '0xc')])
        self.assertNotIn(('focus', '0xc'), ipc.mutations[:-1], 'the new app is focused only after it joins the card')

    def test_failed_add_restores_the_previous_mark_by_address(self):
        ipc = self.fullscreen()
        ipc.snapshot['marked'] = '0xd'
        flow = setup.Edit(ipc, Picker('add', '0xc'))
        plan = flow.prepare('0xb')
        ipc.refuse_attach = True
        with self.assertRaisesRegex(setup.SetupError, 'too small'): flow.apply(plan)
        self.assertIn(('action', 'mark 0xd'), ipc.mutations)
        self.assertNotIn(('focus', '0xd'), ipc.mutations)
        self.assertNotIn(('focus', '0xc'), ipc.mutations)
        self.assertEqual(ipc.snapshot['marked'], '0xd')

    def test_layout_and_removal_continue_while_fullscreen(self):
        ipc = self.fullscreen(full=True)
        ipc.clients['0xb']['at'], ipc.clients['0xc']['at'] = [0, 0], [600, 0]
        ipc.snapshot['layout_controls'] = True
        flow = setup.Edit(ipc, Picker('layout', 'layout vertical'))
        flow.apply(flow.prepare('0xb'))
        self.assertEqual(ipc.mutations, [('focus', '0xb'), ('action', 'layout vertical')])
        ipc.mutations.clear()
        flow = setup.Edit(ipc, Picker('release:0xc'))
        flow.apply(flow.prepare('0xb'))
        self.assertIn(('action', 'release'), ipc.mutations)

    def test_ungroup_and_reopen_wait_until_fullscreen_ends(self):
        ipc = self.fullscreen()
        ipc.snapshot['repair_cards'] = True
        picker = Picker(None)
        with self.assertRaises(setup.Cancelled): setup.Edit(ipc, picker).prepare('0xb')
        values = [c.value for c in picker.prompts[0][1]]
        self.assertNotIn('unpair', values)
        self.assertNotIn('repair', values)
        picker = Picker(None)
        with self.assertRaises(setup.Cancelled): setup.Edit(self.fullscreen(full=True), picker).prepare('0xb')
        self.assertNotIn('unpair', [c.value for c in picker.prompts[0][1]])
        plan = setup.EditPlan('0xb', deepcopy(ipc.snapshot['containers'][0]),
                              {a: ipc.clients[a] for a in ('0xa', '0xb')}, 'unpair')
        with self.assertRaisesRegex(setup.SetupError, 'Leave card fullscreen'): setup.Edit(ipc, Picker()).apply(plan)
        self.assertEqual(ipc.mutations, [])

    def test_hy3_or_unrelated_fullscreen_still_refuses(self):
        for case in ('hy3', 'other'):
            with self.subTest(case=case):
                ipc = self.fullscreen(native=case != 'hy3')
                if case == 'other':
                    ipc.clients['0xb']['fullscreen'] = 0
                    ipc.clients['0xd']['fullscreen'] = 2
                with self.assertRaisesRegex(setup.SetupError, 'Leave fullscreen'):
                    setup.Edit(ipc, Picker('add', '0xc')).prepare('0xb')
                self.assertEqual(ipc.mutations, [])

    def test_mark_address_rejects_anything_but_an_address(self):
        ipc = CardIPC()
        for value in ('0xc; flip', 'mark', None, '0xZ'):
            with self.assertRaises(setup.SetupError): setup.mark_address(ipc, value)
        self.assertEqual(ipc.mutations, [])

    def test_name_face_action_applies_through_edit_flow(self):
        ipc = CardIPC()
        ipc.snapshot['containers'][0]['names'] = ['', '']
        original_action = ipc.action
        ipc.action = lambda act: (original_action(act), 'ok: ok')[1]
        picker = Picker('name_face', 'Research')
        picker.input = lambda prompt: picker.choose(prompt, [])
        flow = setup.Edit(ipc, picker)
        plan = flow.prepare('0xb')
        self.assertEqual((plan.action, plan.name), ('name_face', 'Research'))
        flow.apply(plan)
        self.assertIn(('action', 'card 1 name 2 Research'), ipc.mutations)


if __name__ == '__main__': unittest.main()
