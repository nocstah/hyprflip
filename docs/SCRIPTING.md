# Driving cards from other programs

A workspace manager, a launcher or a phone companion can build and drive cards
over `hyprctl hyprflip` without taking the keyboard from the person at the
desktop. Everything here works on dwindle and floating cards with only the core
loaded; [multi-app cards](CONTAINERS.md) describes the cards themselves.

## Find a card

`hyprctl hyprflip status` prints JSON. Each entry of `containers` (multi-app
cards) and of `pairs` (two-window native groups) has an `id`. A container also
lists:

| Field | Meaning |
| --- | --- |
| `faces` | Window addresses of the front (`faces[0]`) and the back (`faces[1]`) |
| `active` | The side shown: 0 front, 1 back |
| `unfolded` | Both sides shown side by side |
| `workspace` | `id`, `name` and `special` (true on a special workspace) |
| `floating`, `box` | Placement, and the whole card's `[x, y, w, h]` |
| `cover`, `covered` | The window covering the card, or null, and whether it is the face shown ([below](#cover-a-card-with-a-window)) |
| `owner` | The program that manages the card, such as `OmaRelay`, or null ([below](#mark-the-program-that-manages-a-card)) |

An id lasts as long as its card. After the plugin or Hyprland reloads, read
the ids again.

## Build a card

```sh
hyprctl hyprflip restore [quiet] <tiled|floating> <active> <unfolded> <x> <y> <w> <h> \
  front <axis> <focused> <address:ratio>... back <axis> <focused> <address:ratio>... \
  [face <axis> <focused> <address:ratio>...]... [owner <name>] [cover <address>]
```

`restore` turns open windows on one workspace into a native card. `active` is
the face to show, from 0, and `unfolded` 0 or 1. A `face …` group follows the
back for each further face, up to six faces in all (the status's
`container_max_faces`). The box is the card's frame for
a floating card; a tiled card takes its front app's tile, and the box only
checks that every app's size limits fit. For each face, `axis` is `horizontal`
or `vertical`, `focused` is the app that has that face's focus, and each app is
`0xADDRESS:ratio` (the ratios of a face are shares, any positive numbers). A face
holds one to five apps.

Without `quiet`, the card takes the focus on its shown side, switching to its
workspace. With `quiet`, the focus stays where it is, unless it was on one of
the card's apps: then it goes to the shown side, never staying on a hidden app.

It replies `ok: ok`. Read the new card's id from `status`, by one of its
addresses. It refuses apps that are gone, already in a card or whose size
limits do not fit, and refuses while a grab or drag is in progress
([scripted calls and input](#scripted-calls-and-input) says which input holds
up a quiet restore).

```sh
hyprctl hyprflip restore quiet tiled 0 0 0 0 1200 900 \
  front horizontal 0x55d0a1b2c3d0 0x55d0a1b2c3d0:1 \
  back horizontal 0x55d0a1b2c4e0 0x55d0a1b2c4e0:1
```

A `face …` group comes after the back: one before it is refused with "Each
face needs an axis and a focused app address."

A quiet restore without a cover also builds a card whose apps are all on one
special workspace, there and unseen, as it was [parked](#parked-cards): it
does not show that workspace or move the focus to it. Cores that do this
report `"restore_parked": true` in `status`. Any other restore of apps on a
special workspace is refused.

### Build a card under a cover

A host window tagged `hyprflip-cover-only` (such as a shared workspace host like
Main `herdr-app`) is allowed as a card `cover`, and refused on all manual-card
or non-cover face paths (`mark`, `pair`, `adopt`, `attach`, `replace`,
`floating`, drag-drop, pick and `restore` faces). Pop-out windows that drop the
tag remain ordinary windows.

`cover <address>`, last in the line, builds the card under that window as its
[cover](#cover-a-card-with-a-window) in the same call, so a program never shows
the card on its own first. Cores that have it report `"restore_cover": true`
in `status`. With a cover:

- The back may be left out. The card then has one face of its own, the front,
  and turns between it and the cover. With the cover, a card has at most six
  faces: "A card has at most 6 faces, its cover included." Such a card cannot
  unfold, which would only set the cover beside its face, or move an app to
  another side: "This card has one face of its own."
- The card is tiled and folded, and `active` is one of its own faces: the one
  it shows when the cover is turned over, or, for a card with two faces of its
  own or more, when the cover leaves; a card with one face of its own comes
  apart then ([uncovering](#cover-a-card-with-a-window)). A floating or
  unfolded line is refused: "A covered card is restored tiled.", "Fold the
  card before covering it."
- The card is built on the cover's tile: it takes that tile exactly, wherever
  the card's apps were tiled, and the cover stays in it. When card frames are
  enabled (`card_frame = true`), the cover sits under the card's header, as
  after `card <id> cover`: its window is shorter by the header and keeps its
  tile's left edge, width and bottom. A program that checks the place should
  compare the card's `box` with the tile, not the cover's window. The box only
  checks that the size limits fit, as for any tiled card.
- The card shows the cover from its first frame. With `quiet`, the cover
  counts as one of the card's apps: when the cover or one of the apps had the
  keyboard, the cover has it afterwards.
- The card's apps must already be on the cover's workspace. A program moves
  them there earlier in the same batch, from a special workspace for example.
- The cover is refused with the sentences `card <id> cover` gives: when it is
  gone, in a card, pair or group, fullscreen, on a special workspace, or not on
  the apps' workspace. `cover` comes once, after the faces: "Use cover <0x
  address> once, after the faces, in a card description."

```sh
hyprctl --batch "dispatch hl.dsp.window.move({window=\"address:0x55d0a1b2c3d0\",workspace=\"3\",follow=false}) ; \
  hyprflip restore quiet tiled 0 0 0 0 1200 900 \
  front vertical 0x55d0a1b2c3d0 0x55d0a1b2c3d0:1 cover 0x55d0a1b2c5f0"
```

A core without it refuses the whole line, and the apps stay where they are.

## Act on a card by id

| Action | Behavior |
| --- | --- |
| `card <id> show front` / `show back` / `show <n>` | Show that face (`n` from 1: front is 1, back is 2); an unfolded card folds onto it |
| `card <id> show cover` | Show the card's cover ([below](#cover-a-card-with-a-window)) |
| `card <id> flip` | Turn the card with the configured transition; instantly when its workspace is not on screen |
| `card <id> cover <address>` / `uncover` | Cover the card with a window, or take its cover out ([below](#cover-a-card-with-a-window)) |
| `card <id> workspace <workspace>` | Move a multi-app card and follow it |
| `card <id> workspace <workspace> silent` | Move it and stay where you are |
| `card <id> ungroup` | Take the card or pair apart where it is ([below](#ungroup-a-card-by-id)) |

A workspace is a number, `name:<name>`, `special` or `special:<name>` (names of
letters, digits, `-`, `_` and `.`, up to 64). Relative forms such as `+1` or
`previous` are refused: they depend on where the focus is. A pair shows,
flips and ungroups by id; move its windows with Hyprland.

None of these take the focus. When the focus is on one of the card's apps it
moves with the shown side, as a keyboard flip does. A silent move takes the
focus off the card only if it was there, to the next window of the workspace
left behind.

## Ungroup a card by id

`card <id> ungroup` takes a card or a pair apart, shown or parked. Its apps
stay open as separate windows on the card's workspace. It takes no focus and
leaves the pointer where it is. It refuses while one of the card's windows is
fullscreen: `Leave fullscreen before ungrouping the card.` Cores that have it
report `"card_ungroup": true` in `status`.

Ungrouping a card that is on screen re-tiles its place: Hyprland lays its apps
out again as new tiles, and they can split a neighbouring tile. With one app on
each face, the back app takes the card's tile and the front app splits the
neighbour. A program that wants the layout kept parks the card first and
ungroups it there, where its apps come apart without touching the shown
workspace, then moves them where they belong:

```sh
hyprctl hyprflip card 12 workspace special:park silent
hyprctl hyprflip card 12 ungroup
```

## Mark the program that manages a card

```sh
hyprctl hyprflip card 12 owner OmaRelay
hyprctl -- hyprflip card 12 owner -
```

A program that keeps its own cards marks them, so that a panel can say who
manages a card and what that program does with an edit. The mark is never a
lock: the card works as before, and every action by anyone still applies. A
name is one word of letters, digits, `.`, `_` and `-`, at most 32 characters;
`-` clears the mark. hyprctl reads a lone `-` as one of its own options, so
clear a mark after `--`, as above, or in a batch:
`hyprctl --batch "hyprflip card 12 owner -"`. It replies `ok: ok`, never notifies, and takes no focus.
A plain pair cannot be marked: "Only a card made by Hyprflip can have an
owner."

`status` reports the name in each card's `owner`, or null. The mark stays with
the card through moves, parking, turns, covers, floating, fullscreen and apps
added or removed, and goes when the card does. An update with
`scripts/install.py` keeps it. Cores that have marks report
`"card_owner": true`.

`owner <name>` in a [restore](#build-a-card) marks the card it builds, so no
other program sees it unmarked. It comes once, after the faces and before any
cover: "Use owner <name> once, after the faces, in a card description …". The
card helper's [`open`](#open-a-card) takes `owner` and passes it on.

## Drop zones

A program can offer a place to drop a window that is being dragged:

```sh
hyprctl hyprflip dropzone set shelf 0x55d0c0ffee00 40 60 300 52 Drop to keep
hyprctl hyprflip dropzone set shelf 0x55d0c0ffee00 screen Drop to keep
hyprctl hyprflip dropzone clear shelf
```

The first form is a box on a window: `x y w h` in logical pixels from the
window's top left corner, so it goes where the window goes. The second is a band
across the top centre of the monitor the window is on, two fifths of its width
(480 pixels at least) and at most 120 high, clear of bars. Use the band when
other tiles are around. Hyprland floats a tiled window as it is picked up and the
rest fill its place, so a box on one of them slides away from the pointer. The
band keeps the place it had when the drag began, and no window hides it.

An id is one word of letters, digits, `.`, `_` and `-`, at most 32 characters;
setting it again replaces its zone. `dropzone clear` with no id removes them all.
A label has at most 80 characters, and there are at most 16 zones. A zone goes
with its window. The window itself is never offered its own zone.

A band whose window [covers a card](#cover-a-card-with-a-window) stands for that
card, whichever side is up: the card then shows no drop target of its own. It is
not offered while the card is unfolded or fullscreen.

Zones show only during a drag. Hyprflip does nothing with a window dropped on
one but tell of it on Hyprland's event socket, with the zone's id and the
window's address; the program decides:

```text
hyprflip>>dropzone,shelf,0x55d0c0ffee40
```

`status` lists the zones in `registered_dropzones`, each with its `id`, `window`
and `label`, and its `box` or `"screen": true`. A reload of the plugin forgets
them. Cores that have zones report `"dropzones": true`, and those that have the
band `"dropzone_screen": true`.

## Cover a card with a window

On a narrow screen, a program can put a window of its own over a card instead
of beside it, such as the terminal someone works in. That window becomes the
card's cover: a face of its own after the card's last face, which the card then
shows. A flip, the face key and the face switcher go round the cover like any
other face, so the person turns the cover over to the card's apps and back.
Cores that have it report `"card_cover": true` in `status`.

| Action | Behavior |
| --- | --- |
| `card <id> cover <address>` | The window, by its address with `0x`, becomes the card's cover, and the card shows it |
| `card <id> show cover` | Turn the card to its cover, as `show` turns to any face |
| `face cover` | Turn the focused card to its cover, as `face <n>` turns it; in Lua, `hl.plugin.hyprflip.face("cover")` |
| `card <id> uncover` | The cover leaves the card and is an ordinary window again |

For scripts, the card stays what it was. In `status`, `faces`, `names` and
`layouts` leave the cover out, and face numbers count only the card's own faces:
`card <id> show <n>`, `card <id> name <n>`, `face <n>` and Super+Ctrl+Alt+1 to 4.
`card_frames` and `drop_targets` count them the same way; a drop target on the
cover has `"side": null`. Each container also has:

| Field | Meaning |
| --- | --- |
| `cover` | The cover's address, or null |
| `covered` | True while the cover is the face shown |
| `active` | While covered, the face the card shows again when the cover leaves |
| `current` | The focused app of that face |

Covering:

- A tiled cover's own tile closes and the card takes its place.
- The keyboard goes to the cover when the cover or one of the card's apps had
  it, and otherwise stays where it was. The pointer never moves.
- The cover's face is named after the app, which the card header and the face
  switcher show. `names` leaves it out.
- It is refused with a sentence when the card is a pair, already has a cover,
  has six faces, or is unfolded, fullscreen or on a special workspace; and when
  the window is not mapped, is in a card, pair or group, is fullscreen, or is on
  another workspace than the card.

Uncovering:

- The cover's face goes. The window becomes an ordinary window on the card's
  workspace, in a tile of its own beside the card.
- If the cover was showing, the card shows the face it showed before, or its
  front if that face has gone.
- The keyboard stays on the cover if it had it. On a fullscreen or maximized
  card the keyboard stays in the card, on the face it shows, since the cover is
  then a window under fullscreen.
- A card with one face of its own comes apart where it is, since a card keeps
  two faces: its apps and the cover stay open as ordinary windows on its
  workspace, as after `card <id> ungroup`. A program that turns such a card
  back into tiles beside its window can rely on this.
- A card with no cover replies `ok` and nothing changes.

Out of sight, a card never takes its cover along. `card <id> workspace
special[:<name>]` uncovers the card first, in the same call, so the cover stays
where the card was. A move to a numbered or named workspace takes the cover
along.

Card mode swaps cards under the program's window in one batch: the card that
leaves gives its cover back to the tile as it parks, and the next comes in
beside the cover and takes it, filling the tile:

```sh
hyprctl --batch "hyprflip card 12 workspace special:park silent ; \
  hyprflip card 13 workspace 3 silent ; hyprflip card 13 cover 0x55d0a1b2c5f0"
```

The cover can also leave without the program:

- If the person releases or closes the cover, the card has no cover any more
  (`"cover": null`) and shows the face it showed before. A card with one face
  of its own comes apart instead, as when it is uncovered.
- Releasing the last app of one of the card's two own faces takes the card
  apart, as it does without a cover.
- Closing the last app of one of the card's own faces takes only that face
  while the card keeps two faces with its cover, so a cover over one face is
  still a card that turns between the two. The card shows the face that comes
  into the closed one's place, the cover when that was the last own face.
  Without a cover, a face's last app closing takes the card apart.
- A card with one face of its own and its cover comes apart when it is moved
  to a special workspace, since a card keeps two faces: its apps go there as
  ordinary windows and the cover stays where the card was. The program that
  built it builds it again under the same cover when it comes back, with
  [`restore … cover`](#build-a-card-under-a-cover); that card has a new id.
- `card <id> ungroup` and unloading the plugin leave the cover as an ordinary
  window, like the card's apps. So does uninstalling, the cover shown or not.
- An update with `scripts/install.py` takes each cover off before it unloads
  the plugin. Once the card is back in its tile, the update puts the cover back
  on, and the card shows what it showed: its cover, or the same face. A card
  with one face of its own is no card without its cover, so it keeps it: the
  update rebuilds it under its cover with `restore … cover`, in the cover's
  tile, and the card shows its cover or its face as before. If the cover
  closed meanwhile, or the core refuses it, the update says so, leaves the card
  without it, and goes on. Should a covered card refuse to give up its cover,
  for example during a drag, the update stops before it changes anything. Going
  back to a core without `restore_cover`, the line for a card of one face is
  refused and its apps stay open as separate windows.

The cover's face takes no other app. Attaching an app to it, dropping one on
it and the menus' edits are refused: "This face is the card's cover and holds
only that window." An app can still join the card as a new face, after the
cover, and moving an app to the next face skips the cover. A card with a cover
has room for five faces of its own. Like any card with three faces, a card
with two faces and a cover turns with the sideways slide when the transition is
flip, vertical or slide.

`save` in [`control.py unattended`](#save-a-card) saves the card's own faces;
its `members` leave the cover out.

Not yet: a parked card with one face of its own comes apart, so it comes back
as a new card with a new id. A later core may keep a record of such a card
while it is apart, with its id and faces, and put it together again with
`card <id> cover`. Programs should read the id again after each visit, as they
do now.

## Swap with an animation

For a program that swaps one window or card for another in a tile, three verbs
make what arrives open like a new window, without moving anything else. Cores
that have them report `"reveal": true` in `status`. Each takes a card's id, or a
single window's address with its `0x`.

| Action | Behavior |
| --- | --- |
| `card <id or address> hold` | Keep a still picture of what shows now, under every window, until what is revealed next has faded in over it |
| `card <id or address> reveal` | Give it the user's open animation, as it stands in its tile, at the user's speed |
| `card <id or address> reveal <speed>` | The same with the duration multiplied by `<speed>`, from 0.05 to 4: `0.7` takes 70% as long |
| `card <id or address> reveal [speed] up` / `down` | Slide it into its tile from below (`up`) or from above (`down`) at the window move animation, with no fade, while the held picture slides out the same way beside it, the card's height and a small gap away. It starts once each app has drawn at its tile's size, waiting at most 200 ms with the picture in place: at once for a card parked from that tile, which kept that size (see [Parked cards](#parked-cards)). Cores that have it report `"reveal_slide": true`, and `"last_slide_wait_ms"`: how long the last slide waited, from its reveal to the frame it began in (`null` before the first) |
| `card <id or address> reveal [speed] [up\|down] still` | What arrives is in place already and does not move: a window that has just taken the whole place, such as one that stood over it. The held pictures are drawn over the windows of their workspace instead of under them, and go once each window has drawn at its size: off the way given at the window move animation, or fading out at the user's fade out with no way. The window's `no_anim` stays, for the program to lift once the window's place is settled. Cores that have it report `"reveal_still": true` |
| `card <id or address> leave` | Play the user's close animation from a picture of it, over what comes next |

Send them in one `hyprctl --batch`, so that no frame falls between the requests.
The order matters: `hold` first, while what leaves is in place, and `reveal`
last, once what arrives has its final size. For two windows:

```sh
hyprctl --batch "dispatch hl.dsp.window.set_prop({prop=\"no_anim\",value=\"true\",window=\"address:$old\"}) ; \
  dispatch hl.dsp.window.set_prop({prop=\"no_anim\",value=\"true\",window=\"address:$new\"}) ; \
  hyprflip card $old hold ; \
  dispatch hl.dsp.window.move({window=\"address:$old\",workspace=\"special:parked\",follow=false}) ; \
  dispatch hl.dsp.window.move({window=\"address:$new\",workspace=\"3\",follow=false}) ; \
  hyprflip card $new reveal 0.7"
```

For cards, set `no_anim` on all their windows and move them with
`card <id> workspace … silent`. Set `no_anim` in every batch: it stops Hyprland
animating the moves, and `reveal` lifts it for what arrives. A `no_anim` from a
window rule stays and wins, so that window comes in at once.

The picture of a card has its header in it, so a plain window can replace a
card with no gap above it. A card over a card keeps its frame still while its
panes open. A card over a plain window brings its frame in with its panes.

- A `hold` with no `reveal` in its batch leaves nothing behind. Several `hold`s
  before one `reveal` all stay, which suits a swap of more than one window.
- Moved out of sight in the same batch as its `hold` or `leave`, a window goes
  at once, since the picture stands in for it. Hyprland would otherwise fade it
  out where it was, under or over the picture. So does a covered card's own app
  that `card <id> workspace special… silent` parks: the cover hid it. A window
  moved away without either fades out as Hyprland fades any window.
- A new swap during an animation starts over what shows, and never the
  wallpaper. Only the oldest and the newest swap's pictures are kept.
- While an opaque window fades in over a picture, its `no_blur` reads true. The
  value it had comes back when the fade ends, unless something wrote to it in
  the meantime.
- A window or card that is not on screen or is fullscreen gets nothing, and the
  reply is still `ok`. A batch without these verbs, or sent to a core without
  them, is the same swap as a plain cut: an older core refuses them with a reply
  and no notification, and the moves still run. Let the reply to a move decide
  whether the swap worked, not the reply to one of these.
- A bad id, address, speed or extra word is refused with an `error:` reply. As
  with every call by id, no notification shows.

## Scripted calls and input

`card <id> workspace <workspace> silent`, `card <id> ungroup`,
`card <id> cover …`, `card <id> uncover` and `restore quiet …` go ahead while
the screen is locked and while a button is held on another window. They still
refuse while:

- a keyboard or pointer grab is active, such as an open popup menu;
- a drag-and-drop is in progress;
- the pointer is locked or confined;
- a button pressed on one of the card's windows is still held (for a quiet
  restore, on one of the apps it names; for a cover, on the card or the cover);
- one of those windows is being moved or resized, including a move the app
  asks for itself, such as dragging a GTK header bar.

Every other action still refuses while any input is in progress, a locked
screen included, as before. That includes `card <id> show`, `card <id> flip`,
`card <id> workspace` without `silent` and a plain `restore`. A busy refusal of
`card <id> …` or `restore …` always starts with `Finish the active grab or
drag`. Match that prefix, wait a moment and try again.

## Replies and notifications

A call replies `ok: …` or `error: …`. Calls by id (`card <id> …`) and quiet
restores sent with `hyprctl` never show a notification, desktop or Hyprland's
own, a bare `restore quiet` included: the program that sent them reads the
reply and decides what to tell. A refused plain `restore …`, a refused Lua call
and the other actions still notify as before.

Hyprland 0.56's `hyprctl` exits 7 when the reply is an error; the reply is still
on stdout. Exits 1 to 6 are its own failures to reach Hyprland, such as 4 when
it cannot connect and 6 when no answer comes within its 5 seconds. Treat 7 with
an `error:` reply as a refusal, and the others as Hyprland not answering.
`hyprctl --batch` exits 0 with one reply per command, refusals included. A
batch that Hyprland never answered exits 0 as well; its last line names the
failure, such as `Couldn't connect to … (4)`. Without a loaded core, Hyprland
answers `unknown request` and exits 0: treat any reply to an action that does
not start with `ok:` as not done.

## Parked cards

A card moved to a special workspace that is not shown is parked: its apps keep
running, Find leaves it out (it lists apps on normal workspaces only) and
drag-to-add offers only cards on visible normal workspaces. Bring it back with
`card <id> workspace <number> silent`.

While parked, its apps keep the size they had on screen: the special
workspace's layout is not applied to them unseen, so none redraws for it, and a
card brought back to the tile it left comes in already drawn at its size.
Showing that special workspace lays the card out there at once.

The saved-card menus and OmaCards leave a parked card alone. They never count
it as an open saved card, go to it, reveal it or fill in its missing apps, and
they name an app it holds instead of taking it (see
[saved cards](SAVED_CARDS.md#opening-behavior)).

An update with `scripts/install.py` keeps a parked card parked: the new core
rebuilds it on its special workspace, unseen, with its faces, the face it shows
and its size, and the installer says how many of the cards it kept were parked.
A parked card that is fullscreen stays as separate windows there, for the
program that parked it. If the new core refuses to rebuild a card, that card's
apps stay as separate windows and the other cards are still kept. If `hyprctl`
cannot reach Hyprland, the update is rolled back and the installer keeps its
recovery file; the next update in the same Hyprland session rebuilds the pairs
and cards from it when no card or pair is open. Before 0.3.0-rc.26 an update
left every parked card as separate windows.

## Through an update

An update unloads the core, loads the new one and rebuilds the cards, which
come apart and come back under new ids meanwhile. A program that keeps its own
cards, or parks them, can wait for that instead of taking it for the user's
doing:

- **The request lock.** Before it changes anything, `scripts/install.py` takes
  the request lock the card menus, OmaCards and
  [`control.py unattended`](#locking-and-cancelling) share, and holds it until
  the update ends. If a menu or another program keeps it for 10 seconds, the
  update stops without changing anything: "A card menu or another program is
  changing cards. Close the menu or wait for it, then update again; nothing was
  changed." So an update never starts in the middle of a change that takes it.
- **The marker.** While it updates, `$XDG_STATE_HOME/hyprflip/updating`
  (`~/.local/state/hyprflip/updating` by default) holds
  `{"pid": …, "release": "0.3.0-rc.26", "started_ms": …}`, `started_ms` in
  milliseconds since the epoch. It is written whole, renamed into place, and
  removed when the update ends, installed or rolled back. Leave cards alone while
  it is there. A marker whose `pid` is gone was left by an installer that was
  killed; ignore it.
- **The result.** As it ends, the installer writes `update-result.json` beside
  the marker, also renamed into place:

  ```json
  {"release": "0.3.0-rc.26", "finished_ms": 1795507200000, "ok": true, "kept": 3,
   "apart": [{"workspace": "special:park", "owner": "OmaRelay", "apps": [
     {"address": "0x55d0a1b2c3d0", "pid": 4242, "class": "foot"}]}]}
  ```

  `ok` is false when the update was rolled back or refused after it began.
  `kept` counts the cards rebuilt, parked ones included. `apart` lists the cards
  left as separate windows, with each one's workspace, its
  [owner](#mark-the-program-that-manages-a-card) or null, and the apps still
  open, as they are now. A `finished_ms` before the marker's `started_ms` belongs to
  an earlier update.
- **The event.** After an update that installed, once the marker is gone, the
  new core posts `hyprflip>>updated,<release>` on Hyprland's event socket
  (`$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/.socket2.sock`). No event
  follows a rollback, so take the marker going as the end too.

The installer sends `announce updated <release>` to post the event; the
release is letters, digits and `.-+_`, at most 40 of them. An announcement
never shows a notification.

## Why an app closed

Hyprland closes every window the same way and keeps no reason. Hyprflip notes
each close request and kill as Hyprland sends it, and when a window goes it
records why, with the place the window had in its card. A program that rebuilds
cards, such as a workspace manager, can read these records to tell an app the
person closed from one that quit or crashed by itself, and so decide whether to
leave the app out of the card or bring it back.

Cores that have it add two top-level fields to `status`:

```json
"close_reasons": true,
"closes": {
  "instance": "9f2c1e7a40b35d18",
  "next": 43,
  "oldest": 41,
  "watch": {"close": true, "kill": true},
  "list": [
    {"seq": 41, "age_ms": 5120, "address": "0x55d0a1b2c3d0", "stable_id": "3f", "pid": null,
     "initial_class": "org.gnome.Nautilus", "workspace": {"id": 3, "name": "3", "special": false},
     "card": 12, "face": 2, "index": 0, "faces": 3, "cover": false, "dissolved": false,
     "reason": "own", "via": null, "asked_ms": null},
    {"seq": 42, "age_ms": 830, "address": "0x55d0a1b2c3e0", "stable_id": "40", "pid": 41234,
     "initial_class": "org.gnome.TextEditor", "workspace": {"id": 3, "name": "3", "special": false},
     "card": 12, "face": 1, "index": 0, "faces": 3, "cover": false, "dissolved": false,
     "reason": "requested", "via": "key", "asked_ms": 140}
  ]
}
```

| `reason` | Meaning |
| --- | --- |
| `requested` | Hyprland asked the app to close this window, at most 120 s before it went. A repeated request starts the 120 s again |
| `killed` | Hyprland killed this window's process, at most 10 s before it went. A kill counts before a close request |
| `own` | Nothing in Hyprland asked: the app quit or crashed, was killed from outside Hyprland, or went along with another window of its process that was killed |
| `unknown` | Nothing asked that Hyprflip could see, but it could not watch every way of asking (`close_reasons` false), so it does not claim `own` |

| `via` | Who asked |
| --- | --- |
| `key` | A key bind, Lua-function binds included, such as Omarchy's Super+W with `hl.dsp.window.close()` |
| `click` | A click in `hyprctl kill`'s mode |
| `other` | Anything else: `hyprctl dispatch` (Omarchy's title-bar ×, its close-all at logout, reboot and shutdown, a workspace manager's own closes), a trackpad gesture, a taskbar, or XWayland being switched off |

`via` is null exactly when `reason` is `own` or `unknown`. Read a `via` you do
not know as `other`.

Each record has:

| Field | Meaning |
| --- | --- |
| `seq` | Its number: 1 for the first record after the plugin loads, then one more each |
| `age_ms` | How long ago the window went |
| `address` | The window's address, as `faces` gave it |
| `stable_id` | Hyprland's id for the window, lower-case hex without `0x`, as `hyprctl clients -j` gives `stableId`. Unlike an address, a later window never gets it again |
| `pid` | The process, taken when the request came where there was one, or null |
| `initial_class` | The class the app opened with: valid UTF-8, at most 256 bytes. A title is never recorded |
| `workspace` | `id`, `name` and `special`, or null |
| `card` | The card's id, or null for a window in no card |
| `face`, `index`, `faces` | The window's face and its place on it, and how many faces the card had, numbered as `containers` numbers the card's own faces, taken before the close; null for the cover and for a window in no card |
| `cover` | True when the window was the card's cover (`card` set, `face` null) |
| `dissolved` | True when the card no longer exists after this close, as when the last app of one of its two faces went |
| `asked_ms` | The time from the latest request to the close, or null |

Every requested or killed close gets a record, and so does any close of a
card's app or cover, whatever the reason. Other windows that go by themselves
get none.

`close_reasons` is true when Hyprflip can see both close requests and kills;
`watch` says which of the two it sees (`close` and `kill`). Without both, a
close with nothing pending reads `unknown`, and `requested` and `killed` records
can still be trusted. Hooks into Hyprland's functions work only on x86_64, so on
an aarch64 machine both are false; a click in `hyprctl kill`'s mode still reads
`killed`. Setting `HYPRFLIP_CLOSE_HOOKS=0` in Hyprland's environment leaves the
hooks out, as on such a machine, to try that case.

The list is oldest first, at most 64 records, each at most 10 minutes old.
`instance` is 16 lower-case hex digits, new each time the plugin loads; `seq`
starts at 1 again with it, as card ids do. `next` is the number the next record
will get, and `oldest` is the first listed one, or `next` when none is listed.

To read them, keep the instance and the last `seq` you took, and at each status
read take the records after it. When the instance changed, or `oldest - 1` is
above your last `seq`, records were missed. A record is made in the same turn
of Hyprland's main loop that takes the window out of its card, so a status that
no longer lists a closed app already lists its record; Hyprland's own
`closewindow>>` event on its socket is the moment to read again.

Heal by default: bring the app back on `own`, on `unknown`, when a card app is
gone with no record, and when records were missed. Only a `requested` or
`killed` close is the person's doing, and only `via` `key` or `click` says they
meant this window: Omarchy's close-all at shutdown asks every window to close
through `hyprctl dispatch`, which reads `via` `other`. A program that closes
windows itself sees its own closes as `requested` with `via` `other` too.

Some closes the person chose still read `own`: a browser closing on its own
Ctrl+W after its last tab, a key bound to `hl.dsp.window.signal`, the Terminate
button of Hyprland's not-responding dialog, and `kill` or `pkill` from a
terminal.

## Open and save cards unattended

A program that builds cards while the user works elsewhere, such as a workspace
manager that gives each workspace its own card, can open a definition as a card
and save a live card by its id through the helper, with nobody at a menu:

```sh
python3 ~/.local/lib/hyprflip/control.py unattended --request '<JSON object>'
```

`scripts/install-setup.py` installs the helper; `--backend-only` is enough. It
never asks anything, never shows a notification and never reads stdin. It never
switches the workspace or moves the pointer. When one of its apps takes the
keyboard, it gives the keyboard back to `focus` where it can, and
`focus_returned` is false when one of the card's apps keeps it. It prints
exactly one JSON line and exits 0 when that line says `"ok": true`, 1
otherwise. A helper too old to have `unattended` prints nothing on stdout and
exits 2 with a usage error.

A request is a JSON object of at most 65536 bytes with `"protocol": 1`, an
`action` and only the fields that action takes. When `XDG_RUNTIME_DIR` or
`HYPRLAND_INSTANCE_SIGNATURE` is missing, a valid request gets `unavailable`.

| Action | Fields (optional in brackets) | Reply |
| --- | --- | --- |
| `capabilities` | none | `actions`, `core`, `max_panes`, `max_faces`, `one_face`, `card_owner` |
| `list` | `store` [`name`, `one_face`] | `cards` |
| `delete` | `store`, `name`, `token` [`one_face`, `lock_ms`] | `result`: `deleted` or `absent` |
| `open` | `workspace`; `name` and `store`, or `recipe` [`bind`, `owned`, `focus`, `launch`, `timeout_ms`, `lock_ms`, `one_face`, `owner`, `cover` or `tiles`] | `result`: `opened`, and the card; or `tiles` |
| `save` | `store`, `name`, `card`, `members`, `previous` [`base`, `keep`, `floating`, `owned`, `one_face`, `lock_ms`] | `result`: `saved` or `unchanged` |
| `put` | `store`, `name`, `recipe`, `previous` [`one_face`, `lock_ms`] | `result`: `saved` or `unchanged` |

A reply that succeeds carries `protocol`, `"ok": true` and a `result` named
after its action, or after what happened.

`capabilities` lists the actions and says `"core": true` when the loaded core
has native cards and `card <id> ungroup`. It says `"core": false` only when
Hyprland answers without such a core; when Hyprland does not answer, the reply
is the `hyprland` error. `max_panes` is the core's limit of apps per face, 0
without a core. `max_faces` is the most faces the core lets a card hold, a
cover included: the status's `container_max_faces`, and 2 for a core that does
not say or no core. `one_face` is true when the loaded core builds a card
under a cover (`"restore_cover": true` in `status`), so that `open` can bring
back [a definition of one face](#cards-of-one-face) under one. A helper that
lists `put` accepts the `one_face`, `cover` and `tiles` fields whatever the
core; an older one answers `invalid_request` to any of them.

`list` gives each definition in the store, or only `name`, with its `token`,
its `active` face, whether it is `floating` and its `faces`. Each app there has
a `class`, `initial_class`, `label` and `launcher` (true when the definition
remembers a launcher for it). A store that does not exist yet lists no cards.
`delete` removes `name` only while `token` is still its token; otherwise the
reply is `conflict`. Neither of them asks Hyprland anything.

### Open a card

```json
{"protocol": 1, "action": "open", "store": "/home/me/.local/state/example/cards.json",
 "name": "acme", "workspace": 3, "bind": ["0x55d0a1b2c3d0", "0x55d0a1b2c4e0"],
 "owned": ["example-browser", "example-terminal"], "focus": "0x55d0a1b2c5f0",
 "launch": true, "timeout_ms": 15000, "lock_ms": 2000}
```

- `workspace` is the numbered workspace the card opens on. It must exist and
  use dwindle; anything else is `unsupported_workspace`. A workspace the
  definition names is ignored. To hide the new card, park it afterwards with
  `card <id> workspace special:<name> silent`.
- `name` opens a definition from `store`. `recipe` gives
  [a definition](#a-definition) in the request instead, with every `title`
  empty. It is never stored, and the reply's `token` is null.
- `bind` names up to 10 windows the card may take. Each fills the first open
  slot of its app, front face first, unless that leaves a face with no app: a
  definition can name an app on two faces while one window of it is bound, and
  that window then goes to the face it alone can fill, when its first face keeps
  another app. No other window is ever taken. A bound window that no slot wants
  stays where it is and is listed in `unused`.
- `owned` lists up to 8 app classes the caller opens itself. A slot whose class
  or initial class is listed is never launched.
- `focus` is the window the keyboard goes back to. It defaults to the window
  that had the keyboard when the request started.
- `launch` (default true) lets it launch missing apps. `timeout_ms` (1000 to
  60000, default 20000) is how long it waits for their windows, and `lock_ms`
  (0 to 30000, default 5000) how long it waits for the lock.
- `owner` [marks the card](#mark-the-program-that-manages-a-card) for that
  program in the restore that builds it, such as `"owner": "OmaRelay"`. On a
  core without marks (`card_owner` false in `capabilities`) the card opens
  unmarked. The reply's `owner` says which it got. `tiles` takes no owner.

A window can be bound when it is mapped, belongs to no card, pair or group, and
is not pinned, hidden or fullscreen. It must be on a numbered workspace, or on
a special workspace whose name has only letters, digits, `-`, `_` and `.`, up
to 56 of them: those are the places it can be sent back to. A window in a card,
pair or group is `in_card`, a fullscreen one `fullscreen`, and any other window
that cannot be bound `changed`. A fullscreen window on the destination
workspace is `fullscreen` too.

A slot that no bound window fills is launched unless the table below says
otherwise. `missing` says why a slot stayed empty:

| `missing` | Why |
| --- | --- |
| `owned` | Its class or initial class is in `owned` |
| `open_elsewhere` | A window of that app is open outside `bind` |
| `not_launched` | `launch` is false |
| `no_launcher` | No launcher matches it |
| `launch_failed` | Its launcher failed before a window came |
| `timeout` | No window of its own came within `timeout_ms` |

A launcher is the one the definition remembers (`desktop_id`), or else the one
installed launcher whose file name or `StartupWMClass` matches the app's class.
A label never picks a launcher. Apps start through `gio launch`, and the helper
waits for their windows without holding the lock. The user moving around does
not end that wait. A new window fills a slot only when it is plainly that
slot's own.

Slots left empty drop out: the apps left share their face's room in their saved
proportions, and the face's focus goes to the nearest app left. A face with no
app at all is `incomplete`, and nothing moves. When that is clear before
anything launches, nothing is launched either.

Then the helper commits, under the lock again. The definition must still have
its token (`conflict`), and every chosen window must still be bindable, with
the same process, class, workspace and floating state (`changed`). Floating
apps are tiled first. One `hyprctl --batch` then sends a silent move
(`follow=false`) for each app on another workspace, followed by the core's
`restore quiet`. The reply names the card that `status` shows with exactly
those apps, even when the batch's own reply was lost. When there is none, every
app goes back where it came from, special workspaces included, and an app that
floated floats again. The reply is then `refused`, `busy` when the core refused
for input in progress, or `hyprland` when the batch got no answer. An app that
could not go back is listed in `stranded`, with `rollback_failed`.

Opening never switches the workspace. A launched app may take the keyboard as
its window maps. The helper gives it back to `focus` from windows of the apps
this request launched, matched by their class, once per window, while the user
is still on the workspace where the request started and `focus` is there. After
the batch, it gives the keyboard back when one of the card's apps holds it and
`focus` is outside the card, still on the current workspace; a user who moved
elsewhere is never pulled back. `focus_returned` is false when one of the
card's apps keeps the keyboard. The helper never focuses the window that
already has the keyboard. Hyprland's focus puts the pointer in the middle of
the window it focuses, so the helper's focus is a single request that turns
`cursor:no_warps` on for that focus alone and back to what it was, and the
pointer stays where it is.

When `name` opened a stored definition and a launched app filled a slot, the
launcher that brought it is written back to the store, checked against the
token. The reply's `token` is then the definition's token after that write; use
it as the next `previous`. `remembered` appears only in that case: true, or
false when the write failed. The card stays open either way.

```json
{"protocol": 1, "ok": true, "result": "opened", "card": 12, "token": "…", "owner": null,
 "workspace": {"id": 3, "name": "3", "special": false},
 "slots": [[{"class": "example-browser", "initial_class": "example-browser",
             "label": "example-browser", "launcher": false, "address": "0x55d0a1b2c3d0"}],
           [{"class": "example-terminal", "initial_class": "example-terminal",
             "label": "example-terminal", "launcher": false, "address": "0x55d0a1b2c4e0"},
            {"class": "obsidian", "initial_class": "obsidian", "label": "obsidian",
             "launcher": true, "address": null, "missing": "open_elsewhere"}]],
 "launched": [], "unused": [], "focus_returned": true}
```

`slots` gives every slot of the definition, face by face: its app, the
`address` of the window in it (null when there is none) and, for an empty one,
`missing`. `launched` lists the apps this request started, with their `class`,
`initial_class`, `wm_class`, `desktop_id` and the `address` of their window
(null if none came in time), so a caller can still find a window that comes
late. `card` is the new card's id, ready for `card <id> …` calls.

### Cards of one face

A [covered card](#cover-a-card-with-a-window) can have one face of its own,
and its apps can also sit as plain tiles beside the caller's window. Requests
for these take three fields:

- `one_face: true`, in any request with a store, asks for the store's view
  that holds definitions of one face ([the store](#the-store)). Without it a
  request sees, and is answered, exactly as by a helper before them.
- `cover` names a window on `workspace` to build the card under, with
  [`restore … cover`](#build-a-card-under-a-cover): the card takes the cover's
  tile and shows the cover, and the keyboard stays there. The cover must be
  open on `workspace` (`changed`), in no card, pair or group (`in_card`) and
  not fullscreen (`fullscreen`); the core checks the rest. It is never bound,
  never moved and never counted as a copy of an app open elsewhere, and a cover
  in `bind` is `invalid_request`. It takes a face of the core's `max_faces`
  (`too_many_faces`). A covered card is tiled: a definition's `floating` is
  ignored. A core without `restore_cover` answers `unavailable` before
  anything moves. At the commit the cover must still have the same process,
  class and workspace and be in no card (`changed`), and the batch ends with
  the restore under it.
- `tiles: true` binds and launches as usual, then moves and groups nothing.
  The reply is `"result": "tiles"` with the definition's `token`, `slots`
  with the windows found, `launched`, `unused` and, when a launcher was written
  back, `remembered`. Launched apps open where their launchers put them,
  usually the active workspace, and arranging them is the caller's job.

`cover` and `tiles` exclude each other. A definition of one face opens only
with one of them: a stored one without either is `needs_cover`, and a
`recipe` of one face without either is `invalid_request`. A definition of two
faces or more opens under a cover or as tiles too.

### Save a card

```json
{"protocol": 1, "action": "save", "store": "/home/me/.local/state/example/cards.json",
 "name": "acme", "card": 12, "members": ["0x55d0a1b2c3d0", "0x55d0a1b2c4e0"],
 "previous": "<token>", "keep": [{"face": 1, "index": 1}], "floating": false,
 "owned": ["example-browser", "example-terminal"], "lock_ms": 200}
```

`save` captures the native card with that id, shown or parked, into the
caller's store. It never focuses, moves or changes the card, and it never
touches the user's library.

- `members` must be exactly the card's apps, without its cover (`changed`). An unknown id is
  `no_card`, a pair `not_native`, and a fullscreen card `fullscreen`.
- A covered card with one face of its own saves as a definition of one face,
  written only with `one_face: true`. Without it the reply is
  `one_face_store` and the store is left as it was. `base` may have one face
  only with `one_face`.
- `previous` is the token the caller last read for `name`, or null for a new
  name. A token that no longer matches, or null for a name that exists, is
  `conflict`. A new name is always written. An existing one is written only
  when the card differs from it (`saved`); otherwise the reply is `unchanged`.
- `keep` lists closed apps to keep from the definition being replaced, each by
  its `face` (from 0: 0 to 5 on a six-face card) and its `index` there. A face that lost only those apps
  and shares its room evenly, as Hyprflip leaves it after a close, is kept as
  it was. Otherwise each kept app goes back at its place with its saved share,
  shrunk if needed so the apps still open keep, between them, at least a tenth
  of the face for each. Kept apps beyond the core's limit of apps per face are
  left out and listed in `dropped`.
- `base` is the definition the card came from, such as the `recipe` it was
  opened with ([a definition](#a-definition), with every `title` empty). It is
  allowed only with `previous` null, and stands in for the replaced definition
  there: `keep` indexes it, and needs it when not empty. With a token, `keep`
  indexes the stored definition and `base` is `invalid_request`.
- `floating`, when given, replaces whether the card floats. A workspace the
  replaced definition names is kept.
- An app whose class or initial class is in `owned` never gets a launcher. Any
  other keeps the one the replaced definition remembered, or gets the one
  installed launcher its class matches, never one found by its label. Each
  app's label comes from its class.

The reply carries `name`, the definition's `token`, `dropped` and `slots`,
where a kept app's `address` is null.

### Put a definition

```json
{"protocol": 1, "action": "put", "store": "/home/me/.local/state/example/cards.json",
 "name": "acme", "recipe": {"active": 0, "faces": [{"apps": [{"class": "example-browser",
 "initial_class": "example-browser", "title": "", "label": "Browser"}], "ratios": [1],
 "axis": "horizontal", "focus": 0}]}, "previous": "<token>", "one_face": true}
```

`put` writes a definition without a card, such as one the caller keeps for
apps it shows as tiles. `recipe` is [a definition](#a-definition) with every
`title` empty, and one of one face needs `one_face` (`invalid_request`).
`previous` works as in `save`: null for a new name, else the name's current
token (`conflict`). A definition equal to the stored one is `unchanged`. It
never asks Hyprland anything. The reply is the one `save` gives, with
`dropped` empty and every `address` null.

### A definition

A store keeps a definition under each name, and `recipe` and `base` carry one in
the request. `list` shows only part of it, so a caller that sends its own builds
it by these rules:

```json
{"active": 0, "floating": false,
 "faces": [{"apps": [{"class": "example-browser", "initial_class": "example-browser",
                      "title": "", "label": "Browser",
                      "desktop_id": "example-browser.desktop"}],
            "ratios": [1], "axis": "horizontal", "focus": 0},
           {"apps": [{"class": "example-terminal", "initial_class": "example-terminal",
                      "title": "", "label": "Terminal"},
                     {"class": "example-notes", "initial_class": "example-notes",
                      "title": "", "label": "Notes"}],
            "ratios": [0.7, 0.3], "axis": "vertical", "focus": 0}]}
```

- `active` is the face shown, from 0. `floating` (true or false) and `workspace`
  (1 to 2147483647) are optional.
- `faces` holds two to six faces, front first, or one in the `one_face` view
  ([cards of one face](#cards-of-one-face)). Each has `apps` (1 to 5),
  `ratios`, `axis` (`horizontal` or `vertical`) and `focus`, the index of the
  app that has the face's focus. A store or request is read with up to eight,
  so that a later core's definitions stay readable; `open` refuses a definition
  with more faces than the loaded core holds (`max_faces` in `capabilities`) as
  `too_many_faces`, before anything changes.
- `ratios` has one number per app, each above 0 and at most 1, and together
  they sum to 1. That is stricter than `restore`, which takes any positive
  shares.
- Each app has `class`, `initial_class`, `title` (always empty in a request) and
  a non-empty `label`, each at most 512 characters, and optionally `desktop_id`,
  the file name of its launcher, such as `example-browser.desktop`.

A definition in a request that breaks one of these is `invalid_request`.

### The store

`store` is required by `list`, `delete` and `save`, and by `open` with a
`name`. It is a file of the caller's own, never the user's library:

- an absolute, normalized path to a `.json` file whose name has 1 to 64
  letters, digits, `-`, `_` or `.` before `.json`;
- in a real directory, not a symlink, that the caller owns and nobody else can
  write;
- if the file exists, a regular file with one link, owned by the caller;
- neither the library nor a file in the library's folder.

Anything else is `invalid_store`, before anything is read or created. The
helper never creates the folder. The file has the library's format and limits:
at most 100 definitions and 1 MiB, with names of up to 64 characters. It is
written atomically with mode `0600`, and its lock and temporary files sit
beside it. It never keeps a window title: titles are blanked before anything is
compared, digested or written. A file the helper cannot read is
`store_unreadable`, and it is never overwritten.

Definitions of one face sit in a second map beside the cards:
`{"version": 1, "cards": {…}, "one_face": {…}}`.

- Only a request with `one_face: true` sees them. Its view is `cards` with
  `one_face` laid over it by name, and its tokens are those of the
  definitions it sees. Any other request sees `cards` alone.
- A write of one face goes to `one_face` and leaves the name's entry in
  `cards`, when it has one, as the fallback the other view goes on reading. A
  write of two faces or more goes to `cards` and takes the name out of
  `one_face`. A delete, from either view, takes the name out of both.
- The 100 definitions count each name once, in either map.
- The map is written only while it holds something, so a store without one is
  written byte for byte as before.
- A helper from before cards of one face reads `cards` alone and writes back
  only `cards`: its first write drops the map, and the fallbacks stay.
- A bad entry in `one_face` makes the store `store_unreadable`, as one in
  `cards` does. The user's library never has the map.

### Errors

```json
{"protocol": 1, "ok": false, "code": "busy",
 "message": "Another card change is still in progress. Try again in a moment.",
 "labels": [], "launched": []}
```

Each code has a fixed message, and `labels` names apps by their labels: no
reply carries a window title or an exception's text. `incomplete` also carries
`slots`, and `rollback_failed` carries `stranded`. A failed `open` lists the
apps it started in `launched`; they stay open.

| Code | Meaning | What to do |
| --- | --- | --- |
| `invalid_request` | The JSON, the protocol, a field or an address is wrong, or a definition in the request has a title | Fix the request |
| `invalid_store` | The store path breaks a rule above | Use a private folder of your own |
| `store_unreadable` | The store could not be read or written; a damaged file is never overwritten | Repair or move the file |
| `invalid_name` | The name is empty, longer than 64 characters, or has control characters or extra spaces | Fix the name |
| `not_found` | The store has no definition by that name | List again, or send a `recipe` |
| `unavailable` | Hyprland answered without a core that has native cards and `card <id> ungroup`, or without `restore_cover` for a `cover`, or the session variables are missing | Wait until such a core is loaded, or run the helper inside the Hyprland session |
| `hyprland` | Hyprland did not answer, or refused one of the helper's own steps | Try again soon |
| `unsupported_workspace` | The workspace is not an existing numbered dwindle workspace | Choose another one |
| `too_many_faces` | The definition has more faces than the loaded core's `container_max_faces` (`max_faces` in `capabilities`), a cover counted; nothing changed | Open a definition with fewer faces, or update Hyprflip |
| `needs_cover` | A definition of one face was opened with neither `cover` nor `tiles`; nothing changed | Open it under a cover window, or as tiles |
| `one_face_store` | A card with one face of its own was saved without `one_face`; the store is unchanged | Save it with `one_face: true` |
| `fullscreen` | A window on that workspace, a bound window or the card to save is fullscreen | Try again after fullscreen ends |
| `incomplete` | A face has no app to show; `slots` says why | Bind, allow or install the missing apps |
| `in_card` | A bound window or the cover already belongs to a card, pair or group | Bind another window, or choose another cover |
| `busy` | The lock stayed taken for `lock_ms`, or the core refused for input in progress | Try again in a moment |
| `changed` | A bound window or the cover closed, changed or cannot be used, or `members` no longer match the card | Read the windows again |
| `conflict` | The definition changed since the caller read it, or a new name already exists | List again and use the current token |
| `refused` | The core refused the card; every app went back | Do not repeat the request unchanged |
| `rollback_failed` | The core refused the card, and the apps in `stranded` could not go back | Move those windows back, or tell the user |
| `not_native` | The id names a pair or a card that is not native | Save native cards only |
| `no_card` | No card has that id | Read the ids from `status` |
| `limit` | The store already holds 100 definitions | Delete one first |
| `cancelled` | A signal stopped the request before any app moved | Nothing to undo |
| `internal` | Something unexpected failed | Report it |

### Locking and cancelling

`open` takes the menus' request lock while it checks the request and again for
its commit, never while it waits for launched apps. `save`, `put` and `delete`
hold it throughout. Each waits up to `lock_ms` for the lock and then replies `busy`.
An unattended request never supersedes a menu or panel request that waits for
an answer, as a newer menu request does: it only waits its turn. Store writes
also take the store's own lock. `list` and `capabilities` take no lock.

SIGTERM or SIGINT ends a waiting request with one `cancelled` line and exit 1:
a request that waits for the lock, or an `open` before its batch goes out.
Nothing has moved then: apps tiled for the card float again, and apps it
launched stay open. Once the batch has gone out, a signal waits for the result,
and the request prints its usual reply.

### Window titles

A request travels on the command line, where other local users can read it,
so it never carries a window title: a `recipe` or `base` with a title is
`invalid_request`. The helper's own `hyprctl` calls carry addresses, numbers
and checked names only, and its replies and its store carry no title either.

## How this is tested

`tests/card_id_workflows.py` checks the calls by id,
`tests/cover_workflows.py` covers,
`tests/close_reason_workflows.py` why apps closed,
`tests/reveal_workflows.py` the swap with an animation and
`tests/unattended_workflows.py` the helper, each in a nested session with only
the core loaded. The refusal during a move the app asks for itself has been
checked by hand so far.
