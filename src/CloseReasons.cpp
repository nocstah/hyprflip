#include "CloseReasons.hpp"
#include "FunctionHook.hpp"
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/keybinds/Manager.hpp>

namespace Hyprflip::CloseReasons {
namespace {
void *plugin = nullptr;
CloseLedger *ledger = nullptr;
CFunctionHook *closeHook = nullptr, *killHook = nullptr, *bindHook = nullptr;
int keybindDepth = 0;

struct BindDepthGuard {
    bool active = false;
    explicit BindDepthGuard(bool on) : active(on) {
        if (active)
            ++keybindDepth;
    }
    ~BindDepthGuard() {
        if (active)
            --keybindDepth;
    }
};

using InvokeBind = Keybinds::SBindResult (*)(Keybinds::CKeybindManager *, const Keybinds::PBind &, bool,
                                             Keybinds::SPressedInput *);
Keybinds::SBindResult bindInvoked(Keybinds::CKeybindManager *self, const Keybinds::PBind &bind, bool pressed,
                                  Keybinds::SPressedInput *pressedInput) {
    const BindDepthGuard guard(!bind || !bind->hasFlag(Keybinds::BIND_FLAG_MOUSE));
    return reinterpret_cast<InvokeBind>(bindHook->m_original)(self, bind, pressed, pressedInput);
}

// Desktop::View::CWindow::sendClose(): xdg_toplevel.close or the X11
// close, for a key bind, Lua, hyprctl dispatch, a gesture, a taskbar or a group bar.
using SendClose = void (*)(Desktop::View::CWindow *);
void closeAsked(Desktop::View::CWindow *self) {
    if (ledger && self && self->mapped())
        ledger->ask(self->metadata().stableID(), CloseAsk::Close, currentVia(), self->backend().pid(), Clock::now());
    reinterpret_cast<SendClose>(closeHook->m_original)(self);
}
// Config::Actions::killWindow: SIGKILL to the window's process, with no event.
// The target is read the way Hyprland reads it, and the pid before the kill.
using KillWindow = Config::Actions::ActionResult (*)(std::optional<PHLWINDOW>);
Config::Actions::ActionResult killAsked(std::optional<PHLWINDOW> w) {
    if (ledger)
        if (const auto target = w.value_or(Desktop::focusState()->window()))
            ledger->ask(target->metadata().stableID(), CloseAsk::Kill, currentVia(), target->backend().pid(),
                        Clock::now());
    return reinterpret_cast<KillWindow>(killHook->m_original)(w);
}
} // namespace

CloseVia currentVia() { return keybindDepth > 0 ? CloseVia::Key : CloseVia::Other; }

CloseWatch install(void *handle, CloseLedger *closes, bool hooksAllowed) {
    uninstall();
    plugin = handle;
    ledger = closes;
    if (!hooksAllowed)
        return {};
    bindHook = hookFunction(handle, "invokeBind", "Keybinds::CKeybindManager::invokeBind(",
                            reinterpret_cast<void *>(&bindInvoked));
    closeHook =
        hookFunction(handle, "sendClose", "Desktop::View::CWindow::sendClose(", reinterpret_cast<void *>(&closeAsked));
    killHook = hookFunction(handle, "killWindow", "Config::Actions::killWindow(", reinterpret_cast<void *>(&killAsked));
    return {closeHook != nullptr, killHook != nullptr};
}

void uninstall() {
    ledger = nullptr;
    keybindDepth = 0;
    for (auto *h : {closeHook, killHook, bindHook})
        if (h)
            HyprlandAPI::removeFunctionHook(plugin, h);
    closeHook = killHook = bindHook = nullptr;
    plugin = nullptr;
}
} // namespace Hyprflip::CloseReasons
