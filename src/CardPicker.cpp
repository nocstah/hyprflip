// SPDX-License-Identifier: MIT
#include "CardPicker.hpp"
#include "CardFrames.hpp"
#include "ControllerUtil.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/src/desktop/state/ViewState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/input/Keys.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/PassElement.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <linux/input-event-codes.h>

namespace Hyprflip {
namespace {
constexpr double HUD_PAD_X = 12, HUD_PAD_Y = 8, BTN_PAD_X = 12, BTN_H = 30, BTN_GAP = 6, HINT_H = 18;
constexpr int FONT_BTN = 13, FONT_BADGE = 13, FONT_HINT = 11;

CHyprColor activeAccent() {
    static auto active = CConfigValue<Config::IComplexConfigValue>("general:col.active_border");
    const auto grad = *static_cast<Config::CGradientValueData *>(active.ptr());
    return grad.m_colors.empty() ? CHyprColor(0.38, 0.68, 1.0, 1.0) : grad.m_colors.front();
}

CHyprColor faceColor(unsigned face) {
    switch (face) {
    case 0:
        return activeAccent();
    case 1:
        return CHyprColor(0.22, 0.78, 0.88, 1.0);
    case 2:
        return CHyprColor(0.95, 0.68, 0.24, 1.0);
    case 3:
        return CHyprColor(0.68, 0.48, 0.96, 1.0);
    case 4:
        return CHyprColor(0.32, 0.82, 0.56, 1.0);
    default:
        return CHyprColor(0.94, 0.44, 0.58, 1.0);
    }
}

std::string shortFaceTitle(unsigned face) {
    if (face == 0)
        return "Front";
    if (face == 1)
        return "Back";
    return "Face " + std::to_string(face + 1);
}

std::string upperFaceTag(unsigned face) {
    if (face == 0)
        return "FRONT";
    if (face == 1)
        return "BACK";
    return "FACE " + std::to_string(face + 1);
}

bool windowVisibleOn(const PHLWINDOW &w, const PHLMONITOR &mon) {
    return w && mon && w->mapped() && !w->isHidden() && w->m_workspace && w->m_workspace->visible() &&
           w->presentation().alpha(Desktop::View::WINDOW_ALPHA_LAYOUT)->value() > .01F &&
           detail::windowDrawnBox(w, Desktop::View::IGeometric::GEOMETRIC_CURRENT).overlaps(mon->logicalBox());
}

struct WindowOverlayPaint {
    CBox frame;
    CBox pill;
    CBox textBox;
    CHyprColor wash;
    Config::CGradientValueData border;
    CHyprColor pillFill;
    SP<Render::ITexture> text;
    int round = 8;
    int borderSize = 3;
    int pillRound = 7;
};

struct HudButtonPaint {
    CBox box;
    CBox textBox;
    CHyprColor fill;
    Config::CGradientValueData border;
    SP<Render::ITexture> text;
    int round = 7;
    int borderSize = 1;
};

struct PickerPassData {
    std::vector<WindowOverlayPaint> windows;
    bool hasHud = false;
    CBox hudPanel;
    CHyprColor hudFill;
    Config::CGradientValueData hudBorder;
    int hudRound = 11;
    int hudBorderSize = 2;
    std::vector<HudButtonPaint> buttons;
    CBox hintBox;
    SP<Render::ITexture> hintText;
};

class PickerPass final : public IPassElement {
  public:
    explicit PickerPass(PickerPassData data) : data(std::move(data)) {}
    std::vector<UP<IPassElement>> draw(Render::CRenderContext &ctx) override {
        auto &gl = Render::GL::g_pHyprOpenGL;
        if (!gl)
            return {};
        const auto drawRect = [&](const CBox &b, const CHyprColor &col, int round) {
            if (b.w < 1.0 || b.h < 1.0 || col.a <= 0.001F)
                return;
            Render::GL::CHyprOpenGLImpl::SRectRenderData rect{};
            rect.round = round;
            gl->renderRect(ctx, b, col, rect);
        };
        const auto drawBorder = [&](const CBox &b, const Config::CGradientValueData &grad, int round, int borderSize) {
            if (borderSize <= 0)
                return;
            const auto inner = b.copy().expand(-borderSize);
            if (inner.w < 1.0 || inner.h < 1.0)
                return;
            gl->renderBorder(ctx, inner, grad, {.round = round, .borderSize = borderSize});
        };
        for (const auto &w : data.windows) {
            drawRect(w.frame, w.wash, w.round);
            drawBorder(w.frame, w.border, w.round, w.borderSize);
            if (!w.pill.empty()) {
                drawRect(w.pill, w.pillFill, w.pillRound);
                drawBorder(w.pill, w.border, w.pillRound, std::max(1, w.borderSize - 1));
                if (w.text && w.textBox.w >= 1.0 && w.textBox.h >= 1.0)
                    gl->renderTexture(ctx, w.text, w.textBox, {});
            }
        }
        if (data.hasHud) {
            drawRect(data.hudPanel, data.hudFill, data.hudRound);
            drawBorder(data.hudPanel, data.hudBorder, data.hudRound, data.hudBorderSize);
            for (const auto &btn : data.buttons) {
                drawRect(btn.box, btn.fill, btn.round);
                drawBorder(btn.box, btn.border, btn.round, btn.borderSize);
                if (btn.text && btn.textBox.w >= 1.0 && btn.textBox.h >= 1.0)
                    gl->renderTexture(ctx, btn.text, btn.textBox, {});
            }
            if (data.hintText && data.hintBox.w >= 1.0 && data.hintBox.h >= 1.0)
                gl->renderTexture(ctx, data.hintText, data.hintBox, {});
        }
        return {};
    }
    bool needsLiveBlur(Render::CRenderContext &) override { return false; }
    bool needsPrecomputeBlur(Render::CRenderContext &) override { return false; }
    const char *passName() override { return "HyprflipCardPickerPass"; }
    ePassElementType type() override { return EK_CUSTOM; }
    bool disableSimplification(Render::CRenderContext &) override { return true; }
    PickerPassData data;
};
} // namespace

CardPicker::CardPicker(EligibleCheck eligible, MarkedSource marked, CommitCallback commit, NotifyCallback notify)
    : m_eligible(std::move(eligible)), m_marked(std::move(marked)), m_commit(std::move(commit)),
      m_notify(std::move(notify)) {
    auto &e = Event::bus()->m_events;
    m_listeners.emplace_back(e.input.mouse.move.listen([this](Vector2D, Event::SCallbackInfo &) {
        if (m_active)
            updateHover();
    }));
    m_listeners.emplace_back(e.render.stage.listen([this](const Event::SRenderStageEvent &ev) {
        if (ev.stage != RENDER_POST_WINDOWS || !ev.context)
            return;
        auto &ctx = ev.context->get();
        if (m_active) {
            paint(ctx);
        } else {
            const auto mon = ev.monitor ? ev.monitor : ctx.m_data.pMonitor.lock();
            if (mon)
                paintMarked(ctx, mon);
        }
    }));
    m_listeners.emplace_back(e.config.reloaded.listen([this]() {
        if (!m_textures.empty() && g_pHyprRenderer && g_pHyprRenderer->glBackend())
            g_pHyprRenderer->glBackend()->makeEGLCurrent();
        m_textures.clear();
    }));
    m_listeners.emplace_back(e.window.close.listen([this](PHLWINDOW) { refresh(); }));
    m_listeners.emplace_back(e.window.destroy.listen([this](PHLWINDOWREF) { refresh(); }));
    m_listeners.emplace_back(e.workspace.active.listen([this](PHLWORKSPACE) {
        if (m_active)
            updateHover();
        else
            damageMarked();
    }));
}

CardPicker::~CardPicker() {
    m_listeners.clear();
    m_active = false;
    damageAll();
    damageMarked();
    if (g_pHyprRenderer) {
        auto &ctx = g_pHyprRenderer->context();
        ctx.m_pass.removeAllOfType("HyprflipCardPickerPass");
        if (ctx.m_currentPass && ctx.m_currentPass != &ctx.m_pass)
            ctx.m_currentPass->removeAllOfType("HyprflipCardPickerPass");
        if (g_pHyprRenderer->glBackend())
            g_pHyprRenderer->glBackend()->makeEGLCurrent();
    }
    m_textures.clear();
}

bool CardPicker::startBuild(PHLWINDOW seedFront) {
    damageAll();
    damageMarked();
    m_faces = {};
    m_vertical = {};
    m_axisExplicit = {};
    m_history.clear();
    m_addMode = false;
    m_targetCardID = 0;
    m_targetFace = 0;
    m_targetFaceLabel.clear();
    m_addNewFace = false;
    m_existingCount = 0;
    m_faceCount = 2;
    m_activeFace = 0;
    m_floating = false;
    m_pressedButton.reset();
    m_pressedKeys.clear();
    m_hovered.reset();
    m_hoverReason.clear();
    m_hoveredHud.clear();
    m_active = true;

    if (seedFront && m_eligible && m_eligible(seedFront).empty()) {
        m_faces[0].push_back(seedFront);
        m_history.push_back(seedFront);
        m_floating = seedFront->isFloating();
        const auto box = seedFront->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
        const bool tall = box.h > box.w;
        m_vertical.fill(tall);
        m_activeFace = 1; // Front is seeded; next click lands straight on Back.
    }

    updateHover();
    damageAll();
    return true;
}

bool CardPicker::startAdd(uint64_t cardID, unsigned faceIndex, const std::string &faceLabel, bool newFace,
                          bool defaultVertical, unsigned existingCount) {
    damageAll();
    damageMarked();
    m_faces = {};
    m_vertical = {};
    m_axisExplicit = {};
    m_history.clear();
    m_addMode = true;
    m_targetCardID = cardID;
    m_targetFace = faceIndex;
    m_targetFaceLabel = faceLabel;
    m_addNewFace = newFace;
    m_existingCount = existingCount;
    m_faceCount = 1;
    m_activeFace = 0;
    m_floating = false;
    m_vertical[0] = defaultVertical;
    m_pressedButton.reset();
    m_pressedKeys.clear();
    m_hovered.reset();
    m_hoverReason.clear();
    m_hoveredHud.clear();
    m_active = true;

    updateHover();
    damageAll();
    return true;
}

void CardPicker::cancel() {
    if (!m_active)
        return;
    m_active = false;
    m_pressedButton.reset();
    m_pressedKeys.clear();
    m_hovered.reset();
    m_hoverReason.clear();
    m_hoveredHud.clear();
    m_faces = {};
    m_history.clear();
    damageAll();
    damageMarked();
}

unsigned CardPicker::maxPickCount() const {
    if (!m_addMode)
        return CONTAINER_MAX_PANES;
    if (m_addNewFace)
        return CONTAINER_MAX_PANES;
    return m_existingCount < CONTAINER_MAX_PANES ? (CONTAINER_MAX_PANES - m_existingCount) : 0;
}

unsigned CardPicker::totalPicked() const {
    unsigned n = 0;
    for (unsigned s = 0; s < m_faceCount; ++s)
        n += static_cast<unsigned>(m_faces[s].size());
    return n;
}

bool CardPicker::canConfirm() const {
    if (!m_active)
        return false;
    if (m_addMode)
        return !m_faces[0].empty();
    unsigned populated = 0;
    for (unsigned s = 0; s < m_faceCount; ++s)
        if (!m_faces[s].empty())
            ++populated;
    return populated >= 2;
}

std::optional<std::pair<unsigned, unsigned>> CardPicker::findPicked(const PHLWINDOW &w) const {
    if (!w)
        return std::nullopt;
    for (unsigned s = 0; s < m_faceCount; ++s) {
        for (unsigned i = 0; i < m_faces[s].size(); ++i)
            if (m_faces[s][i].lock() == w)
                return std::pair<unsigned, unsigned>{s, i};
    }
    return std::nullopt;
}

void CardPicker::prune() {
    if (!m_active)
        return;
    for (unsigned s = 0; s < m_faceCount; ++s) {
        std::erase_if(m_faces[s], [&](const PHLWINDOWREF &ref) {
            const auto w = ref.lock();
            return !w || (m_eligible && !m_eligible(w).empty());
        });
    }
    std::erase_if(m_history, [&](const PHLWINDOWREF &ref) {
        const auto w = ref.lock();
        return !w || !findPicked(w).has_value();
    });
    if (!m_addMode && m_faces[0].empty() && m_activeFace > 0) {
        bool anyOther = false;
        for (unsigned s = 1; s < m_faceCount; ++s)
            anyOther |= !m_faces[s].empty();
        if (!anyOther)
            m_activeFace = 0;
    }
}

void CardPicker::addWindow(const PHLWINDOW &w) {
    if (!w || !m_active)
        return;
    if (m_eligible) {
        if (const auto err = m_eligible(w); !err.empty()) {
            if (m_notify)
                m_notify(false, err);
            return;
        }
    }
    const unsigned cap = m_addMode ? maxPickCount() : CONTAINER_MAX_PANES;
    if (m_faces[m_activeFace].size() >= cap) {
        if (m_notify)
            m_notify(false, m_addMode ? "This face already has the maximum of 5 apps."
                                      : shortFaceTitle(m_activeFace) + " already has 5 apps.");
        return;
    }
    const bool wasFrontEmpty = !m_addMode && m_faces[0].empty();
    m_faces[m_activeFace].push_back(w);
    m_history.push_back(w);
    if (wasFrontEmpty && m_activeFace == 0) {
        m_floating = w->isFloating();
        const auto box = w->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
        const bool tall = box.h > box.w;
        for (unsigned s = 0; s < CONTAINER_MAX_FACES; ++s)
            if (!m_axisExplicit[s])
                m_vertical[s] = tall;
        if (m_faces[1].empty())
            m_activeFace = 1;
    }
}

void CardPicker::removeWindow(const PHLWINDOW &w) {
    const auto found = findPicked(w);
    if (!found)
        return;
    auto &vec = m_faces[found->first];
    vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(found->second));
    std::erase_if(m_history, [&](const PHLWINDOWREF &ref) { return ref.lock() == w; });
    if (!m_addMode && found->first == 0 && m_faces[0].empty())
        m_activeFace = 0;
}

void CardPicker::undoLast() {
    prune();
    if (m_history.empty())
        return;
    const auto last = m_history.back().lock();
    m_history.pop_back();
    if (last)
        removeWindow(last);
    updateHover();
    damageAll();
}

bool CardPicker::toggleWindow(PHLWINDOW w) {
    if (!m_active || !w)
        return false;
    prune();
    if (findPicked(w))
        removeWindow(w);
    else
        addWindow(w);
    updateHover();
    damageAll();
    return true;
}

bool CardPicker::setFace(unsigned faceIndex) {
    if (!m_active || m_addMode || faceIndex >= CONTAINER_MAX_FACES)
        return false;
    if (faceIndex >= m_faceCount)
        m_faceCount = faceIndex + 1;
    m_activeFace = faceIndex;
    updateHover();
    damageAll();
    return true;
}

bool CardPicker::setAxis(bool vertical) {
    if (!m_active)
        return false;
    m_vertical[m_activeFace] = vertical;
    m_axisExplicit[m_activeFace] = true;
    damageAll();
    return true;
}

bool CardPicker::setFloating(bool floating) {
    if (!m_active || m_addMode)
        return false;
    m_floating = floating;
    damageAll();
    return true;
}

bool CardPicker::confirm() {
    if (!m_active)
        return false;
    prune();
    if (!canConfirm()) {
        if (m_notify)
            m_notify(false, m_addMode ? "Click at least one window to add, or press Esc to cancel."
                                      : "Click at least one window for Front and one for Back, or press Esc.");
        return false;
    }
    PickPlan plan;
    plan.addMode = m_addMode;
    plan.targetCardID = m_targetCardID;
    plan.targetFace = m_targetFace;
    plan.addNewFace = m_addNewFace;
    plan.floating = m_floating;
    for (unsigned s = 0; s < m_faceCount; ++s) {
        if (m_faces[s].empty())
            continue;
        plan.faces.push_back(PickFacePlan{.windows = m_faces[s], .vertical = m_vertical[s]});
    }
    cancel();
    if (m_commit)
        m_commit(std::move(plan));
    return true;
}

CardPicker::HudLayout CardPicker::computeHud() const {
    HudLayout out;
    if (!m_active || !g_pInputManager || !Desktop::focusState())
        return out;
    const auto pos = g_pInputManager->getMouseCoordsInternal();
    PHLMONITOR mon = Desktop::focusState()->monitor();
    if (State::monitorState()) {
        for (const auto &m : State::monitorState()->monitors()) {
            if (m && m->logicalBox().containsPoint(pos)) {
                mon = m;
                break;
            }
        }
    }
    if (!mon)
        return out;
    out.monitor = mon;

    std::vector<HudButton> btns;
    if (m_addMode) {
        const auto count = static_cast<unsigned>(m_faces[0].size());
        const unsigned targetZero = m_targetFace > 0 ? m_targetFace - 1 : 0;
        const std::string title =
            m_addNewFace ? "New face" : (m_targetFaceLabel.empty() ? shortFaceTitle(targetZero) : m_targetFaceLabel);
        btns.push_back({.id = "face:0",
                        .label = std::format("{} ({})", title, count),
                        .box = {},
                        .active = true,
                        .accent = false,
                        .enabled = true,
                        .faceIndex = static_cast<int>(m_addNewFace ? 1 : targetZero)});
        btns.push_back({.id = "axis",
                        .label = m_vertical[0] ? "Stacked" : "Beside",
                        .box = {},
                        .active = false,
                        .accent = false,
                        .enabled = true,
                        .faceIndex = -1});
        btns.push_back({.id = "confirm",
                        .label = count ? std::format("Add ({})", count) : "Add",
                        .box = {},
                        .active = false,
                        .accent = true,
                        .enabled = canConfirm(),
                        .faceIndex = -1});
        btns.push_back({.id = "cancel", .label = "Cancel", .box = {}, .active = false, .accent = false, .enabled = true, .faceIndex = -1});
        out.hint = "Click windows to add  ·  H/V split  ·  Backspace undo  ·  Enter/Right-click apply  ·  Esc cancel";
    } else {
        for (unsigned s = 0; s < m_faceCount; ++s) {
            const auto count = static_cast<unsigned>(m_faces[s].size());
            btns.push_back({.id = "face:" + std::to_string(s),
                            .label = count ? std::format("{} ({})", shortFaceTitle(s), count) : shortFaceTitle(s),
                            .box = {},
                            .active = s == m_activeFace,
                            .accent = false,
                            .enabled = true,
                            .faceIndex = static_cast<int>(s)});
        }
        if (m_faceCount < CONTAINER_MAX_FACES)
            btns.push_back({.id = "add_face", .label = "+ Face", .box = {}, .active = false, .accent = false, .enabled = true, .faceIndex = -1});
        btns.push_back({.id = "axis",
                        .label = m_vertical[m_activeFace] ? "Stacked" : "Beside",
                        .box = {},
                        .active = false,
                        .accent = false,
                        .enabled = true,
                        .faceIndex = -1});
        btns.push_back({.id = "mode",
                        .label = m_floating ? "Floating" : "Tiled",
                        .box = {},
                        .active = m_floating,
                        .accent = false,
                        .enabled = true,
                        .faceIndex = -1});
        btns.push_back({.id = "confirm",
                        .label = "Create",
                        .box = {},
                        .active = false,
                        .accent = true,
                        .enabled = canConfirm(),
                        .faceIndex = -1});
        btns.push_back({.id = "cancel", .label = "Cancel", .box = {}, .active = false, .accent = false, .enabled = true, .faceIndex = -1});
        out.hint = std::format("Click windows for {}  ·  Tab/1-{} face  ·  H/V split  ·  F float/tile  ·  Enter/Right-click create  ·  Esc cancel",
                               shortFaceTitle(m_activeFace), CONTAINER_MAX_FACES);
    }

    double rowW = 0;
    for (auto &b : btns) {
        const double estW = std::max(56.0, static_cast<double>(b.label.size()) * 8.2 + BTN_PAD_X * 2.0);
        b.box = {0, 0, std::round(estW), BTN_H};
        rowW += b.box.w;
    }
    if (btns.size() > 1)
        rowW += BTN_GAP * static_cast<double>(btns.size() - 1);

    const auto area = mon->logicalBoxMinusReserved();
    if (area.w < 80.0 || area.h < 80.0)
        return out;
    const double maxPanelW = std::max(120.0, area.w - 24.0);
    const double maxRowW = std::max(80.0, maxPanelW - HUD_PAD_X * 2.0);
    if (rowW > maxRowW && !btns.empty()) {
        const double totalGap = btns.size() > 1 ? BTN_GAP * static_cast<double>(btns.size() - 1) : 0.0;
        const double scaleDown = std::max(0.4, (maxRowW - totalGap) / std::max(1.0, rowW - totalGap));
        rowW = totalGap;
        for (auto &b : btns) {
            b.box.w = std::max(34.0, std::floor(b.box.w * scaleDown));
            rowW += b.box.w;
        }
    }
    const double minHintW = std::min(maxRowW, std::max(rowW, 520.0));
    const double panelW = std::min(maxPanelW, std::max(rowW, minHintW) + HUD_PAD_X * 2.0);
    const double panelH = HUD_PAD_Y + BTN_H + 6.0 + HINT_H + HUD_PAD_Y;

    const double panelX = std::round(area.x + (area.w - panelW) / 2.0);
    const double panelY = std::round(area.y + 12.0);
    out.panel = {panelX, panelY, std::round(panelW), std::round(panelH)};

    double curX = std::round(panelX + (panelW - rowW) / 2.0);
    const double btnY = std::round(panelY + HUD_PAD_Y);
    for (auto &b : btns) {
        b.box.x = curX;
        b.box.y = btnY;
        curX += b.box.w + BTN_GAP;
    }
    out.hintBox = {panelX + HUD_PAD_X, btnY + BTN_H + 6.0, panelW - HUD_PAD_X * 2.0, HINT_H};
    out.buttons = std::move(btns);
    return out;
}

void CardPicker::handleHudClick(const std::string &id) {
    if (id == "cancel") {
        cancel();
        return;
    }
    if (id == "confirm") {
        confirm();
        return;
    }
    if (id == "add_face") {
        if (!m_addMode && m_faceCount < CONTAINER_MAX_FACES) {
            m_activeFace = m_faceCount++;
            updateHover();
            damageAll();
        }
        return;
    }
    if (id == "axis") {
        setAxis(!m_vertical[m_activeFace]);
        return;
    }
    if (id == "mode") {
        setFloating(!m_floating);
        return;
    }
    if (id.starts_with("face:")) {
        unsigned idx = 0;
        const auto suffix = std::string_view(id).substr(5);
        const auto [end, ec] = std::from_chars(suffix.data(), suffix.data() + suffix.size(), idx);
        if (ec == std::errc{} && end == suffix.data() + suffix.size() && idx < CONTAINER_MAX_FACES)
            setFace(idx);
    }
}

void CardPicker::updateHover() {
    if (!m_active || !g_pInputManager || !Desktop::viewState())
        return;
    prune();
    const auto pos = g_pInputManager->getMouseCoordsInternal();
    const auto hud = computeHud();
    std::string nextHud;
    PHLWINDOW nextWin;
    std::string nextReason;

    if (hud.monitor && hud.panel.containsPoint(pos)) {
        for (const auto &b : hud.buttons)
            if (b.box.containsPoint(pos)) {
                nextHud = b.id;
                break;
            }
    } else {
        nextWin = Desktop::viewState()->hitTest().windowAt(
            pos, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING,
            nullptr);
        if (nextWin && !findPicked(nextWin) && m_eligible)
            nextReason = m_eligible(nextWin);
    }

    if (nextWin != m_hovered.lock() || nextReason != m_hoverReason || nextHud != m_hoveredHud ||
        hud.monitor != m_hudMonitor.lock()) {
        m_hovered = nextWin;
        m_hoverReason = std::move(nextReason);
        m_hoveredHud = std::move(nextHud);
        m_hudMonitor = hud.monitor;
        damageAll();
    }
}

bool CardPicker::button(const IPointer::SButtonEvent &event, Event::SCallbackInfo &info) {
    if (!m_active)
        return false;
    if (event.state == WL_POINTER_BUTTON_STATE_PRESSED) {
        info.cancelled = true;
        m_pressedButton = event.button;
        updateHover();
        return true;
    }
    if (event.state == WL_POINTER_BUTTON_STATE_RELEASED) {
        if (m_pressedButton && *m_pressedButton == event.button) {
            info.cancelled = true;
            m_pressedButton.reset();
            updateHover();
            if (event.button == BTN_LEFT) {
                const auto pos = g_pInputManager->getMouseCoordsInternal();
                const auto hud = computeHud();
                if (hud.monitor && hud.panel.containsPoint(pos)) {
                    for (const auto &b : hud.buttons)
                        if (b.box.containsPoint(pos)) {
                            handleHudClick(b.id);
                            return true;
                        }
                    return true;
                }
                if (const auto w = m_hovered.lock())
                    toggleWindow(w);
            } else if (event.button == BTN_RIGHT) {
                confirm();
            }
            return true;
        }
        // Never swallow a release for a button that was pressed before the picker opened
        // (e.g. right-clicking a UI button that launches pick-deck), or the client gets stuck.
        return false;
    }
    return false;
}

bool CardPicker::key(const IKeyboard::SKeyEvent &event) {
    if (!m_active || !g_pInputManager)
        return false;
    // Always release keys we ourselves consumed on press, and never swallow releases
    // for keys pressed before the picker opened (prevents stuck keys in Wayland clients).
    if (event.state != WL_KEYBOARD_KEY_STATE_PRESSED)
        return m_pressedKeys.erase(event.keycode) > 0;
    const auto mods = g_pInputManager->getModsFromAllKBs();
    const bool hasNavMods =
        bool(mods & (Input::HL_MODIFIER_META | Input::HL_MODIFIER_CTRL | Input::HL_MODIFIER_ALT));
    if (event.keycode == KEY_ESC) {
        cancel();
        return true;
    }
    // Let Super+1..9 / Alt+Tab / compositor workspace navigation pass through so the user can pick across workspaces.
    if (hasNavMods)
        return false;
    auto consume = [&]() {
        m_pressedKeys.insert(event.keycode);
        return true;
    };
    switch (event.keycode) {
    case KEY_ENTER:
    case KEY_KPENTER:
        confirm();
        return consume();
    case KEY_TAB:
        if (!m_addMode && m_faceCount > 1) {
            const bool shift = bool(mods & Input::HL_MODIFIER_SHIFT);
            m_activeFace = shift ? (m_activeFace + m_faceCount - 1) % m_faceCount : (m_activeFace + 1) % m_faceCount;
            updateHover();
            damageAll();
        }
        return consume();
    case KEY_H:
        setAxis(false);
        return consume();
    case KEY_V:
        setAxis(true);
        return consume();
    case KEY_F:
        setFloating(!m_floating);
        return consume();
    case KEY_BACKSPACE:
        undoLast();
        return consume();
    default:
        break;
    }
    if (!m_addMode && event.keycode >= KEY_1 && event.keycode <= KEY_6) {
        setFace(event.keycode - KEY_1);
        return consume();
    }
    return false;
}

void CardPicker::refresh() {
    if (m_active) {
        prune();
        updateHover();
        damageAll();
    } else {
        damageMarked();
    }
}

void CardPicker::damageMarked() {
    if (!g_pHyprRenderer)
        return;
    if (m_lastMarkedDamage) {
        g_pHyprRenderer->damageBox(m_lastMarkedDamage->copy().expand(8));
        m_lastMarkedDamage.reset();
    }
    if (m_active || !m_marked) {
        m_lastMarked.reset();
        return;
    }
    const auto w = m_marked();
    m_lastMarked = w;
    if (w && w->mapped() && !w->isHidden() && w->m_workspace && w->m_workspace->visible()) {
        const auto box = detail::windowDrawnBox(w, Desktop::View::IGeometric::GEOMETRIC_CURRENT).expand(8);
        g_pHyprRenderer->damageBox(box);
        m_lastMarkedDamage = box;
    }
}

void CardPicker::damageAll() {
    if (!g_pHyprRenderer)
        return;
    if (m_lastHudDamage) {
        g_pHyprRenderer->damageBox(m_lastHudDamage->copy().expand(8));
        m_lastHudDamage.reset();
    }
    for (const auto &b : m_lastWindowDamage)
        g_pHyprRenderer->damageBox(b.copy().expand(8));
    m_lastWindowDamage.clear();

    if (!m_active)
        return;
    const auto hud = computeHud();
    if (hud.monitor) {
        g_pHyprRenderer->damageBox(hud.panel.copy().expand(8));
        m_lastHudDamage = hud.panel;
        hud.monitor->scheduleFrame();
    }
    auto addWinBox = [&](const PHLWINDOW &w) {
        if (!w || !w->mapped() || w->isHidden())
            return;
        const auto box = detail::windowDrawnBox(w, Desktop::View::IGeometric::GEOMETRIC_CURRENT).expand(6);
        g_pHyprRenderer->damageBox(box);
        m_lastWindowDamage.push_back(box);
        if (auto mon = w->m_monitor.lock())
            mon->scheduleFrame();
    };
    for (unsigned s = 0; s < m_faceCount; ++s)
        for (const auto &ref : m_faces[s])
            addWinBox(ref.lock());
    addWinBox(m_hovered.lock());
}

SP<Render::ITexture> CardPicker::textTexture(const std::string &text, CHyprColor color, int sizePx,
                                             const std::string &font) {
    if (!g_pHyprRenderer || sizePx < 1)
        return nullptr;
    const auto key = std::format("{}:{}:{}:{}:{}:{}:{}", text, sizePx, std::lround(color.r * 255),
                                 std::lround(color.g * 255), std::lround(color.b * 255), std::lround(color.a * 255),
                                 font);
    if (m_textures.size() > 96)
        m_textures.clear();
    auto it = m_textures.find(key);
    if (it != m_textures.end())
        return it->second;
    auto tex = g_pHyprRenderer->renderText(text, color, sizePx, false, font);
    m_textures.emplace(key, tex);
    return tex;
}

void CardPicker::paintMarked(Render::CRenderContext &ctx, const PHLMONITOR &monitor) {
    if (!m_marked || (g_pSessionLockManager && g_pSessionLockManager->isSessionLocked()))
        return;
    const auto w = m_marked();
    if (!w || !windowVisibleOn(w, monitor))
        return;
    static auto font = CConfigValue<Config::STRING>("group:groupbar:font_family");
    const double scale = monitor->m_scale;
    const auto local = [&](CBox b) { return b.translate(-monitor->m_position).scale(scale).round(); };
    const auto box = detail::windowDrawnBox(w, Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    m_lastMarkedDamage = box;

    const auto accent = activeAccent();
    const std::string label = "Marked  ·  P pair · H/V attach · Esc cancel";
    auto tex = textTexture(label, CHyprColor(0.96, 0.97, 0.99, 1.0), std::lround(FONT_HINT * scale), *font);

    WindowOverlayPaint wp;
    wp.frame = local(box);
    wp.wash = accent.modifyA(0.05F);
    wp.border = Config::CGradientValueData(accent);
    wp.round = std::lround(8 * scale);
    wp.borderSize = std::max(2, static_cast<int>(std::lround(3 * scale)));
    wp.pillFill = CHyprColor(0.07, 0.08, 0.11, 0.92);
    wp.pillRound = std::lround(7 * scale);
    wp.text = tex;
    const double pillW = std::min(box.w - 16.0, tex ? (tex->m_size.x / scale + 20.0) : 260.0);
    const double pillH = 26.0;
    if (pillW >= 100.0 && box.h >= pillH + 12.0) {
        const CBox pillLogical{box.x + (box.w - pillW) / 2.0, box.y + 8.0, pillW, pillH};
        wp.pill = local(pillLogical);
        if (tex) {
            const double fitX = (wp.pill.w - 16.0 * scale) / std::max(1.0, tex->m_size.x);
            const double fitY = (wp.pill.h - 6.0 * scale) / std::max(1.0, tex->m_size.y);
            const auto sz = tex->m_size * std::min({1.0, fitX, fitY});
            wp.textBox = CBox{wp.pill.pos() + (wp.pill.size() - sz) / 2.0, sz}.round();
        }
    }

    PickerPassData data;
    data.windows.push_back(std::move(wp));
    (ctx.m_currentPass ? ctx.m_currentPass : &ctx.m_pass)->add(makeUnique<PickerPass>(std::move(data)));
}

void CardPicker::paint(Render::CRenderContext &ctx) {
    if (!m_active || (g_pSessionLockManager && g_pSessionLockManager->isSessionLocked()))
        return;
    const auto monitor = ctx.m_data.pMonitor.lock();
    if (!monitor)
        return;
    static auto font = CConfigValue<Config::STRING>("group:groupbar:font_family");
    const double scale = monitor->m_scale;
    const auto local = [&](CBox b) { return b.translate(-monitor->m_position).scale(scale).round(); };

    PickerPassData data;
    const auto hoveredWin = m_hovered.lock();

    auto buildWindowPaint = [&](const PHLWINDOW &w, CHyprColor color, float washAlpha, int borderPx,
                                const std::string &badge) {
        if (!windowVisibleOn(w, monitor))
            return;
        const auto box = detail::windowDrawnBox(w, Desktop::View::IGeometric::GEOMETRIC_CURRENT);
        auto tex = textTexture(badge, CHyprColor(0.97, 0.98, 1.0, 1.0), std::lround(FONT_BADGE * scale), *font);
        WindowOverlayPaint wp;
        wp.frame = local(box);
        wp.wash = color.modifyA(washAlpha);
        wp.border = Config::CGradientValueData(color);
        wp.round = std::lround(8 * scale);
        wp.borderSize = std::max(2, static_cast<int>(std::lround(borderPx * scale)));
        wp.pillFill = CHyprColor(0.07, 0.08, 0.11, 0.94);
        wp.pillRound = std::lround(8 * scale);
        wp.text = tex;
        const double pillW = std::min(box.w - 16.0, tex ? (tex->m_size.x / scale + 24.0) : 180.0);
        const double pillH = 30.0;
        if (pillW >= 64.0 && box.h >= pillH + 10.0) {
            const CBox pillLogical{box.x + (box.w - pillW) / 2.0, box.y + 10.0, pillW, pillH};
            wp.pill = local(pillLogical);
            if (tex) {
                const double fitX = (wp.pill.w - 18.0 * scale) / std::max(1.0, tex->m_size.x);
                const double fitY = (wp.pill.h - 8.0 * scale) / std::max(1.0, tex->m_size.y);
                const auto sz = tex->m_size * std::min({1.0, fitX, fitY});
                wp.textBox = CBox{wp.pill.pos() + (wp.pill.size() - sz) / 2.0, sz}.round();
            }
        }
        data.windows.push_back(std::move(wp));
    };

    // 1. Paint all picked windows visible on this monitor.
    const unsigned targetZero = m_targetFace > 0 ? m_targetFace - 1 : 0;
    for (unsigned s = 0; s < m_faceCount; ++s) {
        const auto color = faceColor(m_addMode ? (m_addNewFace ? 1U : targetZero) : s);
        for (unsigned i = 0; i < m_faces[s].size(); ++i) {
            const auto w = m_faces[s][i].lock();
            if (!w)
                continue;
            const bool isHov = w == hoveredWin;
            const std::string base =
                m_addMode ? std::format("ADD · {}", i + 1)
                          : (m_faces[s].size() > 1 ? std::format("{} · {}", upperFaceTag(s), i + 1) : upperFaceTag(s));
            const std::string badge = isHov ? base + "  ·  Click to remove" : base;
            buildWindowPaint(w, color, isHov ? 0.24F : 0.14F, isHov ? 4 : 3, badge);
        }
    }

    // 2. Paint hovered unpicked window preview.
    if (hoveredWin && !findPicked(hoveredWin)) {
        if (m_hoverReason.empty()) {
            const unsigned targetFaceIdx = m_addMode ? (m_addNewFace ? 1U : targetZero) : m_activeFace;
            const auto color = faceColor(targetFaceIdx);
            const std::string badge =
                m_addMode
                    ? ("+ Add to " +
                       (m_addNewFace ? std::string("New face")
                                     : (m_targetFaceLabel.empty() ? shortFaceTitle(targetZero) : m_targetFaceLabel)))
                    : ("+ " + shortFaceTitle(m_activeFace));
            buildWindowPaint(hoveredWin, color, 0.12F, 3, badge);
        } else {
            buildWindowPaint(hoveredWin, CHyprColor(0.55, 0.57, 0.62, 1.0), 0.08F, 2, m_hoverReason);
        }
    }

    // 3. Paint the clickable HUD bar on the pointer's monitor.
    const auto hud = computeHud();
    if (hud.monitor == monitor) {
        const auto accent = activeAccent();
        data.hasHud = true;
        data.hudPanel = local(hud.panel);
        data.hudFill = CHyprColor(0.06, 0.07, 0.10, 0.94);
        data.hudBorder = Config::CGradientValueData(accent.modifyA(0.85F));
        data.hudRound = std::lround(11 * scale);
        data.hudBorderSize = std::max(1, static_cast<int>(std::lround(2 * scale)));

        for (const auto &b : hud.buttons) {
            const bool isHov = b.id == m_hoveredHud;
            CHyprColor btnCol = b.faceIndex >= 0 ? faceColor(static_cast<unsigned>(b.faceIndex)) : accent;
            HudButtonPaint bp;
            bp.box = local(b.box);
            bp.round = std::lround(7 * scale);
            if (b.accent) {
                bp.fill = b.enabled ? btnCol.modifyA(isHov ? 0.96F : 0.84F) : CHyprColor(0.18, 0.19, 0.23, 0.65);
                bp.border = Config::CGradientValueData(b.enabled ? btnCol : CHyprColor(0.30, 0.32, 0.36, 0.5));
                bp.borderSize = std::max(1, static_cast<int>(std::lround(1.5 * scale)));
            } else if (b.active) {
                bp.fill = btnCol.modifyA(isHov ? 0.38F : 0.28F);
                bp.border = Config::CGradientValueData(btnCol);
                bp.borderSize = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
            } else {
                bp.fill = isHov ? CHyprColor(0.20, 0.22, 0.27, 0.92) : CHyprColor(0.13, 0.14, 0.18, 0.88);
                bp.border = Config::CGradientValueData(
                    b.faceIndex >= 0 ? btnCol.modifyA(isHov ? 0.8F : 0.45F) : CHyprColor(0.32, 0.35, 0.42, 0.6));
                bp.borderSize = std::max(1, static_cast<int>(std::lround(1.0 * scale)));
            }
            const auto textCol = !b.enabled ? CHyprColor(0.55, 0.57, 0.62, 0.85)
                                 : (b.accent ? CHyprColor(0.05, 0.06, 0.08, 1.0) : CHyprColor(0.95, 0.96, 0.98, 1.0));
            bp.text = textTexture(b.label, textCol, std::lround(FONT_BTN * scale), *font);
            if (bp.text) {
                const double fitX = (bp.box.w - 12.0 * scale) / std::max(1.0, bp.text->m_size.x);
                const double fitY = (bp.box.h - 6.0 * scale) / std::max(1.0, bp.text->m_size.y);
                const auto sz = bp.text->m_size * std::min({1.0, fitX, fitY});
                bp.textBox = CBox{bp.box.pos() + (bp.box.size() - sz) / 2.0, sz}.round();
            }
            data.buttons.push_back(std::move(bp));
        }
        auto hintTex =
            textTexture(hud.hint, CHyprColor(0.72, 0.75, 0.82, 0.92), std::lround(FONT_HINT * scale), *font);
        data.hintText = hintTex;
        if (hintTex) {
            const auto area = local(hud.hintBox);
            const double fitX = area.w / std::max(1.0, hintTex->m_size.x);
            const double fitY = area.h / std::max(1.0, hintTex->m_size.y);
            const auto sz = hintTex->m_size * std::min({1.0, fitX, fitY});
            data.hintBox = CBox{area.pos() + (area.size() - sz) / 2.0, sz}.round();
        }
    }

    if (!data.windows.empty() || data.hasHud)
        (ctx.m_currentPass ? ctx.m_currentPass : &ctx.m_pass)->add(makeUnique<PickerPass>(std::move(data)));
}

std::string CardPicker::status() const {
    if (!m_active)
        return "{\"active\":false}";
    std::string faces = "[";
    for (unsigned s = 0; s < m_faceCount; ++s) {
        if (s)
            faces += ',';
        faces += '[';
        bool first = true;
        for (const auto &ref : m_faces[s]) {
            const auto w = ref.lock();
            if (!w)
                continue;
            if (!first)
                faces += ',';
            first = false;
            faces += std::format("\"0x{:x}\"", reinterpret_cast<uintptr_t>(w.get()));
        }
        faces += ']';
    }
    faces += ']';
    return std::format("{{\"active\":true,\"mode\":\"{}\",\"target_card\":{},\"active_face\":{},\"floating\":{},"
                       "\"vertical\":{},\"can_confirm\":{},\"faces\":{}}}",
                       m_addMode ? "add" : "build", m_targetCardID, m_activeFace, m_floating ? "true" : "false",
                       m_vertical[m_activeFace] ? "true" : "false", canConfirm() ? "true" : "false", faces);
}
} // namespace Hyprflip
