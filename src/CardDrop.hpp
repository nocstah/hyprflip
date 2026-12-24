// SPDX-License-Identifier: MIT
#pragma once
#include <functional>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/render/Texture.hpp>
#include <map>
#include <optional>

namespace Hyprflip {
struct CardDropOffer {
    uint64_t id = 0;
    unsigned side = 0, count = 0;
    bool vertical = false;
    CBox box;
    std::vector<PHLWINDOWREF> members;
    std::string refusal;
    std::string name; // the face's own name, if it has one
    // Where status counts the face: among the card's own, which leave a cover out.
    unsigned listed = 0;
    bool cover = false;
    // External drop zone registered by another program (e.g. a panel's Card area):
    // box is the exact target zone in global layout coordinates, and label is painted directly.
    std::string dropzoneId;
    std::string label;
    // A band at the top of the anchor's monitor (dropzone set … screen) rather than a part of the anchor's window.
    // It is painted over everything, so no window hides it, and it stays where it was when the drag began.
    bool screen = false;
};

// Observes native window moves; never takes over the compositor's drag state.
// The controller receives a drop after Hyprland has finished the release.
class CardDrop {
  public:
    using Source = std::function<std::vector<CardDropOffer>(PHLWINDOW)>;
    using Commit = std::function<void(PHLWINDOWREF, CardDropOffer)>;
    CardDrop(Source, Commit);
    ~CardDrop();
    void clear();
    std::string status() const;

  private:
    struct Target {
        CardDropOffer offer;
        CBox zone, preview;
        std::string text;
        bool hovered = false;
    };
    PHLWINDOW dragged() const;
    void refresh();
    void commitPending(PHLWINDOW w);
    void paint(Render::CRenderContext &ctx);
    std::vector<Target> targets(PHLWINDOW);
    Source m_source;
    Commit m_commit;
    std::vector<CHyprSignalListener> m_listeners;
    std::vector<Target> m_targets;
    std::map<std::string, CBox> m_still; // where this drag's screen bands were first shown
    PHLWINDOWREF m_cancelled, m_seen;
    std::optional<uint32_t> m_dragButton;
    std::map<std::string, SP<Render::ITexture>> m_textures;
};
} // namespace Hyprflip
