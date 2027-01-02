#include "Controller.hpp"
#include "AccentColor.hpp"
#include "CloseReasons.hpp"
#include "ControllerUtil.hpp"
#include "FloatingCards.hpp"
#include "Reveal.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <format>
#include <hyprland/src/config/ConfigManager.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/Group.hpp>
#include <hyprland/src/desktop/view/Popup.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowEffectsController.hpp>
#include <hyprland/src/desktop/view/window/WindowGroupMembership.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/ipc/s2/S2.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/target/WindowTarget.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/plugins/PluginSystem.hpp>
#include <hyprland/src/protocols/XDGShell.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/protocols/core/DataDevice.hpp>
#include <hyprland/src/protocols/core/Subcompositor.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/decorations/IHyprWindowDecoration.hpp>
#include <hyprland/src/render/transformer/TransformerList.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprutils/os/Process.hpp>
#include <limits>
#include <linux/input-event-codes.h>
#include <random>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace Hyprflip {
using Clock = std::chrono::steady_clock;
using namespace Desktop::View;
using namespace detail;
namespace {
// The window the seat's pointer focus belongs to, read as CardFrames reads it.
// A subsurface or popup stands for its window; layers and locks have none.
PHLWINDOW pointerWindow() {
    auto surface = g_pSeatManager->m_state.pointerFocus.lock();
    for (int depth = 0; depth < 32 && surface && surface->m_role && surface->m_role->role() == SURFACE_ROLE_SUBSURFACE;
         ++depth) {
        const auto subsurface = static_cast<CSubsurfaceRole *>(surface->m_role.get())->m_subsurface.lock();
        surface = subsurface ? subsurface->m_parent.lock() : nullptr;
    }
    const auto owner = CWLSurface::fromResource(surface);
    const auto view = owner ? owner->view() : nullptr;
    if (const auto popup = CPopup::fromView(view)) {
        const auto head = popup->popupHead();
        for (const auto &w : Desktop::windowState()->windows())
            if (head && w->popupHead() == head)
                return w;
        return nullptr;
    }
    return CWindow::fromView(view);
}
// 16 lower-case hex digits, new for each load of the plugin: a status reader
// that sees another instance knows the close records started again.
std::string closeInstance() {
    std::random_device random;
    return std::format("{:08x}{:08x}", uint32_t(random()), uint32_t(random()));
}
// notify-send on PATH, for desktop notifications through the user's daemon.
std::optional<std::string> notifySend() {
    const char *path = getenv("PATH");
    std::istringstream dirs(path ? path : "/usr/local/bin:/usr/bin:/bin");
    for (std::string dir; std::getline(dirs, dir, ':');) {
        if (dir.empty())
            continue;
        auto candidate = std::filesystem::path(dir) / "notify-send";
        struct stat st{};
        if (stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(candidate.c_str(), X_OK) == 0)
            return candidate.string();
    }
    return std::nullopt;
}
} // namespace

Controller::Controller(HANDLE handle, Settings settings)
    : m_handle(handle), m_settings(std::move(settings)), m_shader(std::make_shared<FlipShader>()),
      m_closes(closeInstance()) {
    // The file as it is now, at load: a later copy over it, or another build loaded, then reads differently.
    Dl_info self{};
    struct stat file{};
    if (dladdr(reinterpret_cast<void *>(&closeInstance), &self) && self.dli_fname && stat(self.dli_fname, &file) == 0)
        m_loadedFile =
            "{\"path\":" + quote(self.dli_fname) + ",\"inode\":" + std::to_string(file.st_ino) +
            ",\"size\":" + std::to_string(file.st_size) + ",\"mtime_ns\":" +
            std::to_string(static_cast<long long>(file.st_mtim.tv_sec) * 1000000000LL + file.st_mtim.tv_nsec) + "}";
    // Only a watchdog for outputs that stop presenting (e.g. DPMS). Motion is
    // sampled by the output's render cycle, never by an independent timer.
    m_timer = makeShared<CEventLoopTimer>(
        std::nullopt,
        [this](SP<CEventLoopTimer>, void *) {
            m_peek.reset();
            finish();
        },
        nullptr);
    g_pEventLoopManager->addTimer(m_timer);
    m_switcher = std::make_unique<FaceSwitcher>(m_shader);
    m_switchTimer = makeShared<CEventLoopTimer>(
        std::nullopt,
        [this](SP<CEventLoopTimer>, void *) {
            // Still held after the delay: show the faces. Released already: a tap.
            if (!m_switch || m_switch->open)
                return;
            if (m_switch->scripted || switchHeld())
                openSwitcher();
            else
                commitSwitch();
        },
        nullptr);
    g_pEventLoopManager->addTimer(m_switchTimer);
    FloatingCards::install(handle);
    // HYPRFLIP_CLOSE_HOOKS=0 in Hyprland's environment leaves the close hooks out, as on a
    // machine that cannot hook, so that case can be tried here.
    const char *closeHooks = getenv("HYPRFLIP_CLOSE_HOOKS");
    m_closeWatch = CloseReasons::install(handle, &m_closes, !(closeHooks && std::string_view(closeHooks) == "0"));
    m_frames = std::make_unique<CardFrames>([this]() { return frameViews(); },
                                            [this](uint64_t id) {
                                                // A button is a click on release. Leave the input dispatch stack before
                                                // changing layout/focus, and resolve the card again in case it closed.
                                                m_frameLater = g_pEventLoopManager->doLaterLock([this, id]() {
                                                    if (m_stopping || inputBusy())
                                                        return;
                                                    const auto p = find(id);
                                                    const auto s = p ? state(*p) : std::nullopt;
                                                    if (!s)
                                                        return;
                                                    if (!s->contains(Desktop::focusState()->window()))
                                                        Desktop::focusState()->fullWindowFocus(
                                                            s->focused[s->active], Desktop::FOCUS_REASON_CLICK);
                                                    const auto result = action(s->unfolded ? "unfold" : "flip");
                                                    if (!result.ok)
                                                        notify(result);
                                                });
                                            });
    m_drop =
        std::make_unique<CardDrop>([this](PHLWINDOW w) { return dropOffers(w); },
                                   [this](PHLWINDOWREF w, CardDropOffer offer) {
                                       m_dropLater = g_pEventLoopManager->doLaterLock([this, w, offer]() {
                                           if (m_stopping || inputBusy() || g_layoutManager->dragController()->target())
                                               return;
                                           const auto result = dropAttach(w.lock(), offer);
                                           reconcile();
                                           if (!result.ok)
                                               notify(result);
                                       });
                                   });
    m_picker = std::make_unique<CardPicker>(
        [this](PHLWINDOW w) { return pickEligible(w); }, [this]() { return m_marked.lock(); },
        [this](PickPlan plan) {
            m_pickLater = g_pEventLoopManager->doLaterLock([this, plan = std::move(plan)]() {
                if (m_stopping)
                    return;
                const auto result = commitPick(plan);
                reconcile();
                notify(result);
            });
        },
        [this](bool ok, const std::string &message) { notify({ok, message}); });
    auto &e = Event::bus()->m_events;
    m_listeners.emplace_back(e.render.preChecks.listen([this](PHLMONITOR m) {
        m_renderingMonitor = m;
        onFrame(m);
    }));
    m_listeners.emplace_back(e.render.pre.listen([](PHLMONITOR) { Reveal::frame(); }));
    m_listeners.emplace_back(e.monitor.removed.listen([](PHLMONITOR monitor) { Reveal::monitorGone(monitor); }));
    m_listeners.emplace_back(e.render.stage.listen([this](const Event::SRenderStageEvent &event) {
        // Hyprglass adds a window's glass to the pass that is current here.
        if (event.stage == RENDER_PRE_WINDOW && m_turn && event.context)
            m_turn->pose->glass->windowPass(&g_pHyprRenderer->currentPass(event.context->get()));
        if (event.stage == RENDER_POST_WINDOW && m_turn)
            m_turn->pose->glass->windowPass(nullptr);
        // Scheduling here sets the compositor's pending-frame flag. Scheduling
        // only before rendering can be consumed by the current commit. The
        // renderer clears renderData.pMonitor in endRender(), before POST.
        const auto mon = event.monitor ? event.monitor : m_renderingMonitor.lock();
        if (event.stage == RENDER_POST && m_turn && mon == m_turn->monitor)
            if (auto monitor = m_turn->monitor.lock())
                monitor->scheduleFrame();
    }));
    m_listeners.emplace_back(e.window.close.listen([this](PHLWINDOW w) { onClose(w); }));
    // hyprctl kill and a click: Hyprland says which window before it kills, so no hook is needed.
    m_listeners.emplace_back(e.window.kill.listen([this](PHLWINDOW w) {
        if (w)
            m_closes.ask(w->metadata().stableID(), CloseAsk::Kill, CloseVia::Click, w->backend().pid(), Clock::now());
    }));
    m_listeners.emplace_back(e.window.destroy.listen([this](PHLWINDOWREF) { deferReconcile(); }));
    m_listeners.emplace_back(e.window.active.listen([this](PHLWINDOW w, Desktop::eFocusReason) { onFocus(w); }));
    m_listeners.emplace_back(e.window.moveToWorkspace.listen([this](PHLWINDOW, PHLWORKSPACE) {
        if (!m_mutating) {
            m_peek.reset();
            finish();
        }
        deferReconcile();
    }));
    m_listeners.emplace_back(e.window.fullscreen.listen([this](PHLWINDOW w) {
        FloatingCards::fullscreened(w);
        if (!m_mutating)
            m_peek.reset();
        if (!m_mutating && m_turn) {
            auto p = find(m_turn->pairID);
            // In a two-window group, fullscreen belongs to an application, not
            // the pair. Keep that application's visible face when fullscreen interrupts.
            finish(!p || !p->containerID);
        }
    }));
    m_listeners.emplace_back(e.window.floating.listen([this](PHLWINDOW) {
        if (!m_mutating) {
            m_peek.reset();
            finish();
        }
    }));
    m_listeners.emplace_back(e.workspace.active.listen([this](PHLWORKSPACE) {
        if (!m_mutating) {
            cancelSwitch();
            m_swipe.reset();
            m_peek.reset();
            finish();
        }
    }));
    m_listeners.emplace_back(e.monitor.preRemoved.listen([this](PHLMONITOR) {
        if (m_picker)
            m_picker->cancel();
        cancelSwitch();
        m_swipe.reset();
        m_peek.reset();
        finish();
    }));
    m_listeners.emplace_back(e.monitor.layoutChanged.listen([this]() {
        if (m_picker)
            m_picker->refresh();
        m_peek.reset();
        finish();
    }));
    m_listeners.emplace_back(e.config.preReload.listen([this]() {
        if (m_picker)
            m_picker->cancel();
        cancelSwitch();
        m_swipe.reset();
        m_peek.reset();
        finish();
        m_marked.reset();
        if (m_picker)
            m_picker->damageMarked();
    }));
    m_listeners.emplace_back(e.config.reloaded.listen([this]() {
        m_stages.reapply();
        deferReconcile();
    }));
    m_listeners.emplace_back(g_pSessionLockManager->m_events.lock.listen([this]() {
        m_keysDown.clear();
        m_lastRelease.reset();
        if (m_picker)
            m_picker->cancel();
        cancelSwitch();
        m_swipe.reset();
        m_peek.reset();
        finish(false);
    }));
    m_listeners.emplace_back(
        e.input.mouse.button.listen([this](const IPointer::SButtonEvent &event, Event::SCallbackInfo &info) {
            if (m_picker && m_picker->button(event, info))
                return;
            if (switcherButton(event, info))
                return;
            if (!m_frames->button(event, info))
                settleInput();
        }));
    m_listeners.emplace_back(
        e.gesture.swipe.begin.listen([this](const IPointer::SSwipeBeginEvent &event, Event::SCallbackInfo &info) {
            if (swipeBegin(event.fingers))
                info.cancelled = true;
        }));
    m_listeners.emplace_back(
        e.gesture.swipe.update.listen([this](const IPointer::SSwipeUpdateEvent &event, Event::SCallbackInfo &info) {
            if (!m_swipe)
                return;
            info.cancelled = true;
            const double dt = (m_swipe->lastTime && event.timeMs > m_swipe->lastTime)
                                  ? std::clamp(double(event.timeMs - m_swipe->lastTime), 1.0, 250.0)
                                  : 16.0;
            m_swipe->lastTime = event.timeMs;
            const double step = -event.delta.x / m_swipe->width;
            m_swipe->velocity = m_swipe->velocity * .6 + (step / dt * 1000.0) * .4; // widths per second
            swipeUpdate(event.delta);
        }));
    m_listeners.emplace_back(
        e.gesture.swipe.end.listen([this](const IPointer::SSwipeEndEvent &event, Event::SCallbackInfo &info) {
            if (!m_swipe)
                return;
            info.cancelled = true;
            swipeEnd(event.cancelled);
        }));
    m_listeners.emplace_back(
        e.input.mouse.axis.listen([this](const IPointer::SAxisEvent &, Event::SCallbackInfo &) { settleInput(); }));
    m_listeners.emplace_back(
        e.input.touch.down.listen([this](const ITouch::SDownEvent &, Event::SCallbackInfo &) { settleInput(); }));
    m_listeners.emplace_back(
        e.input.tablet.tip.listen([this](const CTablet::STipEvent &, Event::SCallbackInfo &) { settleInput(); }));
    m_listeners.emplace_back(
        e.input.keyboard.key.listen([this](const IKeyboard::SKeyEvent &key, Event::SCallbackInfo &info) {
            // A held key that repeats does not end a turn or a peek as another key does: a
            // keyboard can send its repeat as another press, or (an input method's virtual
            // keyboard) as a release and a press at once. A held Fn repeats so on a MacBook,
            // and ended the turn F8 began. A key whose release went missing only stops ending them.
            const bool pressed = key.state == WL_KEYBOARD_KEY_STATE_PRESSED;
            const bool repeat =
                pressed &&
                (std::ranges::contains(m_keysDown, key.keycode) ||
                 (m_lastRelease && m_lastRelease->first == key.keycode && key.timeMs - m_lastRelease->second <= 1));
            if (!pressed) {
                std::erase(m_keysDown, key.keycode);
                m_lastRelease = {key.keycode, key.timeMs};
            } else if (!std::ranges::contains(m_keysDown, key.keycode) && m_keysDown.size() < 128)
                m_keysDown.push_back(key.keycode);
            if (m_picker && m_picker->key(key)) {
                info.cancelled = true;
                return;
            }
            if (m_switch && switcherKey(key)) {
                info.cancelled = true;
                return;
            }
            // Observe the physical key release, even when modifiers were
            // released first. No release binding or background helper is needed.
            if (key.state == WL_KEYBOARD_KEY_STATE_RELEASED && m_peek && m_peek->triggerKey == key.keycode) {
                endPeek();
                return;
            }
            if (!pressed)
                return;
            if (!repeat) {
                if (m_peek && m_peek->triggerKey != key.keycode)
                    m_peek.reset();
                if (m_turn && m_turn->triggerKey != key.keycode)
                    finish();
            }
            m_eventKey = key.keycode;
            m_keyLater = g_pEventLoopManager->doLaterLock([this]() { m_eventKey.reset(); });
        }));
}

Controller::~Controller() {
    m_stopping = true;
    m_peek.reset();
    m_swipe.reset();
    m_switch.reset();
    m_switchLater.reset();
    if (m_switchTimer) {
        m_switchTimer->cancel();
        g_pEventLoopManager->removeTimer(m_switchTimer);
        m_switchTimer.reset();
    }
    m_switcher.reset();
    m_listeners.clear();
    Reveal::shutdown();
    m_reconcileLater.reset();
    m_keyLater.reset();
    m_frameLater.reset();
    m_dropLater.reset();
    m_pickLater.reset();
    m_picker.reset();
    m_drop.reset();
    finish();
    TurnGlass::purge();
    m_frames.reset();
    if (m_timer) {
        m_timer->cancel();
        g_pEventLoopManager->removeTimer(m_timer);
        m_timer.reset();
    }
    for (auto &pair : m_pairs) {
        discardContainer(pair);
        if (auto g = pair.group.lock())
            g->setLocked(pair.previousLock);
    }
    m_pairs.clear();
    m_stages.shutdown();
    CloseReasons::uninstall();
    FloatingCards::shutdown();
    m_marked.reset();
    m_shader.reset();
}

Controller::Pair *Controller::find(PHLWINDOW w) {
    auto it = std::ranges::find_if(m_pairs, [&](const Pair &p) {
        auto s = state(p);
        return s && s->contains(w);
    });
    return it == m_pairs.end() ? nullptr : &*it;
}
Controller::Pair *Controller::cardFor(PHLWINDOW w) {
    if (auto *own = find(w); own || !w || !m_settings.nearbyCard || !m_settings.nearbyCard->value())
        return own;
    const auto workspace = w->m_workspace;
    if (!workspace || workspace->type() == Workspace::eWorkspaceType::SPECIAL)
        return nullptr;
    Pair *only = nullptr;
    for (auto &p : m_pairs) {
        const auto s = state(p);
        if (!s || std::ranges::none_of(s->faces[s->active],
                                       [&](const PHLWINDOW &x) { return x && x->m_workspace == workspace; }))
            continue;
        if (only)
            return nullptr; // two cards here: which one is meant is the focus's to say
        only = &p;
    }
    return only;
}
Controller::Pair *Controller::find(uint64_t id) {
    auto it = std::ranges::find_if(m_pairs, [&](const Pair &p) { return p.id == id; });
    return it == m_pairs.end() ? nullptr : &*it;
}
bool Controller::State::contains(PHLWINDOW w) const {
    if (!w)
        return false;
    for (unsigned s = 0; s < count; ++s)
        if (std::ranges::find(faces[s], w) != faces[s].end())
            return true;
    return false;
}
std::vector<PHLWINDOWREF> Controller::State::windows() const {
    std::vector<PHLWINDOWREF> result;
    for (const auto &face : faces)
        for (const auto &w : face)
            result.emplace_back(w);
    return result;
}
const ContainerAPI *Controller::provider(uint64_t epoch) const {
    // Cards are built by the core itself, on dwindle or floating.
    // Epoch 0 is a plain two-window pair (a Hyprland group): no card engine.
    return epoch == FloatingCards::EPOCH ? FloatingCards::api() : nullptr;
}
void Controller::discardContainer(const Pair &p) {
    if (p.containerID)
        if (auto api = provider(p.providerEpoch))
            api->dissolve(p.containerID);
}
std::optional<Controller::State> Controller::state(const Pair &p) const {
    State result;
    if (p.containerID) {
        const auto api = provider(p.providerEpoch);
        ContainerSnapshot snapshot;
        if (!api || !api->inspect(p.containerID, &snapshot) || snapshot.faces < 2 ||
            snapshot.faces > CONTAINER_MAX_FACES || snapshot.active >= snapshot.faces)
            return std::nullopt;
        result.count = snapshot.faces;
        for (unsigned s = 0; s < snapshot.faces; ++s) {
            if (snapshot.count[s] < 1 || snapshot.count[s] > CONTAINER_MAX_PANES)
                return std::nullopt;
            result.names[s] = std::string(snapshot.names[s], strnlen(snapshot.names[s], CONTAINER_NAME_SIZE));
            result.faces[s].resize(snapshot.count[s]);
            result.vertical[s] = snapshot.vertical[s];
            for (unsigned i = 0; i < snapshot.count[s]; ++i)
                result.ratios[s][i] = snapshot.ratios[s][i];
        }
        // Single scan of desktop windows to resolve all panes of this card.
        unsigned remaining = 0;
        for (unsigned s = 0; s < snapshot.faces; ++s)
            remaining += snapshot.count[s];
        for (const auto &w : Desktop::windowState()->windows()) {
            if (!remaining)
                break;
            if (!w || !w->mapped())
                continue;
            const auto ptr = reinterpret_cast<uintptr_t>(w.get());
            for (unsigned s = 0; s < snapshot.faces; ++s) {
                for (unsigned i = 0; i < snapshot.count[s]; ++i) {
                    if (!result.faces[s][i] && snapshot.windows[s][i] == ptr) {
                        result.faces[s][i] = w;
                        if (snapshot.focused[s] == ptr)
                            result.focused[s] = w;
                        --remaining;
                    }
                }
            }
        }
        if (remaining)
            return std::nullopt;
        for (unsigned s = 0; s < snapshot.faces; ++s)
            if (!result.focused[s])
                return std::nullopt;
        result.active = snapshot.active;
        result.unfolded = snapshot.unfolded;
        result.geometry = {snapshot.x, snapshot.y, snapshot.width, snapshot.height};
        return result;
    }
    auto a = p.windows[0].lock(), b = p.windows[1].lock();
    auto g = p.group.lock();
    if (!a || !b || !a->mapped() || !b->mapped() || !g || g->size() != 2 || a->grouping().group() != g ||
        b->grouping().group() != g || !g->has(a) || !g->has(b))
        return std::nullopt;
    result.faces = {{{a}, {b}}};
    result.focused = {a, b};
    result.active = g->current() == a ? 0 : 1;
    result.geometry = a->geometricBox(IGeometric::GEOMETRIC_GOAL);
    return result;
}
bool Controller::valid(const Pair &p) const { return state(p).has_value(); }
size_t Controller::faceSize() {
    reconcile();
    const auto w = Desktop::focusState()->window();
    const auto p = cardFor(w);
    const auto s = p && p->containerID ? state(*p) : std::nullopt;
    if (!s)
        return 0;
    unsigned side = s->active;
    if (s->unfolded && w) {
        for (unsigned fi = 0; fi < s->count; ++fi)
            if (std::ranges::contains(s->faces[fi], w)) {
                side = fi;
                break;
            }
    }
    return s->faces[side].size();
}
bool Controller::inContainer() {
    reconcile();
    const auto p = cardFor(Desktop::focusState()->window());
    return p && p->containerID;
}
void Controller::reconcile() {
    if (m_mutating)
        return;
    if (m_marked && !m_marked->mapped())
        m_marked.reset();
    std::vector<uint64_t> invalid;
    for (auto &p : m_pairs) {
        const auto s = state(p);
        if (!s) {
            if (m_peek && m_peek->pairID == p.id)
                m_peek.reset();
            if (m_turn && m_turn->pairID == p.id)
                finish(false);
            if (auto g = p.group.lock())
                g->setLocked(p.previousLock);
            discardContainer(p);
            invalid.push_back(p.id);
            continue;
        }
        if (p.cover.lock()) {
            // A cover that left its face has no cover any more. A covered card with
            // one face of its own keeps its cover. Otherwise note the face of its own shown last.
            const auto face = coverFace(p, *s);
            if (!face) {
                p.cover.reset();
                p.uncoverTo.reset();
            } else if (s->active != *face)
                p.uncoverTo = s->focused[s->active];
        }
    }
    if (!invalid.empty())
        std::erase_if(m_pairs, [&](const Pair &p) { return std::ranges::contains(invalid, p.id); });
    syncFrames();
}
void Controller::syncFrames() {
    if (!m_frames || m_mutating || m_stopping)
        return;
    {
        const ScopedMutating guard(m_mutating);
        std::vector<PHLWINDOWREF> native;
        // Card frame header (top label and Flip button) is currently disabled.
        const double header = 0;
        const double globalGap = m_settings.cardGap->value();
        const double divider = m_settings.fullscreenDivider->value();
        for (auto &pair : m_pairs) {
            if (pair.containerID && pair.providerEpoch == FloatingCards::EPOCH) {
                const double gap = pair.gap ? double(*pair.gap) : globalGap;
                FloatingCards::setStyle(pair.containerID, header, gap, divider);
            }
            pair.frame = false;
        }
        m_frames->nativeHeaders(native);
    }
    m_frames->refresh();
}
std::vector<CardFrameView> Controller::frameViews() const {
    std::vector<CardFrameView> result;
    if (m_pairs.empty())
        return result;
    static auto activeBorder = CConfigValue<Config::IComplexConfigValue>("general:col.active_border");
    const auto border = static_cast<Config::CGradientValueData *>(activeBorder.ptr());
    const auto parsed = parseAccent(m_settings.accentColor->value());
    const auto accent = parsed                     ? CHyprColor(*parsed)
                        : border->m_colors.empty() ? CHyprColor(0xffffffff)
                                                   : border->m_colors.front();
    std::optional<CHyprColor> ring;
    if (m_settings.accentRing->value())
        ring = accent;
    for (const auto &pair : m_pairs) {
        if (!pair.frame && !ring && !pair.containerID)
            continue;
        auto s = state(pair);
        if (!s)
            continue;
        CardFrameView view;
        view.id = pair.id;
        view.frame = pair.frame;
        view.ring = ring;
        if (pair.containerID && m_settings.fullscreenDivider->value() > 0) {
            const auto chosen = parseAccent(m_settings.dividerColor->value());
            view.divider = chosen ? CHyprColor(*chosen) : accent.modifyA(1.F);
            view.dividerWidth = m_settings.fullscreenDivider->value();
        }
        view.active = s->active;
        view.reported = reportedFace(pair, *s);
        view.unfolded = s->unfolded;
        view.animating = m_turn && m_turn->pairID == pair.id;
        view.faces = s->count;
        view.names = s->names;
        for (unsigned side = 0; side < s->count; ++side)
            view.count[side] = s->faces[side].size();
        view.windows = s->windows();
        result.push_back(std::move(view));
    }
    return result;
}
// The band of a screen drop zone: wide, at the top of the anchor's monitor, whatever the windows below do meanwhile.
// It stands for the anchor, and for the card the anchor covers whichever side of it is up (`card` is then its id).
std::optional<CardDropOffer> Controller::screenOffer(const std::string &id, PHLWINDOW anchor, uint64_t &card) const {
    const auto workspace = anchor->m_workspace;
    if (!workspace || !workspace->visible() || workspace->type() == Workspace::eWorkspaceType::SPECIAL ||
        workspace->m_renderOffset->isBeingAnimated())
        return std::nullopt;
    const Pair *covered = nullptr;
    for (const auto &p : m_pairs)
        if (const auto s = state(p); s && s->contains(anchor)) {
            const auto cover = coverFace(p, *s);
            // Unfolded, or not this card's cover: its own faces take the app.
            if (s->unfolded || !cover || s->faces[*cover].empty() || s->faces[*cover][0] != anchor)
                return std::nullopt;
            covered = &p;
        }
    const auto fullscreen = Fullscreen::controller()->getFullscreenWindow(workspace);
    if (Fullscreen::controller()->hasFullscreen(workspace) && (covered || fullscreen != anchor))
        return std::nullopt;
    if (!covered && (anchor->isHidden() || anchor->presentation().alpha(WINDOW_ALPHA_LAYOUT)->value() < .01F))
        return std::nullopt;
    const auto monitor = workspace->m_monitor.lock();
    if (!monitor)
        return std::nullopt;
    const auto area = monitor->logicalBoxMinusReserved();
    const double width = std::min(area.w - 16, std::max(480., area.w * .4)), height = std::min(120., area.h / 6);
    if (width < 150 || height < 44)
        return std::nullopt;
    card = covered ? covered->id : 0;
    CardDropOffer offer;
    offer.dropzoneId = id;
    offer.screen = true;
    offer.box = CBox{area.x + (area.w - width) / 2, area.y + 10, width, height}.round();
    offer.members = {anchor};
    return offer;
}
std::vector<CardDropOffer> Controller::dropOffers(PHLWINDOW window) const {
    std::vector<CardDropOffer> offers;
    if (m_stopping || m_mutating || m_turn || !m_settings.dragToAdd->value() || !unavailable(window).empty() ||
        isCoverOnly(window))
        return offers;
    for (const auto &p : m_pairs)
        if (const auto s = state(p); s && s->contains(window))
            return offers;
    std::vector<PHLWINDOW> dropzoneAnchors;
    std::vector<uint64_t> bandCards; // a band takes the apps of these cards: no second target on them
    for (const auto &[id, dz] : m_dropzones) {
        const auto anchor = dz.anchor.lock();
        if (dz.screen) {
            uint64_t card = 0;
            if (!anchor || !anchor->mapped() || anchor == window)
                continue;
            if (auto offer = screenOffer(id, anchor, card)) {
                offer->label = dz.label.empty() ? "Drop to add to card" : dz.label;
                if (card)
                    bandCards.push_back(card);
                offers.push_back(std::move(*offer));
            }
            continue;
        }
        if (!anchor || !anchor->mapped() || anchor->isHidden() || anchor == window ||
            anchor->presentation().alpha(WINDOW_ALPHA_LAYOUT)->value() < .01F)
            continue;
        const auto ws = anchor->m_workspace;
        const auto fsWin = ws ? Fullscreen::controller()->getFullscreenWindow(ws) : nullptr;
        if (!ws || !ws->visible() || ws->type() == Workspace::eWorkspaceType::SPECIAL ||
            (Fullscreen::controller()->hasFullscreen(ws) && fsWin != anchor) || ws->m_renderOffset->isBeingAnimated())
            continue;
        const auto anchorBox = anchor->geometricBox(IGeometric::GEOMETRIC_CURRENT);
        const double x1 = std::max(anchorBox.x + dz.x, anchorBox.x);
        const double y1 = std::max(anchorBox.y + dz.y, anchorBox.y);
        const double x2 = std::min(anchorBox.x + dz.x + dz.w, anchorBox.x + anchorBox.w);
        const double y2 = std::min(anchorBox.y + dz.y + dz.h, anchorBox.y + anchorBox.h);
        if (x2 - x1 < 24 || y2 - y1 < 16)
            continue;
        CardDropOffer offer;
        offer.dropzoneId = id;
        offer.label = dz.label.empty() ? "Drop to add to card" : dz.label;
        offer.box = {x1, y1, x2 - x1, y2 - y1};
        offer.members = {anchor};
        dropzoneAnchors.push_back(anchor);
        offers.push_back(std::move(offer));
    }
    for (const auto &p : m_pairs) {
        if (!p.containerID || std::ranges::find(bandCards, p.id) != bandCards.end())
            continue;
        const auto s = state(p);
        if (!s)
            continue;
        const auto workspace = s->focused[s->active]->m_workspace;
        // A native card fullscreen on this workspace still accepts apps.
        const bool fullscreenCard = workspace && p.providerEpoch == FloatingCards::EPOCH &&
                                    s->contains(Fullscreen::controller()->getFullscreenWindow(workspace));
        if (!workspace || !workspace->visible() || workspace->type() == Workspace::eWorkspaceType::SPECIAL ||
            (Fullscreen::controller()->hasFullscreen(workspace) && !fullscreenCard) ||
            workspace->m_renderOffset->isBeingAnimated())
            continue;
        const auto cover = coverFace(p, *s);
        for (unsigned side = 0; side < s->count; ++side) {
            if (!s->unfolded && side != s->active)
                continue;
            if (cover && side == *cover && !s->faces[side].empty() &&
                std::ranges::find(dropzoneAnchors, s->faces[side][0]) != dropzoneAnchors.end())
                continue;
            CardDropOffer offer;
            offer.id = p.id;
            offer.side = side;
            offer.name = s->names[side];
            offer.count = s->faces[side].size();
            offer.vertical = s->vertical[side];
            offer.members = s->windows();
            bool any = false;
            for (const auto &w : s->faces[side]) {
                auto box = windowDrawnBox(w, IGeometric::GEOMETRIC_CURRENT);
                if (w->isHidden() || w->presentation().alpha(WINDOW_ALPHA_LAYOUT)->value() < .01F)
                    continue;
                if (!any)
                    offer.box = box;
                else {
                    const double x = std::min(offer.box.x, box.x), y = std::min(offer.box.y, box.y);
                    offer.box = {x, y, std::max(offer.box.x + offer.box.w, box.x + box.w) - x,
                                 std::max(offer.box.y + offer.box.h, box.y + box.h) - y};
                }
                any = true;
            }
            if (!any)
                continue;
            if (offer.count >= CONTAINER_MAX_PANES)
                offer.refusal = std::to_string(CONTAINER_MAX_PANES) + " apps already";
            // Status numbers the card's own faces; a cover's face has no number there.
            offer.cover = side == cover;
            offer.listed = cover && side > *cover ? side - 1 : side;
            if (offer.cover)
                offer.refusal = "a cover takes no other app";
            offers.push_back(std::move(offer));
        }
    }
    return offers;
}
Result Controller::dropAttach(PHLWINDOW window, const CardDropOffer &offer) {
    if (!m_settings.dragToAdd->value() || inputBusy())
        return {false, "Adding the app was cancelled."};
    if (isCoverOnly(window))
        return {false, COVER_ONLY_WINDOW};
    if (!unavailable(window).empty() || find(window))
        return {false, "The app changed during the drag. Try again."};
    if (!offer.dropzoneId.empty()) {
        const auto it = m_dropzones.find(offer.dropzoneId);
        const auto anchor = it != m_dropzones.end() ? it->second.anchor.lock() : nullptr;
        if (it == m_dropzones.end() || !anchor || !anchor->mapped() || anchor == window)
            return {false, "The drop target is no longer available."};
        if (IPC::Socket2::sock())
            IPC::Socket2::sock()->postEvent(
                {"hyprflip", std::format("dropzone,{},0x{:x}", offer.dropzoneId, reinterpret_cast<uintptr_t>(window.get()))});
        return {true, "ok"};
    }
    auto p = find(offer.id);
    auto before = p ? state(*p) : std::nullopt;
    const auto cardWs = before && offer.side < before->count ? before->focused[offer.side]->m_workspace : nullptr;
    if (!p || !p->containerID || !before || before->windows() != offer.members || offer.side >= before->count ||
        (!before->unfolded && before->active != offer.side) || !cardWs ||
        cardWs->type() == Workspace::eWorkspaceType::SPECIAL)
        return {false, "The card changed during the drag. Try again."};
    if (offer.side == coverFace(*p, *before))
        return {false, COVER_FACE};
    if (before->faces[offer.side].size() >= CONTAINER_MAX_PANES)
        return {false, "This side already has five apps. Remove an app before adding another."};
    if (Fullscreen::controller()->hasFullscreen(cardWs) &&
        (p->providerEpoch != FloatingCards::EPOCH ||
         !before->contains(Fullscreen::controller()->getFullscreenWindow(cardWs))))
        return {false, "Leave fullscreen before adding an app."};
    const uint64_t pairID = p->id;
    const uint64_t epoch = p->providerEpoch;
    const auto marked = m_marked;
    const bool floating = window->isFloating();
    const auto box = window->geometricBox(IGeometric::GEOMETRIC_GOAL);
    const auto prevWs = window->m_workspace;
    // A chilled card floats; a chilled app joins it as it is. Otherwise Chill
    // hands the app back to tiling before it joins a tiled card.
    const bool cardChilled = std::ranges::any_of(before->windows(), [](const auto &member) {
        const auto w = member.lock();
        return w && w->m_ruleApplicator && w->m_ruleApplicator->m_tagKeeper.isTagged("chillmode");
    });
    const bool chilled =
        !cardChilled && window->m_ruleApplicator && window->m_ruleApplicator->m_tagKeeper.isTagged("chillmode");
    // Keep the existing card workspace protected while the incoming app changes
    // float mode. This is the same public handoff used by the guided picker.
    if (chilled) {
        const auto command =
            "if chillmode and chillmode.handoff then assert(chillmode.handoff(" + address(window) + ")) end";
        HyprlandAPI::invokeHyprctlCommand("eval", command);
        window->m_ruleApplicator->m_tagKeeper.applyTag("-chillmode");
        window->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_TAG);
    }
    if (window->m_workspace != cardWs && window->windowTarget() && cardWs->space()) {
        const ScopedMutating guard(m_mutating);
        window->windowTarget()->assignToSpace(cardWs->space());
    }
    if (epoch != FloatingCards::EPOCH && window->isFloating() && window->layoutTarget())
        g_layoutManager->changeFloatingMode(window->layoutTarget());
    Desktop::focusState()->fullWindowFocus(before->focused[offer.side], Desktop::FOCUS_REASON_CLICK);
    m_marked = window;
    auto result = attach(offer.vertical);
    m_marked = marked;
    if (result.ok)
        return {true, "ok"};
    // Restore the dropped app to the place where normal dragging left it.
    // Existing membership, face axis and pane proportions survive refusal.
    if (window->mapped() && !find(window)) {
        if (prevWs && window->m_workspace != prevWs && window->windowTarget() && prevWs->space()) {
            const ScopedMutating guard(m_mutating);
            window->windowTarget()->assignToSpace(prevWs->space());
        }
        if (window->isFloating() != floating && window->layoutTarget())
            g_layoutManager->changeFloatingMode(window->layoutTarget());
        if (floating && window->layoutTarget()) {
            window->layoutTarget()->setPositionGlobal({.logicalBox = box, .visualBox = {}});
            window->layoutTarget()->warpPositionSize();
        }
        if (chilled && window->m_ruleApplicator) {
            window->m_ruleApplicator->m_tagKeeper.applyTag("+chillmode");
            window->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_TAG);
        }
        // A provider may have attached then released the candidate while
        // checking the final geometry. Restore the original split precisely.
        if (auto *after = find(pairID); after && after->containerID)
            if (auto api = provider(after->providerEpoch))
                for (unsigned side = 0; side < before->count; ++side) {
                    std::array<uintptr_t, CONTAINER_MAX_PANES> windows{};
                    for (unsigned i = 0; i < before->faces[side].size(); ++i)
                        windows[i] = reinterpret_cast<uintptr_t>(before->faces[side][i].get());
                    api->arrange(after->containerID, side, before->vertical[side], before->faces[side].size(),
                                 windows.data(), before->ratios[side].data());
                }
        Desktop::focusState()->fullWindowFocus(window, Desktop::FOCUS_REASON_CLICK);
    }
    return result;
}
void Controller::deferReconcile() {
    if (m_stopping)
        return;
    m_reconcileLater = g_pEventLoopManager->doLaterLock([this]() { reconcile(); });
}
void Controller::onClose(PHLWINDOW w) {
    // The window's place before anything below changes its card.
    const auto place = placeOf(w);
    if (m_peek && std::ranges::find(m_peek->windows, w) != m_peek->windows.end())
        m_peek.reset();
    if (m_marked == w)
        m_marked.reset();
    std::erase_if(m_dropzones, [w](const auto &entry) {
        const auto a = entry.second.anchor.lock();
        return !a || a == w;
    });
    if (m_turn && std::ranges::find(m_turn->windows, w) != m_turn->windows.end())
        finish(false);
    // A cover closing takes only its own face: the card stays, and shows the face it returns to.
    std::optional<uint64_t> coveredID;
    PHLWINDOWREF back;
    for (auto &p : m_pairs)
        if (p.containerID && p.cover.lock() == w) {
            coveredID = p.id;
            back = p.uncoverTo;
        }
    // A face of a covered card that closes with its last app takes only its own face too, while the card keeps two
    // faces with its cover: a program's window over one browser stays a card, and turning goes on between them.
    // Released apps still take a card of two own faces apart, as without a cover.
    std::optional<uint64_t> coverStaysID;
    std::optional<unsigned> dropped;
    for (auto &p : m_pairs)
        if (!coveredID && p.containerID && p.cover.lock() && p.cover.lock() != w)
            if (const auto s = state(p); s && s->contains(w)) {
                coverStaysID = p.id;
                for (unsigned side = 0; side < s->count; ++side)
                    if (std::ranges::find(s->faces[side], w) != s->faces[side].end() && s->faces[side].size() == 1 &&
                        s->count > 2)
                        dropped = side;
            }
    const bool mutating = m_mutating;
    m_mutating = true;
    const bool shown = FloatingCards::closing(w, coveredID.has_value() || coverStaysID.has_value());
    // the face shown before, which a flip from a key goes back to, moves down with the faces after the one that went
    if (auto *coverStays = coverStaysID ? find(*coverStaysID) : nullptr;
        coverStays && dropped && coverStays->lastFace) {
        if (*coverStays->lastFace == *dropped)
            coverStays->lastFace.reset();
        else if (*coverStays->lastFace > *dropped)
            --*coverStays->lastFace;
    }
    if (auto *covered = coveredID ? find(*coveredID) : nullptr) {
        covered->cover.reset();
        covered->uncoverTo.reset();
        covered->lastFace.reset();
        const auto s = shown ? state(*covered) : std::nullopt;
        const auto backWindow = back.lock();
        for (unsigned side = 0; s && backWindow && side < s->count; ++side)
            if (std::ranges::find(s->faces[side], backWindow) != s->faces[side].end()) {
                if (s->active != side)
                    select(*covered, side, s->contains(Desktop::focusState()->window()));
                break;
            }
    }
    m_mutating = mutating;
    const bool dissolved = place.card && ([&] {
                               const auto *p = find(*place.card);
                               return !p || !state(*p);
                           })();
    noteClose(w, place, dissolved);
    deferReconcile();
}
ClosePlace Controller::placeOf(PHLWINDOW w) {
    for (const auto &p : m_pairs) {
        if (!p.containerID)
            continue;
        const auto s = state(p);
        if (!s || !s->contains(w))
            continue;
        const auto coverAt = coverFace(p, *s);
        if (coverAt && s->faces[*coverAt][0] == w)
            return {p.id, std::nullopt, std::nullopt, std::nullopt, true};
        const auto own = ownFaces(*s, coverAt);
        for (unsigned face = 0; face < own.size(); ++face) {
            const auto &apps = s->faces[own[face]];
            if (const auto at = std::ranges::find(apps, w); at != apps.end())
                return {p.id, face, unsigned(at - apps.begin()), unsigned(own.size()), false};
        }
    }
    return {};
}
void Controller::noteClose(PHLWINDOW w, const ClosePlace &place, bool dissolved) {
    const auto now = Clock::now();
    auto verdict = m_closes.closed(w->metadata().stableID(), now, m_closeWatch);
    if (verdict.reason != CloseReason::Requested && verdict.reason != CloseReason::Killed && !place.card)
        return;
    CloseRecord record;
    record.address = reinterpret_cast<uintptr_t>(w.get());
    record.stableId = w->metadata().stableID();
    // Taken at the request where there was one: a Wayland app's pid reads -1 once it is gone.
    if (verdict.pid && *verdict.pid > 0)
        record.pid = verdict.pid;
    else if (const auto pid = w->backend().pid(); pid > 0)
        record.pid = pid;
    // The class the app opened with, never its title or current class.
    record.initialClass = w->metadata().initialAppID();
    if (const auto space = w->m_workspace) {
        const bool special = space->type() == Workspace::eWorkspaceType::SPECIAL;
        record.workspaceId = space->numberedID() ? static_cast<int64_t>(*space->numberedID()) : 0;
        record.workspaceName = special ? space->addressableName() : space->displayName();
        record.workspaceSpecial = special;
    }
    record.place = place;
    record.dissolved = dissolved;
    record.verdict = verdict;
    m_closes.append(std::move(record), now);
}
void Controller::onFocus(PHLWINDOW w) {
    if (m_mutating)
        return;
    if (m_switch) {
        // Focus leaving the card puts its switcher away.
        const auto p = find(m_switch->pairID);
        const auto s = p ? state(*p) : std::nullopt;
        if (!s || !s->contains(w))
            cancelSwitch();
    }
    FloatingCards::focused(w);
    if (m_peek) {
        m_peek.reset();
        finish(false); // An explicit focus change always wins over the return.
    }
    if (m_turn) {
        auto p = find(m_turn->pairID);
        auto s = p ? state(*p) : std::nullopt;
        if (!s)
            finish(false);
        else if (!s->contains(w))
            finish();
        else if (s->active != m_turn->live)
            finish(false);
    }
    deferReconcile();
}
void Controller::settleInput() {
    if (!m_mutating) {
        m_swipe.reset();
        m_peek.reset();
        finish();
    }
}
void Controller::damage(const Pair &p) {
    auto s = state(p);
    if (!s)
        return;
    for (const auto &ref : s->windows())
        if (auto w = ref.lock()) {
            g_pHyprRenderer->damageWindow(w, true);
            if (w->m_monitor)
                w->m_monitor->scheduleFrame();
        }
}
void Controller::select(Pair &p, unsigned index, bool focus) {
    auto s = state(p);
    if (!s || index >= s->count)
        return;
    const ScopedMutating guard(m_mutating);
    if (p.containerID) {
        if (auto api = provider(p.providerEpoch))
            api->select(p.containerID, index, focus && s->contains(Desktop::focusState()->window()));
    } else if (auto g = p.group.lock()) {
        g->setCurrent(p.windows[index].lock());
        for (unsigned i = 0; i < 2; ++i)
            if (auto w = p.windows[i].lock())
                w->presentation().alpha(WINDOW_ALPHA_LAYOUT)->setValueAndWarp(i == index ? 1.F : 0.F);
    }
}
SP<Render::IFramebuffer> Controller::capture(Pair &p, const State &s, unsigned face, const PHLMONITOR &monitor,
                                             std::string &error, bool now) {
    // A face out of sight is drawn where it is. Turning the card to it for its
    // picture would carry the focus there and back: the border would flash, and
    // so might the app. Only fullscreen, which one window has, needs the turn.
    for (const auto &ref : s.windows())
        if (const auto w = ref.lock(); w && Fullscreen::controller()->isFullscreen(w)) {
            select(p, face, false);
            break;
        }
    // Hyprland draws the focused window last and the others in its own order,
    // and a window's shadow falls on those drawn before it.
    const auto last = s.contains(Desktop::focusState()->window()) ? s.focused[face] : nullptr;
    const auto &order = Desktop::windowState()->windows();
    auto panes = s.faces[face];
    std::ranges::sort(panes, {}, [&](const PHLWINDOW &w) {
        return std::pair{w == last, std::ranges::find(order, w) - order.begin()};
    });
    return m_shader->captureFace(panes, monitor, error, now);
}
void Controller::depict(Pair &p, const State &s, unsigned face) {
    auto &pose = *m_turn->pose;
    const unsigned slot = m_turn->slot(face);
    if (slot >= pose.faces.size()) {
        pose.error = "A face past the transition's slots";
        return;
    }
    auto &shown = pose.faces[slot];
    if (snapshots(pose.mode)) {
        const auto bare = TurnGlass::bare();
        auto picture = capture(p, s, face, m_turn->monitor.lock(), pose.error, face == s.active);
        if (!picture) {
            if (pose.error.empty())
                pose.error = "A face could not be captured";
            return;
        }
        shown.picture = std::move(picture);
    }
    shown.panes.clear();
    for (const auto &w : s.faces[face])
        shown.panes.push_back({w, TurnGlass::of(w) != nullptr});
    shown.waits = face != s.active;
    shown.drew = false;
    shown.draws.clear();
    if (!shown.waits || !shown.picture)
        return;
    for (const auto &w : s.faces[face])
        if (const auto app = w->wlSurface() ? w->wlSurface()->resource() : nullptr)
            app->breadthfirst(
                [&shown](SP<CWLSurfaceResource> part, const Vector2D &, void *) {
                    shown.draws.push_back(part->m_events.commit.listen([&shown] { shown.drew = true; }));
                },
                nullptr);
}
void Controller::wake(Pair &p, const State &s, Clock::time_point now) {
    auto &pose = *m_turn->pose;
    for (unsigned face = 0; face < s.count; ++face) {
        if (pose.mode != Transition::Strip && face != m_turn->target)
            continue;
        auto &shown = pose.faces[m_turn->slot(face)];
        if (!shown.waits)
            continue;
        for (const auto &w : s.faces[face])
            Reveal::letDraw(w, now);
        // Its picture still shows what the apps did when it was last in sight,
        // at the size they had. It is taken again for the first few frames they
        // draw, long before much of the face shows: a browser first hands over
        // the one it had left. In fullscreen that would turn the card.
        if (!shown.drew || !shown.again || std::ranges::any_of(m_turn->windows, [](const auto &ref) {
                const auto w = ref.lock();
                return w && Fullscreen::controller()->isFullscreen(w);
            }))
            continue;
        --shown.again;
        depict(p, s, face);
    }
}
void Controller::enliven(Pair &p, const State &s, unsigned face, bool focus) {
    auto &pose = *m_turn->pose;
    if (face == m_turn->live) {
        pose.leaving = false;
        return;
    }
    // Beside its picture a face can give way at any time. The one in view first
    // leaves its own, of the frame that is drawn next: a film goes on from
    // there, and the border keeps the colour of the focus.
    if (snapshots(pose.mode) && !std::exchange(pose.leaving, !pose.leaving))
        return;
    select(p, face, focus);
    m_turn->live = face;
    pose.live = m_turn->slot(face);
    pose.faces[pose.live].waits = false;
    pose.faces[pose.live].draws.clear();
    // It had no focus, or has none still. With inactive_opacity or dim_inactive
    // set the wallpaper would show through it, so a face comes into view at its
    // focused opacity, undimmed, like its picture. The turn's end lets go.
    static auto activeOpacity = CConfigValue<Config::FLOAT>("decoration:active_opacity");
    for (const auto &w : s.faces[face])
        if (!Fullscreen::controller()->isFullscreen(w)) {
            w->presentation()
                .alpha(WINDOW_ALPHA_ACTIVE)
                ->setValueAndWarp(w->m_ruleApplicator->alpha().valueOrDefault().applyAlpha(*activeOpacity));
            w->presentation().warpDimPercent(0.F);
        }
}
void Controller::detach() {
    if (!m_turn)
        return;
    for (unsigned i = 0; i < m_turn->windows.size(); ++i)
        if (auto w = m_turn->windows[i].lock()) {
            // Damage while the transformer is still active so any corners
            // projected outside the resting box during an interrupted turn clear.
            g_pHyprRenderer->damageWindow(w, true);
            if (auto *ours = m_turn->transformers[i])
                ours->deactivate();
            w->effects().transformers()->removeInactive();
            g_pHyprRenderer->damageWindow(w, true);
            if (w->m_monitor)
                w->m_monitor->scheduleFrame();
        }
}
void Controller::finish(bool applyDestination) {
    if (!m_turn)
        return;
    if (m_swipe && m_swipe->pairID == m_turn->pairID)
        m_swipe.reset();
    if (applyDestination)
        if (auto p = find(m_turn->pairID)) {
            const auto destination =
                (m_turn->dragging && !m_turn->settling) ? m_turn->source : m_turn->face(m_turn->timeline.destination());
            remember(*p, m_turn->source, destination);
            select(*p, destination);
        }
    if (auto p = find(m_turn->pairID); p && p->containerID)
        if (auto api = provider(p->providerEpoch))
            api->animating(p->containerID, false);
    detach();
    m_glassDrawn = m_turn->pose->glassDrawn;
    m_glassMissed = m_turn->pose->glassMissed;
    // A face comes into view at its focused opacity, undimmed. Unfocused panes
    // (siblings on a multi-pane face, or a card turned by id while focus is
    // elsewhere) need their resting decoration values back.
    const auto focused = Desktop::focusState()->window();
    for (const auto &ref : m_turn->windows)
        if (auto w = ref.lock(); w && w != focused)
            w->presentation().refreshValues();
    m_turn.reset();
    if (m_timer)
        m_timer->updateTimeout(std::nullopt);
}
bool Controller::inputBusy() const { return interactiveBusy(input({})); }
InputState Controller::input(const std::vector<PHLWINDOW> &targets) const {
    const auto grab = g_pSeatManager->m_seatGrab;
    const bool held = g_pInputManager->hasHeldButtons();
    const auto over = held && !targets.empty() ? pointerWindow() : nullptr;
    // A border resize or a mod+drag can begin where no surface takes the
    // pointer focus. Its target is the window (or card) the press began on.
    const auto drag = g_layoutManager->dragController()->target();
    const auto dragged = drag ? drag->window() : nullptr;
    return {.locked = g_pSessionLockManager->isSessionLocked(),
            .grab = grab && (grab->m_keyboard || grab->m_pointer),
            .dnd = PROTO::data->dndActive(),
            .constrained = g_pInputManager->isConstrained(),
            .held = held,
            .heldOverTarget = (over && std::ranges::find(targets, over) != targets.end()) ||
                              (dragged && std::ranges::find(targets, dragged) != targets.end())};
}
bool Controller::scriptBusy(const std::vector<PHLWINDOW> &targets) const { return scriptedBusy(input(targets)); }
std::vector<PHLWINDOW> Controller::members(const Pair &p) const {
    std::vector<PHLWINDOW> result;
    if (const auto s = state(p))
        for (const auto &face : s->faces)
            result.insert(result.end(), face.begin(), face.end());
    return result;
}
std::string Controller::unavailable(PHLWINDOW w) const {
    if (!w || !w->mapped())
        return "Focus a normal application window first.";
    if (w->grouping().group())
        return "Unpair or remove this window from its existing group first.";
    if (w->m_state & WINDOW_STATE_PINNED)
        return "Unpin the window before pairing it.";
    if (w->grouping().rules() & GROUP_DENY)
        return "This window's rules prohibit grouping.";
    const auto traits = w->backend().traits();
    if (traits.overrideRedirect || traits.modal)
        return "Pair normal application windows, not transient or modal windows.";
    if (Fullscreen::controller()->isFullscreen(w))
        return "Leave fullscreen before creating a pair.";
    if (w->backend().parent() || traits.hasModalChild)
        return "Close the modal dialog before pairing.";
    return {};
}
bool Controller::isCoverOnly(PHLWINDOW w) const {
    return w && w->m_ruleApplicator && w->m_ruleApplicator->m_tagKeeper.isTagged("hyprflip-cover-only");
}
std::string Controller::animationFallback(PHLWINDOW a, PHLWINDOW b) const {
    static auto animations = CConfigValue<Config::BOOL>("animations:enabled");
    if (!m_settings.enabled->value() || !*animations || m_settings.duration->value() == 0)
        return "Animations disabled";
    for (const auto &w : {a, b}) {
        if (!w->m_monitor || !w->m_workspace || !w->m_workspace->visible())
            return "Workspace not visible";
        if (w->popupMappedTreeSize() > 0)
            return "Popup open";
        if (w->backend().traits().hasModalChild)
            return "Modal dialog open";
        const auto surface = w->resource();
        if (!surface || !surface->m_current.texture || surface->m_current.size.x < 1 || surface->m_current.size.y < 1)
            return "Surface not ready";
        if (w->positionAnimation()->isBeingAnimated() || w->sizeAnimation()->isBeingAnimated() ||
            w->m_workspace->m_renderOffset->isBeingAnimated())
            return "Geometry animation in progress";
    }
    if (a->m_monitor != b->m_monitor || a->m_workspace != b->m_workspace ||
        !sameBox(a->geometricBox(IGeometric::GEOMETRIC_CURRENT), b->geometricBox(IGeometric::GEOMETRIC_CURRENT)))
        return "Window geometry differs";
    return {};
}
void Controller::onFrame(PHLMONITOR monitor) {
    if (m_peek && !canReturnPeek())
        m_peek.reset();
    if (!m_turn || monitor != m_turn->monitor)
        return;
    auto p = find(m_turn->pairID);
    auto s = p ? state(*p) : std::nullopt;
    if (!s) {
        finish(false);
        reconcile();
        return;
    }
    auto current = s->focused[s->active];
    if (s->active != m_turn->live) {
        finish(false);
        return;
    }
    if (m_turn->pose->failed) {
        m_lastFallback = m_turn->pose->error;
        notify({false, "Flip rendering failed; switched normally. " + m_lastFallback});
        finish();
        return;
    }
    if (current->m_monitor != m_turn->monitor || !current->m_workspace || current->m_workspace != m_turn->workspace ||
        !current->m_workspace->visible() || !sameBox(s->geometry, m_turn->geometry) ||
        current->popupMappedTreeSize() > 0 || inputBusy()) {
        finish();
        return;
    }
    for (unsigned i = 0; i < m_turn->windows.size(); ++i) {
        auto w = m_turn->windows[i].lock();
        if (!w || !w->mapped() || w->m_monitor != m_turn->monitor || w->m_workspace != m_turn->workspace ||
            !sameBox(w->geometricBox(IGeometric::GEOMETRIC_GOAL), m_turn->windowGeometry[i]) ||
            w->popupMappedTreeSize()) {
            finish();
            return;
        }
    }
    auto now = Clock::now();
    auto &pose = *m_turn->pose;
    pose.begin();
    wake(*p, *s, now);
    if (m_turn->dragging) {
        // Integrate in small steps, so the motion does not depend on the
        // frame rate or on how evenly the trackpad reports.
        double left = std::min(50.0, std::chrono::duration<double, std::milli>(now - m_turn->last).count()) / 1000.0;
        m_turn->last = now;
        while (left > 0) {
            const double dt = std::min(left, .004);
            left -= dt;
            if (m_turn->settling) {
                // A critically damped spring: no overshoot, no stop and restart.
                constexpr double omega = 22.0;
                const double accel = -omega * omega * (m_turn->shown - m_turn->goal) - 2 * omega * m_turn->speed;
                m_turn->speed += accel * dt;
                m_turn->shown += m_turn->speed * dt;
            } else {
                const double before = m_turn->shown;
                m_turn->shown += (m_turn->goal - m_turn->shown) * (1.0 - std::exp(-dt / .028));
                m_turn->speed = (m_turn->shown - before) / dt;
            }
        }
        pose.travel = float(m_turn->shown);
        // The face that fills most of the card is the live one. Fingers that
        // rest halfway do not switch it to and fro.
        const double nearest = std::round(m_turn->shown);
        const bool near = std::abs(m_turn->shown - nearest) < .4;
        enliven(*p, *s, near ? s->ahead(m_turn->source, int(nearest)) : m_turn->live, false);
        damage(*p);
        // Within a fifth of a pixel of the face, so that the last step does not show.
        const double pixel = 1.0 / std::max(1.0, s->geometry.w * monitor->m_scale);
        if (m_turn->settling && std::abs(m_turn->shown - m_turn->goal) < pixel / 5 &&
            std::abs(m_turn->speed) < pixel * 60) {
            finish();
            return;
        }
        m_timer->updateTimeout(std::chrono::milliseconds(1500));
        return;
    }
    m_turn->timeline.advance(std::chrono::duration<double, std::milli>(now - m_turn->last).count());
    m_turn->last = now;
    pose.angle = float(m_turn->timeline.angle()) * m_turn->sign();
    pose.progress = m_turn->timeline.progress();
    enliven(*p, *s, m_turn->face(m_turn->timeline.secondSide()));
    if (p->containerID)
        if (auto api = provider(p->providerEpoch))
            api->animating(p->containerID, true);
    damage(*p);
    if (m_turn->timeline.finished()) {
        if (m_turn->previewReturn) {
            m_turn->previewReturn = false;
            m_turn->timeline.reverse();
        } else {
            finish();
            return;
        }
    }
    m_timer->updateTimeout(std::chrono::milliseconds(250));
}
Result Controller::action(const std::string &action) {
    const auto result = dispatch(action);
    reconcile();
    return result;
}
Result Controller::dispatch(const std::string &action) {
    reconcile();
    if (action == "floating")
        return floating();
    if (action == "fullscreen")
        return fullscreen();
    if (action.starts_with("restore "))
        return restore(action.substr(8));
    std::erase_if(m_reservations, [](const auto &entry) { return entry.second.until <= Clock::now(); });
    if (action.starts_with("reserve ")) {
        std::istringstream args(action.substr(8));
        uint32_t workspace = 0, seconds = 60;
        std::string token, extra;
        if (!(args >> workspace >> token) || !workspace || workspace > INT32_MAX || token.size() > 64 ||
            !std::ranges::all_of(token, [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; }))
            return {false, "Use reserve <workspace> <token> [seconds]."};
        if (args >> extra) {
            const auto [end, error] = std::from_chars(extra.data(), extra.data() + extra.size(), seconds);
            if (error != std::errc{} || end != extra.data() + extra.size() || !seconds || seconds > 120)
                return {false, "A workspace reservation lasts between 1 and 120 seconds."};
            if (args >> extra)
                return {false, "Use reserve <workspace> <token> [seconds]."};
        }
        if (m_reservations.size() >= 128 && !m_reservations.contains(token))
            return {false, "Too many workspace reservations are active."};
        m_reservations[token] = {workspace, Clock::now() + std::chrono::seconds(seconds)};
        return {true, "ok"};
    }
    if (action.starts_with("unreserve ")) {
        m_reservations.erase(action.substr(10));
        return {true, "ok"};
    }
    if (action == "dropzone" || action.starts_with("dropzone "))
        return dropzoneAction(action.size() > 9 ? action.substr(9) : "");
    if (action == "stage" || action.starts_with("stage "))
        return stageAction(action.size() > 6 ? action.substr(6) : "");
    if (action == "peek")
        return peek();
    if (action == "peek end")
        return endPeek();
    // Any explicit card operation replaces the temporary peek interaction.
    m_peek.reset();
    if (action == "pick" || action.starts_with("pick "))
        return pickAction(action.size() > 5 ? action.substr(5) : "");
    if (action == "mark")
        return mark();
    if (action.starts_with("mark 0x"))
        return mark(action.substr(5));
    if (action == "pair")
        return pair();
    if (action == "card")
        return pair(true);
    if (action.starts_with("card "))
        return cardAction(action.substr(5));
    if (action.starts_with("adopt ")) {
        std::istringstream arguments(action.substr(6));
        std::string front, back, extra;
        if (!(arguments >> front >> back) || arguments >> extra)
            return {false, "Use adopt <front-address> <back-address>."};
        return adopt(front, back);
    }
    if (action == "flip")
        return flipKey();
    if (action.starts_with("swipe ")) {
        // For tests: the trackpad swipe, fed by hand. Times are in ms.
        std::istringstream input(action.substr(6));
        std::string verb;
        double value = 0, ms = 16;
        input >> verb;
        if (verb == "begin" && input >> value && std::isfinite(value) && value >= 0 && value <= 10)
            return swipeBegin(uint32_t(value)) ? Result{true, "ok"}
                                               : Result{false, "No card with three or more faces under the pointer."};
        if (!m_swipe)
            return {false, "No swipe in progress."};
        if (verb == "move" && input >> value && std::isfinite(value)) {
            if (input >> ms && (!std::isfinite(ms) || ms < 0))
                return {false, "Use swipe begin <fingers>, move <dx> [ms], end or cancel."};
            m_swipe->lastTime += uint32_t(std::min(ms, 60000.0));
            const double step = -value / m_swipe->width;
            m_swipe->velocity = m_swipe->velocity * .6 + (step / std::max(1.0, ms) * 1000.0) * .4;
            swipeUpdate(Vector2D{value, 0.0});
            return {true, "ok"};
        }
        if (verb == "end" || verb == "cancel") {
            swipeEnd(verb == "cancel");
            return {true, "ok"};
        }
        return {false, "Use swipe begin <fingers>, move <dx> [ms], end or cancel."};
    }
    if (action.starts_with("face "))
        return showFace(action.substr(5));
    if (action == "name" || action.starts_with("name ")) {
        auto p = find(Desktop::focusState()->window());
        const auto s = p ? state(*p) : std::nullopt;
        if (!s || !p->containerID)
            return {false, "Focus a card to name the face it shows."};
        return nameFace(*p, s->active, action.size() > 5 ? action.substr(5) : "");
    }
    if (action == "switcher" || action.starts_with("switcher "))
        return switcherAction(action.size() > 9 ? action.substr(9) : "");
    if (action.starts_with("preview ")) {
        auto mode = transition(action.substr(8));
        if (!mode)
            return {false, "Choose flip, vertical, slide, fade, dissolve, portal or instant."};
        return flip(mode);
    }
    if (action == "unpair")
        return unpair();
    if (action == "attach" || action == "attach horizontal")
        return attach(false);
    if (action == "attach vertical")
        return attach(true);
    if (action == "attach face")
        return attach(false, true);
    if (action == "release")
        return release();
    if (action.starts_with("replace "))
        return replacePane(action.substr(8));
    if (action == "unfold")
        return unfold();
    if (action == "other_side")
        return editContainer(ContainerEdit::OtherSide);
    if (action.starts_with("other_side "))
        return editContainer(ContainerEdit::OtherSide, action.substr(11));
    if (action == "layout horizontal")
        return editContainer(ContainerEdit::Horizontal);
    if (action == "layout vertical")
        return editContainer(ContainerEdit::Vertical);
    if (action == "layout balance")
        return editContainer(ContainerEdit::Balance);
    if (action == "layout toggle") {
        // Super+J on a card face: flip its apps between beside and stacked.
        auto w = Desktop::focusState()->window();
        auto p = find(w);
        const auto s = p && p->containerID ? state(*p) : std::nullopt;
        if (!s)
            return {false, "Focus an app in a Hyprflip container first."};
        unsigned side = s->active;
        for (unsigned fi = 0; fi < s->count; ++fi)
            if (std::ranges::contains(s->faces[fi], w)) {
                side = fi;
                break;
            }
        return editContainer(s->vertical[side] ? ContainerEdit::Horizontal : ContainerEdit::Vertical);
    }
    if (action == "layout swap")
        return swapFacePanes();
    if (action.starts_with("arrange "))
        return arrangeFace(action.substr(8));
    if (action.starts_with("move ")) {
        const auto direction = action.substr(5);
        if (direction == "left" || direction == "right" || direction == "up" || direction == "down" ||
            direction == "l" || direction == "r" || direction == "u" || direction == "d")
            return move(direction.front());
        return {false, "Use move <left|right|up|down>."};
    }
    if (action.starts_with("workspace ")) {
        auto value = std::string_view(action).substr(10);
        const bool follow = !value.ends_with(" silent");
        if (!follow)
            value.remove_suffix(7);
        uint32_t destination = 0;
        auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), destination);
        if (error != std::errc{} || end != value.data() + value.size())
            return {false, "Use workspace <number> with a positive workspace number."};
        return workspace(destination, follow);
    }
    if (action == "cancel") {
        if (m_picker && m_picker->active()) {
            m_picker->cancel();
            return {true, "Card picker cancelled."};
        }
        m_marked.reset();
        if (m_picker)
            m_picker->damageMarked();
        return {true, "Pairing cancelled."};
    }
    if (action == "finish") {
        finish();
        return {true, "ok"};
    }
    // After scripts/install.py has put the cards back: a program on socket2 hears hyprflip>>updated,<release>.
    if (action.starts_with("announce ")) {
        constexpr std::string_view prefix = "announce updated ";
        if (!action.starts_with(prefix))
            return {false, "Use announce updated <release>."};
        const auto release = action.substr(prefix.size());
        const bool valid =
            !release.empty() && release.size() <= 40 && std::ranges::all_of(release, [](unsigned char c) {
                return std::isalnum(c) || c == '.' || c == '-' || c == '+' || c == '_';
            });
        if (!valid)
            return {false, "Use announce updated <release>."};
        if (IPC::Socket2::sock())
            IPC::Socket2::sock()->postEvent({"hyprflip", "updated," + release});
        return {true, "ok"};
    }
    return {
        false,
        "Unknown action. Use mark, pair, card, attach [horizontal|vertical], replace <old> <new>, release, unfold, "
        "layout <horizontal|vertical|balance|toggle|swap>, other_side, "
        "workspace <number> [silent], move <left|right|up|down>, cancel, "
        "flip, peek [end], unpair, finish, restore [quiet] ..., announce updated <release>, "
        "card <id> <flip|show <front|back|n|cover>|cover <address>|uncover|ungroup|gap <0..128|default>|"
        "workspace <workspace> [silent]>, "
        "card <id or 0x address> hold|leave|reveal [speed] [up|down], or status."};
}
void Controller::notify(const Result &r) {
    if (!m_settings.notifications->value() || r.message == "ok")
        return;
    // A desktop notification matches the rest of the desktop; the same
    // synchronous hint makes a newer message replace an older one.
    if (m_settings.desktopNotifications->value())
        if (const auto binary = notifySend()) {
            Hyprutils::OS::CProcess process(
                *binary,
                {"--app-name=Hyprflip", "--expire-time=3500", "--hint=string:x-canonical-private-synchronous:hyprflip",
                 "--icon=" + std::string(r.ok ? "dialog-information" : "dialog-warning"), "--", "Hyprflip", r.message});
            if (process.runAsync())
                return;
        }
    HyprlandAPI::addNotification(m_handle, "Hyprflip: " + r.message, CHyprColor(r.ok ? 0xff87c7a1 : 0xffed997b), 3500);
}
} // namespace Hyprflip
