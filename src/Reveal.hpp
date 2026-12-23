// SPDX-License-Identifier: MIT
// Windows and cards that were parked come into view the way a new window opens,
// over a still picture of what they replace.
#pragma once
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <optional>
#include <vector>

namespace Hyprflip::Reveal {
// One card: its windows scale about one centre, so the gap between panes shrinks with them.
// extraTop is the height of its header, or 0 for a card without one.
struct Card {
    bool whole = false;
    double extraTop = 0;
};
// A reveal with a direction slides instead of opening: what arrives moves up into place from below (Up) or down into
// place from above (Down), and the picture of what it replaces moves the same way out of it, alongside, with no fade.
enum class Slide { None, Up, Down };
// What a map does to windows that have been mapped all along: the user's windowsIn on position and size, fadeIn on the
// fade, from the style's start box to the tile. speed scales the duration (1 is exactly the user's animation).
// Still: the windows are in place already, under the pictures held for them, and do not move. Those pictures are drawn
// over the windows of their workspace instead of under every window, and go once the windows have drawn at their size:
// out of the way the slide says, at the user's window move animation, or fading out with no slide.
// Ready: like a slide's wait, hold the arriving windows unseen until each has drawn at its tile's size (at most 200
// ms), then play the user's open animation as one card.
bool reveal(const std::vector<PHLWINDOW> &windows, float speed, Card card, Slide slide = Slide::None,
            bool still = false, bool ready = false);
// The real close animation (windowsOut, fadeOut) of a live window, drawn from a snapshot: call before it moves away.
bool leave(const std::vector<PHLWINDOW> &windows);
// A still picture of a live window, under every window, until what is revealed next has faded in over it.
bool hold(const std::vector<PHLWINDOW> &windows, Card card);
// A window moved out of sight from a workspace in view: Hyprland fades it out where it was (fadeOut) and draws it while
// it does. When a picture held or left for it in this request stands in for it, or nothing of it showed (unseen: under
// its card's cover), it goes at once instead, so its fade never shows over the picture, nor where the cover was once
// that moves aside.
void parked(const PHLWINDOW &w, bool unseen);
// The window came in over a picture of a card's header: its own card's frame stays where it is, solid, instead of
// animating.
bool steady(const PHLWINDOW &w);
// Hyprland tells an app it may draw (its frame callbacks) as it draws that app, and a window out of sight is not
// drawn. An app that asked before it went out of sight, as one drawing every frame does, waits for that word before
// it draws again, at a new size too: the word comes from here, each frame, while the window waits to be seen.
void letDraw(const PHLWINDOW &w, std::chrono::steady_clock::time_point now);
// Runs every frame: hands finished windows back to the move animation, and keeps pictures that are fading damaged.
void frame();
// How long the last slide waited for its apps to draw at their size, in ms: from its reveal to the frame it began in.
// None before the first slide.
std::optional<double> lastSlideWait();
// The monitor went away: its pictures go now, whether or not a frame follows.
void monitorGone(const PHLMONITOR &monitor);
// Before the plugin unloads: nothing of ours may stay in Hyprland's lists.
void shutdown();
} // namespace Hyprflip::Reveal
