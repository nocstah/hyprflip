#pragma once
#include "RestingLook.hpp"
#include <functional>
#include <hyprland/src/render/Framebuffer.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/WindowRenderPresentation.hpp>
#include <hyprland/src/render/decorations/IHyprWindowDecoration.hpp>
#include <memory>
#include <optional>

namespace Hyprflip {
// Hyprglass paints a window's glass into the scene at the window's resting
// place, never into the picture a transformer turns. While a card turns, a copy
// of the scene therefore takes the scene's place while Hyprglass paints, and is
// handed to the turning window. The window so turns with the very glass it shows
// at rest, live in every frame, and neither the first nor the last frame of a
// turn jumps.
class TurnGlass : public std::enable_shared_from_this<TurnGlass> {
  public:
    using Use = std::function<void(Render::CRenderContext &ctx, const SP<Render::IFramebuffer> &glass)>;
    ~TurnGlass();
    // Hyprglass's decoration of a window that shows its glass; null for every
    // other window, which keeps Hyprland's own blur while it turns.
    static IHyprWindowDecoration *of(const PHLWINDOW &window);
    // The pass the next window is drawn into, null after it. Hyprland redirects
    // it for the transformer, while Hyprglass still adds its glass to this one.
    void windowPass(Render::CRenderPass *pass) { m_pass = pass; }
    // Queued ahead of the glass that the window's drawing brings, and after it.
    // `area` is all that Hyprglass may read or paint, in monitor pixels.
    void open(const PHLWINDOW &window, const CBox &area, float alpha,
              const Render::SWindowRenderPresentation &presentation);
    void close();
    // The same for a window whose decorations this frame does not draw: one in
    // fullscreen, or on a face out of sight. Hyprglass is asked for its glass
    // here. With `use`, that gets the glass at once.
    void paint(Render::CRenderContext &ctx, const PHLWINDOW &window, const CBox &area,
               const Render::SWindowRenderPresentation &presentation, Use use = {});
    // What lies behind the window drawn now, with its glass: monitor pixels at
    // their own place. Null when Hyprglass could not paint in this frame.
    SP<Render::IFramebuffer> take();
    // Hyprglass's word that this window's glass will be needed: one that looks
    // through to the wallpaper has a copy of it made in the frame after.
    void announce(Render::CRenderContext &ctx, const PHLWINDOW &window,
                  const Render::SWindowRenderPresentation &presentation);
    // While this lives, windows are pictured without Hyprglass's glass: it is
    // laid under the picture in the scene, where Hyprglass sees what is behind.
    static CHyprSignalListener bare();
    // Steps still queued must not outlive the plugin's code.
    static void purge();

  private:
    void queue(std::function<void(Render::CRenderContext &)> step);
    void enter(Render::CRenderContext &ctx, const CBox &area);
    // The window's shadow, into the copy. Glass that blurs what is behind the
    // window takes it in at its edge.
    void shade(Render::CRenderContext &ctx, const PHLWINDOW &window, float alpha,
               const Render::SWindowRenderPresentation &presentation) const;
    void leave(Render::CRenderContext &ctx);
    Render::CRenderPass *m_pass = nullptr;
    SP<Render::IFramebuffer> m_glass;   // the copy, one buffer for a whole turn
    SP<Render::IFramebuffer> m_scene;   // while the copy is in its place
    std::optional<RestingLook> m_shown; // a hidden face's window, while its glass is painted
    bool m_painted = false;
};
} // namespace Hyprflip
