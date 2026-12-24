# Changelog

## Unreleased

- Added a drop band: `dropzone set <id> <0x address> screen [label]` puts one
  wide target across the top centre of the monitor a window is on. It is still
  for a whole drag: picking up a tiled window makes the others fill its place,
  and a zone placed on one of those moves away from the pointer. No window hides
  the band, and it stands in for the drop targets of a card the window covers,
  whichever side of that card is up. Status reports `"dropzone_screen": true`
  ([details](docs/SCRIPTING.md#drop-zones)).

## 0.3.0-rc.34 — 2026-12-24

- Added external window drop zones (`dropzone`) and scripted card attachment
  (`card <id> attach`), an on-screen click-to-build card picker (`pick`),
  hidden pre-sized app staging (`stage` / `stage_cover`) with direct Unix
  socket IPC in `scripts/workflow.py`, a per-turn framebuffer pool for live
  flips, floating titlebar pane spacing and layout swap, and a themed showcase
  demo (`scripts/showcase.py`); disabled the experimental `card_frame` header
  by default.
- Fixed: see-through windows flickered as a card turned. Their Hyprglass glass
  was switched off for the turn and the wallpaper, blurred another way, took its
  place in the first frame and left in the last. Glass now stays with its window
  in every transition, and Hyprflip no longer touches Hyprglass's tags.
- Fixed: a browser turned into view first showed the page, and after a resize the
  layout, it had when it was last seen, and replaced it in the middle of the turn.
  The apps of the side to come now draw from the start of the turn.
- Slide, Fade, Dissolve and Portal keep the side in view live and begin and end
  on exactly the picture at rest: window shadows, borders and blur no longer jump
  in their first and last frames. A slide by three fingers settles without a
  last visible step.
- `hyprctl hyprflip status` reports `turn_glass`: the windows of the last turn
  drawn with their glass, and those that missed it.
- `tests/glass_workflows.py`, one of the release suites, compares the first and
  last frames of every transition with the picture at rest, and checks that an
  app comes into view up to date.
- Hardened the C++/GLES plugin, Python helper/installer scripts, Omachill
  adapter, and example Lua modules:
  - Eliminated Lua `longjmp` / C++ RAII UB and escaping exceptions across all
    Lua and IPC entrypoints; validated Lua strings (`luaL_checklstring`),
    numeric bounds, and finite JSON numbers, and sanitized invalid UTF-8 in
    JSON output.
  - Added compositor null/lifetime guards across `FlipTransformer`, `TurnGlass`,
    `Reveal`, `Stage`, `FloatingCards`, `CloseReasons`, `CardDrop`, `CardFrames`,
    `CardPicker`, `FaceSwitcher`, and `Controller` (including RAII `m_mutating`,
    balanced `TurnGlass::open`/`close`, `makeEGLCurrent()` before GL texture
    teardown on config reload, and bounded `m_keysDown`/`m_reservations`).
  - Fixed `CardPicker` 1-based face index off-by-one, replaced the $O(\text{diff})$
    pixel loop in `SplitLayout::sharedSplit` with $O(n^2)$ bulk distribution,
    added `CardFrames` mouse-move/layout fast paths, and eliminated redundant
    window/state scans in `Controller` and `FloatingCards`.
  - Fixed Hyprland 0.57 `workspace.id == 0` special-workspace staging detection
    in `Unattended.open`, empty `XDG_*` env var fallbacks across Python and Lua,
    `install.py` rollback when the plugin is already unloaded, `uninstall.py`
    rollback ordering and request locking, `control.py` post-handoff `pick`
    revalidation and accent/divider rollback, `examples/shortcuts.lua` nil
    `hl.bind` handling, `RecipeStore` schema/size/symlink hardening, `Hyprctl`
    socket timeouts/EOF/size caps, `showcase.py` Lua/QML/INI escaping and
    live config restoration, and O(1) indexed/lazy `DesktopApps` lookups.

## 0.3.0-rc.33 — 2026-12-10

- Ported the core C++/GLES plugin and build/hyprpm targets to **Hyprland 0.57.2**
  (`11cbc6c577`, Aquamarine 0.16.0, Lua 5.5): updated for the 0.57 window and
  presentation headers, `Render::CRenderContext` and `Event::SRenderStageEvent`
  render hooks, `IPC::Socket1::SCommand` registration with clean teardown on
  unload, and explicit shader UV clip matrices (`sampleToClip` and
  `backdropToClip`).
- Updated `scripts/workflow.py`, `scripts/card_restore.py`, and tests to handle
  special workspaces that omit `workspace.id` in Hyprland 0.57's `hyprctl -j`
  output.
- Updated installation and compatibility documentation for Hyprland 0.57.2 and
  matching Lua libraries.

## 0.3.0-rc.32 — 2026-12-03

- `scripts/setup.py` (`--cards` / `--launch`, bound to C and L) now routes to
  standalone `hyprcards open <page>` when the Omarchy OmaCards panel is
  unavailable and `hyprcards` is on `PATH`, before falling back to interactive
  menus; `--legacy` continues to bypass both panels.
- Updated companion documentation and release tooling links to
  `https://github.com/nocstah/hyprcards` (covering both standalone Hyprcards and
  the OmaCards Omarchy bar plugin).

## 0.3.0-rc.31 — 2026-12-02

- Clicking a face preview in the face switcher highlights it on press and turns
  cleanly to it on release instead of cancelling the flip while the button is
  still held; clicking outside the panel dismisses the switcher without turning.
- `card <id or address> reveal still` now works without an explicit speed, and
  unloading the plugin during a reveal stand-in or slide wait cancels pending
  callbacks cleanly and restores window fade opacity.
- Closing a focused cover now moves keyboard focus to the face the card returns
  to, uncovering an unfocused card no longer steals focus from outside windows,
  and finishing a turn restores resting opacity and dimming on every unfocused
  pane of a multi-pane face.
- Hardened core lifecycle, input and restore paths: fixed `announce` short-input
  parsing, validated `swipe` and `restore` numeric/percent-encoded inputs,
  reverted interrupted swipe drags to their source face, cancelled active
  switchers and swipes on workspace/monitor/reload/lock events, preserved
  fullscreen geometry on floating-card operations, and guarded GL/EGL teardown
  and raw pointer lifetimes across layout and Lua callbacks.
- Fixed the `name_face` reserved action in `scripts/workflow.py`'s edit flow,
  preserved face names when merging saved cards, handled faces literally named
  `owner` in `scripts/card_restore.py`, removed `installed-files.json` and
  `update-result.json` during uninstall, and hardened malformed-output and
  zero-size handling across the helper scripts and example Lua modules.
- Split `src/Controller.cpp` into focused modules (`Controller.cpp`,
  `ControllerActions.cpp`, `ControllerInput.cpp`, `ControllerState.cpp`,
  `ControllerUtil.hpp`), kept `tests/core_test.cpp` compatible with both C++20
  and C++23, resolved all compiler warnings, and formatted all C++ sources with
  `.clang-format`.

## 0.3.0-rc.30 — 2026-11-26

- `card <id or address> reveal … still`, for a window that has already taken
  the place at once, such as Herdr's window standing over the place of the card
  that left: the held picture is drawn over it and slides off the way the switch
  went, or fades, once the window has drawn at its size. The window never moves
  or animates, and its `no_anim` stays for the caller. Status reports
  `"reveal_still": true`.
- A card parked in the same batch as its `hold` or `leave` goes at once instead
  of also fading out in its tile, which Hyprland does for any window moved away
  from a workspace in view: that fade showed over or beside the picture, and
  where a window moved out of the place at once, as a ghost of the card. A
  covered card's own apps, which the cover hid, go at once too.
- A picture behind a see-through window has the window's blur under it (the
  wallpaper's alone for Hyprglass's glass and `xray`), so it looks as the
  window did instead of showing what is under it, tinted.

## 0.3.0-rc.29 — 2026-11-18

- The face switcher shows each face as it looks when turned to. An app still
  fading in, after it opened or came from another workspace, made its face's
  preview dark for as long as the switcher stayed open, and with
  `inactive_opacity` or `dim_inactive` set every face but the one shown was
  dimmed or see-through, on a fullscreen or maximized card too. Turns that use
  snapshots draw such apps the same way.
- Taking the focused app out of a fullscreen or maximized card left no window
  with the keyboard, so keys went nowhere. The card stays fullscreen or
  maximized over the app it released, and Hyprland takes the keyboard from a
  window under it without giving it to another. The keyboard now stays in the
  card, on the side it shows. Out of fullscreen it still stays on the released
  app. Uncovering a fullscreen or maximized card whose cover had the keyboard
  leaves it in the card the same way.

## 0.3.0-rc.28 — 2026-11-18

- A card with one face of its own under a cover no longer unfolds, which only
  set the cover beside its face: "This card has one face of its own.", as for
  moving an app to the other side. Folding a card that is already unfolded
  still works.
- A held key that repeats no longer ends a turn as another key does. On a
  MacBook a held Fn repeats as a release and a press at once, so the first
  Fn+F8 (a key bound to `flip`) flipped without its animation; further presses
  with Fn still held animated. A different key pressed during a turn still
  finishes it at once.
- `scripts/release.py --trailer TEXT` adds a trailer, such as a co-author, to
  the release commit and the pin commit.

## 0.3.0-rc.27 — 2026-11-18

- A card can be marked with the program that manages it: `card <id> owner
  <name>` (`-` clears it), or `owner <name>` in the restore that builds it.
  `status` reports each card's `owner` and `"card_owner": true`. The mark is
  never a lock; it stays with the card until the card goes, and an update keeps
  it (a core without marks gets the card unmarked). See
  [Mark the program that manages a card](docs/SCRIPTING.md#mark-the-program-that-manages-a-card).
- The card helper's `open` takes `owner` and marks the card in the same batch;
  its reply and `capabilities` say whether it could. Snapshot cards report
  `owner`, and capabilities `card_owner`, so a panel can say who manages a card.
- An update names the program that rebuilds the cards it left apart: "OmaRelay
  rebuilds them", "Could not keep a card OmaRelay manages", and each `apart`
  entry of `update-result.json` has its `owner`.
- `scripts/release.py <version>` makes a release in one command: the
  changelog heading, README and beta guide, the unit tests, the release commit
  and tag, and the `hyprpm.toml` pin. It refuses until TESTING.md records the
  release's checks, and pushes nothing.

## 0.3.0-rc.26 — 2026-11-18

- An update with `scripts/install.py` keeps parked cards: the new core
  rebuilds a card on the special workspace it was parked on, unseen, with its
  faces, the face it shows and its size, and the installer says how many of the
  cards it kept were parked. Before, every parked card came apart into separate
  windows for the program that parked it to rebuild. A parked card that is
  fullscreen still stays as separate windows. A quiet restore without a cover
  now builds a card whose apps are all on one special workspace; cores that do
  this report `"restore_parked": true`.
- Programs that keep their own cards can see an update through: the installer
  takes the card request lock before it changes anything (and stops, changing
  nothing, if a menu or another program keeps it for 10 seconds), marks the
  update in `$XDG_STATE_HOME/hyprflip/updating`, writes what became of the
  cards to `update-result.json` beside it, and has the new core post
  `hyprflip>>updated,<release>` on Hyprland's event socket. See
  [Through an update](docs/SCRIPTING.md#through-an-update).
- The helper snapshot says whether what runs is what was installed:
  `install_check` names the helper files changed since the install, and whether
  the running core was loaded from the installed file as it is now. The core's
  `status` reports the file it was loaded from in `loaded_file`, and
  `scripts/bootstrap.py` records each installed file in
  `installed-files.json`.
- Cards in the snapshot report `has_cover`, true while a cover is on the card
  even when it shows a face of its own, so a panel counts the cover before it
  offers another face.

## 0.3.0-rc.25 — 2026-11-18

- A card can be built under its cover in one call: `restore … cover
  <address>`. With a cover the back may be left out, so the card has one face
  of its own and turns between it and the cover. The card is built on the
  cover's tile, so it takes that tile exactly and the cover stays in it (with
  card frames on, under the card's header, as with `card <id> cover`), and
  it shows the cover from its first frame, the keyboard staying there. Cores
  that have it report `"restore_cover": true`. A `face …` group before the
  back, or any face after the cover, is refused. See
  [Build a card under a cover](docs/SCRIPTING.md#build-a-card-under-a-cover).
- An update with `scripts/install.py` keeps a covered card with one face of
  its own under its cover, on the face it showed. Before, it took the card
  apart and left it to the program that built it.
- The card helper's unattended requests handle cards of one face: `open`
  takes `cover` (build the card under that window, in its tile, in the same
  batch) or `tiles` (bind and launch the apps, then leave them as tiles), and
  a definition of one face opened with neither is `needs_cover`. `save` and
  the new `put` action keep definitions of one face in a `one_face` map of the
  caller's store, only for requests that send `one_face: true`; others get
  `one_face_store` and the store is left alone. Older helpers ignore the map
  and keep reading the card of two faces saved under the same name.
  `capabilities` lists `put` and says `one_face`. See
  [Cards of one face](docs/SCRIPTING.md#cards-of-one-face).
- Fix: on a covered card with one face of its own, Edit card no longer offers
  to move an app to another face, and the core refuses it with "This card has
  one face of its own."; saving it from the menu says saved cards keep two
  faces or more instead of failing with an empty message.

## 0.3.0-rc.24 — 2026-11-18

- Another module can take one of Hyprflip's keys. It claims the key in the
  global table `hyprflip_claimed_keys` (chord to owner) and binds it itself.
  Guided setup then leaves the key to it: the key is no conflict, and after the
  reload setup checks that exactly one binding, the owner's, is on it. Before,
  a module such as OmaRelay's card key on Super+Ctrl+Alt+O stopped every
  guided-setup install: first with "is assigned to another action" and, with a
  `Hyprflip:` description, at the check after the reload. A claim made before
  Hyprflip's modules load keeps them from binding the key. The shortcut editor
  shows a claimed key with its owner (`owner` in the shortcut rows) and does
  not move it. A claim lasts as long as its module is loaded. See
  [the install guide](docs/INSTALL.md#leave-a-hyprflip-key-to-another-module).
- Guided setup's summary names each key as the shortcut editor set it, and
  names the module a claimed key is left to.

## 0.3.0-rc.23 — 2026-11-18

- Status reports why apps went away: `close_reasons` and `closes` (requested,
  killed, own, unknown; who asked: key, click, other). Hyprflip notes each
  close request and kill as Hyprland sends it and keeps the last 64 closes for
  10 minutes, with the card, face and place each app had, so a program that
  rebuilds cards can leave out an app the person closed and bring back one that
  quit or crashed. See [Why an app closed](docs/SCRIPTING.md#why-an-app-closed).
- Fix: the card helper and `scripts/install-setup.py` no longer fail to read
  the status when an app class or workspace name contains 'Lua error' or
  invalid UTF-8.
- A program can cover a card with a window of its own:
  `hyprctl hyprflip card <id> cover <address>`. On a narrow screen, a workspace
  manager can put the terminal someone works in over a card instead of beside
  it. The window joins the card as an extra face after the last, and the card
  shows it. Flips, the face key and the face switcher go round it like any
  face. `card <id> show cover` and `face cover` turn to it, and
  `card <id> uncover` takes it out as an ordinary tile again.
- For scripts the card keeps its own faces. In `status`, `faces`, `names` and
  `layouts` leave the cover out, and face numbers count only the card's own
  faces, in `card <id> show <n>`, `card <id> name <n>`, `face <n>` and
  Super+Ctrl+Alt+1 to 4. Each container reports `cover` and `covered`, and the
  core reports `"card_cover": true`.
- A card that goes to a special workspace leaves its cover where it was. The
  cover's face takes no other app. If the person releases or closes the cover,
  the card stays, with no cover. See
  [covering a card](docs/SCRIPTING.md#cover-a-card-with-a-window).
- Closing the last app of one of a covered card's own faces takes only that
  face, down to one face of its own and the cover, so turning goes on between
  what is left. Before, the card came apart and the cover had nothing to turn
  to. Parked on a special workspace, a card with one face of its own comes
  apart there, its apps out of sight and the cover in place. In `status` such a
  card lists one face.
- The panel API reports `covered` for each card, and its `face`, `edit`,
  `flip` and `add_face` requests take the cover into account.
- Cards hold up to six faces (a cover counts as one); keys 1-4 stay, faces
  5-6 by flip, swipe or the face switcher.
- Saved-card schema accepts up to 8 faces; unattended open refuses a recipe
  the core cannot hold (`too_many_faces`); capabilities report `max_faces`.
- The edit menu's "Add an app as a new face" counts a card's cover, as the
  panel already did, so a covered card at the most faces no longer offers it.
- Downgrade: an older helper refuses a library with a 5- or 6-face card, and an
  older core leaves such cards' apps apart after reinstall; cut them to four
  faces first.
- Internal: ContainerABI 10.
- `scripts/install.py` keeps covers through an update. It takes each cover
  off before the unload and puts it back once the card is back in its tile,
  covered or showing the face it showed. Before, the card came back without its
  cover, and the cover was left as a stray tile beside it. A covered card with
  one face of its own comes apart into ordinary tiles, for the program that
  built it to rebuild. The recovery file and a failed update's way back keep
  the covers too.
- The move keys and Super+J act on the focused window again when it is beside
  a card. Since 0.3.0-rc.18, with `nearby_card` on, `in_container()` and
  `face_size()` also answer for the one card beside a window in no card, so the
  card keys reach that card. The shipped movement module took that answer to
  mean the window was in the card. Super+Shift+<number>,
  Super+Shift+Alt+<number> and Super+Shift+arrows on such a window, such as a
  new app opened beside a card, asked the card to move. The card refused with
  "Focus a multi-app card to move it as a unit." and nothing moved. Super+J
  from the guided setup likewise asked the card's two-app face to turn and was
  refused. Both now act on a card only when the focused window is in it
  (`card_box()` answers only for a card's own windows). Otherwise they move or
  split that window as Hyprland does. Flip, the face keys, peek, unfold and
  card fullscreen still reach the card from beside it.
- Super+Shift+arrow from a window in no card toward a card beside it moves
  the window past the card, which stays whole. Hyprland swaps no window with
  a card's locked group, so the key did nothing there. It now uses Hyprland's
  window move when the nearest tile in that direction is a card. Every other
  neighbour is swapped as before, since Hyprland's window move would also
  cross to the next monitor at a screen edge.
- The number keys of the movement module follow Omarchy's per-monitor
  workspaces where Omarchy has them. Omarchy 4.5 gives each monitor its own
  1…10, so on a second monitor Super+Shift+3 means that monitor's third
  workspace, as Omarchy's own key does; the module took a card or window to
  workspace 3 instead. A window in no card now moves with Omarchy's own key.
  A configuration can define `hyprflip_workspace_id(number)` for a numbering
  of its own, which the module asks when a number key is pressed
  (docs/INSTALL.md).
- `scripts/install-setup.py --navigation` installs the movement module as
  `hyprflip-navigation.lua` and loads it, and later runs keep it current.
  Without `--navigation` it is updated only while it is as an install or a
  release left it: a copy with changes of its own stays as it is, and
  `--navigation` replaces it, keeping that copy with the backup. Before, the
  module was copied by hand and no installer updated it. `scripts/bootstrap.py
  --navigation` passes the option on.
- The movement shortcuts can be switched off again.
  `scripts/install-setup.py --no-navigation` removes `hyprflip-navigation.lua`
  and its require line, keeping a copy with changes of its own with the backup,
  and later runs leave the shortcuts off. Panels switch them through the
  helper: snapshots report `capabilities.navigation`, `navigation` (`on`,
  `edited` or `off`) and `navigation_choice`, and the `navigation` action turns
  them on or off and reloads Hyprland, so the keys change at once, without a
  handoff. For that the guided setup puts the shipped module beside the helper,
  as `~/.local/lib/hyprflip/navigation.lua`. The user's choice is kept in
  `~/.local/state/hyprflip/navigation-choice`: `--navigation`,
  `--no-navigation` and the action write it, and `scripts/uninstall.py` removes
  it, so that a later install counts as a new setup.
- `hl.plugin.hyprflip.card_of(address)` returns the id of the multi-app card
  a window is in (the focused window without an address) and the number of
  apps on its shown face, or nil. Unlike `in_container()` and `face_size()`,
  it never answers for the card beside a window. The shipped key modules use
  it, and fall back to `in_container()`, `face_size()` and `card_box()` on an
  older core.
- `tests/key_suites.py` runs every compositor suite that loads the shipped key
  modules, each in its own nested session; CONTRIBUTING.md now has a release
  checklist that runs it. `tests/workflows.py` already caught the bug above,
  but it had not been run since 0.3.0-rc.18.
- On an existing install, the next guided-setup install brings all of this:
  it rewrites `hyprflip-setup.lua`, and it updates `hyprflip-navigation.lua`
  when that is the unchanged copy from docs/INSTALL.md. A copy you have
  edited stays as it is; move your changes into your own configuration (a
  numbering into `hyprflip_workspace_id`) and run it with `--navigation`.

## 0.3.0-rc.22 — 2026-11-13

- Updating in place builds again. 0.3.0-rc.21 reused the Lua 5.4 that an
  older build directory had found, saw it did not match the Lua 5.5 Hyprland
  links, and stopped at the build step, so OmaCards' panel, hyprpm and `make`
  could not update an existing Hyprflip; a fresh clone built. Nothing was
  installed or reloaded when it stopped. The build now searches again in a
  directory configured for another Lua.

## 0.3.0-rc.21 — 2026-11-13

- `scripts/uninstall.py` removes Hyprflip as its installers put it in place:
  - their lines in hyprland.lua;
  - the plugin, unloaded with a reload, with open cards coming apart into
    ordinary windows;
  - the helper;
  - the Lua modules and the installers' backups, which move to
    `~/.local/state/hyprflip/uninstalled-<time>/`.

  Saved cards and preferences stay unless `--purge`. A new configuration error
  puts everything back, and a parked card stops it before it changes anything.
  The Inapse Spaces installer runs it to reverse its own Hyprflip install.
- The plugin is built against the Lua that Hyprland links instead of always
  Lua 5.4. Hyprland runs the plugin's Lua functions on its own Lua state, and
  Arch's hyprland 0.56.2-4 links Lua 5.5, so the plugin was compiled with 5.4
  headers and called into 5.5. The calls it makes happen to be the same in
  both, so nothing broke, but a change could have. The build reads the Lua
  library from Hyprland (`-DHYPRFLIP_LUA=5.5` sets it by hand), a new self-test
  fails if the plugin links any other, and the installer's check names the
  package for that Lua: `lua` for 5.5, `lua54` for 5.4.

## 0.3.0-rc.20 — 2026-11-11

- Changing face moved from Super+Ctrl+Alt+F to **Super+Ctrl+Alt+Tab**, and the
  action is called Change face instead of Flip card: on cards of three or four
  faces it changes face more often than it flips. It works like Alt+Tab: a tap
  goes back to the last face shown, and holding it opens the face switcher, where
  Tab steps. Omarchy 4.5 binds Super+Ctrl+Alt+F to its full-screen desktop toggle,
  so the installer stopped there; Super+Ctrl+Alt+Tab is free. A key saved in the
  shortcut settings stays, and configs that still call the action "turn window
  over" stay editable there.
- A slide lets the apps it waits for draw while they wait unseen. An app given
  another size out of sight draws only when Hyprland says it may, and Hyprland
  says so as it draws the app, which it does not while the slide waits. An app
  that drew every frame when it went out of sight (a spinner, a blinking caret)
  waited for that word: the slide waited its full 200 ms and the app still came
  in at its old size, the background showing where its picture no longer
  reached. The word now comes each frame of the wait, and the slide begins once
  the app has drawn, within a frame or two.
- An unattended `open` gives a bound window to a face it alone can fill. A
  definition that names an app on two faces, with one window of it bound and
  another open elsewhere, put that window on the first face and left the other
  empty, so the card was `incomplete` and could never be opened again, even
  though one window was enough for every face to have an app.
- A tiled card's faces slide inside the card. Its place in the layout also
  holds the gap towards the window beside it, and a slide (a card with three or
  more faces, or the slide transition) was drawn across that whole place, so
  the gap beside the card shrank by half until the slide ended.

## 0.3.0-rc.19 — 2026-11-10

- The panel helper has a `face` action that shows any face of a card and
  focuses a chosen app on it, without opening Edit card's action chooser.
  Snapshots report `capabilities.show_face`. Panels can now select an app on
  a hidden third or fourth face directly; before, they could only flip a
  two-face card or open the chooser.

## 0.3.0-rc.18 — 2026-11-10

- Edit card offers **Ungroup card** on a side with several apps too, not only
  on a side with one app, matching the direct Ungroup shortcut. Panels can use
  it from any face: snapshots report `capabilities.ungroup_any_face`.
- A panel request for a card that changed since its snapshot says “The card
  changed. Try again.” instead of pointing to a Refresh Cards button that
  OmaCards no longer has.
- A parked card keeps its apps at the size they had on screen instead of
  taking its special workspace's layout unseen. Brought back to the tile it
  left, it is already drawn at its size, so a sliding reveal starts at once
  rather than waiting up to 200 ms for its apps to redraw. Showing that special
  workspace lays the card out there at once. `status` reports
  `last_slide_wait_ms`, how long the last slide waited.
- A reveal that slides waits, up to 200 ms and with the held picture still in
  place, until each app has drawn at the size of its tile. A card parked at
  another size no longer shows its old layout for a few frames and then
  reflows on its way in.
- Card keys work from beside a card. With `plugin:hyprflip:nearby_card`
  (on by default), flip, the face keys and switcher, peek, unfold and card
  fullscreen act on the one card shown on the focused window's workspace when
  that window is in no card, such as the terminal beside OmaRelay's workspace
  card; the focus stays where it is. With two cards there, nothing happens.
  Off, the keys act only inside a card. The panel helper has the switch:
  `nearby` action, `capabilities.nearby` and `nearby_card` in snapshots.

## 0.3.0-rc.17 — 2026-11-10

- `scripts/bootstrap.py` records the release it installed, the newest release
  tag its commit contains, next to the commit in
  `$XDG_STATE_HOME/hyprflip/installed-release`. The helper's snapshot reports
  it as `installed_release`, so a panel can accept a minimum release or any
  later one instead of one exact commit, and never offers an older Hyprflip
  as an update. Helper protocol 1 is unchanged.
- `card <id or address> reveal [speed] [up|down]`: with a direction, what
  arrives slides into its tile from below (`up`) or above (`down`) at the
  window move animation, with no fade, and the held picture of what it
  replaces slides out alongside it. Without one it opens as before. `status`
  reports `"reveal_slide": true`. OmaRelay uses it to move workspace cards in
  the direction you switch workspaces.

## 0.3.0-rc.16 — 2026-11-09

- Cards with three or more faces slide sideways instead of flipping: the faces
  stand in a row, the next comes in from the right and the one before from
  the left, and a face further away slides past the ones between. Two-face
  cards keep the transition chosen; flip, vertical and slide all slide on
  bigger cards, while fade, dissolve, portal and instant are kept.
- Face switcher. On a card with three or more faces, a tap of the flip key
  goes back to the last face shown. Holding it shows a strip of face
  previews: press the key again (or Tab, the arrow keys) to step, a digit
  1–4 or a click to pick, Escape to put it away; letting go turns to the face
  highlighted. `plugin:hyprflip:switcher` (on) and
  `plugin:hyprflip:switcher_delay_ms` (200) control it. Flips from hyprctl,
  scripts and the Flip button still turn to the next face.
- Swipe three fingers sideways over a card with three or more faces to slide
  its faces under your fingers; lifting them settles on the nearest face, and
  a quick flick moves one face. `plugin:hyprflip:swipe_fingers` (3; 0 turns it
  off) sets the fingers. The swipe is taken only over such a card, so a
  workspace swipe elsewhere keeps working. `status` reports `swiping`.
- Super+Ctrl+Alt+1 to 4 go straight to a face of the focused card, sliding
  past the faces between (`hyprctl hyprflip face <n>`, Lua
  `hyprflip.face(n)`). They are listed in the shortcut settings.
- Faces can have names, such as Mail or Code, in place of Front, Back, Face 3
  and Face 4: **Name this face…** in Edit card, `hyprctl hyprflip name
  [text]` for the focused face, or `card <id> name <n> [text]`; an empty name
  gives back the default. Names show in the card header, the switcher and
  the drop target, and are kept by saved cards, updates and `restore`
  (`name <n> <percent-encoded name>`). `status` lists `names` per card. The
  internal container interface moves to version 9.
- `hyprctl hyprflip switcher open|step [back]|pick <n>|commit|cancel|last`
  drives the same switcher; `last` goes to the last face. `status` reports
  `switcher` and `switch_pending`.
- Ending a peek on a card with three or more faces returns to the face it
  started from, not the next one round.

## 0.3.0-rc.15 — 2026-11-09

- Cards can have up to four faces. Mark an app and press Super+Ctrl+Alt+N
  (or **Add as new face** in the card menu and OmaCards) to add it as Face 3,
  then Face 4; the card turns to it. Each flip turns to the next face, and the
  last comes round to the front. `card <id> show <n>` turns straight to a face.
- Moving an app to the other side moves it to the next face. Taking the only
  app off a face removes that face while the card keeps at least two; a
  two-face card comes apart as before.
- Unfolding lays every face out side by side, each with the room its apps need.
- Saved cards, updates and `restore` keep every face: `restore` takes faces
  after the back as `face …`, saved definitions hold two to four faces, and
  cards saved by earlier versions load unchanged. `status` reports
  `container_max_faces`; the panel protocol adds face names and
  `capabilities.faces`, and stays at version 1.
- The card header names the face shown, such as “Face 3 of 3”.

## 0.3.0-rc.14 — 2026-11-09

- hy3 is retired. Cards are built by the core alone, tiled on Omarchy's
  default dwindle layout or floating; the hy3 integration, its provider
  build, updater and container trial are gone, and `status` no longer reports
  `hy3_provider`. Cards from the hy3 provider must be ungrouped
  (Super+Ctrl+Alt+U) before updating; [the install guide](docs/INSTALL.md)
  explains the switch.
- Attaching and releasing apps have default keys again: Super+Ctrl+Alt+H adds
  the marked app beside the focused pane, V below it, and E takes the focused
  app out of its card. They are set by the guided setup module and can be
  changed in OmaCards like the other shortcuts.
- Releasing a pane keeps the focus where it was, instead of moving it to the
  card's first app.
- Moving a pane to the other face keeps the proportions of the panes it leaves
  and joins, gives the moved app an even share, and turns the card to show it.
- Replacing an app in a tiled card trades the two apps' tiles, so the incoming
  app takes the outgoing one's place at the same size, and the outgoing app
  gets the incoming one's old tile. A replacement whose outgoing app cannot fit
  the incoming tile is refused before anything moves.
- Reopening a card's missing apps tries the card's present box first, keeping
  its id, and rebuilds the whole card only when the apps do not fit.
- Every nested test suite runs on dwindle with the core alone.

## 0.3.0-rc.13 — 2026-11-09

- Opening a saved card that is already open on another workspace brings it to
  the workspace you are on, instead of sending you to it. A card saved for a
  workspace of its own still goes there. Saved-card rows say so: “Bring here
  from workspace 1”, or “Open on this workspace”.
- Opening a saved card that was saved floating, and is open as a tile, floats
  it again at a size that fits its apps. A tile in half a 14" screen is too
  narrow for ChatGPT beside Claude Desktop.
- Reopening a card's missing apps rebuilds the whole card in one quiet
  `restore`, as opening a saved card does since 0.3.0-rc.12, instead of
  attaching each app inside the card's present box. That failed with “This
  split is too small for the applications” whenever the box was too small for
  the apps it should hold. Needs a core with `card_ungroup`; older cores keep
  the earlier path.
- Bridge ABI 7 and helper protocol 1 are unchanged.

## 0.3.0-rc.12 — 2026-11-08

- Saved cards open in one step at a size that fits their apps. Opening one
  from the panel, the menus or `control.py` used to build it pane by pane
  inside the front app's tile, so a floating card failed whenever that tile
  was narrower than one app's minimum size, however big the finished card
  would be: a terminal in a third of a 14" screen could not take ChatGPT,
  which needs 480 px. The helper now sends the whole card in one quiet
  `restore`, as unattended opening already did, when the core has
  `card_ungroup`.
- A floating card that has to grow to fit its apps grows on its screen: it is
  moved back from an edge it would cross, along the side it grew. A card that
  fits as given stays exactly where it was asked to be, as an update puts it
  back, on whichever monitor that is.
- Refusals name the app and the sizes. A restore that cannot fit says, for
  example, “Claude needs at least 600 px, so this card would have to be
  1818 px wide, and the screen has 1512. Put fewer apps side by side, or give
  Claude a bigger share.”; mark and pair say which window's place is too small.
  Messages use the app's name from its class, never a window title. A refusal
  for any other limit keeps the general wording. A card that cannot be made
  leaves its apps open where they were.
- Bridge ABI 7 and helper protocol 1 are unchanged.

## 0.3.0-rc.11 — 2026-11-03

- Swap a window or card into a tile with the real open animation.
  `card <id or address> hold` keeps a still picture of what is leaving under
  every window, `card <id or address> reveal [speed]` gives what arrives the
  user's open animation, faster or slower by `speed`, and `card <id or address>
  leave` plays the close animation. All three go in one `hyprctl --batch` with
  the moves, and nothing else moves, takes the focus or moves the pointer.
  `status` carries `"reveal": true`. See
  [swap with an animation](docs/SCRIPTING.md#swap-with-an-animation).
- Take a card or pair apart by its id, shown or parked: `card <id> ungroup`.
  It refuses while one of the card's windows is fullscreen, and `status`
  carries `"card_ungroup": true`. A card ungrouped on screen re-tiles its
  place, so a program that wants the layout kept parks the card first and
  ungroups it there.
- Scripted calls no longer refuse for input elsewhere. `card <id> workspace …
  silent`, `card <id> ungroup` and `restore quiet …` go ahead while the screen
  is locked or a button is held on another window (`card <id> ungroup` does so
  from the start). They still refuse for a grab, a drag-and-drop, a locked or
  confined pointer, a button pressed on one of the card's windows, or while one
  of those windows is moved or resized, a move the app asks for included
  (dragging a GTK header bar). Their busy refusals still start with
  `Finish the active grab or drag`.
- `card …` and `restore quiet …` sent with hyprctl no longer show a
  notification, desktop or Hyprland's own, a bare `restore quiet` included: the
  program that sent them reads the reply. A refused plain restore or Lua call
  still notifies.
- `control.py unattended` opens a saved definition as a card, and saves a live
  card by its id, for programs that build cards while the user works
  elsewhere. It asks nothing, notifies nothing and prints one JSON line. It
  never switches the workspace or moves the pointer, and when one of its apps
  takes the keyboard, it gives the keyboard back to the caller's `focus` where
  it can. Its store is the caller's own and never keeps a window title. See
  [open and save cards unattended](docs/SCRIPTING.md#open-and-save-cards-unattended).
- Saved cards leave hidden cards alone. A card another program parked on a
  special workspace is no longer shown as open, gone to, revealed or filled in
  with missing apps. An app it holds is never offered, and opening names it
  (“… is held by a hidden card”) instead of taking it.
- Updating the core leaves hidden cards as separate windows on their special
  workspace and says how many; the program that parked them rebuilds them.
  When the new core refuses to rebuild one card, its apps stay as separate
  windows and the other cards are still kept. Before, that refusal aborted the
  whole update, since Hyprland 0.56's hyprctl exits 7 on it. When Hyprland
  cannot be reached, the update is still rolled back and the recovery file
  kept.
- An update leaves the keyboard, the pointer and what each monitor shows as
  they were. It rebuilds cards quietly, so the last one no longer takes the
  keyboard and shows its workspace. Unloading the core takes the keyboard from
  most apps of a multi-app face, and it now goes back to that app once the cards
  are rebuilt, before any tile is corrected; on an app the card no longer shows,
  it stays on the shown side. If it ends up otherwise, or Hyprland did not say,
  the installer prints a line saying so.
- Every card is rebuilt before any tile is corrected, so two tiled cards alone on
  a workspace, with `dwindle:default_split_ratio` unset, no longer end up with one
  squeezed to a sliver. Putting a tiled card
  back in its tile no longer warps the pointer. It shows the card's workspace and
  moves the focus to its monitor only for those steps: the workspace each monitor
  showed, an open special workspace, the focused monitor and the keyboard come
  back afterwards, also with the keyboard on another monitor, on nothing or in a
  special workspace. The steps act only while the card has the keyboard, so a focus
  that moves meanwhile stops them and keeps the keyboard, and the card's size comes
  back only once it is in its corner, as a resize from elsewhere squeezes another
  tile.
- A tiled card stays where the reload left it, no other tile is rearranged and the
  installer prints a line saying so, if it does not take the keyboard, while any
  monitor shows a named workspace, which a focus could not show again, or with the
  keyboard in a special workspace open over it and `input:special_fallthrough` on.
  While a window on its workspace is fullscreen or maximized, that window stays so
  and the tile is left as the rebuild made it, also after that ends. A rollback
  still restores plainly and corrects no tile, since an older core refuses quiet
  restores, so the last card rebuilt gets the keyboard and shows its workspace,
  and a tile the reload moved stays moved. With two more tiles on a workspace,
  tiles can still end up elsewhere and at other sizes: see `TESTING.md`.
- A card the new core refuses to rebuild no longer shows a notification: the
  installer prints why, and `bootstrap.py` reports how many it could not keep,
  how many hidden cards it left, how many tiles it could not check or return and
  whether the keyboard or what a monitor shows is not as it was.

## 0.3.0-rc.10 — 2026-11-01

- Drive a card by its id without taking the focus: `card <id> show
  <front|back>`, `card <id> flip` and `card <id> workspace <workspace>
  [silent]`. A native card can now move to named and special workspaces, so a
  program can park it out of sight; Find and drag-to-add already leave such
  cards out. `restore quiet` builds a card and leaves the focus where it is,
  and `status` names each card's workspace. See
  [driving cards from other programs](docs/SCRIPTING.md).
- A card turned while the focus is elsewhere gets its resting opacity and dim
  back when the turn ends.

## 0.3.0-rc.9 — 2026-10-17

- Keep window titles off command lines. The Omarchy menu receives its rows
  as a command-line argument, which other local users can read from `/proc`,
  so app pickers there no longer include window titles: every candidate
  window's title was exposed, not just the chosen one's. Rows show the app,
  workspace and status, and two windows of the same app are numbered.
  Fuzzel, Rofi and Wofi read rows on stdin and still show titles. Set
  `HYPRFLIP_MENU_TITLES=1` to show titles in the Omarchy menu on a computer
  only you use.
- Opening a saved card now completes an open card that still holds part of
  it, instead of failing with “… is already open but unavailable”. With Gmail
  and Telegram open as a card and WhatsApp closed, opening the saved card
  goes to that card and reopens WhatsApp in its slot, as Reopen missing apps
  does. Apps must still be on their saved sides; a fullscreen card, or an app
  held by a different card, is left alone as before.

## 0.3.0-rc.8 — 2026-10-15

- Fix Hyprland aborting after Super+G on a floating card. Toggling the group
  could empty the card's group while the card still held it, and the next
  focus read its missing current window (`out_of_range`).
- Fix a face with several apps losing all but one of them during a flip. The
  glass backdrop a pane turns over covered the whole card, so the last pane
  drawn frosted over the others: they vanished into a stationary blur and
  popped back when the turn ended. The backdrop now stays inside each pane's
  own area. It is also only applied to windows Hyprglass actually frosts
  (tagged `hyprglass_enabled`, or its global `enabled`); Hyprglass decorates
  every window, so plain translucent apps had been getting it too.

## 0.3.0-rc.7 — 2026-10-09

- Keep `gaps_in` around tiled cards on dwindle. Hyprland only adds inner gaps
  when a tiled window receives an empty visual slot, and card panes always pass
  one, so a card touched a neighbouring card and sat 5 px from a normal window
  with `gaps_in = 5`. Panes now inset a tiled card's slot by `gaps_in` (including
  workspace rules) on every edge away from the work area, as Hyprland does.
- Turn every face at its focused opacity, undimmed. Focus moves to the other
  face only when a turn ends, so with `inactive_opacity` below 1 or
  `dim_inactive` the incoming face turned translucent and dimmed, then faded
  up afterwards.
- Keep glass faces frosted while they flip. Hyprflip suspends Hyprglass during
  a turn, so a translucent glass face showed the sharp wallpaper through it.
  In the flip transitions, faces that had Hyprglass now turn over Hyprland's
  cached xray blur: one texture lookup per covered pixel, with no extra blur
  pass or buffer. Other windows and the snapshot transitions are unchanged.
## 0.3.0-rc.6 — 2026-10-07

- Keep a tiled card in its tile through an update. While a card is briefly
  separate tiles, dwindle (notably with `smart_split`) can reflow the
  workspace, so a card beside a neighbour came back stacked under it. The
  installer now corrects a restored tiled card with dwindle's own
  `togglesplit`, `swapsplit` and a resize, keeping only steps that bring it
  back. The card description and correction live in `scripts/card_restore.py`.
## 0.3.0-rc.5 — 2026-10-06

- Find app reveals apps in a fullscreen card instead of refusing. Native cards
  and pairs turn while fullscreen; hy3 cards, which cannot, leave fullscreen
  first. An unrelated fullscreen app on the workspace still asks you to leave
  it, since focusing past it would end it anyway.
- `bootstrap.py` records the installed source commit in
  `$XDG_STATE_HOME/hyprflip/installed-commit`, and the helper snapshot reports
  it as `installed_commit`, so OmaCards can offer updates.
- Updating no longer means ungrouping cards. `scripts/install.py` records open
  dwindle and floating cards, reloads the core and rebuilds them with the same
  apps, sides, proportions, focus and floating frame, through a new core
  `restore` action. hy3 cards keep their dedicated updater.
- `scripts/bootstrap.py` checks prerequisites (Hyprland 0.56.2 and matching
  headers, a supported Hyprland commit, CMake, Ninja, pkg-config, C++, Lua 5.4,
  GLES), naming the `pacman` packages for anything missing, then builds,
  self-tests and runs both installers. `--json` streams one event per step for
  panels.
## 0.3.0-rc.4 — 2026-10-05

- Super+J on a native card face with several apps flips them between beside
  and stacked, as it did for hy3 cards; elsewhere it is still Omarchy's
  split toggle. New `layout toggle` action and Lua `face_size()`; guided
  setup installs the binding.
- Keep the background blurred behind translucent cards during slide, fade,
  dissolve and portal. Those transitions draw a snapshot of the card, which
  had turned blur off for every pane; the snapshot's leader now keeps its
  blur and gives Hyprland a matte shaped like the turning card.
- Fix a floating card turning behind another floating window. Focusing a card
  raised only the focused pane's own target, so a card could stay under other
  windows, and a flip passed behind them. Focus and face changes now raise
  every app of the card together, focused app last.
- A native card moved onto a chilled workspace joins Chill like a newly opened
  app instead of being refused, through Omachill's `chillmode.join` (1.5.0, or
  adapter v4). hy3 cards and engines without `join` keep the refusal.
- Omachill 1.4.0 includes the card integration (adapter v1–v3), so updating
  Omachill no longer drops it; `prepare-source.py` is only needed for older
  engines.
## 0.3.0-rc.3 — 2026-10-02

- Show Hyprflip's messages as desktop notifications through `notify-send`
  (mako on Omarchy), with a newer message replacing an older one, instead of
  Hyprland's notification bar. `desktop_notifications = false` restores the
  bar, which is also the fallback when `notify-send` is missing.
- Omachill adapter v3: toggling Chill on a workspace with a fullscreen native
  card leaves fullscreen and chills the card instead of refusing. An hy3 card
  keeps its fullscreen and Chill explains why. v3 upgrades v1 and v2 engines.
- Fullscreen a whole card on dwindle and floating cards. Fullscreening any
  app (or maximizing it) fills the screen with every app on the visible face,
  meeting at a thin divider in the accent color (`accent_color`, else the
  active border color) with no gaps, borders or rounding between them; the
  card frame hides until you leave. The pointer focuses whichever app it is
  over. Flip, peek, unfold and
  face layout changes keep working, and moving focus between the card's apps
  keeps the card fullscreen under every `misc:on_focus_under_fullscreen`
  setting. Leaving fullscreen restores the card's tile or floating frame.
  hy3 cards keep the previous single-app fullscreen. Status reports
  `fullscreen_focus` and `card_dividers`.
- Add, replace, release and drag apps into a fullscreen native card without
  leaving fullscreen. `hyprflip mark 0x<address>` marks an app without
  focusing it, since focusing an outside app would end fullscreen.
- `fullscreen_divider` (0–16 px, default 2; 0 lets apps touch) and
  `divider_color` (`#RRGGBB`; empty follows `accent_color`, then the active
  border) style the line between fullscreen apps.
- A `fullscreen` action (Lua `hyprflip.fullscreen()`) fills the screen with
  the whole card without telling the apps they are fullscreen, so browsers
  keep their toolbars. It follows flips and focus; the action or the normal
  fullscreen toggle leaves. Status reports each card's `fullscreen`.
- Chill mode can take a workspace that holds native dwindle cards. The card
  floats in place as one chilled window at the chilled size, both faces
  sharing that frame, and tiles back into its slot. New `chill_blocked`,
  `card_box` and `card_place` Lua functions support Omachill adapter v2
  (`integrations/omachill/prepare-source.py`, which also upgrades a v1
  engine). `protects_workspace` is unchanged, so engines with only the v1
  guard still keep card workspaces tiled. hy3 cards and fullscreen cards stay
  out of Chill.
- Helper and panel: add a `fullscreen` panel action (targeted like `floating`,
  native dwindle/floating cards only) and a `divider` action (`width` 0–16,
  optional `color` `#RRGGBB` or empty to follow the accent). Snapshots report
  `capabilities.fullscreen`/`capabilities.divider`, `fullscreen_divider`,
  `divider_color`, and per-card `fullscreen` and `native`. The divider width
  and color persist in `$XDG_STATE_HOME/hyprflip` with rollback on failure and
  are reapplied at login by `preferences.lua`.
- Guided setup binds **Super+Ctrl+Alt+Return** to fullscreen the whole card
  (on cores that support it), checks it for conflicts, and lists it in the
  shortcut editor as **Fullscreen whole card**.
- Keep editing a fullscreen native card from the helper: flip, unfold, layout,
  add, replace, remove and Find app no longer ask you to leave fullscreen when
  the only fullscreen app on the workspace belongs to that card. Added apps are
  marked by address (`hyprflip mark 0x…`) so focus never leaves the card.
  hy3 cards, unrelated fullscreen apps, ungrouping and reopening missing apps
  still require leaving fullscreen first.
- Add an optional accent ring around every card, in Classic tabs and Card
  frame appearances. `accent_ring` turns it on; `accent_color` (`#RRGGBB`) sets
  its color. The focused card's ring is fully opaque and other cards' rings are
  quieter. The helper persists both, reapplies them at login, and adds an
  `accent` panel action plus `control.py accent-color` so a shell can follow
  its theme. Status reports `card_rings` for tests.
- Recognise Chromium web apps in saved cards after the default browser
  changes. A card saved with Brave's `brave-gmail.com__-Default` now reopens
  with Helium's or Chrome's `chrome-gmail.com__-Default` instead of waiting
  for a window that never appears. The site and browser profile must still
  match.

## 0.3.0-rc.2 — 2026-09-23

- Let native dwindle and floating cards allocate unequal space to unfolded
  faces according to application minimum and maximum sizes. Keep balanced
  faces when they fit, try both directions, and retain the saved pane layouts.
  Gmail / WhatsApp + Telegram now unfolds in the existing 1440×900 laptop tile.
- Add real GTK regressions at 1440×900 and 1280×800, with Classic and Card frame
  appearance, exact fold restoration and refusal when neither direction fits.
- Validate the published installers with a fresh home, stock Omarchy 4.0.4
  configuration and real shell menus: no hy3, no shortcut conflicts, and a
  saved three-app card cold-launches correctly. This uses existing host
  packages; a fresh OS install and independent-user beta remain outstanding.
- Add a reproducible isolated installer test, beta checklist and invitation
  draft for default-dwindle users.

## 0.3.0-rc.1 — 2026-09-23

Preview release for Hyprland 0.56.2, focused on Omarchy's default dwindle layout.

- Create, edit, unfold and reopen multi-app cards directly on dwindle using
  native Hyprland groups. The core alone supplies the card backend; the hy3
  provider remains optional for hy3 workspaces. Preserve the existing M/P
  two-window pairing path and use O for editable cards.
- Add a core-only dwindle demo with `tests/nested_session.py --native-cards`.
- Check tiled app size limits after the incoming tile releases its space.
  Saved cards can now group apps whose minimum sizes fit the completed card
  but exceed the smaller tile available during construction.
- Restore saved native-card pane proportions through the card layout API;
  ordinary dwindle resizing operates on the card's outer tile.
- Support up to five apps per face with the matching ABI 7 core and hy3 provider.
  Preserve pane proportions when adding or removing apps, and unfold large
  horizontal faces above one another to retain their width.
- Add temporary Front/Back drop targets for dragging outside windows into
  containers, with slot previews, Escape cancellation and size-limit rollback.
- Offer Classic tabs or an experimental shared card frame with Flip/Fold
  controls. OmaCards saves appearance and Desktop/Compact spacing preferences;
  compact gaps leave 12 logical pixels between card apps.
- Preserve application minimum sizes during upgrades by reconstructing cards
  on a temporary workspace, then restoring their original workspace and size.
  Failed or interrupted reconstruction rolls back with recovery metadata.
- Run guided creation, editing and saved-card workflows without Omarchy. Prefer
  its responding shell; otherwise detect Fuzzel, Rofi or Wofi, with an explicit
  override and clear feedback when no picker is installed.
- Make Lua module imports work in plain Hyprland and use portable notification
  flags for saved-card launch progress and cancellation.
- Find apps across open cards with Super+Ctrl+Alt+K: show the workspace and face,
  reveal hidden panes, and focus the exact app without changing membership.
- Offer an optional Super+Ctrl+Alt+middle-click flip binding through
  `install-setup.py --mouse-flip`; existing drag bindings remain available.

## 0.2.0 — 2026-09-22

Two-face workflows and the first public [OmaCards](https://github.com/nocstah/omacards)
companion. Hyprland remains pinned to 0.56.2; the optional hy3 bridge uses ABI 6.

- Tiled or floating cards with up to three live apps on each face. Floating cards
  move and resize as one unit and retain membership through edits and transitions.
- Unfold/fold, hold to peek, seven transitions, previews and saved motion preferences.
- Add, remove, replace, reorder or transfer any pane; import apps from other workspaces.
- Save named arrangements, launch missing apps, reuse existing windows, and repair
  missing panes. Assign a destination workspace and remember floating mode.
- OmaCards adds a native Omarchy bar library, two-face editor and Settings for
  motion and keyboard shortcuts. Shortcut recording temporarily inhibits desktop
  bindings; changes persist, check conflicts and roll back on failure.
- Share one guarded workflow backend between the panel and native menus.
- Preserve cards during matching core/provider upgrades. Refuse an update while
  the desktop is locked, before touching compositor libraries or arrangements.

Build from source against the running compositor's matching headers and compiler.
See [installation and upgrade paths](docs/INSTALL.md), [tested behavior](TESTING.md),
and [compatibility limits](README.md#compatibility-and-limits).

## 0.1.1 — 2026-09-20

First public release, for Hyprland 0.56.2.

- Pair two real windows as the front and back of a rotating card.
- Reuse native groups for layout, focus, movement, resizing and fullscreen.
- Synchronize the perspective turn to the pair's output render cycle.
- Use a reversible 420 ms turn with gentle departure and landing, restrained perspective and filtered texture detail.
- Provide Lua and IPC actions, optional shortcuts, reduced motion and clean unpairing.
- Handle window closure, external group changes, input interruption and plugin unloading.
- Support tested Wayland/XWayland pairs, fractional scaling, rotated outputs and Hyprglass 1.0 coexistence.
- Preserve native pairs through installer upgrades; retain recovery metadata until restoration succeeds.
- Include a nested compositor test harness and automated core/installer checks.

Pairs are not persisted across compositor restarts. See [TESTING.md](TESTING.md) for the tested configurations and limits.
