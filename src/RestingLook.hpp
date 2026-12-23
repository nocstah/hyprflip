#pragma once
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <ranges>
#include <utility>
#include <vector>

namespace Hyprflip {
// A picture of a face shows it as it looks once it is turned to: every app in
// sight at its focused opacity, undimmed and done fading in. Captured as they
// are, an app still fading in after it opened or came from another workspace,
// or any app on a hidden face when inactive_opacity or dim_inactive is set,
// stays dark in the switcher for as long as it is open. Only the drawn values
// change, and only while this lives: each animation carries on from where it
// was.
class RestingLook {
  public:
    explicit RestingLook(const PHLWINDOW &window) : m_window(window) {
        using namespace Desktop::View;
        static auto activeOpacity = CConfigValue<Config::FLOAT>("decoration:active_opacity");
        static auto fullscreenOpacity = CConfigValue<Config::FLOAT>("decoration:fullscreen_opacity");
        auto &pres = window->presentation();
        hold(pres.alpha(WINDOW_ALPHA_FADE), pres.alpha(WINDOW_ALPHA_FADE)->goal());
        hold(pres.alpha(WINDOW_ALPHA_MOVE_FROM_WORKSPACE), pres.alpha(WINDOW_ALPHA_MOVE_FROM_WORKSPACE)->goal());
        // What hides a side that is out of sight. One that takes no input is
        // drawn on its whole shadow, which would darken all that shows through.
        hold(pres.alpha(WINDOW_ALPHA_LAYOUT), 1.F);
        m_blocked =
            window->isInputBlockedReasonAnyOf(FOCUS_BLOCK_GROUP_INACTIVE) && Desktop::focusState()->window() != window;
        if (m_blocked)
            window->setInputBlocked(FOCUS_BLOCK_GROUP_INACTIVE, false);
        m_dim = pres.dimPercent();
        if (m_dim > 0.F) {
            m_changedDim = true;
            pres.warpDimPercent(0.F);
        }
        // The opacity Hyprland gives a focused app: fullscreen_opacity in
        // fullscreen, active_opacity otherwise, maximized included. On a
        // fullscreen card the switcher moves fullscreen to each face's app just
        // before its snapshot, and Hyprland only sets the goal of its opacity.
        auto &rules = *window->m_ruleApplicator;
        hold(pres.alpha(WINDOW_ALPHA_ACTIVE),
             Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_FULLSCREEN
                 ? rules.alphaFullscreen().valueOrDefault().applyAlpha(*fullscreenOpacity)
                 : rules.alpha().valueOrDefault().applyAlpha(*activeOpacity));
    }
    ~RestingLook() {
        for (const auto &[variable, value] : std::views::reverse(m_held))
            (*variable)->value() = value;
        if (m_changedDim)
            m_window->presentation().warpDimPercent(m_dim);
        if (m_blocked)
            m_window->setInputBlocked(Desktop::View::FOCUS_BLOCK_GROUP_INACTIVE, true);
    }
    RestingLook(const RestingLook &) = delete;
    RestingLook &operator=(const RestingLook &) = delete;

  private:
    // The window owns its variables and outlives the snapshot.
    void hold(PHLANIMVAR<float> &variable, float shown) {
        m_held.emplace_back(&variable, variable->value());
        variable->value() = shown;
    }
    PHLWINDOW m_window;
    float m_dim = 0.F;
    bool m_changedDim = false, m_blocked = false;
    std::vector<std::pair<PHLANIMVAR<float> *, float>> m_held;
};
} // namespace Hyprflip
