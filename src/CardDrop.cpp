// SPDX-License-Identifier: MIT
#include "CardDrop.hpp"
#include "CardFrames.hpp"
#include "ControllerUtil.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/state/ViewState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/protocols/core/DataDevice.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/PassElement.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <linux/input-event-codes.h>

namespace Hyprflip {
namespace {
bool blocked() {
    const auto grab = g_pSeatManager->m_seatGrab;
    return g_pSessionLockManager->isSessionLocked() || (grab && (grab->m_keyboard || grab->m_pointer)) ||
           PROTO::data->dndActive() || g_pInputManager->isConstrained();
}
int fontSize() {
    static auto value = CConfigValue<Config::INTEGER>("group:groupbar:font_size");
    return std::clamp<int>(*value, 12, 24);
}
struct Paint {
    CBox zone, preview, textBox;
    Config::CGradientValueData border;
    CHyprColor fill, tint, zoneWash;
    SP<Render::ITexture> text;
    int round = 0;
    int borderSize = 2;
    bool hasZoneWash = false;
};
class DropPass final : public IPassElement {
  public:
    explicit DropPass(Paint data) : data(std::move(data)) {}
    std::vector<UP<IPassElement>> draw(Render::CRenderContext &ctx) override {
        auto &gl = Render::GL::g_pHyprOpenGL;
        if (!gl)
            return {};
        Render::GL::CHyprOpenGLImpl::SRectRenderData rectData{};
        rectData.round = data.round;
        if (!data.preview.empty()) {
            gl->renderRect(ctx, data.preview, data.tint, rectData);
            gl->renderBorder(ctx, data.preview.copy().expand(-data.borderSize), data.border,
                             {.round = data.round, .borderSize = data.borderSize});
        }
        gl->renderRect(ctx, data.zone, data.fill, rectData);
        if (data.hasZoneWash)
            gl->renderRect(ctx, data.zone, data.zoneWash, rectData);
        gl->renderBorder(ctx, data.zone.copy().expand(-data.borderSize), data.border,
                         {.round = data.round, .borderSize = data.borderSize});
        if (data.text)
            gl->renderTexture(ctx, data.text, data.textBox, {});
        return {};
    }
    bool needsLiveBlur(Render::CRenderContext &) override { return false; }
    bool needsPrecomputeBlur(Render::CRenderContext &) override { return false; }
    const char *passName() override { return "HyprflipCardDropPass"; }
    ePassElementType type() override { return EK_CUSTOM; }
    bool disableSimplification(Render::CRenderContext &) override { return true; }
    Paint data;
};
} // namespace

CardDrop::CardDrop(Source source, Commit commit) : m_source(std::move(source)), m_commit(std::move(commit)) {
    auto &e = Event::bus()->m_events;
    m_listeners.emplace_back(e.input.mouse.move.listen([this](Vector2D, Event::SCallbackInfo &info) {
        if (!info.cancelled)
            m_seen = dragged();
        refresh();
    }));
    if (const auto &drag = g_layoutManager->dragController()) {
        m_listeners.emplace_back(drag->m_events.motion.listen([this]() {
            if (const auto w = dragged())
                m_seen = w;
            refresh();
        }));
        m_listeners.emplace_back(drag->m_events.ended.listen([this]() {
            const auto w = m_seen.lock();
            if (w && w != m_cancelled)
                commitPending(w);
            m_dragButton.reset();
            clear();
        }));
    }
    m_listeners.emplace_back(e.render.pre.listen([this](PHLMONITOR) { refresh(); }));
    m_listeners.emplace_back(e.render.stage.listen([this](const Event::SRenderStageEvent &ev) {
        if (ev.stage == RENDER_POST_WINDOWS && ev.context)
            paint(ev.context->get()); // above the moving app, below menus and lock surfaces
    }));
    m_listeners.emplace_back(
        e.input.mouse.button.listen([this](const IPointer::SButtonEvent &event, Event::SCallbackInfo &info) {
            if (info.cancelled)
                return;
            if (event.state == WL_POINTER_BUTTON_STATE_PRESSED) {
                if (!g_layoutManager->dragController()->target())
                    m_dragButton = event.button;
                return;
            }
            if (event.state != WL_POINTER_BUTTON_STATE_RELEASED)
                return;
            // Honor any mouse button bound to window dragging (e.g. BTN_LEFT or an MX thumb button),
            // while ignoring releases of unrelated buttons clicked mid-drag.
            if (m_dragButton && event.button != *m_dragButton)
                return;
            const auto w = dragged();
            refresh();
            if (w && w == m_seen && w != m_cancelled)
                commitPending(w);
            m_dragButton.reset();
            clear();
        }));
    m_listeners.emplace_back(
        e.input.keyboard.key.listen([this](const IKeyboard::SKeyEvent &key, Event::SCallbackInfo &) {
            if (key.state == WL_KEYBOARD_KEY_STATE_PRESSED && key.keycode == KEY_ESC) {
                m_cancelled = dragged();
                m_dragButton.reset();
                clear();
            }
        }));
    m_listeners.emplace_back(e.config.preReload.listen([this]() {
        m_cancelled = dragged();
        m_dragButton.reset();
        clear();
    }));
    m_listeners.emplace_back(e.config.reloaded.listen([this]() {
        if (!m_textures.empty() && g_pHyprRenderer && g_pHyprRenderer->glBackend())
            g_pHyprRenderer->glBackend()->makeEGLCurrent();
        m_textures.clear();
    }));
    m_listeners.emplace_back(e.window.close.listen([this](PHLWINDOW) {
        m_dragButton.reset();
        clear();
    }));
    m_listeners.emplace_back(g_pSessionLockManager->m_events.lock.listen([this]() {
        m_cancelled = dragged();
        m_dragButton.reset();
        clear();
    }));
}
void CardDrop::commitPending(PHLWINDOW w) {
    if (!w || m_targets.empty())
        return;
    const auto pos = g_pInputManager->getMouseCoordsInternal();
    for (const auto &target : m_targets)
        if (target.hovered && target.zone.containsPoint(pos)) {
            m_commit(w, target.offer);
            return;
        }
}
CardDrop::~CardDrop() {
    m_listeners.clear();
    clear();
    if (g_pHyprRenderer) {
        auto &ctx = g_pHyprRenderer->context();
        ctx.m_pass.removeAllOfType("HyprflipCardDropPass");
        if (ctx.m_currentPass && ctx.m_currentPass != &ctx.m_pass)
            ctx.m_currentPass->removeAllOfType("HyprflipCardDropPass");
        if (g_pHyprRenderer->glBackend())
            g_pHyprRenderer->glBackend()->makeEGLCurrent();
    }
    m_textures.clear();
}
PHLWINDOW CardDrop::dragged() const {
    static auto threshold = CConfigValue<Config::INTEGER>("binds:drag_threshold");
    const auto &drag = g_layoutManager->dragController();
    const auto target = drag->target();
    // Hyprland clears this flag after dispatching a bind. With a zero threshold
    // it stays false during a valid drag; our motion listener still requires
    // actual pointer movement before showing or accepting a target.
    if (blocked() || !target || drag->mode() != MBIND_MOVE || (*threshold > 0 && !drag->dragThresholdReached()))
        return nullptr;
    return target->window();
}
std::vector<CardDrop::Target> CardDrop::targets(PHLWINDOW w) {
    std::vector<Target> result;
    if (!w || w == m_cancelled || w != m_seen)
        return result;
    const auto pos = g_pInputManager->getMouseCoordsInternal();
    const auto under = Desktop::viewState()->hitTest().windowAt(
        pos, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING, w);
    for (auto offer : m_source(w)) {
        const auto box = offer.box;
        const bool custom = !offer.dropzoneId.empty();
        Target target;
        if (custom) {
            if (box.w < 24 || box.h < 16)
                continue;
            target.offer = std::move(offer);
            // Picking up a tiled window makes the others fill its place: a band stays put while they move.
            target.zone = target.offer.screen ? m_still.try_emplace(target.offer.dropzoneId, box).first->second : box;
        } else {
            const double width = std::min(box.w - 16, 480.);
            const double height = std::max(44., double(fontSize() + 30));
            if (width < 150 || box.h < height + 16)
                continue;
            target.offer = std::move(offer);
            target.zone = {box.x + (box.w - width) / 2, box.y + 10, width, height};
        }
        // Only hide a target when all three horizontal sample points are occluded by unrelated windows,
        // so a small floating overlay sitting on the center pixel cannot erase the drop area.
        constexpr auto HIT_FLAGS =
            Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING;
        const double midY = target.zone.y + target.zone.h / 2.;
        const std::array<Vector2D, 3> probes = {
            Vector2D{target.zone.x + target.zone.w * 0.25, midY},
            Vector2D{target.zone.x + target.zone.w * 0.50, midY},
            Vector2D{target.zone.x + target.zone.w * 0.75, midY},
        };
        const bool visible =
            target.offer.screen || std::ranges::any_of(probes, [&](const Vector2D &pt) {
                const auto covering = Desktop::viewState()->hitTest().windowAt(pt, HIT_FLAGS, w);
                return !covering || std::ranges::find(target.offer.members, covering) != target.offer.members.end();
            });
        if (!visible)
            continue;
        target.hovered = target.zone.containsPoint(pos) &&
                         (target.offer.screen || !under ||
                          std::ranges::find(target.offer.members, under) != target.offer.members.end());
        if (custom) {
            target.text = target.offer.refusal.empty() ? target.offer.label : target.offer.refusal;
        } else {
            const std::string face = faceName(target.offer.side, target.offer.name);
            target.text = target.offer.refusal.empty() ? "Drop to add to " + face : face + ": " + target.offer.refusal;
            if (target.hovered && target.offer.refusal.empty()) {
                target.preview = box;
                if (target.offer.vertical) {
                    target.preview.h = box.h / (target.offer.count + 1);
                    target.preview.y += box.h - target.preview.h;
                } else {
                    target.preview.w = box.w / (target.offer.count + 1);
                    target.preview.x += box.w - target.preview.w;
                }
            }
        }
        result.push_back(std::move(target));
    }
    return result;
}
void CardDrop::clear() {
    for (const auto &t : m_targets) {
        g_pHyprRenderer->damageBox(t.offer.box.copy().expand(4));
        g_pHyprRenderer->damageBox(t.zone.copy().expand(4));
    }
    m_targets.clear();
    m_seen.reset();
}
void CardDrop::refresh() {
    const auto w = dragged();
    if (!w) {
        m_cancelled.reset();
        m_dragButton.reset();
        m_still.clear();
        if (!m_targets.empty())
            clear();
        return;
    }
    auto next = targets(w);
    const auto same = [](const Target &a, const Target &b) {
        return a.offer.id == b.offer.id && a.offer.side == b.offer.side &&
               a.offer.dropzoneId == b.offer.dropzoneId && a.offer.box == b.offer.box &&
               a.zone == b.zone && a.preview == b.preview && a.text == b.text && a.hovered == b.hovered;
    };
    if (std::ranges::equal(next, m_targets, same))
        return;
    for (const auto &t : m_targets) {
        g_pHyprRenderer->damageBox(t.offer.box.copy().expand(4));
        g_pHyprRenderer->damageBox(t.zone.copy().expand(4));
    }
    for (const auto &t : next) {
        g_pHyprRenderer->damageBox(t.offer.box.copy().expand(4));
        g_pHyprRenderer->damageBox(t.zone.copy().expand(4));
    }
    m_targets = std::move(next);
}
void CardDrop::paint(Render::CRenderContext &ctx) {
    const auto monitor = ctx.m_data.pMonitor.lock();
    if (!monitor || blocked())
        return;
    static auto active = CConfigValue<Config::IComplexConfigValue>("general:col.active_border");
    static auto inactive = CConfigValue<Config::IComplexConfigValue>("general:col.inactive_border");
    static auto font = CConfigValue<Config::STRING>("group:groupbar:font_family");
    static auto textColor = CConfigValue<Config::INTEGER>("group:groupbar:text_color");
    const auto color = CHyprColor(*textColor).stripA();
    const auto linear = [](double c) { return c <= .04045 ? c / 12.92 : std::pow((c + .055) / 1.055, 2.4); };
    const double luminance = .2126 * linear(color.r) + .7152 * linear(color.g) + .0722 * linear(color.b);
    const double scale = monitor->m_scale;
    const auto local = [&](CBox b) { return b.translate(-monitor->m_position).scale(scale).round(); };
    const auto activeGrad = *static_cast<Config::CGradientValueData *>(active.ptr());
    const auto accentColor = activeGrad.m_colors.empty() ? CHyprColor(0xffffffff) : activeGrad.m_colors.front();
    for (const auto &t : m_targets) {
        if (!t.zone.overlaps(monitor->logicalBox()))
            continue;
        Paint p;
        const bool custom = !t.offer.dropzoneId.empty();
        const bool allowed = t.offer.refusal.empty();
        p.zone = local(t.zone);
        p.preview = t.preview.empty() ? CBox{} : local(t.preview);
        p.round = std::lround(8 * scale);
        p.borderSize = std::max(2, static_cast<int>(std::lround((t.hovered ? 3. : 2.) * scale)));
        p.border = *static_cast<Config::CGradientValueData *>((t.hovered ? active : inactive).ptr());
        // Honor the groupbar foreground and retain at least 4.5:1 contrast.
        p.fill = luminance > .179 ? CHyprColor(0xff000000) : CHyprColor(0xffffffff);
        p.tint = accentColor.modifyA(.26F);
        if (allowed && (t.hovered || custom)) {
            p.hasZoneWash = true;
            p.zoneWash = accentColor.modifyA(t.hovered ? .34F : .14F);
        }
        const auto key = std::format("{}:{}:{}:{}:{}", t.text, scale, fontSize(), *textColor, *font);
        if (m_textures.size() > 24)
            m_textures.clear();
        auto &texture = m_textures[key];
        if (!texture)
            texture = g_pHyprRenderer->renderText(t.text, color, std::lround(fontSize() * scale), false, *font);
        p.text = texture;
        if (texture) {
            const double fitX = (p.zone.w - 20 * scale) / std::max(1., texture->m_size.x);
            const double fitY = (p.zone.h - 10 * scale) / std::max(1., texture->m_size.y);
            const auto size = texture->m_size * std::min({1., fitX, fitY});
            p.textBox = CBox{p.zone.pos() + (p.zone.size() - size) / 2., size}.round();
        }
        (ctx.m_currentPass ? ctx.m_currentPass : &ctx.m_pass)->add(makeUnique<DropPass>(std::move(p)));
    }
}
std::string CardDrop::status() const {
    std::string json = "[";
    for (const auto &t : m_targets) {
        if (json.size() > 1)
            json += ',';
        if (!t.offer.dropzoneId.empty()) {
            json +=
                std::format("{{\"dropzone\":{},\"zone\":[{},{},{},{}],\"hovered\":{},\"allowed\":{}}}",
                            detail::quote(t.offer.dropzoneId), detail::jsonNumber(t.zone.x),
                            detail::jsonNumber(t.zone.y), detail::jsonNumber(t.zone.w), detail::jsonNumber(t.zone.h),
                            t.hovered ? "true" : "false", t.offer.refusal.empty() ? "true" : "false");
        } else {
            json += std::format("{{\"id\":{},\"side\":{},\"zone\":[{},{},{},{}],\"hovered\":{},\"allowed\":{}}}",
                                t.offer.id, t.offer.cover ? "null" : std::to_string(t.offer.listed),
                                detail::jsonNumber(t.zone.x), detail::jsonNumber(t.zone.y),
                                detail::jsonNumber(t.zone.w), detail::jsonNumber(t.zone.h),
                                t.hovered ? "true" : "false", t.offer.refusal.empty() ? "true" : "false");
        }
    }
    return json + ']';
}
} // namespace Hyprflip
