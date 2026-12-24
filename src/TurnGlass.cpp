#include "TurnGlass.hpp"
#include <algorithm>
#include <cmath>
#include <hyprland/src/config/ConfigManager.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/decorations/CHyprDropShadowDecoration.hpp>
#include <hyprland/src/render/gl/GLFramebuffer.hpp>
#include <hyprland/src/render/pass/PassElement.hpp>
#include <utility>

namespace Hyprflip {
namespace {
constexpr const char *PASS_NAME = "HyprflipTurnGlassPass";
constexpr const char *HYPRGLASS_PASS_NAME = "CGlassPassElement";
constexpr const char *HYPRGLASS_NAME = "HyprGlass";

// A step in the scene's own pass, between what lies behind a window and the
// window. It owns all it needs; no window or controller can dangle until then.
class TurnGlassPass final : public IPassElement {
  public:
    explicit TurnGlassPass(std::function<void(Render::CRenderContext &)> step) : m_step(std::move(step)) {}
    std::vector<UP<IPassElement>> draw(Render::CRenderContext &ctx) override {
        m_step(ctx);
        return {};
    }
    bool needsLiveBlur(Render::CRenderContext &) override { return false; }
    bool needsPrecomputeBlur(Render::CRenderContext &) override { return false; }
    const char *passName() override { return PASS_NAME; }
    ePassElementType type() override { return EK_CUSTOM; }
    bool undiscardable(Render::CRenderContext &) override { return true; }

  private:
    std::function<void(Render::CRenderContext &)> m_step;
};

GLuint framebufferID(const SP<Render::IFramebuffer> &buffer) {
    auto *gl = dynamic_cast<Render::GL::CGLFramebuffer *>(buffer.get());
    return gl ? gl->getFBID() : 0;
}

// Copies the pixels of a box to the same place in another buffer. Bindings and
// scissor go back to what they were, so Hyprland's own record of them stays true.
void copy(const SP<Render::IFramebuffer> &from, const SP<Render::IFramebuffer> &to, const CBox &box) {
    if (!from || !to || !std::isfinite(box.x) || !std::isfinite(box.y) || !std::isfinite(box.w) ||
        !std::isfinite(box.h))
        return;
    const double maxW = std::min(from->m_size.x, to->m_size.x), maxH = std::min(from->m_size.y, to->m_size.y);
    const auto x0 = GLint(std::clamp(std::floor(box.x), 0.0, maxW)),
               y0 = GLint(std::clamp(std::floor(box.y), 0.0, maxH)),
               x1 = GLint(std::clamp(std::ceil(box.x + box.w), 0.0, maxW)),
               y1 = GLint(std::clamp(std::ceil(box.y + box.h), 0.0, maxH));
    if (x1 <= x0 || y1 <= y0)
        return;
    GLint draw = 0, read = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebufferID(from));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebufferID(to));
    glBlitFramebuffer(x0, y0, x1, y1, x0, y0, x1, y1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
    if (scissor)
        glEnable(GL_SCISSOR_TEST);
}
} // namespace

TurnGlass::~TurnGlass() {
    if (m_glass && g_pHyprRenderer && g_pHyprRenderer->glBackend())
        g_pHyprRenderer->glBackend()->makeEGLCurrent();
}

IHyprWindowDecoration *TurnGlass::of(const PHLWINDOW &window) {
    if (!window || !window->m_ruleApplicator)
        return nullptr;
    const auto &tags = window->m_ruleApplicator->m_tagKeeper;
    if (tags.isTagged("hyprglass_disabled"))
        return nullptr;
    // Hyprglass decorates every window, but draws glass only where it is on.
    const auto &decorations = window->presentation().decorations();
    const auto glass =
        std::ranges::find_if(decorations, [](const auto &deco) { return deco->getDisplayName() == HYPRGLASS_NAME; });
    if (glass == decorations.end())
        return nullptr;
    if (tags.isTagged("hyprglass_enabled"))
        return glass->get();
    // Hyprglass's own option, read in place: the plugin may be reloaded. It is
    // a number in older builds.
    const auto global = Config::mgr()->getConfigValue("plugin:hyprglass:enabled");
    if (!global.dataptr || !global.type)
        return nullptr;
    const bool on =
        *global.type == typeid(Config::BOOL)
            ? **reinterpret_cast<Config::BOOL *const *>(global.dataptr)
            : *global.type == typeid(Config::INTEGER) && **reinterpret_cast<Config::INTEGER *const *>(global.dataptr);
    return on ? glass->get() : nullptr;
}

void TurnGlass::queue(std::function<void(Render::CRenderContext &)> step) {
    m_pass->add(makeUnique<TurnGlassPass>(std::move(step)));
}

void TurnGlass::open(const PHLWINDOW &window, const CBox &area, float alpha,
                     const Render::SWindowRenderPresentation &presentation) {
    if (m_pass)
        queue([self = shared_from_this(), area, alpha, presentation, shown = PHLWINDOWREF{window}](auto &ctx) {
            self->enter(ctx, area);
            self->shade(ctx, shown.lock(), alpha, presentation);
        });
}

void TurnGlass::close() {
    if (m_pass)
        queue([self = shared_from_this()](auto &ctx) { self->leave(ctx); });
}

void TurnGlass::paint(Render::CRenderContext &ctx, const PHLWINDOW &window, const CBox &area,
                      const Render::SWindowRenderPresentation &presentation, Use use) {
    const auto monitor = ctx.m_data.pMonitor.lock();
    auto *glass = m_pass && monitor ? of(window) : nullptr;
    if (!glass)
        return;
    queue([self = shared_from_this(), area, presentation, shown = PHLWINDOWREF{window}](auto &ctx) {
        self->enter(ctx, area);
        // Hyprglass fades with its window, and one out of sight is faded out.
        const auto w = shown.lock();
        if (w && self->m_scene)
            self->m_shown.emplace(w);
        self->shade(ctx, w, 1.F, presentation);
    });
    {
        // Into the scene's pass, like the glass of the windows Hyprland draws.
        const auto redirect = g_pHyprRenderer->redirectPass(ctx, m_pass);
        glass->draw(ctx, monitor, 1.F, presentation);
    }
    queue([self = shared_from_this(), use = std::move(use)](auto &ctx) {
        self->leave(ctx);
        if (use)
            if (const auto glass = self->take())
                use(ctx, glass);
    });
}

void TurnGlass::announce(Render::CRenderContext &ctx, const PHLWINDOW &window,
                         const Render::SWindowRenderPresentation &presentation) {
    const auto monitor = ctx.m_data.pMonitor.lock();
    auto *glass = monitor ? of(window) : nullptr;
    if (!glass)
        return;
    Render::CRenderPass unused;
    const auto redirect = g_pHyprRenderer->redirectPass(ctx, &unused);
    glass->draw(ctx, monitor, 1.F, presentation);
}

CHyprSignalListener TurnGlass::bare() {
    return Event::bus()->m_events.render.stage.listen([](const Event::SRenderStageEvent &event) {
        if (event.stage == RENDER_POST_WINDOW && event.context)
            g_pHyprRenderer->currentPass(event.context->get()).removeAllOfType(HYPRGLASS_PASS_NAME);
    });
}

void TurnGlass::enter(Render::CRenderContext &ctx, const CBox &area) {
    auto &render = ctx.m_data;
    const auto scene = render.currentFB;
    m_scene.reset();
    m_shown.reset();
    m_painted = false;
    // Only frames that Hyprglass paints in: no snapshot, no capture of a
    // workspace, and no other plugin's target or zoom.
    if (ctx.m_renderingSnapshot || ctx.m_renderingCapture || !scene || scene != render.mainFB ||
        (render.renderModif.enabled && !render.renderModif.modifs.empty()) || !framebufferID(scene))
        return;
    if (!m_glass)
        m_glass = g_pHyprRenderer->createFB("Hyprflip glass");
    if (!m_glass || !m_glass->alloc(int(scene->m_size.x), int(scene->m_size.y), scene->m_drmFormat) ||
        !framebufferID(m_glass)) {
        m_glass.reset();
        return;
    }
    m_glass->setImageDescription(scene->imageDescription());
    copy(scene, m_glass, area);
    m_scene = scene;
    render.mainFB = m_glass;
    g_pHyprRenderer->bindFB(ctx, m_glass);
}

void TurnGlass::shade(Render::CRenderContext &ctx, const PHLWINDOW &window, float alpha,
                      const Render::SWindowRenderPresentation &presentation) const {
    const auto monitor = ctx.m_data.pMonitor.lock();
    if (!m_scene || !window || !monitor ||
        Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_FULLSCREEN)
        return;
    for (const auto &deco : window->presentation().decorations()) {
        if (deco->getDisplayName() == HYPRGLASS_NAME)
            break;
        if (auto *shadow = dynamic_cast<CHyprDropShadowDecoration *>(deco.get()))
            shadow->render(ctx, monitor, alpha, presentation);
    }
}

void TurnGlass::leave(Render::CRenderContext &ctx) {
    m_shown.reset();
    if (!m_scene)
        return;
    ctx.m_data.mainFB = m_scene;
    g_pHyprRenderer->bindFB(ctx, m_scene);
    m_scene.reset();
    m_painted = true;
}

SP<Render::IFramebuffer> TurnGlass::take() { return std::exchange(m_painted, false) ? m_glass : nullptr; }

void TurnGlass::purge() {
    if (!g_pHyprRenderer)
        return;
    auto &ctx = g_pHyprRenderer->context();
    ctx.m_pass.removeAllOfType(PASS_NAME);
    if (ctx.m_currentPass && ctx.m_currentPass != &ctx.m_pass)
        ctx.m_currentPass->removeAllOfType(PASS_NAME);
}
} // namespace Hyprflip
