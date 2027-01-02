// SPDX-License-Identifier: MIT
#include "Controller.hpp"
#include "ControllerUtil.hpp"
#include "FloatingCards.hpp"
#include "Reveal.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/shared/workspace/WorkspaceRuleManager.hpp>
#include <hyprland/src/config/values/types/CssGapValue.hpp>
#include <hyprland/src/desktop/rule/windowRule/WindowRuleApplicator.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/Group.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowEffectsController.hpp>
#include <hyprland/src/desktop/view/window/WindowGroupMembership.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/algorithm/Algorithm.hpp>
#include <hyprland/src/layout/algorithm/TiledAlgorithm.hpp>
#include <hyprland/src/layout/algorithm/tiled/dwindle/DwindleAlgorithm.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/transformer/TransformerList.hpp>
#include <hyprland/src/state/WorkspaceState.hpp>
#include <hyprland/src/state/workspace/Resolver.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <sstream>

namespace Hyprflip {
using Clock = std::chrono::steady_clock;
using namespace Desktop::View;
using namespace detail;

Result Controller::mark(const std::string &target) {
    // An address marks without focusing, so a fullscreen card can take an app
    // that focusing would otherwise pull the card out of fullscreen for.
    auto w = Desktop::focusState()->window();
    if (!target.empty()) {
        w = nullptr;
        for (const auto &candidate : Desktop::windowState()->windows())
            if (address(candidate) == quote(target))
                w = candidate;
    }
    if (find(w))
        return {false, "Release this window from its Hyprflip card before marking it."};
    if (isCoverOnly(w)) {
        m_marked.reset();
        if (m_picker)
            m_picker->damageMarked();
        return {false, COVER_ONLY_WINDOW};
    }
    if (auto error = unavailable(w); !error.empty())
        return {false, error};
    if (inputBusy())
        return {false, "Finish the active grab or drag before pairing."};
    m_marked = w;
    if (m_picker)
        m_picker->damageMarked();
    return {true, "Window marked. Focus another window to pair, or a card face to attach."};
}
Result Controller::pair(bool multiApp) {
    auto a = m_marked.lock(), b = Desktop::focusState()->window();
    if (!a)
        return {false, "Mark the first window before pairing."};
    if (a == b)
        return {false, "Focus a different window for the second side."};
    for (const auto &w : {a, b}) {
        if (isCoverOnly(w))
            return {false, COVER_ONLY_WINDOW};
        if (auto error = unavailable(w); !error.empty())
            return {false, error};
    }
    if (find(a) || find(b))
        return {false, "A window already belongs to a Hyprflip card. Use attach to add a pane."};
    if (inputBusy())
        return {false, "Finish the active grab or drag before pairing."};
    if (a->m_workspace != b->m_workspace)
        return {false, "Move both windows to the same workspace before pairing."};
    if (a->isFloating() != b->isFloating())
        return {false, "Both windows must be tiled, or both floating."};
    const auto minA = a->minSize().value_or(Vector2D{1, 1}), minB = b->minSize().value_or(Vector2D{1, 1});
    const auto maxA = a->maxSize().value_or(Vector2D{1e9, 1e9}), maxB = b->maxSize().value_or(Vector2D{1e9, 1e9});
    if (std::max(minA.x, minB.x) > std::min(maxA.x, maxB.x) || std::max(minA.y, minB.y) > std::min(maxA.y, maxB.y))
        return {false, "These windows have incompatible size limits."};
    finish();
    const ScopedMutating guard(m_mutating);
    const auto space = a->m_workspace ? a->m_workspace->space() : nullptr;
    const auto algo = space ? space->algorithm() : nullptr;
    // Built-in layouts use their concrete type. A plain two-window pair on a
    // tiled layout is a Hyprland group, below; cards are the core's own.
    const bool dwindle = algo && dynamic_cast<Layout::Tiled::CDwindleAlgorithm *>(algo->tiledAlgo().get());
    const auto api = a->isFloating() || (multiApp && dwindle) ? FloatingCards::api() : nullptr;
    if (api && api->supports(reinterpret_cast<uintptr_t>(a.get())) &&
        api->supports(reinterpret_cast<uintptr_t>(b.get()))) {
        const auto id = api->create(reinterpret_cast<uintptr_t>(a.get()), reinterpret_cast<uintptr_t>(b.get()));
        if (id) {
            m_pairs.push_back(Pair{.id = m_nextID++, .containerID = id, .providerEpoch = api->epoch});
            const auto created = state(m_pairs.back());
            std::string tooSmall = created ? "" : "The card could not be laid out.";
            if (created)
                for (const auto &ref : created->windows())
                    if (const auto w = ref.lock();
                        tooSmall.empty() && w && !fits(w, w->size(IGeometric::GEOMETRIC_GOAL)))
                        tooSmall = sizeProblem(w, w->size(IGeometric::GEOMETRIC_GOAL));
            if (!tooSmall.empty()) {
                discardContainer(m_pairs.back());
                m_pairs.pop_back();
                return {false, tooSmall};
            }
            m_marked.reset();
            if (m_picker)
                m_picker->damageMarked();
        }
        return {id != 0, id ? "Card created. Flip sides, or mark another window and attach it to a face."
                            : "Could not create the card."};
    }
    if (multiApp)
        return {false, "Cards open on a normal dwindle workspace, or float the first window."};
    auto g = CGroup::create({a});
    if (!b->grouping().canBeGroupedInto(g)) {
        g->destroy();
        return {false, "Hyprland's group locks or window rules prevent this pairing."};
    }
    g->add(b);
    g->setCurrent(a);
    if (!fits(a, a->size(IGeometric::GEOMETRIC_GOAL)) || !fits(b, a->size(IGeometric::GEOMETRIC_GOAL))) {
        const auto size = a->size(IGeometric::GEOMETRIC_GOAL);
        g->destroy();
        return {false, sizeProblem(fits(a, size) ? b : a, size)};
    }
    const bool previousLock = g->locked();
    g->setLocked(true);
    m_pairs.push_back(Pair{.id = m_nextID++, .windows = {a, b}, .group = g, .previousLock = previousLock});
    select(m_pairs.back(), 0);
    Desktop::focusState()->fullWindowFocus(a, Desktop::FOCUS_REASON_KEYBIND);
    m_marked.reset();
    if (m_picker)
        m_picker->damageMarked();
    damage(m_pairs.back());
    return {true, "Paired. Flip to reveal the other side."};
}
Result Controller::adopt(const std::string &front, const std::string &back) {
    // An installer can reattach metadata after replacing this library. Resolve
    // addresses against live windows; never dereference an IPC-supplied pointer.
    PHLWINDOW a, b;
    for (const auto &w : Desktop::windowState()->windows()) {
        if (address(w) == quote(front))
            a = w;
        if (address(w) == quote(back))
            b = w;
    }
    if (!a || !b || a == b || !a->mapped() || !b->mapped())
        return {false, "Adopt requires two different live window addresses."};
    if (find(a) || find(b))
        return {false, "A window already belongs to a Hyprflip pair."};
    if (isCoverOnly(a) || isCoverOnly(b))
        return {false, COVER_ONLY_WINDOW};
    auto g = a->grouping().group();
    if (!g || b->grouping().group() != g || g->size() != 2 || !g->has(a) || !g->has(b))
        return {false, "Adopt requires the two members of one existing native group."};
    m_pairs.push_back(Pair{.id = m_nextID++, .windows = {a, b}, .group = g, .previousLock = g->locked()});
    g->setLocked(true);
    return {true, "ok"};
}
Result Controller::nameFace(Pair &pair, unsigned face, const std::string &raw) {
    // Trim, keep it on one line, and keep it short enough for the header.
    std::string name;
    name.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c == '\n' || c == '\r' || c == '\t')
            name += ' ';
        else if (c >= 32 && c != 127)
            name += static_cast<char>(c);
    }
    const auto first = name.find_first_not_of(' '), last = name.find_last_not_of(' ');
    name = first == std::string::npos ? "" : name.substr(first, last - first + 1);
    if (name.size() > CONTAINER_NAME_SIZE - 1)
        return {false, "A face name has at most 47 characters."};
    if (pair.providerEpoch != FloatingCards::EPOCH || !FloatingCards::name(pair.containerID, face, name))
        return {false, "This face could not be named."};
    if (m_frames)
        m_frames->refresh(true);
    return {true, "ok"};
}
Result Controller::flip(std::optional<Transition> preview, Pair *target, std::optional<unsigned> to) {
    auto p = target ? target : cardFor(Desktop::focusState()->window());
    if (!p || !valid(*p))
        return {false, "This window has no reverse side. Use mark, then pair."};
    if (inputBusy())
        return {false, "Finish the active grab or drag before flipping."};
    if (m_turn && !m_turn->dragging && m_turn->pairID == p->id &&
        (!to || *to == m_turn->source || *to == m_turn->target)) {
        m_turn->previewReturn = false;
        if (preview)
            return {false, "Wait for this turn to finish before previewing another transition."};
        if (!to || *to != m_turn->face(m_turn->timeline.destination()))
            m_turn->timeline.reverse();
        return {true, "ok"};
    }
    finish();
    auto s = state(*p);
    if (!s)
        return {false, "This card changed. Pair its windows again."};
    const unsigned source = s->active, goal = to.value_or(s->next());
    if (goal >= s->count || goal == source)
        return {false, goal == source ? "This face is already showing." : "This card has no such face."};
    const auto mode =
        m_forceStrip ? Transition::Strip
                     : preview.value_or(
                           forFaces(transition(m_settings.transition->value()).value_or(Transition::Flip), s->count));
    const float travel = Turn::travel(source, goal, s->count);
    if (s->unfolded) {
        if (preview)
            return {false, "Fold the card with O before previewing a transition."};
        for (const auto &ref : s->windows())
            if (p->providerEpoch != FloatingCards::EPOCH && Fullscreen::controller()->isFullscreen(ref.lock()))
                return {false, "Leave fullscreen before folding this container."};
        auto api = provider(p->providerEpoch);
        m_mutating = true;
        const bool ok = api && api->unfold(p->containerID, false) && api->select(p->containerID, goal, true);
        if (ok)
            remember(*p, source, goal);
        m_mutating = false;
        return {ok, ok ? "ok" : "The layout could not fold this card."};
    }
    auto a = s->focused[source], b = s->focused[goal];
    if (!p->containerID && !fits(b, a->size(IGeometric::GEOMETRIC_GOAL)))
        return {false, "The other side no longer fits this size. Resize the pair before flipping."};
    std::string reason;
    if (p->containerID) {
        for (const auto &ref : s->windows()) {
            auto member = ref.lock();
            if (p->providerEpoch != FloatingCards::EPOCH && Fullscreen::controller()->isFullscreen(member))
                return {false, "Leave fullscreen before flipping this container."};
            if (!fits(member, member->size(IGeometric::GEOMETRIC_GOAL)))
                return {false, "A pane no longer fits its application's size limits. Resize the card before flipping."};
            if (reason.empty())
                reason = animationFallback(member, member);
        }
    } else
        reason = animationFallback(a, b);
    if (!reason.empty() || mode == Transition::Instant) {
        // A preview of Instant leaves the card where it started.
        if (preview)
            return {true, "ok"};
        remember(*p, source, goal);
        select(*p, goal);
        damage(*p);
        m_lastFallback = reason.empty() ? "" : "Instant switch: " + reason;
        return {true, "ok"};
    }
    auto pose = std::make_shared<Pose>();
    pose->mode = mode;
    pose->direction = goal > source ? 1.F : -1.F;
    pose->count = mode == Transition::Strip ? s->count : 2;
    pose->live = mode == Transition::Strip ? source : 0;
    pose->from = float(source);
    pose->travel = travel;
    pose->perspective = m_settings.perspective->value();
    pose->retreat = m_settings.retreat->value();
    if (p->containerID)
        pose->containerBox = drawnBox(s->windows(), s->geometry);
    m_turn.emplace(Turn{p->id,
                        source,
                        // A longer slide takes a little longer, not proportionally.
                        Timeline(double(m_settings.duration->value()) *
                                 (mode == Transition::Strip ? 1.0 + .3 * (std::abs(travel) - 1) : 1.0)),
                        Clock::now(),
                        pose,
                        {},
                        s->windows(),
                        s->geometry,
                        a->m_monitor,
                        a->m_workspace,
                        m_eventKey,
                        {},
                        {}});
    m_turn->target = goal;
    m_turn->live = source;
    m_turn->transformers.resize(m_turn->windows.size());
    m_turn->previewReturn = preview.has_value();
    m_captureMs = 0;
    for (const auto &ref : m_turn->windows) {
        const auto w = ref.lock();
        if (!w) {
            finish(false);
            return {false, "This card changed. Pair its windows again."};
        }
        m_turn->windowGeometry.push_back(w->geometricBox(IGeometric::GEOMETRIC_GOAL));
        w->effects().resetMotionBlur();
    }
    select(*p, source);
    if (p->containerID)
        if (auto api = provider(p->providerEpoch))
            api->animating(p->containerID, true);
    if (snapshots(mode)) {
        const auto started = Clock::now();
        const auto monitor = a->m_monitor.lock();
        // A slide along the faces shows those it passes; a swipe the face and its neighbours.
        std::vector<unsigned> seen{source, goal};
        if (mode == Transition::Strip) {
            seen.clear();
            const int steps = m_swipeCapture ? 1 : int(std::abs(travel));
            const int sign = !m_swipeCapture && travel < 0 ? -1 : 1;
            for (int k = m_swipeCapture ? -1 : 0; k <= steps; ++k) {
                const unsigned face = s->ahead(source, sign * k);
                if (std::ranges::find(seen, face) == seen.end())
                    seen.push_back(face);
            }
        }
        // The peak capture budget is one native-sized RGBA buffer per face,
        // one temporary pane and one reusable transition output.
        if (!monitor || !g_pHyprRenderer->glBackend() ||
            monitor->m_pixelSize.x * monitor->m_pixelSize.y * 4 * (seen.size() + 2) > 256 * 1024 * 1024)
            pose->error = "Snapshot transition exceeds the 256 MiB buffer budget";
        {
            const ScopedMutating guard(m_mutating);
            for (const auto face : seen)
                if (pose->error.empty())
                    depict(*p, *s, face);
            select(*p, source);
        }
        m_captureMs = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        if (!pose->error.empty()) {
            m_lastFallback = "Instant switch: " + pose->error;
            finish(!preview);
            return {true, "ok"};
        }
        m_turn->last = Clock::now(); // capture time is not part of motion progress
    } else
        depict(*p, *s, goal);
    for (unsigned i = 0; i < m_turn->windows.size(); ++i) {
        auto w = m_turn->windows[i].lock();
        if (!w) {
            finish(false);
            return {false, "This card changed. Pair its windows again."};
        }
        m_turn->transformers[i] =
            w->effects().transformers()->emplace<FlipTransformer>(w, pose, m_shader, TurnGlass::of(w) != nullptr);
    }
    m_lastFallback.clear();
    damage(*p);
    m_timer->updateTimeout(std::chrono::milliseconds(250));
    return {true, "ok"};
}
Result Controller::unpair() {
    if (inputBusy())
        return {false, "Finish the active grab or drag before unpairing."};
    auto p = find(Desktop::focusState()->window());
    if (!p)
        return {false, "This window is not a Hyprflip pair."};
    ungroup(*p);
    return {true, "Unpaired. All windows are available in the layout."};
}
Result Controller::ungroup(Pair &p) {
    finish();
    const auto id = p.id;
    auto g = p.group.lock();
    m_mutating = true;
    discardContainer(p);
    if (g) {
        g->setLocked(p.previousLock);
        g->destroy();
    }
    m_mutating = false;
    std::erase_if(m_pairs, [id](const Pair &pair) { return pair.id == id; });
    return {true, "ok"};
}
Result Controller::attach(bool vertical, bool newFace) {
    if (inputBusy())
        return {false, "Finish the active grab or drag before attaching."};
    auto w = m_marked.lock();
    if (isCoverOnly(w)) {
        m_marked.reset();
        if (m_picker)
            m_picker->damageMarked();
        return {false, COVER_ONLY_WINDOW};
    }
    if (auto error = unavailable(w); !error.empty())
        return {false, error};
    if (find(w))
        return {false, "The marked window already belongs to a card."};
    auto p = find(Desktop::focusState()->window());
    if (!p || !p->containerID)
        return {false, "Focus a multi-app card created with O, then attach the marked window."};
    finish();
    auto s = state(*p);
    if (!s)
        return {false, "This card changed. Pair its windows again."};
    if (newFace && s->count >= CONTAINER_MAX_FACES)
        return {false, "This card already has " + std::to_string(CONTAINER_MAX_FACES) + " faces."};
    if (!newFace && s->active == coverFace(*p, *s))
        return {false, COVER_FACE};
    if (!newFace && s->faces[s->active].size() >= CONTAINER_MAX_PANES)
        return {false, "This side already has five apps. Remove an app before adding another."};
    for (const auto &member : s->windows())
        if (p->providerEpoch != FloatingCards::EPOCH && Fullscreen::controller()->isFullscreen(member.lock()))
            return {false, "Leave fullscreen before attaching to this container."};
    if ((w->isFloating() && p->providerEpoch != FloatingCards::EPOCH) ||
        w->m_workspace != s->focused[s->active]->m_workspace)
        return {false, "Tile the marked window on the same workspace before attaching it."};
    auto api = provider(p->providerEpoch);
    m_mutating = true;
    // A new face goes after the last one, and the card turns to it.
    const unsigned side = newFace ? s->count : s->active;
    bool ok = api && api->attach(p->containerID, reinterpret_cast<uintptr_t>(w.get()), side, vertical);
    if (ok) {
        const auto attached = state(*p);
        bool fitsAll = attached.has_value();
        if (attached)
            for (const auto &ref : attached->windows()) {
                const auto member = ref.lock();
                fitsAll &= member && fits(member, member->size(IGeometric::GEOMETRIC_GOAL));
            }
        if (!fitsAll) {
            api->release(p->containerID, reinterpret_cast<uintptr_t>(w.get()));
            Desktop::focusState()->fullWindowFocus(s->focused[s->active], Desktop::FOCUS_REASON_KEYBIND);
            m_mutating = false;
            return {false, "This split is too small for the applications. Resize the card or try the other axis."};
        }
    }
    m_mutating = false;
    if (ok) {
        m_marked.reset();
        if (m_picker)
            m_picker->damageMarked();
    }
    if (ok && newFace)
        return {true, "Added as " + faceName(side) + ". Flip to go round the faces."};
    return {ok, ok ? "Pane attached to this face." : "The layout could not attach this window."};
}
Result Controller::replacePane(const std::string &arguments) {
    std::istringstream input(arguments);
    std::string outgoing, incoming, extra;
    if (!(input >> outgoing >> incoming) || input >> extra)
        return {false, "Use replace <current-app-address> <replacement-address>."};
    if (inputBusy())
        return {false, "Finish the active grab or drag before replacing an app."};
    auto p = find(Desktop::focusState()->window());
    if (!p || !p->containerID)
        return {false, "Focus an app in a Hyprflip container first."};
    finish();
    auto s = state(*p);
    if (!s)
        return {false, "This card changed. Open the card menu again."};
    if (s->active == coverFace(*p, *s))
        return {false, "The card's cover is not replaced. Uncover the card, then add the app to one of its faces."};
    PHLWINDOW old, next;
    for (const auto &w : s->faces[s->active])
        if (address(w) == quote(outgoing))
            old = w;
    for (const auto &w : Desktop::windowState()->windows())
        if (address(w) == quote(incoming))
            next = w;
    if (!old)
        return {false, "The app to replace is no longer on this side."};
    if (isCoverOnly(next))
        return {false, COVER_ONLY_WINDOW};
    if (auto error = unavailable(next); !error.empty())
        return {false, error};
    if (find(next) || next->grouping().group())
        return {false, "The replacement already belongs to a card or group."};
    if ((next->isFloating() && p->providerEpoch != FloatingCards::EPOCH) || next->m_workspace != old->m_workspace)
        return {false, "Tile the replacement on the card workspace first."};
    for (const auto &w : s->windows())
        if (p->providerEpoch != FloatingCards::EPOCH && Fullscreen::controller()->isFullscreen(w.lock()))
            return {false, "Leave fullscreen before replacing an app."};
    auto api = provider(p->providerEpoch);
    m_mutating = true;
    const bool ok = api && api->replace(p->containerID, reinterpret_cast<uintptr_t>(old.get()),
                                        reinterpret_cast<uintptr_t>(next.get()));
    m_mutating = false;
    if (ok && m_marked == next)
        m_marked.reset();
    return {ok, ok ? "ok" : "The apps do not fit in those positions. The original card was kept."};
}
Result Controller::release() {
    if (inputBusy())
        return {false, "Finish the active grab or drag before releasing."};
    auto w = Desktop::focusState()->window();
    auto p = find(w);
    if (!p)
        return {false, "This window is not in a Hyprflip card."};
    if (!p->containerID)
        return unpair();
    finish();
    if (const auto s = state(*p))
        if (const auto coverAt = coverFace(*p, *s)) {
            // Released, the cover leaves as uncover takes it out.
            if (s->faces[*coverAt][0] == w) {
                const auto result = uncover(*p);
                return result.ok ? Result{true, "Window released into the layout."} : result;
            }
            // The last app of one of the card's two own faces takes the card apart, as it does with no cover.
            for (unsigned side = 0; side < s->count; ++side)
                if (s->faces[side].size() == 1 && s->faces[side][0] == w && s->count <= 3) {
                    ungroup(*p);
                    return {true, "Window released into the layout."};
                }
        }
    auto api = provider(p->providerEpoch);
    m_mutating = true;
    const bool ok = api && api->release(p->containerID, reinterpret_cast<uintptr_t>(w.get()));
    m_mutating = false;
    return {ok, ok ? "Window released into the layout." : "The layout could not release this window."};
}
Result Controller::workspace(uint32_t destination, bool follow) {
    if (!destination || destination > INT32_MAX)
        return {false, "Use workspace <number> with a positive workspace number."};
    if (inputBusy())
        return {false, "Finish the active grab or drag before moving the card."};
    auto p = find(Desktop::focusState()->window());
    if (!p || !p->containerID)
        return {false, "Focus a multi-app card to move it as a unit."};
    return moveCard(*p, std::to_string(destination), follow);
}
Result Controller::moveCard(Pair &card, const std::string &destination, bool follow, bool scripted) {
    if (!workspaceName(destination))
        return {false, "Use a workspace number, name:<name>, special or special:<name>."};
    if (scripted ? scriptBusy(members(card)) : inputBusy())
        return {false, "Finish the active grab or drag before moving the card."};
    finish();
    auto s = state(card);
    if (!s)
        return {false, "This card changed. Pair its windows again."};
    // 0 for named and special workspaces.
    uint32_t number = 0;
    std::from_chars(destination.data(), destination.data() + destination.size(), number);
    // A native card joins a chilled destination the way a new app does, when
    // Chill (Omachill 1.5+) offers join. Otherwise the move is refused.
    const bool chilled = number && std::ranges::any_of(Desktop::windowState()->windows(), [&](const auto &window) {
                             return window->mapped() && window->isFloating() && window->m_workspace &&
                                    window->m_workspace->numberedID() == number &&
                                    window->m_ruleApplicator->m_tagKeeper.isTagged("chillmode");
                         });
    const bool joins = chilled && HyprlandAPI::invokeHyprctlCommand(
                                      "repl", "return tostring(chillmode ~= nil and chillmode.join ~= nil)")
                                      .starts_with("true");
    if (chilled && !joins)
        return {false, "Turn off Chill mode on workspace " + std::to_string(number) +
                           " before moving the card there. The card stayed in place."};
    for (const auto &w : s->windows())
        if (Fullscreen::controller()->isFullscreen(w.lock()))
            return {false, "Leave fullscreen before moving this container."};
    // Out of sight, a card never takes its cover along: the cover stays where the card was.
    const auto coverAt = destination.starts_with("special") ? coverFace(card, *s) : std::nullopt;
    // Its windows, and whether the cover kept them out of sight: they go at once where nothing showed them or a
    // picture stands in for them, instead of fading out where they were.
    std::vector<PHLWINDOWREF> leaving;
    for (const auto &w : s->windows())
        if (const auto window = w.lock(); window && window != card.cover.lock())
            leaving.emplace_back(window);
    const bool unseen = coverAt && !s->unfolded && s->active == *coverAt;
    const auto gone = [&](bool ok) {
        if (ok)
            for (const auto &w : leaving)
                Reveal::parked(w.lock(), unseen);
    };
    if (coverAt) {
        // A cover over the card's one face of its own: a card keeps two faces, so the card comes apart, its apps
        // go where it was sent as ordinary windows, and the cover stays where the card was.
        if (s->count == 2) {
            const auto own = s->faces[*coverAt == 0 ? 1 : 0];
            if (const auto result = uncover(card); !result.ok)
                return result;
            bool ok = true;
            m_mutating = true;
            for (const auto &w : own)
                ok = FloatingCards::moveWindowTo(w, destination) && ok;
            m_mutating = false;
            reconcile();
            gone(ok);
            return {ok, ok ? "ok" : "The card's app could not move to that workspace."};
        }
        if (const auto result = uncover(card); !result.ok)
            return result;
    }
    auto api = provider(card.providerEpoch);
    const auto id = card.id;
    if (number)
        m_movingWorkspace = number;
    m_mutating = true;
    const bool ok = number ? api && api->workspace(card.containerID, number, follow)
                           : FloatingCards::moveTo(card.containerID, destination, follow);
    m_mutating = false;
    m_movingWorkspace.reset();
    reconcile();
    gone(ok);
    // reconcile() may drop pairs; look the card up again.
    if (auto *moved = ok && joins ? find(id) : nullptr)
        if (const auto after = state(*moved))
            HyprlandAPI::invokeHyprctlCommand("eval", "if chillmode and chillmode.join then chillmode.join(" +
                                                          address(after->focused[after->active]) + ") end");
    return {ok, ok ? "ok" : "The card could not move to that workspace."};
}
Result Controller::show(Pair &p, unsigned side) {
    if (inputBusy())
        return {false, "Finish the active grab or drag before turning the card."};
    finish();
    auto s = state(p);
    if (!s)
        return {false, "This card changed. Pair its windows again."};
    for (const auto &ref : s->windows())
        if (p.providerEpoch != FloatingCards::EPOCH && Fullscreen::controller()->isFullscreen(ref.lock()))
            return {false, "Leave fullscreen before turning this container."};
    if (s->unfolded) {
        auto api = provider(p.providerEpoch);
        m_mutating = true;
        const bool ok = api && api->unfold(p.containerID, false);
        m_mutating = false;
        if (!ok)
            return {false, "The layout could not fold this card."};
    } else if (s->active == side)
        return {true, "ok"};
    select(p, side);
    damage(p);
    return {true, "ok"};
}
std::optional<unsigned> Controller::coverFace(const Pair &p, const State &s) const {
    const auto w = p.cover.lock();
    if (!w || !p.containerID || s.count < 2)
        return std::nullopt;
    for (unsigned face = 0; face < s.count; ++face)
        if (s.faces[face].size() == 1 && s.faces[face][0] == w)
            return face;
    return std::nullopt;
}
std::vector<unsigned> Controller::ownFaces(const State &s, std::optional<unsigned> cover) {
    std::vector<unsigned> faces;
    for (unsigned face = 0; face < s.count; ++face)
        if (face != cover)
            faces.push_back(face);
    return faces;
}
unsigned Controller::returnFace(const Pair &p, const State &s, unsigned cover) const {
    if (const auto back = p.uncoverTo.lock())
        for (unsigned face = 0; face < s.count; ++face)
            if (face != cover && std::ranges::find(s.faces[face], back) != s.faces[face].end())
                return face;
    return cover == 0 ? 1 : 0;
}
unsigned Controller::reportedFace(const Pair &p, const State &s) const {
    const auto cover = coverFace(p, s);
    const unsigned face = cover && s.active == *cover ? returnFace(p, s, *cover) : s.active;
    return cover && face > *cover ? face - 1 : face;
}
Result Controller::cover(Pair &p, const std::string &target) {
    if (!p.containerID || p.providerEpoch != FloatingCards::EPOCH)
        return {false, "Only a multi-app card takes a cover; a pair does not."};
    uintptr_t wanted = 0;
    bool parsed = target.starts_with("0x");
    if (parsed) {
        const auto [end, error] = std::from_chars(target.data() + 2, target.data() + target.size(), wanted, 16);
        parsed = error == std::errc{} && end == target.data() + target.size();
    }
    if (!parsed)
        return {false, "Use card <id> cover <0x address>."};
    PHLWINDOW w;
    for (const auto &candidate : Desktop::windowState()->windows())
        if (reinterpret_cast<uintptr_t>(candidate.get()) == wanted && candidate->mapped())
            w = candidate;
    if (!w)
        return {false, "No window has address " + target + "."};
    auto s = state(p);
    if (!s)
        return {false, "This card changed. Read the ids from status."};
    if (coverFace(p, *s))
        return {false, "This card already has a cover. Uncover it first."};
    if (find(w) || w->grouping().group())
        return {false, "That window is already in a card, pair or group. Release it first."};
    if (Fullscreen::controller()->isFullscreen(w))
        return {false, "Leave fullscreen before covering a card with that window."};
    if (std::ranges::any_of(s->windows(),
                            [](const auto &ref) { return Fullscreen::controller()->isFullscreen(ref.lock()); }))
        return {false, "Leave fullscreen before covering the card."};
    if (s->unfolded)
        return {false, "Fold the card before covering it."};
    if (s->count >= CONTAINER_MAX_FACES)
        return {false, "This card already has " + std::to_string(CONTAINER_MAX_FACES) +
                           " faces, the most it can hold; a cover needs a face of its own."};
    const auto space = s->focused[s->active]->m_workspace;
    if (!space || w->m_workspace != space)
        return {false, "Move the window to the card's workspace before covering the card with it."};
    if (space->type() == Workspace::eWorkspaceType::SPECIAL)
        return {false, "Bring the card back from its special workspace before covering it."};
    if (auto problem = unavailable(w); !problem.empty())
        return {false, problem};
    auto busy = members(p);
    busy.push_back(w);
    if (scriptBusy(busy))
        return {false, "Finish the active grab or drag before covering the card."};
    cancelSwitch();
    finish();
    s = state(p);
    if (!s)
        return {false, "This card changed. Read the ids from status."};
    // The keyboard goes to the cover only from the cover itself or the card.
    const auto had = Desktop::focusState()->window();
    const bool takes = had && (had == w || s->contains(had));
    const auto source = s->active;
    const auto back = s->focused[source];
    m_mutating = true;
    bool ok = FloatingCards::attachFace(p.containerID, reinterpret_cast<uintptr_t>(w.get()), takes);
    std::string problem;
    if (ok) {
        // A tiled cover's tile closes and the card takes its place; a window that
        // cannot have the card's size leaves again.
        const auto covered = state(p);
        if (!covered)
            problem = "The card could not be laid out with that window.";
        else
            for (const auto &ref : covered->windows())
                if (const auto win = ref.lock();
                    problem.empty() && win && !fits(win, win->size(IGeometric::GEOMETRIC_GOAL)))
                    problem = sizeProblem(win, win->size(IGeometric::GEOMETRIC_GOAL));
        if (!problem.empty()) {
            if (auto api = provider(p.providerEpoch))
                api->release(p.containerID, reinterpret_cast<uintptr_t>(w.get()));
            if (auto after = state(p); after && source < after->count)
                select(p, source, false);
            if (had && Desktop::focusState()->window() != had)
                Desktop::focusState()->fullWindowFocus(had, Desktop::FOCUS_REASON_KEYBIND);
            ok = false;
        }
    }
    m_mutating = false;
    if (!ok)
        return {false, problem.empty() ? "The card could not take that window as its cover." : problem};
    p.cover = w;
    p.uncoverTo = back;
    if (const auto after = state(p))
        if (const auto face = coverFace(p, *after)) {
            remember(p, source, *face);
            FloatingCards::name(p.containerID, *face, FloatingCards::appName(w));
        }
    damage(p);
    if (m_frames)
        m_frames->refresh(true);
    return {true, "ok"};
}
Result Controller::uncover(Pair &p) {
    cancelSwitch();
    finish();
    const auto s = state(p);
    const auto face = s ? coverFace(p, *s) : std::nullopt;
    if (!face) {
        p.cover.reset();
        p.uncoverTo.reset();
        return {true, "ok"};
    }
    const auto w = s->faces[*face][0];
    const bool shown = s->active == *face;
    const auto back = s->focused[returnFace(p, *s, *face)];
    auto api = provider(p.providerEpoch);
    m_mutating = true;
    // The engine's release keeps the keyboard on the cover when it had it, or,
    // on a fullscreen or maximized card, in the card on the face it shows.
    const bool ok = api && api->release(p.containerID, reinterpret_cast<uintptr_t>(w.get()));
    m_mutating = false;
    p.cover.reset();
    p.uncoverTo.reset();
    if (!ok)
        return {false, "The cover could not leave the card."};
    if (p.lastFace) {
        if (*p.lastFace == *face)
            p.lastFace.reset();
        else if (*p.lastFace > *face)
            --*p.lastFace;
    }
    if (const auto after = shown ? state(p) : std::nullopt)
        for (unsigned side = 0; side < after->count; ++side)
            if (std::ranges::find(after->faces[side], back) != after->faces[side].end()) {
                if (after->active != side)
                    select(p, side, after->contains(Desktop::focusState()->window()));
                break;
            }
    damage(p);
    return {true, "ok"};
}
Result Controller::dropzoneAction(const std::string &arguments) {
    static constexpr auto USAGE = "Use dropzone set <id> <0x address> <x> <y> <w> <h> [label], "
                                  "dropzone set <id> <0x address> screen [label] or dropzone clear [id].";
    std::istringstream input(arguments);
    std::string verb, id;
    if (!(input >> verb))
        return {false, USAGE};
    if (verb == "clear") {
        std::string extra;
        if (!(input >> id)) {
            m_dropzones.clear();
            return {true, "ok"};
        }
        if (input >> extra || !ownerName(id))
            return {false, USAGE};
        m_dropzones.erase(id);
        return {true, "ok"};
    }
    if (verb != "set")
        return {false, USAGE};
    std::string target;
    double x = 0, y = 0, w = 0, h = 0;
    if (!(input >> id >> target) || !ownerName(id))
        return {false, USAGE};
    // `screen` in place of a box: a band at the top of the monitor the window is on.
    const auto boxAt = input.tellg();
    std::string word;
    const bool screen = input >> word && word == "screen";
    if (!screen) {
        input.clear();
        input.seekg(boxAt);
        if (!(input >> x >> y >> w >> h) || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) ||
            !std::isfinite(h) || w < 24 || h < 16 || w > 16384 || h > 16384 || std::abs(x) > 16384 ||
            std::abs(y) > 16384)
            return {false, USAGE};
    }
    if (m_dropzones.size() >= 16 && !m_dropzones.contains(id))
        return {false, "Too many drop zones registered."};
    PHLWINDOW anchor;
    for (const auto &candidate : Desktop::windowState()->windows())
        if (address(candidate) == quote(target)) {
            anchor = candidate;
            break;
        }
    if (!anchor || !anchor->mapped())
        return {false, "No window has address " + target + "."};
    std::string rest;
    std::getline(input, rest);
    const auto first = rest.find_first_not_of(" \t");
    std::string label = first == std::string::npos ? "" : rest.substr(first);
    std::erase_if(label, [](unsigned char c) { return c < 32 || c == 127; });
    label = truncateUtf8(label, 80);
    m_dropzones[id] =
        Dropzone{.anchor = anchor, .x = x, .y = y, .w = w, .h = h, .label = std::move(label), .screen = screen};
    return {true, "ok"};
}
Result Controller::stageAction(const std::string &arguments) {
    static constexpr auto USAGE = "Use stage start <token> <special:name> <workspace> [ttl <seconds>] "
                                  "[gap <0..128>] [anchor <0xaddr>|card <id>|box <w> <h>] "
                                  "[slot <h|v> <count> <ratio> [exec <token>] [class <pct>]... [webapp <pct>]...]... "
                                  "[exec <token>] [class <pct>]... [webapp <pct>]... or stage end <token> [release].";
    const auto validToken = [](std::string_view value) {
        return !value.empty() && value.size() <= 64 &&
               std::ranges::all_of(value, [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; });
    };
    std::istringstream input(arguments);
    std::string verb, token, extra;
    if (!(input >> verb >> token) || !validToken(token))
        return {false, USAGE};
    if (verb == "end") {
        bool release = false;
        if (input >> extra) {
            if (extra != "release" || input >> extra)
                return {false, USAGE};
            release = true;
        }
        m_stages.end(token, release);
        return {true, "ok"};
    }
    if (verb != "start")
        return {false, USAGE};
    std::string workspace, destText;
    uint32_t destWorkspace = 0, ttl = 60;
    if (!(input >> workspace >> destText) || !workspace.starts_with("special:") || workspace.size() <= 8 ||
        workspace.size() > 64 || !workspaceName(workspace))
        return {false, USAGE};
    {
        const auto [end, ec] = std::from_chars(destText.data(), destText.data() + destText.size(), destWorkspace);
        if (ec != std::errc{} || end != destText.data() + destText.size() || !destWorkspace ||
            destWorkspace > INT32_MAX)
            return {false, USAGE};
    }
    struct SlotSpec {
        bool sized = false, vertical = false;
        unsigned count = 1;
        double ratio = 1.0;
        StageSlot slot;
    };
    bool sawTtl = false;
    std::optional<int64_t> gapOverride;
    std::optional<uintptr_t> anchorAddr;
    std::optional<uint64_t> cardId;
    std::optional<Vector2D> explicitBox;
    std::vector<SlotSpec> specs;
    size_t totalMatchers = 0;
    SlotSpec *current = nullptr;
    const auto ensureFlat = [&]() -> SlotSpec & {
        if (!current) {
            specs.push_back(SlotSpec{});
            current = &specs.back();
        }
        return *current;
    };
    std::string key, value;
    while (input >> key) {
        if (key == "ttl" && !sawTtl && specs.empty() && input >> value) {
            const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), ttl);
            if (ec != std::errc{} || end != value.data() + value.size() || !ttl || ttl > 120)
                return {false, "A staging lease lasts between 1 and 120 seconds."};
            sawTtl = true;
        } else if (key == "gap" && !gapOverride && specs.empty() && input >> value) {
            int64_t parsed = -1;
            const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if (ec != std::errc{} || end != value.data() + value.size() || parsed < 0 || parsed > 128)
                return {false, "A staging gap must be between 0 and 128 pixels."};
            gapOverride = parsed;
        } else if (key == "anchor" && !anchorAddr && !cardId && !explicitBox && specs.empty() && input >> value) {
            uintptr_t parsed = 0;
            if (!value.starts_with("0x"))
                return {false, USAGE};
            const auto [end, ec] = std::from_chars(value.data() + 2, value.data() + value.size(), parsed, 16);
            if (ec != std::errc{} || end != value.data() + value.size() || !parsed)
                return {false, USAGE};
            anchorAddr = parsed;
        } else if (key == "card" && !anchorAddr && !cardId && !explicitBox && specs.empty() && input >> value) {
            uint64_t parsed = 0;
            const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if (ec != std::errc{} || end != value.data() + value.size() || !parsed)
                return {false, USAGE};
            cardId = parsed;
        } else if (key == "box" && !anchorAddr && !cardId && !explicitBox && specs.empty()) {
            double bw = 0, bh = 0;
            if (!(input >> bw >> bh) || !std::isfinite(bw) || !std::isfinite(bh) || bw < 100 || bh < 100 ||
                bw > 16384 || bh > 16384)
                return {false, USAGE};
            explicitBox = {bw, bh};
        } else if (key == "slot" && specs.size() < 16) {
            std::string axisText, countText, ratioText;
            unsigned count = 0;
            double ratio = 0;
            if (!(input >> axisText >> countText >> ratioText) || (axisText != "h" && axisText != "v"))
                return {false, USAGE};
            const auto [ce, cec] = std::from_chars(countText.data(), countText.data() + countText.size(), count);
            const auto [re, rec] = std::from_chars(ratioText.data(), ratioText.data() + ratioText.size(), ratio);
            if (cec != std::errc{} || ce != countText.data() + countText.size() || !count ||
                count > CONTAINER_MAX_PANES || rec != std::errc{} || re != ratioText.data() + ratioText.size() ||
                !std::isfinite(ratio) || ratio <= 0 || ratio > 1.01)
                return {false, USAGE};
            specs.push_back(
                SlotSpec{.sized = true, .vertical = axisText == "v", .count = count, .ratio = ratio, .slot = {}});
            current = &specs.back();
        } else if (key == "exec" && input >> value && validToken(value)) {
            auto &target = ensureFlat();
            if (!target.slot.execToken.empty())
                return {false, USAGE};
            target.slot.execToken = value;
        } else if (key == "class" && totalMatchers < 64 && input >> value) {
            auto decoded = percentDecodeStrict(value);
            if (!decoded || decoded->empty())
                return {false, USAGE};
            ensureFlat().slot.classes.push_back(std::move(*decoded));
            ++totalMatchers;
        } else if (key == "webapp" && totalMatchers < 64 && input >> value) {
            auto decoded = percentDecodeStrict(value);
            if (!decoded || decoded->empty())
                return {false, USAGE};
            ensureFlat().slot.webapps.push_back(std::move(*decoded));
            ++totalMatchers;
        } else {
            return {false, USAGE};
        }
    }

    // Predict the finished card's outer slot on destWorkspace so pre-sized slots
    // map floating at their exact final pane dimensions on frame 0.
    const bool anySized = std::ranges::any_of(specs, [](const SlotSpec &s) { return s.sized; });
    std::optional<Vector2D> outerSize;
    PHLWORKSPACE destWs;
    if (anySized) {
        const auto wsSpec = ::State::Workspace::resolver()->getWorkspaceTargetFromString(std::to_string(destWorkspace));
        if (wsSpec.valid())
            destWs = ::State::workspaceState()->find(wsSpec);
        static auto gapsInCfg = CConfigValue<Config::IComplexConfigValue>("general:gaps_in");
        const auto wsRule = destWs ? Config::workspaceRuleMgr()->getWorkspaceRuleFor(destWs) : std::nullopt;
        const auto gapsIn = wsRule.and_then([](auto r) { return r.m_gapsIn; })
                                .value_or(*static_cast<Config::CCssGapData *>(gapsInCfg.ptr()));
        if (cardId) {
            if (auto *p = find(*cardId))
                if (const auto s = state(*p); s && s->geometry.w >= 100 && s->geometry.h >= 100)
                    outerSize = s->geometry.size();
        } else if (anchorAddr) {
            for (const auto &w : Desktop::windowState()->windows())
                if (reinterpret_cast<uintptr_t>(w.get()) == *anchorAddr && w->mapped()) {
                    const auto box = w->geometricBox(IGeometric::GEOMETRIC_GOAL).expand(w->presentation().borderSize());
                    if (box.w >= 100 && box.h >= 100)
                        outerSize = box.size();
                    break;
                }
        } else if (explicitBox) {
            outerSize = *explicitBox;
        } else {
            auto space = destWs ? destWs->space() : nullptr;
            if (!space)
                if (const auto mon = Desktop::focusState()->monitor(); mon && mon->m_activeWorkspace)
                    space = mon->m_activeWorkspace->space();
            if (space) {
                const auto area = space->workArea(false);
                // Count distinct tiled slots (a group counts as one tile) on destWs.
                std::vector<void *> tiledUnits;
                PHLWINDOW focusedTiled;
                const auto focusedWin = Desktop::focusState()->window();
                for (const auto &w : Desktop::windowState()->windows()) {
                    if (!w || !w->mapped() || w->isHidden() || w->isFloating() || !w->m_workspace ||
                        w->m_workspace != destWs)
                        continue;
                    void *unit = w->grouping().group() ? static_cast<void *>(w->grouping().group().get())
                                                       : static_cast<void *>(w.get());
                    if (!std::ranges::contains(tiledUnits, unit))
                        tiledUnits.push_back(unit);
                    if (w == focusedWin)
                        focusedTiled = w;
                }
                if (tiledUnits.empty()) {
                    outerSize = area.size();
                } else if (tiledUnits.size() == 1) {
                    const double gx = std::max<int64_t>(0, gapsIn.m_left + gapsIn.m_right);
                    const double gy = std::max<int64_t>(0, gapsIn.m_top + gapsIn.m_bottom);
                    if (area.w >= area.h)
                        outerSize = {std::floor((area.w - gx) / 2.0), area.h};
                    else
                        outerSize = {area.w, std::floor((area.h - gy) / 2.0)};
                } else if (focusedTiled) {
                    auto tile = focusedTiled->geometricBox(IGeometric::GEOMETRIC_GOAL)
                                    .expand(focusedTiled->presentation().borderSize());
                    if (const auto *p = find(focusedTiled))
                        if (const auto s = state(*p))
                            tile = s->geometry;
                    const double gx = std::max<int64_t>(0, gapsIn.m_left + gapsIn.m_right);
                    const double gy = std::max<int64_t>(0, gapsIn.m_top + gapsIn.m_bottom);
                    if (tile.w >= tile.h)
                        outerSize = {std::floor((tile.w - gx) / 2.0), tile.h};
                    else
                        outerSize = {tile.w, std::floor((tile.h - gy) / 2.0)};
                }
            }
        }
        static auto borderCfg = CConfigValue<Config::INTEGER>("general:border_size");
        const double border = std::max<int64_t>(0, *borderCfg);
        // Card frame header (top label and Flip button) is currently disabled.
        const double header = 0;
        std::optional<int64_t> effectiveGap = gapOverride;
        if (!effectiveGap && cardId)
            if (const auto *p = find(*cardId))
                effectiveGap = p->gap;
        const int64_t cardGap = effectiveGap.value_or(m_settings.cardGap->value());
        const double gapH = cardGap >= 0 ? double(cardGap) : std::max<int64_t>(0, gapsIn.m_left + gapsIn.m_right);
        const double gapV = cardGap >= 0 ? double(cardGap) : std::max<int64_t>(0, gapsIn.m_top + gapsIn.m_bottom);
        if (outerSize && outerSize->x >= 100 && outerSize->y >= 100) {
            const double faceW = outerSize->x;
            const double faceH = std::max(1.0, outerSize->y - header);
            for (auto &spec : specs) {
                if (!spec.sized)
                    continue;
                const double gutter = spec.vertical ? gapV : gapH;
                const double space = std::max(1.0, (spec.vertical ? faceH : faceW) - gutter * (spec.count - 1));
                const double extent = std::round(spec.ratio * space);
                const double paneW = (spec.vertical ? faceW : extent) - 2.0 * border;
                const double paneH = (spec.vertical ? extent : faceH) - 2.0 * border;
                if (paneW >= 100 && paneH >= 100)
                    spec.slot.size = Vector2D{paneW, paneH};
            }
        }
    }

    std::vector<StageSlot> slots;
    slots.reserve(specs.size());
    for (auto &spec : specs)
        slots.push_back(std::move(spec.slot));
    if (auto res = m_stages.start(token, workspace, destWorkspace, ttl, slots); !res)
        return {false, res.error()};
    return {true, "ok"};
}
Result Controller::cardAttach(Pair &pair, const std::string &arguments) {
    static constexpr auto USAGE = "Use card <id> attach <0x address> [face <n>|new] [vertical].";
    if (!pair.containerID || pair.providerEpoch != FloatingCards::EPOCH)
        return {false, "Only a native Hyprflip card accepts scripted attach."};
    std::istringstream input(arguments);
    std::string target, token;
    if (!(input >> target))
        return {false, USAGE};
    bool newFace = false, vertical = false;
    std::optional<unsigned> faceNum;
    while (input >> token) {
        if (token == "new" && !newFace && !faceNum) {
            newFace = true;
        } else if (token == "face" && !newFace && !faceNum) {
            std::string numStr;
            unsigned parsed = 0;
            if (!(input >> numStr))
                return {false, USAGE};
            const auto [end, err] = std::from_chars(numStr.data(), numStr.data() + numStr.size(), parsed);
            if (err != std::errc{} || end != numStr.data() + numStr.size() || !parsed)
                return {false, USAGE};
            faceNum = parsed;
        } else if (token == "vertical" && !vertical) {
            vertical = true;
        } else {
            return {false, USAGE};
        }
    }
    const auto cardMembers = members(pair);
    if (scriptBusy(cardMembers))
        return {false, "Finish the active grab or drag before attaching to this card."};
    finish();
    const auto before = state(pair);
    if (!before)
        return {false, "This card changed. Read status again."};
    const auto coverAt = coverFace(pair, *before);
    const auto own = ownFaces(*before, coverAt);
    if (own.empty())
        return {false, "This card has no own faces."};
    PHLWINDOW w;
    for (const auto &candidate : Desktop::windowState()->windows())
        if (address(candidate) == quote(target)) {
            w = candidate;
            break;
        }
    if (!w)
        return {false, "No window has address " + target + "."};
    if (isCoverOnly(w))
        return {false, COVER_ONLY_WINDOW};
    if (auto err = unavailable(w); !err.empty())
        return {false, err};
    if (find(w) || w->grouping().group())
        return {false, "That window already belongs to a card or group."};
    const auto cardWs = before->focused[before->active]->m_workspace;
    if (!cardWs || cardWs->type() == Workspace::eWorkspaceType::SPECIAL)
        return {false, "Unhide the card before attaching a window."};
    if (Fullscreen::controller()->hasFullscreen(cardWs) &&
        !before->contains(Fullscreen::controller()->getFullscreenWindow(cardWs)))
        return {false, "Leave fullscreen before adding an app."};
    unsigned side = 0;
    if (newFace) {
        if (before->count >= CONTAINER_MAX_FACES)
            return {false, "This card already has " + std::to_string(CONTAINER_MAX_FACES) + " faces."};
        side = before->count;
    } else if (faceNum) {
        if (*faceNum > own.size())
            return {false, "Face must be between 1 and " + std::to_string(own.size()) + "."};
        side = own[*faceNum - 1];
    } else {
        side = own[reportedFace(pair, *before)];
    }
    if (!newFace && before->faces[side].size() >= CONTAINER_MAX_PANES)
        return {false, "This side already has five apps. Remove an app before adding another."};
    const uint64_t pairID = pair.id;
    const bool wasCovered = coverAt && before->active == *coverAt;
    const bool wasFloating = w->isFloating();
    const auto wasBox = w->geometricBox(IGeometric::GEOMETRIC_GOAL);
    const auto prevWs = w->m_workspace;
    const auto wsDest = [](PHLWORKSPACE ws) -> std::string {
        if (!ws)
            return "";
        if (ws->type() == Workspace::eWorkspaceType::SPECIAL)
            return ws->addressableName();
        if (ws->numberedID())
            return std::to_string(*ws->numberedID());
        return "name:" + ws->displayName();
    };
    const std::string prevDest = wsDest(prevWs);
    const bool cardChilled = std::ranges::any_of(before->windows(), [](const auto &member) {
        const auto mw = member.lock();
        return mw && mw->m_ruleApplicator && mw->m_ruleApplicator->m_tagKeeper.isTagged("chillmode");
    });
    const bool chilled = !cardChilled && w->m_ruleApplicator && w->m_ruleApplicator->m_tagKeeper.isTagged("chillmode");
    if (chilled) {
        const auto command =
            "if chillmode and chillmode.handoff then assert(chillmode.handoff(" + address(w) + ")) end";
        HyprlandAPI::invokeHyprctlCommand("eval", command);
        w->m_ruleApplicator->m_tagKeeper.applyTag("-chillmode");
        w->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_TAG);
    }
    const bool crossWs = w->m_workspace != cardWs;
    std::optional<bool> savedNoAnim;
    if (crossWs && w->m_ruleApplicator) {
        auto &noAnim = w->m_ruleApplicator->noAnim();
        if (noAnim.hasValue() && noAnim.getPriority() == Desktop::Types::PRIORITY_SET_PROP)
            savedNoAnim = noAnim.value();
        noAnim.set(true, Desktop::Types::PRIORITY_SET_PROP);
    }
    const bool showAttached = !wasCovered && newFace;
    bool ok = false;
    bool fitsAll = true;
    {
        const ScopedMutating guard(m_mutating);
        ok = FloatingCards::attachSilent(pair.containerID, reinterpret_cast<uintptr_t>(w.get()), side, vertical,
                                         showAttached, crossWs);
        if (ok) {
            const auto attached = state(pair);
            fitsAll = attached.has_value();
            if (attached)
                for (const auto &ref : attached->windows()) {
                    const auto member = ref.lock();
                    fitsAll &= member && fits(member, member->size(IGeometric::GEOMETRIC_GOAL));
                }
            if (!fitsAll) {
                if (auto api = provider(pair.providerEpoch))
                    api->release(pair.containerID, reinterpret_cast<uintptr_t>(w.get()));
                ok = false;
            }
        }
    }
    if (crossWs && w->m_ruleApplicator) {
        w->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_ON_WORKSPACE);
        w->presentation().alpha(WINDOW_ALPHA_MOVE_FROM_WORKSPACE)->setValueAndWarp(1.F);
        auto &noAnim = w->m_ruleApplicator->noAnim();
        if (savedNoAnim)
            noAnim.set(*savedNoAnim, Desktop::Types::PRIORITY_SET_PROP);
        else
            noAnim.unset(Desktop::Types::PRIORITY_SET_PROP);
    }
    if (ok) {
        if (wasCovered)
            pair.uncoverTo = w;
        damage(pair);
        if (m_frames)
            m_frames->refresh(true);
        return {true, "ok"};
    }
    if (w->mapped() && !find(w)) {
        if (prevWs && w->m_workspace != prevWs && !prevDest.empty())
            FloatingCards::moveWindowTo(w, prevDest);
        if (w->isFloating() != wasFloating && w->layoutTarget())
            g_layoutManager->changeFloatingMode(w->layoutTarget());
        if (wasFloating && w->layoutTarget()) {
            w->layoutTarget()->setPositionGlobal({.logicalBox = wasBox, .visualBox = {}});
            w->layoutTarget()->warpPositionSize();
        }
        if (chilled && w->m_ruleApplicator) {
            w->m_ruleApplicator->m_tagKeeper.applyTag("+chillmode");
            w->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_TAG);
        }
        if (auto *after = find(pairID); after && after->containerID)
            if (auto api = provider(after->providerEpoch))
                for (unsigned f = 0; f < before->count; ++f) {
                    std::array<uintptr_t, CONTAINER_MAX_PANES> windows{};
                    for (unsigned i = 0; i < before->faces[f].size(); ++i)
                        windows[i] = reinterpret_cast<uintptr_t>(before->faces[f][i].get());
                    api->arrange(after->containerID, f, before->vertical[f], before->faces[f].size(), windows.data(),
                                 before->ratios[f].data());
                }
    }
    return {false, !fitsAll ? "This split is too small for the applications. Resize the card or try the other axis."
                            : "The layout could not attach this window."};
}
Result Controller::cardAction(const std::string &arguments) {
    static constexpr auto USAGE =
        "Use card <id> flip, card <id> show <front|back|face number|cover>, card <id> name <n> [name], "
        "card <id> cover <0x address>, card <id> uncover, card <id> attach <0x address> [face <n>|new] [vertical], "
        "card <id> ungroup, card <id> owner <name|->, card <id> gap <0..128|default|-> or "
        "card <id> workspace <number|name:<name>|special[:<name>]> [silent], or "
        "card <id or 0x address> hold|leave|reveal [speed from 0.05 to 4] [up|down] [still].";
    std::istringstream input(arguments);
    std::string text, verb, value, extra;
    uint64_t id = 0;
    if (!(input >> text >> verb))
        return {false, USAGE};
    if (verb == "reveal" || verb == "leave" || verb == "hold") {
        static constexpr auto REVEAL_USAGE =
            "Use card <id or 0x address> hold, card <id or 0x address> leave or "
            "card <id or 0x address> reveal [speed from 0.05 to 4] [up|down] [still|ready].";
        double speed = 1;
        auto slide = Reveal::Slide::None;
        bool still = false, ready = false;
        if (verb == "reveal" && input >> value) {
            if (value != "up" && value != "down" && value != "still" && value != "ready") {
                const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), speed);
                if (error != std::errc{} || end != value.data() + value.size() || !std::isfinite(speed) ||
                    !(speed >= .05 && speed <= 4))
                    return {false, "The speed of a reveal is a number from 0.05 to 4, not " + value + "."};
                if (!(input >> value))
                    value.clear();
            }
            if (value == "up" || value == "down") {
                slide = value == "up" ? Reveal::Slide::Up : Reveal::Slide::Down;
                if (!(input >> value))
                    value.clear();
            }
            // still: what it reveals is in place already, and the pictures held for it go over it
            if (value == "still")
                still = true;
            else if (value == "ready" && slide == Reveal::Slide::None)
                ready = true;
            else if (!value.empty())
                return {false, REVEAL_USAGE};
        }
        if (input >> extra)
            return {false, REVEAL_USAGE};
        // A window by its address, or a card by its id: the windows it shows.
        std::vector<PHLWINDOW> windows;
        Reveal::Card whole;
        if (text.starts_with("0x")) {
            uintptr_t wanted = 0;
            const auto [end, error] = std::from_chars(text.data() + 2, text.data() + text.size(), wanted, 16);
            if (error != std::errc{} || end != text.data() + text.size())
                return {false, REVEAL_USAGE};
            for (const auto &w : Desktop::windowState()->windows())
                if (reinterpret_cast<uintptr_t>(w.get()) == wanted && w->mapped())
                    windows.push_back(w);
            if (windows.empty())
                return {false, "No window has address " + text + "."};
        } else {
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
            if (error != std::errc{} || end != text.data() + text.size() || !id)
                return {false, REVEAL_USAGE};
            if (m_turn && m_turn->pairID == id)
                finish();
            auto *p = find(id);
            const auto s = p ? state(*p) : std::nullopt;
            if (!s)
                return {false, "No card has id " + text + ". Read the ids from status."};
            for (unsigned side = 0; side < s->count; ++side)
                if (s->unfolded || side == s->active)
                    windows.insert(windows.end(), s->faces[side].begin(), s->faces[side].end());
            whole = {.whole = true, .extraTop = p->frame ? CardFrames::headerHeight() : 0};
        }
        // A fullscreen window has no tile to come into, so this asks nothing of it: the same batch is then a plain cut.
        if (std::ranges::any_of(windows, [](const auto &w) { return Fullscreen::controller()->isFullscreen(w); }))
            return {true, "ok"};
        if (verb == "reveal") {
            Reveal::reveal(windows, speed, whole, slide, still, ready);
            return {true, "ok"};
        }
        // A snapshot of a window has no card frame in it unless the frames draw into it.
        const auto runSnap = [&]() { verb == "leave" ? Reveal::leave(windows) : Reveal::hold(windows, whole); };
        if (m_frames)
            m_frames->capture(runSnap);
        else
            runSnap();
        return {true, "ok"};
    }
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
    if (error != std::errc{} || end != text.data() + text.size() || !id)
        return {false, USAGE};
    auto *p = find(id);
    const auto s = p ? state(*p) : std::nullopt;
    if (!p || !s)
        return {false, "No card has id " + text + ". Read the ids from status."};
    if (verb == "flip" && !(input >> extra))
        return flip(std::nullopt, p);
    // Face numbers count the card's own faces: a cover's face is not one of them.
    const auto coverAt = coverFace(*p, *s);
    const auto own = ownFaces(*s, coverAt);
    if (verb == "name" && input >> value) {
        // card <id> name <face from 1> [name...]; no name gives back the default.
        unsigned face = 0;
        const auto [last, bad] = std::from_chars(value.data(), value.data() + value.size(), face);
        if (bad != std::errc{} || last != value.data() + value.size() || !face || face > own.size())
            return {false,
                    "Use card <id> name <face number from 1 to " + std::to_string(s ? own.size() : 2) + "> [name]."};
        std::string rest;
        std::getline(input, rest);
        return nameFace(*p, own[face - 1], rest);
    }
    if (verb == "show" && input >> value && !(input >> extra)) {
        // front and back, or a face by its number from 1: front is 1, back is 2.
        unsigned face = 0;
        const auto [last, bad] = std::from_chars(value.data(), value.data() + value.size(), face);
        const bool number = bad == std::errc{} && last == value.data() + value.size();
        if (value == "cover") {
            if (!coverAt)
                return {false, "This card has no cover."};
            return show(*p, *coverAt);
        }
        if ((value == "front" || value == "back") && own.size() >= 2)
            return show(*p, own[value == "back"]);
        if (number && face >= 1 && face <= own.size())
            return show(*p, own[face - 1]);
        return {false, "Use card <id> show front, back, cover or a face number from 1 to " +
                           std::to_string(s ? own.size() : 2) + "."};
    }
    if (verb == "face" && input >> value && !(input >> extra)) {
        // Animated turn to a specific face by card id without stealing focus.
        if (!s)
            return {false, "This card changed. Read the ids from status."};
        unsigned face = 0;
        const auto [last, bad] = std::from_chars(value.data(), value.data() + value.size(), face);
        const bool number = bad == std::errc{} && last == value.data() + value.size();
        std::optional<unsigned> goal;
        if (value == "cover") {
            if (!coverAt)
                return {false, "This card has no cover."};
            goal = coverAt;
        } else if ((value == "front" || value == "back") && own.size() >= 2) {
            goal = own[value == "back"];
        } else if (number && face >= 1 && face <= own.size()) {
            goal = own[face - 1];
        } else {
            return {false, "Use card <id> face front, back, cover or a face number from 1 to " +
                               std::to_string(own.size()) + "."};
        }
        if (*goal == s->active && !(m_turn && m_turn->pairID == p->id))
            return {true, "ok"};
        return flip(std::nullopt, p, goal);
    }
    if (verb == "cover" && input >> value && !(input >> extra))
        return cover(*p, value);
    if (verb == "attach") {
        std::string rest;
        std::getline(input, rest);
        return cardAttach(*p, rest);
    }
    // A mark, never a lock: the card works as before, and a panel says who manages it. - clears it.
    if (verb == "owner") {
        if (!(input >> value) || input >> extra || (value != "-" && !ownerName(value)))
            return {false,
                    "Use card <id> owner <name> (letters, digits, '.', '_' or '-', at most 32) or card <id> owner -."};
        if (!p->containerID)
            return {false, "Only a card made by Hyprflip can have an owner."};
        p->owner = value == "-" ? "" : value;
        return {true, "ok"};
    }
    // Per-card gap between apps on a face (0..128), or default/- to follow plugin:hyprflip:card_gap.
    if (verb == "gap") {
        if (!(input >> value) || input >> extra)
            return {false, "Use card <id> gap <0..128|default|->."};
        if (!p->containerID || p->providerEpoch != FloatingCards::EPOCH)
            return {false, "Only a native Hyprflip card accepts a per-card gap."};
        std::optional<int64_t> parsed;
        if (value != "-" && value != "default") {
            int64_t n = -1;
            const auto [last, bad] = std::from_chars(value.data(), value.data() + value.size(), n);
            if (bad != std::errc{} || last != value.data() + value.size() || n < 0 || n > 128)
                return {false, "Use card <id> gap <0..128|default|->."};
            parsed = n;
        }
        if (p->gap != parsed) {
            p->gap = parsed;
            syncFrames();
            damage(*p);
        }
        return {true, "ok"};
    }
    if (verb == "uncover" && !(input >> extra)) {
        if (!coverAt)
            return uncover(*p);
        if (scriptBusy(members(*p)))
            return {false, "Finish the active grab or drag before uncovering the card."};
        return uncover(*p);
    }
    // Another program takes its card apart, parked or on screen; the focus stays.
    if (verb == "ungroup" && !(input >> extra)) {
        const auto windows = members(*p);
        if (std::ranges::any_of(windows, [](const auto &w) { return Fullscreen::controller()->isFullscreen(w); }))
            return {false, "Leave fullscreen before ungrouping the card."};
        if (scriptBusy(windows))
            return {false, "Finish the active grab or drag before ungrouping the card."};
        return ungroup(*p);
    }
    if (verb == "workspace" && input >> value) {
        const bool silent = bool(input >> extra);
        if (silent && (extra != "silent" || input >> extra))
            return {false, USAGE};
        if (!p->containerID)
            return {false, "Only a multi-app card moves as a unit; move a pair's windows with Hyprland."};
        return moveCard(*p, value, !silent, silent);
    }
    return {false, USAGE};
}
std::optional<CBox> Controller::cardBox(const std::string &window) const {
    if (m_stopping)
        return std::nullopt;
    for (const auto &pair : m_pairs) {
        const auto card = state(pair);
        if (!card)
            continue;
        for (const auto &w : card->windows())
            if (address(w.lock()) == quote(window))
                return card->geometry;
    }
    return std::nullopt;
}
std::optional<std::pair<uint64_t, size_t>> Controller::cardOf(const std::string &window) {
    if (m_stopping)
        return std::nullopt;
    reconcile();
    PHLWINDOW w;
    if (window.empty())
        w = Desktop::focusState()->window();
    else
        for (const auto &candidate : Desktop::windowState()->windows())
            if (address(candidate) == quote(window)) {
                w = candidate;
                break;
            }
    const auto p = find(w);
    const auto s = p && p->containerID ? state(*p) : std::nullopt;
    if (!s)
        return std::nullopt;
    unsigned side = s->active;
    if (s->unfolded) {
        for (unsigned fi = 0; fi < s->count; ++fi)
            if (std::ranges::contains(s->faces[fi], w)) {
                side = fi;
                break;
            }
    }
    return std::pair{p->id, s->faces[side].size()};
}
bool Controller::placeCard(const std::string &window, CBox box) {
    if (m_stopping || m_mutating || inputBusy() || !std::isfinite(box.x) || !std::isfinite(box.y) ||
        !std::isfinite(box.w) || !std::isfinite(box.h) || box.w < 1 || box.h < 1)
        return false;
    for (auto &pair : m_pairs) {
        const auto card = state(pair);
        if (!card || pair.providerEpoch != FloatingCards::EPOCH ||
            std::ranges::none_of(card->windows(), [&](const auto &w) { return address(w.lock()) == quote(window); }))
            continue;
        finish();
        const ScopedMutating guard(m_mutating);
        return FloatingCards::place(pair.containerID, box);
    }
    return false;
}
bool Controller::protectsWorkspace(uint32_t workspace) const {
    if (!workspace || m_stopping)
        return false;
    if (m_movingWorkspace == workspace)
        return true;
    for (const auto &[token, reservation] : m_reservations)
        if (reservation.workspace == workspace && reservation.until > Clock::now())
            return true;
    for (const auto &pair : m_pairs) {
        if (!pair.containerID)
            continue;
        const auto card = state(pair);
        if (card && card->focused[0] && card->focused[0]->m_workspace &&
            card->focused[0]->m_workspace->numberedID() == workspace)
            return true;
    }
    return false;
}
bool Controller::blocksChill(uint32_t workspace) const {
    if (!workspace || m_stopping)
        return false;
    if (m_movingWorkspace == workspace)
        return true;
    for (const auto &[token, reservation] : m_reservations)
        if (reservation.workspace == workspace && reservation.until > Clock::now())
            return true;
    for (const auto &pair : m_pairs) {
        if (!pair.containerID)
            continue;
        const auto card = state(pair);
        if (!card || !card->focused[0] || !card->focused[0]->m_workspace ||
            card->focused[0]->m_workspace->numberedID() != workspace)
            continue;
        // Chill floats a native card as one window, both faces sharing its
        // frame. Fullscreen cards stay out of Chill.
        if (pair.providerEpoch != FloatingCards::EPOCH || std::ranges::any_of(card->windows(), [](const auto &w) {
                return Fullscreen::controller()->isFullscreen(w.lock());
            }))
            return true;
    }
    return false;
}
Result Controller::move(char direction) {
    if (inputBusy())
        return {false, "Finish the active grab or drag before moving the card."};
    auto p = find(Desktop::focusState()->window());
    if (!p || !p->containerID)
        return {false, "Focus a Hyprflip container to move it as a unit."};
    finish();
    auto s = state(*p);
    if (!s)
        return {false, "This card changed. Pair its windows again."};
    for (const auto &w : s->windows())
        if (Fullscreen::controller()->isFullscreen(w.lock()))
            return {false, "Leave fullscreen before moving this container."};
    auto api = provider(p->providerEpoch);
    m_mutating = true;
    const bool ok = api && api->move(p->containerID, direction);
    m_mutating = false;
    return {ok, ok ? "ok" : "The layout could not move this card."};
}
Result Controller::unfold() {
    if (inputBusy())
        return {false, "Finish the active grab or drag before unfolding the card."};
    auto p = cardFor(Desktop::focusState()->window());
    if (!p || !p->containerID)
        return {false, "Focus a Hyprflip container to show both faces together."};
    finish();
    auto s = state(*p);
    if (!s)
        return {false, "This card changed. Pair its windows again."};
    // A cover's face is not the card's own: with one face of its own, unfolding would only set the cover beside
    // it, which the cover is there to avoid. Folding stays allowed.
    if (!s->unfolded && ownFaces(*s, coverFace(*p, *s)).size() < 2)
        return {false, "This card has one face of its own."};
    for (const auto &w : s->windows())
        if (p->providerEpoch != FloatingCards::EPOCH && Fullscreen::controller()->isFullscreen(w.lock()))
            return {false, "Leave fullscreen before unfolding this container."};
    auto api = provider(p->providerEpoch);
    m_mutating = true;
    const bool ok = api && api->unfold(p->containerID, !s->unfolded);
    m_mutating = false;
    return {ok, ok ? "ok" : "Both faces need more room. Enlarge the card before unfolding."};
}
Result Controller::editContainer(ContainerEdit operation, const std::string &target) {
    if (inputBusy())
        return {false, "Finish the active grab or drag before changing the layout."};
    auto w = Desktop::focusState()->window();
    auto p = find(w);
    if (!p || !p->containerID)
        return {false, "Focus an app in a Hyprflip container first."};
    finish();
    auto s = state(*p);
    if (!s)
        return {false, "This card changed. Open the card menu again."};
    w = s->focused[s->active];
    if (!target.empty()) {
        w = nullptr;
        for (const auto &member : s->faces[s->active])
            if (address(member) == quote(target))
                w = member;
        if (!w)
            return {false, "That app is no longer on this side. Open the card menu again."};
    }
    for (const auto &member : s->windows())
        if (p->providerEpoch != FloatingCards::EPOCH && Fullscreen::controller()->isFullscreen(member.lock()))
            return {false, "Leave fullscreen before changing the card layout."};
    // The next face among the card's own: a cover's face takes no app.
    const auto coverAt = coverFace(*p, *s);
    const auto own = ownFaces(*s, coverAt).size();
    // With one face of its own, the next face round the cover is the same one.
    if (operation == ContainerEdit::OtherSide && own < 2)
        return {false, "This card has one face of its own."};
    if (s->faces[s->active].size() < 2)
        return {false, "This side needs at least two apps. Add an app from the card menu first."};
    unsigned next = s->next();
    if (next == coverAt)
        next = (next + 1) % s->count;
    if (operation == ContainerEdit::OtherSide && s->faces[next].size() >= CONTAINER_MAX_PANES)
        return {false, own > 2 ? "The next face already has five apps. Remove an app there first."
                               : "The other side already has five apps. Remove an app there first."};
    auto api = provider(p->providerEpoch);
    m_mutating = true;
    const bool ok = operation == ContainerEdit::OtherSide && coverAt
                        ? FloatingCards::moveToFace(p->containerID, reinterpret_cast<uintptr_t>(w.get()), next)
                        : api && api->edit(p->containerID, reinterpret_cast<uintptr_t>(w.get()), operation);
    m_mutating = false;
    return {ok, ok ? "ok" : "The apps need more room for that layout. Enlarge the card and try again."};
}
Result Controller::swapFacePanes() {
    if (inputBusy())
        return {false, "Finish the active grab or drag before changing the layout."};
    auto w = Desktop::focusState()->window();
    auto p = find(w);
    if (!p || !p->containerID)
        return {false, "Focus an app in a Hyprflip container first."};
    finish();
    auto s = state(*p);
    if (!s)
        return {false, "This card changed. Try again."};
    for (const auto &member : s->windows())
        if (p->providerEpoch != FloatingCards::EPOCH && Fullscreen::controller()->isFullscreen(member.lock()))
            return {false, "Leave fullscreen before changing the card layout."};
    unsigned side = s->active;
    for (unsigned fi = 0; fi < s->count; ++fi)
        if (std::ranges::contains(s->faces[fi], w)) {
            side = fi;
            break;
        }
    const auto &face = s->faces[side];
    const auto &faceRatios = s->ratios[side];
    const auto n = static_cast<uint32_t>(std::min<size_t>(face.size(), CONTAINER_MAX_PANES));
    if (n < 2)
        return {false, "This side needs at least two apps to swap."};
    std::array<uintptr_t, CONTAINER_MAX_PANES> windows{};
    std::array<double, CONTAINER_MAX_PANES> ratios{};
    uint32_t focusedIndex = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (!face[i])
            return {false, "This card changed. Try again."};
        windows[i] = reinterpret_cast<uintptr_t>(face[i].get());
        ratios[i] = std::isfinite(faceRatios[i]) && faceRatios[i] > 0 ? faceRatios[i] : 1.0;
        if (face[i] == w)
            focusedIndex = i;
    }
    const uint32_t other = (focusedIndex + 1) % n;
    std::swap(windows[focusedIndex], windows[other]);
    std::swap(ratios[focusedIndex], ratios[other]);
    auto api = provider(p->providerEpoch);
    m_mutating = true;
    const bool ok =
        api && api->arrange(p->containerID, side, s->vertical[side], n, windows.data(), ratios.data());
    m_mutating = false;
    return {ok, ok ? "ok" : "The apps could not swap positions."};
}
Result Controller::arrangeFace(const std::string &arguments) {
    std::istringstream input(arguments);
    std::string axis, token;
    std::array<uintptr_t, CONTAINER_MAX_PANES> windows{};
    std::array<double, CONTAINER_MAX_PANES> ratios{};
    uint32_t count = 0;
    if (!(input >> axis) || (axis != "horizontal" && axis != "vertical"))
        return {false, "Use arrange <horizontal|vertical> <address:ratio> ..."};
    while (input >> token) {
        const auto colon = token.find(':');
        if (count == CONTAINER_MAX_PANES || !token.starts_with("0x") || colon == std::string::npos || colon <= 2)
            return {false, "Invalid pane order or proportions."};
        const auto [addressEnd, addressError] =
            std::from_chars(token.data() + 2, token.data() + colon, windows[count], 16);
        const auto [ratioEnd, ratioError] =
            std::from_chars(token.data() + colon + 1, token.data() + token.size(), ratios[count]);
        if (addressError != std::errc{} || addressEnd != token.data() + colon || ratioError != std::errc{} ||
            ratioEnd != token.data() + token.size() || !std::isfinite(ratios[count]) || ratios[count] <= 0)
            return {false, "Invalid pane order or proportions."};
        ++count;
    }
    if (!count || inputBusy())
        return {false, "Finish the active grab or drag before restoring the face."};
    auto p = find(Desktop::focusState()->window());
    if (!p || !p->containerID)
        return {false, "Focus an app in a Hyprflip container first."};
    finish();
    auto s = state(*p);
    if (!s)
        return {false, "This card changed. Open the card menu again."};
    for (const auto &member : s->windows())
        if (p->providerEpoch != FloatingCards::EPOCH && Fullscreen::controller()->isFullscreen(member.lock()))
            return {false, "Leave fullscreen before restoring the card layout."};
    auto api = provider(p->providerEpoch);
    m_mutating = true;
    const bool ok =
        api && api->arrange(p->containerID, s->active, axis == "vertical", count, windows.data(), ratios.data());
    m_mutating = false;
    return {ok, ok ? "ok" : "The face changed or its apps need more room. Enlarge the card and try again."};
}
Result Controller::fullscreen() {
    if (inputBusy())
        return {false, "Finish the active grab or drag before changing fullscreen."};
    auto p = cardFor(Desktop::focusState()->window());
    if (!p || !p->containerID || p->providerEpoch != FloatingCards::EPOCH)
        return {false, "Focus an app in a multi-app card to fullscreen the card."};
    finish();
    m_mutating = true;
    const bool ok = FloatingCards::fullscreen(p->containerID);
    m_mutating = false;
    return {ok, ok ? "ok" : "The card could not change fullscreen."};
}
Result Controller::floating() {
    if (inputBusy())
        return {false, "Finish the active drag before changing the card mode."};
    auto p = find(Desktop::focusState()->window());
    if (!p)
        return {false, "Choose a card first."};
    cancelSwitch();
    finish();
    auto current = state(*p);
    if (!current)
        return {false, "This card changed. Open Cards again."};
    for (const auto &w : current->windows())
        if (Fullscreen::controller()->isFullscreen(w.lock()))
            return {false, "Leave fullscreen before changing the card mode."};
    const auto coverWindow = p->cover.lock();
    for (const auto &w : current->windows()) {
        const auto locked = w.lock();
        if (locked && locked != coverWindow && isCoverOnly(locked))
            return {false, COVER_ONLY_WINDOW};
    }
    m_mutating = true;
    if (p->providerEpoch == FloatingCards::EPOCH) {
        const bool ok = FloatingCards::toggle(p->containerID);
        m_mutating = false;
        return {ok, ok ? "ok" : "The card could not change mode."};
    }
    ContainerSnapshot snapshot;
    snapshot.active = current->active;
    snapshot.unfolded = current->unfolded;
    snapshot.x = current->geometry.x;
    snapshot.y = current->geometry.y;
    snapshot.width = current->geometry.w;
    snapshot.height = current->geometry.h;
    snapshot.faces = current->count;
    for (unsigned side = 0; side < current->count; ++side) {
        snapshot.count[side] = current->faces[side].size();
        snapshot.focused[side] = reinterpret_cast<uintptr_t>(current->focused[side].get());
        snapshot.vertical[side] = current->vertical[side];
        current->names[side].copy(snapshot.names[side], CONTAINER_NAME_SIZE - 1);
        for (unsigned i = 0; i < current->faces[side].size(); ++i) {
            snapshot.windows[side][i] = reinterpret_cast<uintptr_t>(current->faces[side][i].get());
            snapshot.ratios[side][i] =
                current->ratios[side][i] > 0 ? current->ratios[side][i] : 1. / current->faces[side].size();
        }
    }
    if (!FloatingCards::canCreate(snapshot, true)) {
        m_mutating = false;
        return {false, "These apps have incompatible size limits. The current card was kept."};
    }
    if (p->containerID)
        discardContainer(*p);
    else if (auto g = p->group.lock()) {
        g->setLocked(p->previousLock);
        g->destroy();
    }
    const auto id = FloatingCards::create(snapshot);
    if (id) {
        p->containerID = id;
        p->providerEpoch = FloatingCards::EPOCH;
        p->group.reset();
        p->windows = {};
    }
    m_mutating = false;
    return {id != 0, id ? "Card floats as one unit. Drag or resize any app."
                        : "These apps cannot fit a floating card. They remain open."};
}

std::string Controller::pickEligible(PHLWINDOW w) const {
    if (!w || !w->mapped() || w->isHidden())
        return "Window unavailable";
    if (w->m_state & WINDOW_STATE_PINNED)
        return "Pinned window";
    if (!w->m_workspace || w->m_workspace->type() == Workspace::eWorkspaceType::SPECIAL)
        return "Special workspace";
    if (Fullscreen::controller()->isFullscreen(w))
        return "Leave fullscreen first";
    for (const auto &p : m_pairs)
        if (const auto s = state(p); s && s->contains(w))
            return "Already in a card";
    if (w->grouping().group())
        return "Already in a group";
    if (isCoverOnly(w))
        return "Cover-only host window";
    if (const auto why = unavailable(w); !why.empty())
        return why;
    return "";
}

Result Controller::pickAction(const std::string &arguments) {
    static constexpr auto USAGE =
        "Use pick [new [0xaddr]|card <id> [face <n>|new]|toggle <0xaddr>|face <n>|axis <horizontal|vertical>|"
        "mode <floating|tiled>|confirm|cancel].";
    if (!m_picker)
        return {false, "Card picker is unavailable."};
    const auto validHexAddr = [](std::string_view text) {
        if (text.size() < 3 || text.size() > 18 || !text.starts_with("0x"))
            return false;
        uintptr_t parsed = 0;
        const auto [end, ec] = std::from_chars(text.data() + 2, text.data() + text.size(), parsed, 16);
        return ec == std::errc{} && end == text.data() + text.size() && parsed != 0;
    };
    std::istringstream input(arguments);
    std::string verb, arg, extra;
    if (!(input >> verb)) {
        if (m_picker->active()) {
            m_picker->cancel();
            return {true, "ok"};
        }
        if (inputBusy())
            return {false, "Finish the active grab or drag first."};
        cancelSwitch();
        finish();
        const auto focused = Desktop::focusState()->window();
        if (auto *p = find(focused); p && p->containerID && p->providerEpoch == FloatingCards::EPOCH) {
            if (const auto s = state(*p)) {
                const auto coverAt = coverFace(*p, *s);
                if (!coverAt || s->active != *coverAt) {
                    const auto ownIdx = reportedFace(*p, *s);
                    const auto own = ownFaces(*s, coverAt);
                    if (ownIdx < own.size()) {
                        const auto faceSlot = own[ownIdx];
                        m_picker->startAdd(p->id, ownIdx + 1, s->name(faceSlot), false, s->vertical[faceSlot],
                                           static_cast<unsigned>(s->faces[faceSlot].size()));
                        return {true, "ok"};
                    }
                }
            }
        }
        m_picker->startBuild(focused);
        return {true, "ok"};
    }
    if (verb == "new") {
        PHLWINDOW seed = Desktop::focusState()->window();
        if (input >> arg) {
            if ((input >> extra) || !validHexAddr(arg))
                return {false, USAGE};
            seed = nullptr;
            for (const auto &candidate : Desktop::windowState()->windows())
                if (address(candidate) == quote(arg)) {
                    seed = candidate;
                    break;
                }
            if (!seed)
                return {false, "No window has that address."};
        }
        if (inputBusy())
            return {false, "Finish the active grab or drag first."};
        cancelSwitch();
        finish();
        m_picker->startBuild(seed);
        return {true, "ok"};
    }
    if (verb == "cancel" && !(input >> extra)) {
        m_picker->cancel();
        return {true, "ok"};
    }
    if (verb == "confirm" && !(input >> extra)) {
        if (!m_picker->active())
            return {false, "Card picker is not active."};
        return m_picker->confirm() ? Result{true, "ok"}
                                   : Result{false, "Pick at least one window for Front and one for Back."};
    }
    if (verb == "card" && input >> arg) {
        uint64_t id = 0;
        const auto [end, err] = std::from_chars(arg.data(), arg.data() + arg.size(), id);
        if (err != std::errc{} || end != arg.data() + arg.size() || !id)
            return {false, USAGE};
        auto *p = find(id);
        const auto s = p ? state(*p) : std::nullopt;
        if (!p || !s || !p->containerID || p->providerEpoch != FloatingCards::EPOCH)
            return {false, "No multi-app card has id " + arg + "."};
        const auto coverAt = coverFace(*p, *s);
        const auto own = ownFaces(*s, coverAt);
        if (own.empty())
            return {false, "This card has no own faces."};
        bool newFace = false;
        unsigned faceNum = reportedFace(*p, *s) + 1;
        std::string opt;
        if (input >> opt) {
            if (opt == "new" && !(input >> extra)) {
                if (s->count >= CONTAINER_MAX_FACES)
                    return {false, "This card already has " + std::to_string(CONTAINER_MAX_FACES) + " faces."};
                newFace = true;
            } else if (opt == "face" && input >> opt && !(input >> extra)) {
                unsigned parsed = 0;
                const auto [fend, ferr] = std::from_chars(opt.data(), opt.data() + opt.size(), parsed);
                if (ferr != std::errc{} || fend != opt.data() + opt.size() || !parsed || parsed > own.size())
                    return {false, "Face must be between 1 and " + std::to_string(own.size()) + "."};
                faceNum = parsed;
            } else {
                return {false, USAGE};
            }
        }
        if (inputBusy())
            return {false, "Finish the active grab or drag first."};
        cancelSwitch();
        finish();
        if (!faceNum || faceNum > own.size())
            return {false, "This card has no such face."};
        const unsigned faceSlot = own[faceNum - 1];
        m_picker->startAdd(p->id, faceNum, newFace ? "New face" : s->name(faceSlot), newFace,
                           newFace ? false : s->vertical[faceSlot],
                           newFace ? 0U : static_cast<unsigned>(s->faces[faceSlot].size()));
        return {true, "ok"};
    }
    if (!m_picker->active())
        return {false, "Card picker is not active."};
    if (verb == "toggle" && input >> arg && !(input >> extra)) {
        if (!validHexAddr(arg))
            return {false, USAGE};
        PHLWINDOW w;
        for (const auto &candidate : Desktop::windowState()->windows())
            if (address(candidate) == quote(arg)) {
                w = candidate;
                break;
            }
        if (!w)
            return {false, "No window has that address."};
        return m_picker->toggleWindow(w) ? Result{true, "ok"} : Result{false, "Could not toggle window."};
    }
    if (verb == "face" && input >> arg && !(input >> extra)) {
        unsigned n = 0;
        const auto [end, err] = std::from_chars(arg.data(), arg.data() + arg.size(), n);
        if (err != std::errc{} || end != arg.data() + arg.size() || !n || n > CONTAINER_MAX_FACES)
            return {false, "Use pick face <1-" + std::to_string(CONTAINER_MAX_FACES) + ">."};
        return m_picker->setFace(n - 1) ? Result{true, "ok"} : Result{false, "Could not select face."};
    }
    if (verb == "axis" && input >> arg && !(input >> extra)) {
        if (arg != "horizontal" && arg != "vertical")
            return {false, "Use pick axis <horizontal|vertical>."};
        return m_picker->setAxis(arg == "vertical") ? Result{true, "ok"} : Result{false, "Could not set axis."};
    }
    if (verb == "mode" && input >> arg && !(input >> extra)) {
        if (arg != "floating" && arg != "tiled")
            return {false, "Use pick mode <floating|tiled>."};
        return m_picker->setFloating(arg == "floating") ? Result{true, "ok"} : Result{false, "Could not set mode."};
    }
    return {false, USAGE};
}

Result Controller::commitPick(const PickPlan &plan) {
    if (plan.addMode) {
        auto *p = find(plan.targetCardID);
        if (!p || !valid(*p) || !p->containerID || p->providerEpoch != FloatingCards::EPOCH)
            return {false, "The target card closed or changed."};
        if (plan.faces.empty() || plan.faces[0].windows.empty())
            return {false, "No windows selected."};
        unsigned faceNum = plan.targetFace;
        bool makeNew = plan.addNewFace;
        const bool vertical = plan.faces[0].vertical;
        unsigned added = 0;
        for (const auto &ref : plan.faces[0].windows) {
            auto *target = find(plan.targetCardID);
            if (!target || !valid(*target) || !target->containerID || target->providerEpoch != FloatingCards::EPOCH)
                return added ? Result{true, "Added " + std::to_string(added) + " app(s); target card closed."}
                             : Result{false, "The target card closed or changed."};
            const auto w = ref.lock();
            if (!w || !pickEligible(w).empty())
                continue;
            const std::string addrText = std::format("0x{:x}", reinterpret_cast<uintptr_t>(w.get()));
            std::string args = addrText;
            if (makeNew) {
                args += " new";
            } else {
                args += " face " + std::to_string(faceNum);
            }
            if (vertical)
                args += " vertical";
            const auto res = cardAttach(*target, args);
            if (!res.ok)
                return added ? Result{true, "Added " + std::to_string(added) + " app(s); " + res.message} : res;
            ++added;
            if (makeNew) {
                makeNew = false;
                if (auto *reloaded = find(plan.targetCardID)) {
                    if (const auto after = state(*reloaded)) {
                        const auto own = ownFaces(*after, coverFace(*reloaded, *after));
                        faceNum = static_cast<unsigned>(own.size());
                    }
                }
            }
        }
        return added ? Result{true, "Added " + std::to_string(added) + (added == 1 ? " app to card." : " apps to card.")}
                     : Result{false, "Selected windows are no longer available."};
    }

    // Build mode: create a fresh multi-app card atomically.
    struct LiveFace {
        std::vector<PHLWINDOW> windows;
        bool vertical = false;
    };
    std::vector<LiveFace> faces;
    std::vector<PHLWINDOW> all;
    for (const auto &fp : plan.faces) {
        LiveFace lf;
        lf.vertical = fp.vertical;
        for (const auto &ref : fp.windows) {
            const auto w = ref.lock();
            if (!w || !pickEligible(w).empty())
                continue;
            if (std::ranges::contains(all, w))
                continue;
            if (lf.windows.size() >= CONTAINER_MAX_PANES)
                break;
            lf.windows.push_back(w);
            all.push_back(w);
        }
        if (!lf.windows.empty())
            faces.push_back(std::move(lf));
    }
    if (faces.size() < 2)
        return {false, "Pick at least one window on two faces to build a card."};
    if (faces.size() > CONTAINER_MAX_FACES)
        return {false, "A card holds at most " + std::to_string(CONTAINER_MAX_FACES) + " faces."};

    const auto front = faces[0].windows[0];
    const auto destWs = front->m_workspace;
    if (!destWs || destWs->type() == Workspace::eWorkspaceType::SPECIAL)
        return {false, "Cards open on a normal workspace."};
    if (!plan.floating) {
        const auto space = destWs->space();
        const auto algo = space ? space->algorithm() : nullptr;
        const auto *tiledAlgo = algo ? algo->tiledAlgo().get() : nullptr;
        if (!dynamic_cast<const Layout::Tiled::CDwindleAlgorithm *>(tiledAlgo))
            return {false, "Switch this workspace to dwindle, or toggle Floating (F) in the picker."};
    }
    if (Fullscreen::controller()->hasFullscreen(destWs))
        return {false, "Leave fullscreen on this workspace before building a card."};

    const auto wsDest = [](const PHLWORKSPACE &ws) -> std::string {
        if (!ws)
            return "";
        if (ws->type() == Workspace::eWorkspaceType::SPECIAL)
            return ws->addressableName();
        if (ws->numberedID())
            return std::to_string(*ws->numberedID());
        return "name:" + ws->displayName();
    };
    const std::string destName = wsDest(destWs);

    struct SavedWin {
        PHLWINDOW w;
        PHLWORKSPACE prevWs;
        std::string prevDest;
        bool wasFloating = false;
        CBox prevBox;
        bool movedWs = false;
        bool setNoAnim = false;
        bool flippedFloat = false;
        std::optional<bool> savedNoAnim;
    };
    std::vector<SavedWin> saved;
    saved.reserve(all.size());
    for (const auto &w : all) {
        SavedWin sw;
        sw.w = w;
        sw.prevWs = w->m_workspace;
        sw.prevDest = wsDest(w->m_workspace);
        sw.wasFloating = w->isFloating();
        sw.prevBox = w->geometricBox(IGeometric::GEOMETRIC_GOAL);
        auto &noAnim = w->m_ruleApplicator->noAnim();
        if (noAnim.hasValue() && noAnim.getPriority() == Desktop::Types::PRIORITY_SET_PROP)
            sw.savedNoAnim = noAnim.value();
        saved.push_back(std::move(sw));
    }

    auto restoreNoAnimAll = [&]() {
        for (const auto &sw : saved) {
            if (!sw.setNoAnim || !sw.w)
                continue;
            if (sw.movedWs) {
                sw.w->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_ON_WORKSPACE);
                sw.w->presentation().alpha(WINDOW_ALPHA_MOVE_FROM_WORKSPACE)->setValueAndWarp(1.F);
            }
            auto &noAnim = sw.w->m_ruleApplicator->noAnim();
            if (sw.savedNoAnim)
                noAnim.set(*sw.savedNoAnim, Desktop::Types::PRIORITY_SET_PROP);
            else
                noAnim.unset(Desktop::Types::PRIORITY_SET_PROP);
        }
    };

    auto rollbackAll = [&]() {
        m_mutating = true;
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
            if (!it->w || !it->w->mapped() || find(it->w))
                continue;
            if (it->movedWs && it->prevWs && it->w->m_workspace != it->prevWs && !it->prevDest.empty())
                FloatingCards::moveWindowTo(it->w, it->prevDest);
            if (it->flippedFloat && it->w->isFloating() != it->wasFloating && it->w->layoutTarget())
                g_layoutManager->changeFloatingMode(it->w->layoutTarget());
            if (it->wasFloating && it->w->isFloating() && it->w->layoutTarget()) {
                it->w->layoutTarget()->setPositionGlobal({.logicalBox = it->prevBox, .visualBox = {}});
                it->w->layoutTarget()->warpPositionSize();
            }
        }
        m_mutating = false;
        restoreNoAnimAll();
    };

    // Move cross-workspace windows silently to Front's workspace (and unfloat only when building a tiled card).
    m_mutating = true;
    for (auto &sw : saved) {
        if (sw.w->m_workspace != destWs) {
            sw.w->m_ruleApplicator->noAnim().set(true, Desktop::Types::PRIORITY_SET_PROP);
            sw.setNoAnim = true;
            if (!FloatingCards::moveWindowTo(sw.w, destName)) {
                m_mutating = false;
                rollbackAll();
                return {false, "Could not move a selected window to this workspace."};
            }
            sw.movedWs = true;
        }
        if (!plan.floating && sw.w->isFloating() && sw.w->layoutTarget()) {
            g_layoutManager->changeFloatingMode(sw.w->layoutTarget());
            sw.flippedFloat = true;
        }
    }
    m_mutating = false;

    CBox initialBox = front->geometricBox(IGeometric::GEOMETRIC_GOAL).expand(front->presentation().borderSize());
    if (plan.floating && !front->isFloating()) {
        if (const auto mon = front->m_monitor.lock()) {
            const auto area = mon->logicalBoxMinusReserved();
            if (initialBox.w > area.w * 0.85 || initialBox.h > area.h * 0.85) {
                initialBox.w = std::round(std::min(1100.0, area.w * 0.72));
                initialBox.h = std::round(std::min(820.0, area.h * 0.74));
                initialBox.x = std::round(area.x + (area.w - initialBox.w) / 2.0);
                initialBox.y = std::round(area.y + (area.h - initialBox.h) / 2.0);
            }
        }
    }

    ContainerSnapshot snapshot{};
    snapshot.active = 0;
    snapshot.unfolded = false;
    snapshot.x = initialBox.x;
    snapshot.y = initialBox.y;
    snapshot.width = initialBox.w;
    snapshot.height = initialBox.h;
    snapshot.faces = static_cast<unsigned>(faces.size());
    for (unsigned s = 0; s < faces.size(); ++s) {
        snapshot.count[s] = static_cast<unsigned>(faces[s].windows.size());
        snapshot.vertical[s] = faces[s].vertical;
        snapshot.focused[s] = reinterpret_cast<uintptr_t>(faces[s].windows[0].get());
        for (unsigned i = 0; i < faces[s].windows.size(); ++i) {
            snapshot.windows[s][i] = reinterpret_cast<uintptr_t>(faces[s].windows[i].get());
            snapshot.ratios[s][i] = 1.0 / static_cast<double>(faces[s].windows.size());
        }
    }

    if (!FloatingCards::canCreate(snapshot, plan.floating)) {
        const auto why = FloatingCards::fitProblem(snapshot, plan.floating);
        rollbackAll();
        return {false, why.empty() ? "Selected apps cannot fit in one card." : why};
    }

    finish();
    m_mutating = true;
    const auto id = FloatingCards::create(snapshot, plan.floating, true, 0, false, 0, false);
    if (id)
        m_pairs.push_back(Pair{.id = m_nextID++, .containerID = id, .providerEpoch = FloatingCards::EPOCH});
    m_mutating = false;
    restoreNoAnimAll();

    if (!id) {
        const auto why = FloatingCards::fitProblem(snapshot, plan.floating);
        rollbackAll();
        return {false, why.empty() ? "The card could not be created; its apps stay open." : why};
    }

    syncFrames();
    damage(m_pairs.back());
    return {true, std::format("Card created ({} · {} faces). Flip with F8.", plan.floating ? "floating" : "tiled",
                              faces.size())};
}
} // namespace Hyprflip
