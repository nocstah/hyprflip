// SPDX-License-Identifier: MIT
#include "Controller.hpp"
#include "ControllerUtil.hpp"
#include "FloatingCards.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <linux/input-event-codes.h>
#include <sstream>

namespace Hyprflip {
using namespace Desktop::View;
using namespace detail;

bool Controller::canReturnPeek() const {
    if (!m_peek || inputBusy() || !m_peek->workspace || !m_peek->workspace->visible() || !m_peek->monitor ||
        !m_peek->monitor->m_dpmsStatus)
        return false;
    const auto p = std::ranges::find_if(m_pairs, [this](const Pair &pair) { return pair.id == m_peek->pairID; });
    const auto s = p == m_pairs.end() ? std::nullopt : state(*p);
    // a peek from a window beside the card (nearby_card) comes back as one from inside it
    if (!s || s->unfolded || const_cast<Controller *>(this)->cardFor(Desktop::focusState()->window()) != &*p ||
        !sameBox(s->geometry, m_peek->geometry) || s->windows() != m_peek->windows)
        return false;
    for (const auto &ref : s->windows()) {
        auto w = ref.lock();
        if (!w || w->m_workspace != m_peek->workspace || w->m_monitor != m_peek->monitor || w->popupMappedTreeSize() ||
            (p->providerEpoch != FloatingCards::EPOCH && Fullscreen::controller()->isFullscreen(w)))
            return false;
    }
    return true;
}
Result Controller::peek() {
    if (m_peek)
        return {true, "ok"};
    if (m_turn)
        return {false, "Let the turn finish before peeking."};
    auto p = cardFor(Desktop::focusState()->window());
    auto s = p ? state(*p) : std::nullopt;
    if (!s)
        return {false, "Focus an app in a Hyprflip card before peeking."};
    if (s->unfolded)
        return {false, "Both sides are already visible. Fold the card with O before peeking."};
    Peek pending{
        p->id,       s->active,   m_eventKey, s->focused[s->active]->m_workspace, s->focused[s->active]->m_monitor,
        s->geometry, s->windows()};
    auto result = flip();
    if (result.ok)
        m_peek = std::move(pending);
    return result;
}
Result Controller::endPeek() {
    if (!m_peek)
        return {true, "ok"};
    const auto pending = *m_peek;
    const bool returnable = canReturnPeek();
    m_peek.reset();
    if (!returnable)
        return {true, "ok"};
    if (m_turn && m_turn->pairID == pending.pairID) {
        if (m_turn->face(m_turn->timeline.destination()) != pending.source)
            m_turn->timeline.reverse();
        return {true, "ok"};
    }
    auto p = find(pending.pairID);
    auto s = p ? state(*p) : std::nullopt;
    return s && s->active != pending.source ? flip(std::nullopt, p, pending.source) : Result{true, "ok"};
}
Result Controller::showFace(const std::string &number) {
    unsigned face = 0;
    const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), face);
    const bool cover = number == "cover";
    if (!cover && (error != std::errc{} || end != number.data() + number.size() || !face || face > CONTAINER_MAX_FACES))
        return {false, "Use face <number>, from 1 to " + std::to_string(CONTAINER_MAX_FACES) + ", or face cover."};
    auto p = cardFor(Desktop::focusState()->window());
    const auto s = p ? state(*p) : std::nullopt;
    if (!s)
        return {false, "Focus a card first."};
    // Numbers count the card's own faces; a cover's face is reached by name.
    const auto coverAt = coverFace(*p, *s);
    const auto own = ownFaces(*s, coverAt);
    if (cover && !coverAt)
        return {false, "This card has no cover."};
    if (!cover && face > own.size())
        return {false, "This card has " + std::to_string(own.size()) + " faces."};
    const unsigned goal = cover ? *coverAt : own[face - 1];
    cancelSwitch();
    if (goal == s->active && !(m_turn && m_turn->pairID == p->id))
        return {true, "ok"};
    return flip(std::nullopt, p, goal);
}
void Controller::remember(Pair &pair, unsigned shown, unsigned next) {
    if (shown != next)
        pair.lastFace = shown;
}
bool Controller::swipeBegin(uint32_t fingers) {
    m_swipe.reset();
    const auto wanted = m_settings.swipeFingers->value();
    if (!wanted || fingers != uint32_t(wanted) || m_switch || inputBusy())
        return false;
    const auto pointer = g_pInputManager->getMouseCoordsInternal();
    const auto focused = Desktop::focusState()->window();
    Pair *best = nullptr;
    double bestWidth = 1.0;
    for (auto &pair : m_pairs) {
        if (!pair.containerID)
            continue;
        const auto s = state(pair);
        if (!s || s->count <= 2 || s->unfolded || !s->geometry.containsPoint(pointer))
            continue;
        const auto shown = s->focused[s->active];
        if (!shown || !shown->m_workspace || !shown->m_workspace->visible())
            continue;
        if (!best || s->contains(focused)) {
            best = &pair;
            bestWidth = std::max(1.0, s->geometry.w);
        }
    }
    if (!best)
        return false;
    m_swipe = Swipe{best->id, bestWidth};
    return true;
}
void Controller::swipeUpdate(Vector2D delta) {
    if (!m_swipe || !std::isfinite(delta.x) || !std::isfinite(delta.y))
        return;
    const uint64_t pairID = m_swipe->pairID;
    auto p = find(pairID);
    auto s = p ? state(*p) : std::nullopt;
    if (!p || !s)
        return m_swipe.reset();
    if (!m_swipe->started) {
        // Mostly vertical: let the swipe go, untouched.
        if (std::abs(delta.y) > std::abs(delta.x) * 1.5 && std::abs(m_swipe->moved) < .01)
            return;
        m_swipe->started = true;
        if (m_turn && m_turn->pairID == pairID) {
            const auto saved = m_swipe;
            finish();
            m_swipe = saved;
            p = find(pairID);
            s = p ? state(*p) : std::nullopt;
            if (!p || !s)
                return m_swipe.reset();
        }
        m_forceStrip = m_swipeCapture = true;
        const auto result = flip(std::nullopt, p, s->next());
        m_forceStrip = m_swipeCapture = false;
        p = find(pairID);
        if (!result.ok || !p || !m_turn || m_turn->pairID != pairID || m_turn->pose->mode != Transition::Strip) {
            if (m_turn && m_turn->pairID == pairID)
                finish(false);
            m_swipe.reset();
            return;
        }
        m_turn->dragging = true;
        m_turn->pose->from = float(m_turn->source);
        m_turn->pose->travel = 0;
        m_turn->pose->progress = 1;
    }
    if (!m_swipe || !m_turn || m_turn->pairID != pairID || !m_turn->dragging)
        return m_swipe.reset();
    m_swipe->moved = std::clamp(m_swipe->moved + (-delta.x / m_swipe->width), -100.0, 100.0);
    // Only the neighbours were captured: past one face the card resists.
    const double over = std::max(0.0, std::abs(m_swipe->moved) - 1.0);
    m_turn->goal = std::copysign(std::min(std::abs(m_swipe->moved), 1.0) + over * .25 / (1.0 + over), m_swipe->moved);
    if (auto *livePair = find(pairID))
        damage(*livePair);
}
void Controller::swipeEnd(bool cancelled) {
    if (!m_swipe)
        return;
    const auto swipe = *m_swipe;
    m_swipe.reset();
    if (!swipe.started || !m_turn || m_turn->pairID != swipe.pairID || !m_turn->dragging || m_turn->settling)
        return;
    auto p = find(swipe.pairID);
    auto s = p ? state(*p) : std::nullopt;
    if (!p || !s)
        return finish(false);
    // Settle on the nearest face; a quick flick carries on to the next one.
    const double at = m_turn->shown;
    double settle = cancelled ? 0 : std::clamp(std::round(at), -1.0, 1.0);
    if (!cancelled && std::abs(swipe.velocity) > 1.2 && std::abs(at) < .5)
        settle = swipe.velocity > 0 ? 1 : -1;
    m_turn->target = s->ahead(m_turn->source, int(settle));
    m_turn->goal = settle;
    m_turn->settling = true;
    // Carry the fingers' speed into the settle, never more than a flick's.
    if (!cancelled)
        m_turn->speed = std::clamp(swipe.velocity, -6.0, 6.0);
    damage(*p);
}
bool Controller::switchHeld() const {
    return m_switch && (m_switch->key || bool(g_pInputManager->getModsFromAllKBs()));
}
Result Controller::flipKey() {
    auto p = cardFor(Desktop::focusState()->window());
    if (m_switch) {
        if (p && p->id == m_switch->pairID) {
            // Each further press steps along the faces.
            if (m_eventKey)
                m_switch->key = m_eventKey;
            m_switch->selected = (m_switch->selected + 1) % m_switch->count;
            if (!m_switch->open)
                openSwitcher();
            if (m_switch)
                m_switcher->select(m_switch->selected);
            return {true, "ok"};
        }
        cancelSwitch();
    }
    if (!m_eventKey || !p || !m_settings.switcher->value() || (m_turn && m_turn->pairID == p->id))
        return flip();
    const auto s = state(*p);
    if (!s || s->count <= 2 || s->unfolded)
        return flip();
    const unsigned last =
        p->lastFace && *p->lastFace < s->count && *p->lastFace != s->active ? *p->lastFace : s->next();
    m_switch = Switch{p->id, m_eventKey, last, s->count};
    m_switchTimer->updateTimeout(std::chrono::milliseconds(std::max<int64_t>(1, m_settings.switcherDelay->value())));
    return {true, "ok"};
}
bool Controller::switcherKey(const IKeyboard::SKeyEvent &key) {
    if (key.state != WL_KEYBOARD_KEY_STATE_PRESSED) {
        if (m_switch->key == key.keycode)
            m_switch->key.reset();
        // Modifiers change after this event; decide once it has gone through.
        if (!m_switch->scripted)
            m_switchLater = g_pEventLoopManager->doLaterLock([this]() {
                if (m_switch && !m_switch->scripted && !switchHeld())
                    commitSwitch();
            });
        return false;
    }
    if (m_switch->key == key.keycode)
        return false;
    const auto step = [this](int by) {
        m_switch->selected = (m_switch->selected + m_switch->count + by) % m_switch->count;
        if (!m_switch->open)
            openSwitcher();
        if (m_switch)
            m_switcher->select(m_switch->selected);
    };
    switch (key.keycode) {
    case KEY_ESC:
        cancelSwitch();
        return true;
    case KEY_ENTER:
    case KEY_KPENTER:
    case KEY_SPACE:
        commitSwitch();
        return true;
    case KEY_LEFT:
    case KEY_UP:
        step(-1);
        return true;
    case KEY_RIGHT:
    case KEY_DOWN:
    case KEY_TAB:
        step(1);
        return true;
    default:
        break;
    }
    if (key.keycode >= KEY_1 && key.keycode <= KEY_9) {
        // Digits pick a face, and never reach bindings such as SUPER + 1.
        const unsigned face = key.keycode - KEY_1;
        if (face < m_switch->count) {
            m_switch->selected = face;
            commitSwitch();
        }
        return true;
    }
    return false;
}
bool Controller::switcherButton(const IPointer::SButtonEvent &event, Event::SCallbackInfo &info) {
    if (m_switchButton && event.button == *m_switchButton && event.state == WL_POINTER_BUTTON_STATE_RELEASED) {
        const bool clicking = m_switchClick;
        m_switchButton.reset();
        m_switchClick = false;
        info.cancelled = true;
        if (!clicking || !m_switch || !m_switch->open)
            return true;
        const auto face = m_switcher->hit(g_pInputManager->getMouseCoordsInternal());
        const auto chosen = *m_switch;
        cancelSwitch();
        if (!face)
            return true;
        // Leave the input dispatch stack so held-button state has cleared before flipping.
        const uint64_t generation = m_switchGeneration;
        m_switchLater = g_pEventLoopManager->doLaterLock([this, id = chosen.pairID, selected = *face, generation]() {
            if (m_stopping || generation != m_switchGeneration)
                return;
            auto p = find(id);
            const auto s = p ? state(*p) : std::nullopt;
            if (!s || selected >= s->count || selected == s->active)
                return;
            const auto result = flip(std::nullopt, p, selected);
            if (!result.ok)
                notify(result);
        });
        return true;
    }
    if (m_switch && m_switch->open && event.state == WL_POINTER_BUTTON_STATE_PRESSED) {
        // A left-button click on a face highlights on press and commits on release;
        // any other press puts the switcher away while consuming the matching release.
        info.cancelled = true;
        m_switchButton = event.button;
        const auto face = m_switcher->hit(g_pInputManager->getMouseCoordsInternal());
        if (face && event.button == BTN_LEFT) {
            m_switchClick = true;
            m_switch->selected = *face;
            m_switcher->select(*face);
        } else {
            m_switchClick = false;
            cancelSwitch();
        }
        return true;
    }
    return false;
}
void Controller::openSwitcher() {
    if (!m_switch)
        return;
    const uint64_t pairID = m_switch->pairID;
    auto p = find(pairID);
    auto s = p ? state(*p) : std::nullopt;
    if (!s || s->unfolded || s->count < 2)
        return cancelSwitch();
    finish();
    if (!m_switch || m_switch->pairID != pairID)
        return;
    p = find(pairID);
    s = p ? state(*p) : std::nullopt;
    const auto monitor = s ? s->focused[s->active]->m_monitor.lock() : nullptr;
    if (!p || !s || !monitor)
        return cancelSwitch();
    const CBox card = drawnBox(s->windows(), s->geometry);
    SwitcherView view{.pairID = p->id,
                      .monitor = monitor,
                      .card = card,
                      .count = s->count,
                      .active = s->active,
                      .selected = m_switch->selected};
    for (unsigned face = 0; face < s->count; ++face)
        view.names.push_back(s->name(face));
    view.captured = card.copy().translate(-monitor->m_position).scale(monitor->m_scale);
    // Hidden faces do not draw, so the previews are snapshots taken now.
    if (g_pHyprRenderer->glBackend() &&
        monitor->m_pixelSize.x * monitor->m_pixelSize.y * 4 * (s->count + 1) <= 256 * 1024 * 1024) {
        std::string error;
        const ScopedMutating guard(m_mutating);
        for (unsigned face = 0; face < s->count; ++face)
            view.faces.push_back(capture(*p, *s, face, monitor, error));
        select(*p, s->active);
    }
    if (!m_switch || m_switch->pairID != pairID)
        return;
    m_switch->open = true;
    m_switcher->show(std::move(view));
}
void Controller::commitSwitch() {
    if (!m_switch)
        return;
    const auto chosen = *m_switch;
    cancelSwitch();
    auto p = find(chosen.pairID);
    const auto s = p ? state(*p) : std::nullopt;
    if (!s || chosen.selected >= s->count || chosen.selected == s->active)
        return;
    const auto result = flip(std::nullopt, p, chosen.selected);
    if (!result.ok)
        notify(result);
}
void Controller::cancelSwitch() {
    ++m_switchGeneration;
    m_switchClick = false;
    m_switch.reset();
    if (m_switchTimer)
        m_switchTimer->updateTimeout(std::nullopt);
    if (m_switcher)
        m_switcher->hide();
}
Result Controller::switcherAction(const std::string &arguments) {
    // For scripts and tests: the same switcher, driven without holding keys.
    std::istringstream input(arguments);
    std::string verb, value, extra;
    input >> verb;
    if (verb == "open") {
        auto p = find(Desktop::focusState()->window());
        const auto s = p ? state(*p) : std::nullopt;
        if (!s || s->count <= 2)
            return {false, "Focus a card with three or more faces."};
        if (s->unfolded)
            return {false, "Fold the card with O before switching faces."};
        cancelSwitch();
        const unsigned last =
            p->lastFace && *p->lastFace < s->count && *p->lastFace != s->active ? *p->lastFace : s->next();
        m_switch = Switch{p->id, std::nullopt, last, s->count, false, true};
        openSwitcher();
        return {m_switch.has_value(), m_switch ? "ok" : "The switcher could not open."};
    }
    if (verb == "last") {
        // What a tap of the flip key does on a card with three or more faces.
        auto p = find(Desktop::focusState()->window());
        const auto s = p ? state(*p) : std::nullopt;
        if (!s)
            return {false, "Focus a card first."};
        const unsigned last =
            p->lastFace && *p->lastFace < s->count && *p->lastFace != s->active ? *p->lastFace : s->next();
        return flip(std::nullopt, p, last);
    }
    if (!m_switch)
        return {false, "The face switcher is not open."};
    if (verb == "step") {
        int by = 1;
        if (input >> value)
            by = value == "back" ? -1 : 1;
        m_switch->selected = (m_switch->selected + m_switch->count + by) % m_switch->count;
        m_switcher->select(m_switch->selected);
        return {true, "ok"};
    }
    if (verb == "pick" && input >> value && !(input >> extra)) {
        unsigned face = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), face);
        if (error != std::errc{} || end != value.data() + value.size() || !face || face > m_switch->count)
            return {false, "Pick a face from 1 to " + std::to_string(m_switch->count) + "."};
        m_switch->selected = face - 1;
        commitSwitch();
        return {true, "ok"};
    }
    if (verb == "commit") {
        commitSwitch();
        return {true, "ok"};
    }
    if (verb == "cancel") {
        cancelSwitch();
        return {true, "ok"};
    }
    return {false, "Use switcher open, step [back], pick <n>, commit, cancel or last."};
}
} // namespace Hyprflip
