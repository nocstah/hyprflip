// SPDX-License-Identifier: MIT
#pragma once
#include "ContainerABI.hpp"
#include <array>
#include <functional>
#include <hyprland/src/devices/IKeyboard.hpp>
#include <hyprland/src/devices/IPointer.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/helpers/math/Math.hpp>
#include <hyprland/src/render/Texture.hpp>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace Hyprflip {
struct PickFacePlan {
    std::vector<PHLWINDOWREF> windows;
    bool vertical = false;
};

struct PickPlan {
    bool addMode = false;
    uint64_t targetCardID = 0;
    unsigned targetFace = 0;
    bool addNewFace = false;
    bool floating = false;
    std::vector<PickFacePlan> faces;
};

/**
 * Compositor-native on-screen window picker ("Card Builder") and live marked-window badge.
 *
 * When active, draws color-coded borders and face badges on every picked window across visible
 * monitors, hover previews on any eligible window under the cursor, and a compact clickable HUD bar
 * near the top of the pointer's monitor. Clicking windows toggles them into the active face;
 * Enter/Right-click or clicking Create builds the card atomically (keeping floating cards floating
 * with zero tiling flash). Also renders a subtle on-window badge when a window is marked via M.
 */
class CardPicker {
  public:
    using EligibleCheck = std::function<std::string(PHLWINDOW)>;
    using MarkedSource = std::function<PHLWINDOW()>;
    using CommitCallback = std::function<void(PickPlan)>;
    using NotifyCallback = std::function<void(bool ok, const std::string &message)>;

    CardPicker(EligibleCheck eligible, MarkedSource marked, CommitCallback commit, NotifyCallback notify);
    ~CardPicker();

    bool active() const { return m_active; }
    bool startBuild(PHLWINDOW seedFront);
    bool startAdd(uint64_t cardID, unsigned faceIndex, const std::string &faceLabel, bool newFace, bool defaultVertical,
                  unsigned existingCount);
    void cancel();
    bool confirm();

    // Scriptable / test controls while active.
    bool toggleWindow(PHLWINDOW w);
    bool setFace(unsigned faceIndex);
    bool setAxis(bool vertical);
    bool setFloating(bool floating);

    bool button(const IPointer::SButtonEvent &event, Event::SCallbackInfo &info);
    bool key(const IKeyboard::SKeyEvent &event);

    void refresh();
    void damageMarked();
    std::string status() const;

  private:
    struct HudButton {
        std::string id;
        std::string label;
        CBox box;
        bool active = false;
        bool accent = false;
        bool enabled = true;
        int faceIndex = -1; // >= 0 for face color tint
    };
    struct HudLayout {
        PHLMONITOR monitor;
        CBox panel;
        CBox hintBox;
        std::string hint;
        std::vector<HudButton> buttons;
    };

    void prune();
    void updateHover();
    void damageAll();
    bool canConfirm() const;
    unsigned maxPickCount() const;
    unsigned totalPicked() const;
    std::optional<std::pair<unsigned, unsigned>> findPicked(const PHLWINDOW &w) const;
    void addWindow(const PHLWINDOW &w);
    void removeWindow(const PHLWINDOW &w);
    void undoLast();
    HudLayout computeHud() const;
    void handleHudClick(const std::string &id);
    void paint(Render::CRenderContext &ctx);
    void paintMarked(Render::CRenderContext &ctx, const PHLMONITOR &monitor);
    SP<Render::ITexture> textTexture(const std::string &text, CHyprColor color, int sizePx, const std::string &font);

    EligibleCheck m_eligible;
    MarkedSource m_marked;
    CommitCallback m_commit;
    NotifyCallback m_notify;

    bool m_active = false;
    bool m_addMode = false;
    uint64_t m_targetCardID = 0;
    unsigned m_targetFace = 0;
    std::string m_targetFaceLabel;
    bool m_addNewFace = false;
    unsigned m_existingCount = 0;

    std::array<std::vector<PHLWINDOWREF>, CONTAINER_MAX_FACES> m_faces;
    std::array<bool, CONTAINER_MAX_FACES> m_vertical{};
    std::array<bool, CONTAINER_MAX_FACES> m_axisExplicit{};
    unsigned m_faceCount = 2;
    unsigned m_activeFace = 0;
    bool m_floating = false;
    std::vector<PHLWINDOWREF> m_history;

    PHLWINDOWREF m_hovered;
    std::string m_hoverReason;
    std::string m_hoveredHud;
    PHLMONITORREF m_hudMonitor;
    std::optional<uint32_t> m_pressedButton;
    std::set<uint32_t> m_pressedKeys;
    std::optional<CBox> m_lastHudDamage;
    std::vector<CBox> m_lastWindowDamage;
    std::optional<CBox> m_lastMarkedDamage;
    PHLWINDOWREF m_lastMarked;

    std::vector<CHyprSignalListener> m_listeners;
    std::unordered_map<std::string, SP<Render::ITexture>> m_textures;
};
} // namespace Hyprflip
