#pragma once
#include "ContainerABI.hpp"
#include <hyprland/src/desktop/DesktopTypes.hpp>
#include <hyprutils/math/Box.hpp>
#include <string>

namespace Hyprflip::FloatingCards {
inline constexpr uint64_t EPOCH = 0x484650464c4f4154ULL;
// Space between the panes of a fullscreen card, filled by a divider line.
inline constexpr double FULLSCREEN_DIVIDER = 2;
const ContainerAPI *api();
// A native outer group can occupy a dwindle tile or float as one unit. Without
// focus the card leaves the focus where it is. The group is founded on the
// first app of face root, so a tiled card takes that app's tile: a covered
// card is founded on its cover. Native only: the ABI's create keeps face 0.
// With parked, apps on a special workspace may make the card there, as an
// update puts a parked card back; menus and the ABI never build one there.
// With destWorkspace > 0, the card is assembled on an existing member's tile
// on that workspace or built off-screen and moved there as one unit.
uint64_t create(const ContainerSnapshot &snapshot, bool floating = true, bool focus = true, unsigned root = 0,
                bool parked = false, uint32_t destWorkspace = 0, bool allowSpecial = false);
bool canCreate(const ContainerSnapshot &snapshot, bool floating = false);
// Names a face; an empty name gives it back its default.
bool name(uint64_t id, unsigned side, const std::string &value);
// Why the card a snapshot describes cannot be made, in words for the person:
// which app needs more room than the card or the screen has.
std::string fitProblem(const ContainerSnapshot &snapshot, bool floating);
// An app's name for messages: its class, never its title, shortened.
std::string appName(const PHLWINDOW &w);
// A window is closing. The last app of a face takes the card apart, unless
// spare: an app alone on a face the card can lose (a cover, or any face of a
// covered card that keeps two faces) takes only that face. Returns whether
// that face was the one shown.
bool closing(PHLWINDOW window, bool spare = false);
// Adds a window as a new face after the last and shows it. The keyboard goes
// to it only with focus.
bool attachFace(uint64_t id, uintptr_t window, bool focus);
// Adds a window onto an existing face (or a new face when side == count) without moving keyboard focus.
// With show false, keeps the card's current active face visible (e.g. a cover stays in front).
// With crossWorkspace true, absorbs a window directly from another workspace (including a stage workspace)
// into the card's group without inserting it into the card workspace's layout first.
bool attachSilent(uint64_t id, uintptr_t window, uint32_t side, bool vertical, bool show, bool crossWorkspace = false);
// Moves an app to another face of its card, as the OtherSide edit moves it to
// the next one.
bool moveToFace(uint64_t id, uintptr_t window, unsigned side);
void focused(PHLWINDOW window);
void shutdown();
// Keeps fullscreen on the focused pane of a fullscreen card.
void install(void *handle);
bool focusShared();
void fullscreened(PHLWINDOW window);
bool toggle(uint64_t id);
bool setStyle(uint64_t id, double header, double gap, double divider);
// Toggles whole-card fullscreen without telling the apps they are fullscreen.
bool fullscreen(uint64_t id);
// Sets a floating card's whole frame; false for tiled or fullscreen cards.
bool place(uint64_t id, Hyprutils::Math::CBox box);
// Moves a card to a workspace as Hyprland names it: a number, name:<name>,
// special or special:<name>. Focus goes along only when it follows; a silent
// move takes the focus off the card only when it was there.
bool moveTo(uint64_t id, const std::string &destination, bool follow);
// An ordinary window (in no card or group) to the workspace a destination names, as a card's move takes it.
bool moveWindowTo(PHLWINDOW window, const std::string &destination);
} // namespace Hyprflip::FloatingCards
