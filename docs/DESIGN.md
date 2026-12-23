---
name: Hyprflip
description: Native application windows as two faces of one card.
spacing:
  card-compact: "12px"
  drop-target-inset: "8px"
rounded:
  drop-target: "6px"
components:
  card-drop-target:
    rounded: "{rounded.drop-target}"
---

# Design

## Overview

Hyprflip treats two application windows as two faces of one object. The applications keep their own contents and state; the visible face is the native group member that receives input.

## Native grouping

Hyprland owns the group and its layout target. Hyprflip stores weak references to exactly two members, locks that group against ordinary automatic insertion, and relinquishes ownership if external commands change its membership. Moving, resizing and fullscreen use native behavior. Unload settles the turn and leaves an accessible ordinary group.

Native multi-app cards use a locked Hyprland outer group as one dwindle layout
target. The pane adapter in `FloatingCards.cpp` divides its geometry into two
faces, restores original window targets before removal/unload, and shares the
same implementation between tiled and floating cards. Guided creation uses the
`card` action; `pair` keeps the existing two-window native behavior on dwindle.

The controller reaches that adapter through a small fixed table of functions
(`ContainerABI.hpp`), internal to the core. It consumes a bounded face snapshot
of one to five windows per face, selects the visible face, and attaches the same
temporary transformers to its members with a shared pivot. There is one
animation controller and no second layout tree: dwindle still owns the card's
tile. Two-window pairs keep their plain-group backend and recovery behavior.
See [multi-app cards](CONTAINERS.md) for behavior and commands.

### Related grouping plugins

[dwindle-autogroup](https://github.com/ItsDrike/hyprland-dwindle-autogroup)
collects a dwindle branch into ordinary tabs.
[hyprdeck](https://github.com/chpock/hyprdeck) uses the native Lua grouping API
for tab-group workspaces and group-aware movement. Their documented models show
one group member at a time; neither supplies multi-pane faces. Native Hyprland
groups already provide the outer layout target needed here, so the dwindle
backend adds no dependency on either plugin. This comparison was checked on
23 September 2026; it is not a runtime compatibility claim for those plugins.

## Layout

Each multi-app face holds one to five panes in a horizontal row or vertical
column. Adding an app preserves the destination face's orientation and the
relative proportions of its existing panes.

**Desktop spacing** (`card_gap = -1`) follows directional `general:gaps_in` and
workspace overrides: left plus right between horizontal neighbors, top plus
bottom between vertical neighbors. **Compact spacing** selects
`spacing.card-compact`. A custom `card_gap` from `0` through `128` measures the
full empty gap in logical pixels between neighboring pane borders, not an
inset on each pane. The override applies within and between visible faces in
both Classic tabs and Card frame appearances. It leaves the desktop's general,
outer and neighboring tile gaps intact.

Pane geometry accounts for each window's border so floating and tiled cards
leave the same empty gap. Desktop spacing keeps the inherited directional
values.

Unfolding preserves each face's pane arrangement. For faces with three or more
apps, horizontal rows prefer faces above and below each other, while vertical
columns prefer faces beside each other. Mixed or smaller layouts use the backend's
available footprint. The inter-face gap follows the chosen axis; application
size limits can select the other axis, and a layout that cannot fit is refused
without changing the card.

## Components

### Card frames

The experimental **Card frame** header (shared outline, Front/Back label and
compact Flip/Fold button) is currently disabled in the core and hidden in
Settings. Dwindle and floating multi-app cards use a border-only appearance, and
two-window pairs keep their native group tab bar. The `plugin:hyprflip:card_frame`
option stays registered as a no-op so existing configurations reload cleanly.

The optional **accent ring** (`accent_ring = true`) marks card membership.
It is drawn 2 logical pixels outside the card's window
borders, follows window rounding, and takes its width
from the border size, capped at 4. The focused card's ring is fully opaque;
other cards' rings use 55% opacity so they never compete with the focus border.
`accent_color` supplies the color; the shell sets it from its theme accent.
When unset or invalid, the ring uses the first active border color.

### Drag to add

Moving an outside application window reveals a temporary target near the top
of each eligible visible face. Its label names the destination, **Drop to add
to Front** or **Drop to add to Back**. Hover highlights that target and shades
the extra pane slot along the face's current orientation. The preview does not
change membership or layout. Only a left-button release over the explicit
target adds the app; an ordinary release elsewhere keeps normal window dragging.

Both appearances use the same gesture for dwindle and floating multi-app
cards. Folded cards expose only the visible face; unfolded cards offer
separate Front and Back targets. Native pairs with one app per face retain
native grouping.
A face at capacity shows **Front: 5 apps already** or **Back: 5 apps already**
and offers no extra-slot preview. Failed size checks restore the existing face
orientation, proportions and membership, and leave the outside app where normal
dragging placed it.

Targets use the desktop's active/inactive border colors and groupbar typography.
The frontmatter's inset and rounding tokens define their small, transient
silhouette. Their opaque fill is chosen for at least 4.5:1 contrast with the
configured text color; preview tint comes from the destination border color.
No separate palette, permanent bar or idle redraw loop is introduced.

Escape cancels adding for the rest of that drag. Resize gestures, file/text
drags, moving an existing card, covering windows, fullscreen, locked sessions,
input grabs and pointer constraints cannot attach an app. Reload, close and
unload clear transient feedback; release revalidates the destination before
changing membership. `drag_to_add = false` disables this gesture.

## Rendering

A temporary `IWindowTransformer` projects the visible member's main pass. The outgoing face rotates toward its edge; before gathering the midpoint frame, the controller selects the incoming native member. The incoming face then rotates into view with readable text. A shared pose keeps the color and blur-matte passes consistent.

The animation samples time on the pair's output render cycle. A 250 ms timer is only a watchdog for an output that stops rendering. The output is retained weakly from `preChecks`: Hyprland clears its renderer's monitor reference before `RENDER_POST`, where the next frame must be requested.

The symmetric quintic angle curve meets rest with zero velocity and acceleration. Another flip retargets the timeline's velocity with a short exponential response, preserving the visible angle and angular velocity. The response is integrated analytically, splitting at the turnaround before clamping the card to its bounds, so dropped frames do not change the trajectory. There is one destination and no queue. Uninterrupted turns keep the configured duration.

The shader keeps projected corners inside the normal window bounds. Output mapping accounts for monitor rotation and fractional scale. Four spatial samples reduce minification shimmer, converging on the original sample positions as the face returns flat. There are no CPU pixel copies, retained screenshot snapshots or client resizes in the animation path.

A restrained directional light field follows the angle in shared card coordinates,
so every pane on a face receives consistent shading. It modifies RGB only, remains
within premultiplied-alpha bounds, and becomes exactly neutral at rest. The lighting
adds no texture samples or offscreen passes and does not change the blur matte.

Input, popups and geometry changes can settle or bypass the turn so native interaction remains coherent. Application popups are separate passes and are not projected.

### The first and the last frame

A turn begins and ends on the picture at rest. What differs there by more than its motion shows as a flicker, so:

- **The side in view is live** in every transition. Its windows draw themselves where the turn has them, with their borders, shadows and blur. Slide, Fade, Dissolve and Portal show only the other sides as pictures, taken as the turn starts. In the middle the live side gives way, and leaves a picture of its last frame. The shares of all sides in a pixel add up to one, whatever lies behind the card.
- **Glass goes along.** Hyprglass paints a window's glass into the scene at the window's resting place, outside the picture a transformer turns. While it paints, a copy of the scene takes the scene's place (`TurnGlass`); the window's see-through pixels are then filled from that copy. A flip reads the glass at each pixel's own place, where it stands still while the window turns; a slide takes it along. Glass for a picture is painted once, and laid under it. Hyprglass's opt-out tag is never used: glass that gives way to another background and comes back is the very flicker to avoid. The copy follows Hyprglass's own rules for the frames it paints in. A window it did not paint counts as missed in `turn_glass` of `hyprctl hyprflip status`.
- **A picture shows a side as it looks once it is turned to** (`RestingLook`): at its focused opacity, undimmed, taking input (Hyprland draws a window that takes none on its whole shadow), its windows stacked as Hyprland draws them, the focused one last.
- **Apps wake up before they are seen.** Hyprland lets only windows in sight draw. A browser out of sight therefore keeps the page, and the layout, it last showed, and would replace them in the middle of a turn. The apps of a side still to come may draw from the start of the turn, and its picture is taken again for the first frames they draw.

`tests/glass_workflows.py` compares the first and last frames of every transition with the picture at rest.

## Prior art

- [Compiz Group and Tab Windows](https://github.com/compiz-reloaded/compiz-plugins-extra/tree/master/src/group) grouped application windows and used a rotating tab transition.
- [Sun Project Looking Glass](https://www.freedesktop.org/software/XDevConf/LG-Xdevconf.pdf) explored ordinary application windows as objects in a 3D desktop, including useful reverse sides.
- Apple Dashboard widgets made the front/back flip a familiar interaction for revealing settings.

These are interaction precedents. Hyprflip's implementation uses Hyprland's native groups and framebuffer-transformer API.
