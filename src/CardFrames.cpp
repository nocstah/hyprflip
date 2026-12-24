// SPDX-License-Identifier: MIT
#include "CardFrames.hpp"
#include "ControllerUtil.hpp"
#include "FloatingCards.hpp"
#include "Reveal.hpp"
#include <algorithm>
#include <cmath>
#include <format>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/View.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowGroupMembership.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/protocols/core/DataDevice.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/decorations/CHyprGroupBarDecoration.hpp>
#include <hyprland/src/render/pass/PassElement.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <linux/input-event-codes.h>

namespace Hyprflip {
namespace {
using namespace Desktop::View;
constexpr auto HEADER_NAME = "Hyprflip card header";
// The accent ring sits just outside the card's window borders.
constexpr int RING_GAP = 2, RING_MAX = 4, DAMAGE_MARGIN = RING_GAP + RING_MAX + 2;
bool shown(PHLWINDOW w) {
    return w && w->mapped() && !w->isHidden() && w->m_workspace && w->m_workspace->visible() &&
           w->presentation().alpha(WINDOW_ALPHA_LAYOUT)->value() > .01F &&
           !Fullscreen::controller()->hasFullscreen(w->m_workspace);
}
bool busy() {
    const auto grab = g_pSeatManager->m_seatGrab;
    return g_pSessionLockManager->isSessionLocked() || (grab && (grab->m_keyboard || grab->m_pointer)) ||
           PROTO::data->dndActive() || g_pInputManager->isConstrained() || g_pInputManager->hasHeldButtons();
}
int fontSize() {
    static auto value = CConfigValue<Config::INTEGER>("group:groupbar:font_size");
    return std::clamp<int>(*value, 11, 24);
}
double luminance(CHyprColor color) {
    const auto linear = [](double c) { return c <= .04045 ? c / 12.92 : std::pow((c + .055) / 1.055, 2.4); };
    return .2126 * linear(color.r) + .7152 * linear(color.g) + .0722 * linear(color.b);
}
double contrast(CHyprColor a, CHyprColor b) {
    const auto x = luminance(a), y = luminance(b);
    return (std::max(x, y) + .05) / (std::min(x, y) + .05);
}
CHyprColor controlFill(CHyprColor text) {
    auto dark = CHyprColor(0xff202329), light = CHyprColor(0xfff4f5f7);
    auto fill = contrast(text, dark) > contrast(text, light) ? dark : light;
    if (contrast(text, fill) < 4.5)
        fill = luminance(text) > .179 ? CHyprColor(0xff000000) : CHyprColor(0xffffffff);
    return fill;
}
// A genuine groupbar subclass keeps native group cleanup/type expectations.
// It reserves the compact header; the common renderer paints all card kinds.
class FrameGroupBar final : public CHyprGroupBarDecoration {
  public:
    explicit FrameGroupBar(PHLWINDOW w) : CHyprGroupBarDecoration(w), window(w) {}
    SDecorationPositioningInfo getPositioningInfo() override {
        const double height =
            window && !Fullscreen::controller()->isFullscreen(window.lock()) ? CardFrames::headerHeight() : 0;
        return {.policy = DECORATION_POSITION_STICKY,
                .edges = DECORATION_EDGE_TOP,
                .priority = 3,
                .desiredExtents = {{0., height}, {}},
                .reserved = true};
    }
    void draw(Render::CRenderContext &, PHLMONITOR, const float &, const Render::SWindowRenderPresentation &) override {
        const double height = getPositioningInfo().desiredExtents.topLeft.y;
        if (height != previousHeight) {
            previousHeight = height;
            g_pDecorationPositioner->repositionDeco(this);
        }
    }
    bool onInputOnDeco(eInputType, const Vector2D &, std::any) override { return false; }
    uint64_t getDecorationFlags() override { return 0; }
    std::string getDisplayName() override { return HEADER_NAME; }
    PHLWINDOWREF window;
    double previousHeight = -1;
};
struct PaintData {
    bool frame = false;
    CBox box, label, button, labelText, buttonText, focusPane, ring;
    std::vector<CBox> dividers;
    CHyprColor dividerColor;
    Config::CGradientValueData border, ringColor;
    int ringWidth = 0, ringRound = 0;
    CHyprColor fill, buttonFill;
    SP<Render::ITexture> labelTexture, buttonTexture;
    float alpha = 1;
    int width = 2, round = 0, controlRound = 0, controlInset = 1;
    float roundingPower = 2;
    int focusWidth = 0, focusRound = 0;
};
// All data is owned by the pass. No controller, provider or window pointers can
// become dangling between pass collection and execution. Purge before dlclose.
class CardFramePass final : public IPassElement {
  public:
    explicit CardFramePass(PaintData data, CBox bounds) : data(std::move(data)), bounds(bounds) {}
    std::vector<UP<IPassElement>> draw(Render::CRenderContext &ctx) override {
        auto &gl = Render::GL::g_pHyprOpenGL;
        if (!gl)
            return {};
        for (const auto &divider : data.dividers)
            gl->renderRect(ctx, divider, data.dividerColor.modifyA(data.dividerColor.a * data.alpha), {});
        if (!data.ring.empty())
            gl->renderBorder(ctx, data.ring, data.ringColor,
                             {.round = data.ringRound,
                              .roundingPower = data.roundingPower,
                              .borderSize = data.ringWidth,
                              .a = data.alpha});
        if (!data.frame)
            return {};
        if (!data.focusPane.empty() && data.focusWidth)
            gl->renderBorder(ctx, data.focusPane, data.border,
                             {.round = data.focusRound,
                              .roundingPower = data.roundingPower,
                              .borderSize = data.focusWidth,
                              .a = data.alpha});
        gl->renderBorder(
            ctx, data.box, data.border,
            {.round = data.round, .roundingPower = data.roundingPower, .borderSize = data.width, .a = data.alpha});
        const auto control = [&](const CBox &box, CHyprColor fill) {
            Render::GL::CHyprOpenGLImpl::SRectRenderData rectData{};
            rectData.round = data.controlRound;
            gl->renderRect(ctx, box, fill.modifyA(fill.a * data.alpha), rectData);
            gl->renderBorder(
                ctx, box.copy().expand(-data.controlInset), data.border,
                {.round = std::max(0, data.controlRound - data.controlInset), .borderSize = 1, .a = data.alpha});
        };
        if (!data.label.empty())
            control(data.label, data.fill);
        control(data.button, data.buttonFill);
        Render::GL::CHyprOpenGLImpl::STextureRenderData textureData{};
        textureData.a = data.alpha;
        if (data.labelTexture && !data.label.empty())
            gl->renderTexture(ctx, data.labelTexture, data.labelText, textureData);
        if (data.buttonTexture)
            gl->renderTexture(ctx, data.buttonTexture, data.buttonText, textureData);
        return {};
    }
    bool needsLiveBlur(Render::CRenderContext &) override { return false; }
    bool needsPrecomputeBlur(Render::CRenderContext &) override { return false; }
    const char *passName() override { return "HyprflipCardFramePass"; }
    ePassElementType type() override { return EK_CUSTOM; }
    std::optional<CBox> boundingBox(Render::CRenderContext &) override { return bounds; }
    bool disableSimplification(Render::CRenderContext &) override { return true; }
    PaintData data;
    CBox bounds;
};
} // namespace

double CardFrames::headerHeight() { return fontSize() + 16; }
CardFrames::CardFrames(Source source, Activate activate)
    : m_source(std::move(source)), m_activate(std::move(activate)) {
    auto &e = Event::bus()->m_events;
    m_listeners.emplace_back(e.render.pre.listen([this](PHLMONITOR) { refresh(false, true); }));
    m_listeners.emplace_back(
        e.render.stage.listen([this](const Event::SRenderStageEvent &event) { this->stage(event); }));
    m_listeners.emplace_back(e.input.mouse.move.listen([this](Vector2D pos, Event::SCallbackInfo &) {
        if (m_pressed && pos.distance(m_pressPosition) > 5)
            m_dragged = true;
        if (!m_hasFrames && !m_hovered)
            return;
        const auto over = busy() ? std::nullopt : hit(pos);
        if (over != m_hovered) {
            m_hovered = over;
            refresh();
        }
    }));
    m_listeners.emplace_back(e.config.reloaded.listen([this]() {
        if (!m_textures.empty() && g_pHyprRenderer && g_pHyprRenderer->glBackend())
            g_pHyprRenderer->glBackend()->makeEGLCurrent();
        m_textures.clear();
        refresh(true);
    }));
    m_listeners.emplace_back(e.window.active.listen([this](PHLWINDOW, Desktop::eFocusReason) { refresh(); }));
    m_listeners.emplace_back(e.window.close.listen([this](PHLWINDOW) {
        clearInput();
        refresh();
    }));
    m_listeners.emplace_back(e.workspace.active.listen([this](PHLWORKSPACE) {
        clearInput();
        refresh();
    }));
    m_listeners.emplace_back(g_pSessionLockManager->m_events.lock.listen([this]() {
        clearInput();
        refresh();
    }));
}
CardFrames::~CardFrames() {
    m_listeners.clear();
    if (g_pHyprRenderer) {
        auto &ctx = g_pHyprRenderer->context();
        ctx.m_pass.removeAllOfType("HyprflipCardFramePass");
        if (ctx.m_currentPass && ctx.m_currentPass != &ctx.m_pass)
            ctx.m_currentPass->removeAllOfType("HyprflipCardFramePass");
    }
    nativeHeaders({});
    if (g_pHyprRenderer) {
        for (const auto &[_, previous] : m_last)
            g_pHyprRenderer->damageBox(previous.box.copy().expand(DAMAGE_MARGIN));
        if (g_pHyprRenderer->glBackend())
            g_pHyprRenderer->glBackend()->makeEGLCurrent();
    }
    m_textures.clear();
}
void CardFrames::nativeHeaders(const std::vector<PHLWINDOWREF> &windows) {
    auto all = Desktop::windowState()->windows();
    for (const auto &ref : m_headerWindows)
        if (auto w = ref.lock(); w && std::ranges::find(all, w) == all.end())
            all.push_back(w);
    for (const auto &w : all) {
        auto current = w->presentation().decoration(DECORATION_GROUPBAR);
        const bool ours = current && current->getDisplayName() == HEADER_NAME;
        const bool wanted = w->mapped() && w->grouping().group() && std::ranges::find(windows, w) != windows.end();
        if (ours == wanted)
            continue;
        if (current) {
            w->presentation().removeDecoration(current.get());
            if (!w->mapped() || w->isHidden())
                g_pDecorationPositioner->uncacheDecoration(current.get());
        }
        if (wanted) {
            w->presentation().addDecoration(makeShared<FrameGroupBar>(w));
            if (std::ranges::find(m_headerWindows, w) == m_headerWindows.end())
                m_headerWindows.push_back(w);
        } else if (w->grouping().group() && w->mapped())
            w->presentation().addDecoration(makeShared<CHyprGroupBarDecoration>(w));
        w->presentation().updateDecorations();
    }
    std::erase_if(m_headerWindows, [](const auto &w) {
        if (!w)
            return true;
        const auto deco = w->presentation().decoration(DECORATION_GROUPBAR);
        return !deco || deco->getDisplayName() != HEADER_NAME;
    });
}
std::vector<CardFrames::Layout> CardFrames::layouts() const {
    std::vector<Layout> result;
    if (g_pSessionLockManager->isSessionLocked())
        return result;
    for (auto view : m_source()) {
        Layout layout;
        layout.view = std::move(view);
        if (std::ranges::any_of(layout.view.windows, [](const auto &ref) {
                auto w = ref.lock();
                return w && w->mapped() && Fullscreen::controller()->isFullscreen(w);
            })) {
            // Fullscreen cards have no frame or ring: only a divider wherever
            // two visible panes meet.
            if (!layout.view.divider || layout.view.animating)
                continue;
            std::vector<CBox> panes;
            for (const auto &ref : layout.view.windows) {
                auto w = ref.lock();
                if (!w || !w->mapped() || w->isHidden() || !w->m_workspace || !w->m_workspace->visible() ||
                    w->presentation().alpha(WINDOW_ALPHA_LAYOUT)->value() <= .01F)
                    continue;
                auto box = w->geometricBox(IGeometric::GEOMETRIC_CURRENT).translate(w->presentation().floatingOffset());
                if (!(w->m_state & WINDOW_STATE_PINNED))
                    box.translate(w->m_workspace->m_renderOffset->value());
                panes.push_back(box);
                layout.anchor = w;
            }
            const double thickness = layout.view.dividerWidth;
            const auto between = [thickness](const CBox &a, const CBox &b, bool vertical) -> std::optional<CBox> {
                const double end = vertical ? a.y + a.h : a.x + a.w, start = vertical ? b.y : b.x;
                const double low = vertical ? std::max(a.x, b.x) : std::max(a.y, b.y);
                const double high = vertical ? std::min(a.x + a.w, b.x + b.w) : std::min(a.y + a.h, b.y + b.h);
                if (start < end - .5 || start - end > thickness + 1 || high - low < 1)
                    return {};
                const double width = std::max(thickness, start - end);
                return vertical ? CBox{low, end, high - low, width} : CBox{end, low, width, high - low};
            };
            for (const auto &a : panes)
                for (const auto &b : panes)
                    for (bool vertical : {false, true})
                        if (auto divider = &a != &b ? between(a, b, vertical) : std::nullopt)
                            layout.dividers.push_back(*divider);
            if (layout.dividers.empty())
                continue;
            layout.box = layout.dividers.front();
            for (const auto &divider : layout.dividers) {
                const double x = std::min(layout.box.x, divider.x), y = std::min(layout.box.y, divider.y);
                layout.box = {x, y, std::max(layout.box.x + layout.box.w, divider.x + divider.w) - x,
                              std::max(layout.box.y + layout.box.h, divider.y + divider.h) - y};
            }
            layout.alpha = layout.anchor->m_workspace->m_alpha->value();
            result.push_back(std::move(layout));
            continue;
        }
        if (!layout.view.frame && !layout.view.ring)
            continue;
        bool any = false;
        for (const auto &w : Desktop::windowState()->windows()) {
            if (!shown(w) || std::ranges::find(layout.view.windows, w) == layout.view.windows.end())
                continue;
            auto box =
                detail::windowDrawnBox(w, Reveal::steady(w) ? IGeometric::GEOMETRIC_GOAL : IGeometric::GEOMETRIC_CURRENT);
            box.translate(w->presentation().floatingOffset());
            if (w->m_workspace && !(w->m_state & WINDOW_STATE_PINNED))
                box.translate(w->m_workspace->m_renderOffset->value());
            if (!any)
                layout.box = box;
            else {
                const double x = std::min(layout.box.x, box.x), y = std::min(layout.box.y, box.y);
                layout.box = {x, y, std::max(layout.box.x + layout.box.w, box.x + box.w) - x,
                              std::max(layout.box.y + layout.box.h, box.y + box.h) - y};
            }
            layout.anchor = w;
            any = true;
        }
        if (!any)
            continue;
        layout.focused =
            std::ranges::find(layout.view.windows, Desktop::focusState()->window()) != layout.view.windows.end();
        layout.alpha =
            layout.anchor->m_workspace->m_alpha->value() *
            (Reveal::steady(layout.anchor.lock()) ? 1.F
                                                  : layout.anchor->presentation().alpha(WINDOW_ALPHA_FADE)->value());
        // Native groups use group-wide border colors. On multi-app faces, keep
        // the actual keyboard recipient distinct using the normal focus color.
        const auto focused = Desktop::focusState()->window();
        // Hyprland renders the focused tiled window after every other tiled
        // window, regardless of window-state order. Insert the frame after it
        // so its group border cannot overwrite the pane's focus outline.
        if (layout.focused && focused && !focused->isFloating() && shown(focused))
            layout.anchor = focused;
        if (!layout.view.frame) {
            result.push_back(std::move(layout));
            continue;
        }
        if (layout.focused && focused && focused->grouping().group() && !layout.view.animating &&
            (layout.view.unfolded || layout.view.count[layout.view.active] > 1)) {
            layout.focusPane = focused->geometricBox(IGeometric::GEOMETRIC_CURRENT)
                                   .translate(focused->presentation().floatingOffset());
            if (!(focused->m_state & WINDOW_STATE_PINNED) && focused->m_workspace)
                layout.focusPane.translate(focused->m_workspace->m_renderOffset->value());
            layout.focusWidth = focused->presentation().borderSize();
            layout.focusRound = focused->presentation().rounding();
        }
        const auto height = headerHeight();
        layout.box.y -= height;
        layout.box.h += height;
        const double controlHeight = height - 4;
        const double buttonWidth = std::min(layout.box.w - 8, fontSize() * 4.0 + 24);
        if (buttonWidth < 38 || layout.box.h < height + 12)
            continue;
        layout.button = {layout.box.x + layout.box.w - buttonWidth - 4, layout.box.y, buttonWidth, controlHeight};
        layout.text = layout.view.unfolded ? (layout.view.faces > 2 ? "All faces" : "Both sides")
                                           : faceName(layout.view.active, layout.view.names[layout.view.active]);
        if (!layout.view.unfolded && layout.view.faces > 2)
            layout.text += " of " + std::to_string(layout.view.faces);
        unsigned count = layout.view.count[layout.view.active];
        if (layout.view.unfolded) {
            count = 0;
            for (unsigned f = 0; f < layout.view.faces; ++f)
                count += layout.view.count[f];
        }
        const auto longText = layout.text + " · " + std::to_string(count) + (count == 1 ? " app" : " apps");
        double labelWidth = longText.size() * fontSize() * .64 + 20;
        if (labelWidth + buttonWidth + 24 <= layout.box.w)
            layout.text = longText;
        else
            labelWidth = layout.text.size() * fontSize() * .64 + 20;
        if (labelWidth + buttonWidth + 24 <= layout.box.w)
            layout.label = {layout.box.x + 8, layout.box.y, labelWidth, controlHeight};
        result.push_back(std::move(layout));
    }
    return result;
}
void CardFrames::refresh(bool force, bool fromRenderPre) {
    auto currentLayouts = layouts();
    bool hasFrames = false;
    std::map<uint64_t, DamageState> next;
    for (const auto &layout : currentLayouts) {
        hasFrames |= layout.view.frame;
        next[layout.view.id] = {
            layout.box,
            layout.focusPane,
            layout.text,
            layout.focused,
            m_hovered == layout.view.id,
            m_pressed == layout.view.id,
            layout.view.frame,
            layout.dividers.empty()
                ? (layout.view.ring ? std::optional(layout.view.ring->getAsHex()) : std::nullopt)
                : (layout.view.divider ? std::optional(layout.view.divider->getAsHex()) : std::nullopt),
            layout.alpha};
    }
    m_hasFrames = hasFrames;
    for (const auto &[id, previous] : m_last) {
        const auto current = next.find(id);
        if (force || current == next.end() || current->second != previous)
            g_pHyprRenderer->damageBox(previous.box.copy().expand(DAMAGE_MARGIN));
    }
    for (const auto &[id, current] : next) {
        const auto previous = m_last.find(id);
        if (force || previous == m_last.end() || previous->second != current)
            g_pHyprRenderer->damageBox(current.box.copy().expand(DAMAGE_MARGIN));
    }
    m_last = std::move(next);
    if (fromRenderPre) {
        m_layouts = std::move(currentLayouts);
        m_layoutsFresh = true;
    } else {
        m_layoutsFresh = false;
    }
}
void CardFrames::capture(const std::function<void()> &snapshots) {
    // Outside the monitor's own pass, the post-window stage still fires for each snapshot.
    m_layouts = layouts();
    m_layoutsFresh = false;
    m_rendered.clear();
    m_rendering = true;
    snapshots();
    m_rendering = false;
}
void CardFrames::stage(const Event::SRenderStageEvent &event) {
    if (event.stage == RENDER_PRE_WINDOWS) {
        if (!std::exchange(m_layoutsFresh, false))
            m_layouts = layouts();
        m_rendered.clear();
        m_rendering = true;
    } else if (event.stage == RENDER_POST_WINDOWS) {
        // Fullscreen windows render in their own order; draw dividers on top.
        if (m_rendering && event.context)
            for (const auto &layout : m_layouts)
                if (!layout.dividers.empty() && m_rendered.insert(layout.view.id).second)
                    paint(event.context->get(), layout);
        m_rendering = false;
    } else if (event.stage == RENDER_POST_WINDOW && m_rendering && event.context) {
        auto &ctx = event.context->get();
        const auto window = ctx.m_data.currentWindow.lock();
        for (const auto &layout : m_layouts)
            if (layout.dividers.empty() && layout.anchor == window && m_rendered.insert(layout.view.id).second)
                paint(ctx, layout);
    }
}
void CardFrames::paint(Render::CRenderContext &ctx, const Layout &layout) {
    const auto monitor = ctx.m_data.pMonitor.lock();
    if (!monitor || !layout.anchor)
        return;
    auto *pass = ctx.m_currentPass ? ctx.m_currentPass : &ctx.m_pass;
    static auto active = CConfigValue<Config::IComplexConfigValue>("general:col.active_border");
    static auto inactive = CConfigValue<Config::IComplexConfigValue>("general:col.inactive_border");
    static auto width = CConfigValue<Config::INTEGER>("general:border_size");
    static auto textColor = CConfigValue<Config::INTEGER>("group:groupbar:text_color");
    static auto font = CConfigValue<Config::STRING>("group:groupbar:font_family");
    const auto color = CHyprColor(*textColor).stripA();
    const auto fill = controlFill(color);
    const auto scale = monitor->m_scale;
    const auto local = [&](CBox box) { return box.translate(-monitor->m_position).scale(scale).round(); };
    PaintData data;
    data.frame = layout.view.frame;
    data.roundingPower = layout.anchor->presentation().roundingPower();
    data.alpha = layout.alpha;
    if (!layout.dividers.empty()) {
        const auto bounds = layout.box.copy().translate(-monitor->m_position);
        if (!CBox{{}, monitor->m_size}.intersection(bounds).size().x)
            return;
        for (const auto &divider : layout.dividers)
            data.dividers.push_back(local(divider));
        data.dividerColor = *layout.view.divider;
        data.frame = false;
        pass->add(makeUnique<CardFramePass>(std::move(data), bounds.copy().expand(DAMAGE_MARGIN)));
        return;
    }
    if (layout.view.ring) {
        // Full strength on the focused card, quieter elsewhere, so the ring
        // marks card membership without competing with the focus border.
        data.ringColor = Config::CGradientValueData(layout.view.ring->modifyA(layout.focused ? 1.F : .55F));
        data.ringWidth = std::clamp<int>(*width, 2, RING_MAX);
        data.ring = local(layout.box.copy().expand(RING_GAP));
        data.ringRound = std::lround(
            (layout.anchor->presentation().rounding() + layout.anchor->presentation().borderSize() + RING_GAP) * scale);
    }
    if (!data.frame) {
        pass->add(makeUnique<CardFramePass>(std::move(data),
                                            layout.box.copy().expand(DAMAGE_MARGIN).translate(-monitor->m_position)));
        return;
    }
    data.width = std::clamp<int>(*width + 1, 2, 6);
    data.round = std::lround(std::max(0.F, layout.anchor->presentation().rounding() +
                                               layout.anchor->presentation().borderSize() - data.width) *
                             scale);
    data.controlRound = std::lround(std::min(6. * scale, double(data.round)));
    data.controlInset = std::lround(scale);
    data.box = local(layout.box.copy().expand(-data.width));
    data.border = *static_cast<Config::CGradientValueData *>((layout.focused ? active : inactive).ptr());
    data.label = layout.label.empty() ? CBox{} : local(layout.label);
    data.button = local(layout.button);
    data.focusPane = layout.focusPane.empty() ? CBox{} : local(layout.focusPane);
    data.focusWidth = layout.focusWidth;
    data.focusRound = std::lround(layout.focusRound * scale);
    data.fill = fill;
    data.buttonFill = fill;
    if (m_hovered == layout.view.id || m_pressed == layout.view.id) {
        float weight = m_pressed == layout.view.id ? .22F : .15F;
        const auto mix = [&](float w) {
            return CHyprColor(fill.r * (1 - w) + color.r * w, fill.g * (1 - w) + color.g * w,
                              fill.b * (1 - w) + color.b * w, 1.F);
        };
        while (weight > .005F && contrast(color, mix(weight)) < 4.5)
            weight *= .5F;
        data.buttonFill = mix(weight);
    }
    const auto text = [&](const std::string &value, CBox box, CBox &out) {
        const auto key = value + std::format("/{}/{}/{}/{}", fontSize(), scale, color.getAsHex(), *font);
        auto it = m_textures.find(key);
        if (it == m_textures.end()) {
            if (m_textures.size() > 64)
                m_textures.clear();
            it = m_textures
                     .emplace(key,
                              g_pHyprRenderer->renderText(value, color, std::lround(fontSize() * scale), false, *font))
                     .first;
        }
        if (it->second) {
            auto size = it->second->m_size;
            const double fit = std::min(
                1., std::min((box.w - 12 * scale) / std::max(1., size.x), (box.h - 4 * scale) / std::max(1., size.y)));
            size *= std::max(.1, fit);
            out = CBox{box.pos() + (box.size() - size) / 2, size}.round();
        }
        return it->second;
    };
    if (!data.label.empty())
        data.labelTexture = text(layout.text, data.label, data.labelText);
    data.buttonTexture = text(layout.view.unfolded ? "Fold" : "Flip", data.button, data.buttonText);
    pass->add(makeUnique<CardFramePass>(std::move(data),
                                        layout.box.copy().expand(DAMAGE_MARGIN).translate(-monitor->m_position)));
}
std::optional<uint64_t> CardFrames::hit(Vector2D pos) const {
    if (!m_hasFrames)
        return {};
    // Layer menus, popups and locks retain priority over compositor controls.
    const auto surface = CWLSurface::fromResource(g_pSeatManager->m_state.pointerFocus.lock());
    const auto view = surface ? surface->view() : nullptr;
    if (view && (view->type() == VIEW_TYPE_LAYER_SURFACE || view->type() == VIEW_TYPE_POPUP ||
                 view->type() == VIEW_TYPE_LOCK_SCREEN)) {
        const auto box = view->logicalBox();
        if (box && box->containsPoint(pos))
            return {};
    }
    auto candidates = layouts();
    for (auto it = candidates.rbegin(); it != candidates.rend(); ++it) {
        if (!it->view.frame || it->button.empty() || !it->button.containsPoint(pos))
            continue;
        const auto anchor = it->anchor.lock();
        if (!anchor)
            continue;
        // A later floating window must be able to cover the card's controls.
        bool above = false;
        for (const auto &w : Desktop::windowState()->windows()) {
            if (w == anchor) {
                above = true;
                continue;
            }
            const bool focusedTileAbove = !anchor->isFloating() && w == Desktop::focusState()->window();
            if ((!above && !(w->isFloating() && !anchor->isFloating()) && !focusedTileAbove) || !shown(w) ||
                std::ranges::find(it->view.windows, w) != it->view.windows.end())
                continue;
            auto box = w->getFullWindowBoundingBox();
            if (w->m_workspace && !(w->m_state & WINDOW_STATE_PINNED))
                box.translate(w->m_workspace->m_renderOffset->value());
            if (box.containsPoint(pos))
                return {};
        }
        return it->view.id;
    }
    return {};
}
bool CardFrames::button(const IPointer::SButtonEvent &event, Event::SCallbackInfo &info) {
    if (event.button != BTN_LEFT)
        return false;
    if (event.state == WL_POINTER_BUTTON_STATE_RELEASED && m_eatRelease) {
        const auto pressed = m_pressed;
        m_pressed.reset();
        m_eatRelease = false;
        info.cancelled = true;
        const auto over = hit(g_pInputManager->getMouseCoordsInternal());
        if (pressed && !m_dragged && over == pressed && !busy() && !bool(g_pInputManager->getModsFromAllKBs()))
            m_activate(*pressed);
        refresh();
        return true;
    }
    if (info.cancelled || event.state != WL_POINTER_BUTTON_STATE_PRESSED || busy() ||
        bool(g_pInputManager->getModsFromAllKBs()))
        return false;
    const auto pos = g_pInputManager->getMouseCoordsInternal();
    if (const auto over = hit(pos)) {
        m_pressed = over;
        m_eatRelease = true;
        m_pressPosition = pos;
        m_dragged = false;
        info.cancelled = true;
        refresh();
        return true;
    }
    return false;
}
void CardFrames::clearInput() {
    m_pressed.reset();
    m_hovered.reset();
    m_dragged = true;
}
std::string CardFrames::status() {
    std::string result = "[";
    for (const auto &layout : layouts()) {
        if (!layout.view.frame || !layout.dividers.empty())
            continue;
        if (result.size() > 1)
            result += ',';
        result += std::format(
            "{{\"id\":{},\"box\":[{},{},{},{}],\"button\":[{},{},{},{}],\"active\":{},\"unfolded\":{}}}",
            layout.view.id, layout.box.x, layout.box.y, layout.box.w, layout.box.h, layout.button.x, layout.button.y,
            layout.button.w, layout.button.h, layout.view.reported, layout.view.unfolded ? "true" : "false");
    }
    return result + ']';
}
std::string CardFrames::dividers() {
    std::string result = "[";
    for (const auto &layout : layouts())
        for (const auto &box : layout.dividers) {
            if (result.size() > 1)
                result += ',';
            result += std::format("{{\"id\":{},\"box\":[{},{},{},{}],\"color\":\"#{:06X}\"}}", layout.view.id, box.x,
                                  box.y, box.w, box.h, layout.view.divider->getAsHex() & 0xffffff);
        }
    return result + ']';
}
std::string CardFrames::rings() {
    std::string result = "[";
    for (const auto &layout : layouts()) {
        if (!layout.view.ring || !layout.dividers.empty())
            continue;
        if (result.size() > 1)
            result += ',';
        const auto box = layout.box.copy().expand(RING_GAP);
        result += std::format("{{\"id\":{},\"box\":[{},{},{},{}],\"color\":\"#{:06X}\",\"focused\":{}}}",
                              layout.view.id, box.x, box.y, box.w, box.h, layout.view.ring->getAsHex() & 0xffffff,
                              layout.focused ? "true" : "false");
    }
    return result + ']';
}
} // namespace Hyprflip
