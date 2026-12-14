// Read-only render-cycle probe, exclusively for the disposable compositor.
// Measures when a pose is actually consumed; polling IPC cannot do that.
#include <chrono>
#include <cstdlib>
#include <format>
#include <hyprland/src/desktop/state/FadingOutState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/protocols/core/DataDevice.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <stdexcept>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
CHyprSignalListener listener, monitorListener;
HANDLE pluginHandle = nullptr;
SP<IPC::Socket1::SCommand> command;
Clock::time_point epoch, frameStart;
std::string pending;
PHLMONITORREF frameMonitor;
std::vector<std::string> samples;
bool recording = false, recordWindows = false;

// Every mapped window's animated and goal boxes and fade, the size its app last drew at, whether Hyprland hides it
// and whether its workspace shows, its fade out of a workspace in view it left (Hyprland draws it there while that
// is above 0; 0 when it is not leaving), and how many fadeouts Hyprland holds.
std::string windows() {
    using namespace Desktop::View;
    std::string json;
    for (const auto &w : Desktop::windowState()->windows()) {
        if (!w->mapped())
            continue;
        const auto at = w->positionAnimation()->value(), size = w->sizeAnimation()->value();
        const auto toAt = w->positionAnimation()->goal(), toSize = w->sizeAnimation()->goal();
        const auto surface = w->wlSurface() ? w->wlSurface()->resource() : nullptr;
        const auto drawn = surface ? surface->m_current.size : Vector2D{};
        json += std::format(
            "{}{{\"address\":\"0x{:x}\",\"box\":[{},{},{},{}],\"goal\":[{},{},{},{}],\"fade\":{},"
            "\"layout_alpha\":{},\"drawn\":[{},{}],\"hidden\":{},\"shown\":{},\"moving_out\":{}}}",
            json.empty() ? "" : ",", reinterpret_cast<uintptr_t>(w.get()), at.x, at.y, size.x, size.y, toAt.x, toAt.y,
            toSize.x, toSize.y, w->presentation().alphaValue(WINDOW_ALPHA_FADE),
            w->presentation().alphaValue(WINDOW_ALPHA_LAYOUT), drawn.x, drawn.y, w->isHidden(),
            w->m_workspace && w->m_workspace->visible(),
            w->presentation().movingFromMonitor() ? w->presentation().alphaValue(WINDOW_ALPHA_MOVE_TO_WORKSPACE) : 0.F);
    }
    return std::format(",\"fadeouts\":{},\"windows\":[{}]", Desktop::fadingOutState()->fadeouts().size(), json);
}
} // namespace
APICALL EXPORT std::string PLUGIN_API_VERSION() { return HYPRLAND_API_VERSION; }
APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    const char *runtime = std::getenv("XDG_RUNTIME_DIR");
    if (!runtime || !std::string_view(runtime).starts_with("/tmp/"))
        throw std::runtime_error("The motion probe is only for disposable test compositors under /tmp");
    if (std::string_view(__hyprland_api_get_hash()) != std::string_view(__hyprland_api_get_client_hash()))
        throw std::runtime_error("Motion probe ABI mismatch");
    pluginHandle = handle;
    samples.reserve(4096);
    monitorListener =
        Event::bus()->m_events.render.preChecks.listen([](PHLMONITOR monitor) { frameMonitor = monitor; });
    listener = Event::bus()->m_events.render.stage.listen([](const Event::SRenderStageEvent &event) {
        if (!recording || samples.size() >= 4096)
            return;
        const auto stage = event.stage;
        if (stage == RENDER_PRE) {
            frameStart = Clock::now();
            auto state = HyprlandAPI::invokeHyprctlCommand("hyprflip", "status");
            if (state.starts_with('{'))
                pending = std::format("{{\"ms\":{},\"state\":{}{}",
                                      std::chrono::duration<double, std::milli>(frameStart - epoch).count(), state,
                                      recordWindows ? windows() : "");
        } else if (stage == RENDER_POST && !pending.empty()) {
            // Both PRE and POST are outside beginRender/endRender: renderData
            // has no monitor there. preChecks supplies the actual output.
            const auto monitor = frameMonitor.lock();
            samples.push_back(
                pending + std::format(",\"monitor\":\"{}\",\"next_frame_pending\":{},\"cpu_render_ms\":{}}}",
                                      monitor ? monitor->m_name : "", monitor && monitor->m_pendingFrame,
                                      std::chrono::duration<double, std::milli>(Clock::now() - frameStart).count()));
            pending.clear();
        }
    });
    command = HyprlandAPI::registerHyprCtlCommand(
        handle, {.name = "hf-motion-probe",
                 .match = IPC::Socket1::COMMAND_MATCH_PREFIX,
                 .handler = [](const IPC::Socket1::SRequest &req) -> IPC::Socket1::SResponse {
                     const auto &request = req.command;
                     if (request.ends_with(" input")) {
                         const auto &drag = g_layoutManager->dragController();
                         const auto grab = g_pSeatManager->m_seatGrab;
                         return std::format("{{\"mods\":{},\"drag\":{},\"mode\":{},\"threshold\":{},\"held\":{},"
                                            "\"grab\":{},\"dnd\":{},\"constrained\":{}}}",
                                            static_cast<uint32_t>(g_pInputManager->getModsFromAllKBs()),
                                            bool(drag->target()), int(drag->mode()), drag->dragThresholdReached(),
                                            g_pInputManager->hasHeldButtons(),
                                            bool(grab && (grab->m_keyboard || grab->m_pointer)),
                                            PROTO::data->dndActive(), g_pInputManager->isConstrained());
                     }
                     if (request.ends_with(" fadeouts"))
                         return std::to_string(Desktop::fadingOutState()->fadeouts().size());
                     // the windows as they are now, between frames
                     if (request.ends_with(" now"))
                         return "{" + windows().substr(1) + "}";
                     if (request.ends_with(" start") || request.ends_with(" start windows")) {
                         samples.clear();
                         pending.clear();
                         epoch = Clock::now();
                         recording = true;
                         recordWindows = request.ends_with(" windows");
                         return std::string("ok");
                     }
                     recording = false;
                     std::string json = "[";
                     for (const auto &sample : samples) {
                         if (json.size() > 1)
                             json += ',';
                         json += sample;
                     }
                     return json + "]";
                 }});
    return {"hf-motion-probe", "Disposable render timing test", "Hyprflip contributors", "1"};
}
APICALL EXPORT void PLUGIN_EXIT() {
    listener.reset();
    monitorListener.reset();
    if (command && pluginHandle)
        HyprlandAPI::unregisterHyprCtlCommand(pluginHandle, command);
    command.reset();
    pluginHandle = nullptr;
    samples.clear();
    pending.clear();
    recording = false;
}
