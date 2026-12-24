#pragma once
#include "ContainerABI.hpp"
#include "Transition.hpp"
#include "TurnGlass.hpp"
#include <array>
#include <hyprland/src/render/transformer/Transformer.hpp>
#include <memory>
#include <optional>
#include <vector>

namespace Hyprflip {
struct Pose {
    // An app of a face that is shown as a picture.
    struct Pane {
        PHLWINDOWREF window;
        bool glass = false; // Hyprglass's glass is still to be laid under it
    };
    struct Face {
        SP<Render::IFramebuffer> picture; // null: not in sight during this turn
        std::vector<Pane> panes;
        bool waits = false; // not in view yet in this turn
        bool drew = false;  // one of its apps did, since its picture was taken
        unsigned again = 4; // how often it may still be taken again
        std::vector<CHyprSignalListener> draws;
    };
    ~Pose();
    // Each frame, before the card's windows are drawn.
    void begin() { queued = 0, blurs = false; }
    // Where a face of a slide or reveal is, in faces along their row: at 0 it
    // fills the card. The two of a reveal stay in place: 0 leaves, 1 comes.
    float place(unsigned face) const;
    Transition mode = Transition::Flip;
    float progress = 0, direction = 1;
    // The face in view is live in every transition: its windows draw themselves
    // where the turn has them, so that it begins and ends on the picture at
    // rest. A slide or reveal shows the other faces in sight as pictures, taken
    // as it starts: source, then target. A card sliding along three or more
    // faces has them in face order, and slides from face `from` by `travel`
    // faces.
    std::array<Face, CONTAINER_MAX_FACES> faces;
    unsigned count = 2, live = 0;
    float from = 0, travel = 1;
    unsigned queued = 0;  // the card's windows drawn so far in this frame; the last one draws the pictures
    bool blurs = false;   // one of them already blurs what lies behind the pictures
    bool leaving = false; // the face in view gives way in the next frame, and leaves its picture in this one
    // Reusable per-turn output buffers. Hyprland's shared CWorkBufferPool caps
    // live buffers at 256 MiB, which a multi-pane face or blurred panes on a 4K
    // 10-bit monitor can exhaust mid-flip.
    std::vector<SP<Render::IFramebuffer>> outputs;
    // The glass Hyprglass draws behind the windows, turned with them.
    std::shared_ptr<TurnGlass> glass = std::make_shared<TurnGlass>();
    unsigned glassDrawn = 0, glassMissed = 0; // windows, over all frames; a missed one flickers
    float angle = 0;
    float perspective = 5.F;
    float retreat = .02F;
    bool failed = false;
    std::string error;
    std::optional<CBox> containerBox;
};

class FlipShader {
  public:
    ~FlipShader();
    bool initialize(std::string &error);
    // A face as it looks once it is turned to, or `now`, as it is in sight this moment.
    SP<Render::IFramebuffer> captureFace(const std::vector<PHLWINDOW> &windows, PHLMONITOR monitor, std::string &error,
                                         bool now = false);
    // Draws a window over a picture. Its buffer holds `box` of the monitor. One
    // that is `glazed` hides what lies behind its glass, like the shadow of the
    // window beside it.
    void lay(const SP<Render::IFramebuffer> &window, const CBox &box, const SP<Render::IFramebuffer> &picture,
             const PHLWINDOW &glazed) const;
    // Lays the glass of one pane under the picture of its face.
    void underlay(Render::CRenderContext &ctx, const Pose &pose, const SP<Render::IFramebuffer> &picture,
                  const SP<Render::IFramebuffer> &glass, const PHLWINDOW &window);
    // Draws the part of a captured face inside `from` (monitor pixels) into
    // `to` on the current target, with rounded corners. For the face switcher.
    void drawPreview(Render::CRenderContext &ctx, const SP<Render::IFramebuffer> &face, CBox from, CBox to, float alpha,
                     float radius);
    // Where the window's glass lies, with its corners.
    void outline(const PHLWINDOW &window, const PHLMONITOR &monitor, const CBox &card) const;
    GLuint previewProgram = 0;
    GLint previewTarget = -1, previewSource = -1, previewTexture = -1, previewAlpha = -1, previewSize = -1,
          previewRadius = -1;
    GLuint program = 0, vao = 0;
    GLint matrix = -1, composite = -1, sampleMatrix = -1, pictureMatrix = -1, backdropMatrix = -1, rotation = -1,
          perspective = -1;
    GLint source = -1, picture = -1, secondPicture = -1, backdrop = -1;
    GLint mode = -1, progress = -1, aspect = -1, pictures = -1, places = -1, spacing = -1, last = -1, blurShape = -1,
          useBackdrop = -1, halfCard = -1, pane = -1, corner = -1, rim = -1, clipBounds = -1;
};

class FlipTransformer final : public Render::IWindowTransformer {
  public:
    // `glass`: Hyprglass draws this window's glass, which turns with it.
    FlipTransformer(PHLWINDOW window, std::shared_ptr<Pose> pose, std::shared_ptr<FlipShader> shader,
                    bool glass = false);
    Render::SWindowTransformBuffer transform(Render::CRenderContext &ctx, const Render::SWindowTransformBuffer &in,
                                             const Render::SWindowTransformContext &context) override;
    void preWindowRender(Render::CRenderContext &ctx, CSurfacePassElement::SRenderData *data) override;
    void amendTransformedRenderData(Render::CRenderContext &ctx, const CBox &currentBox, SMotionBlurData *motionBlur,
                                    const Render::SWindowRenderPresentation &presentation) override;
    bool active() const override { return m_active; }
    CBox transformedExtents(const CBox &currentBox) const override;
    void deactivate() { m_active = false; }

  private:
    void glaze(Render::CRenderContext &ctx, const Render::SWindowRenderPresentation &presentation);
    void leavePicture(Render::CRenderContext &ctx, const Render::SWindowTransformBuffer &in,
                      const SP<Render::IFramebuffer> &glass, const PHLWINDOW &window);
    SP<Render::IFramebuffer> outputBuffer(Render::CRenderContext &ctx, const CBox &outBox,
                                          const SP<Render::IFramebuffer> &in);
    PHLWINDOWREF m_window;
    std::shared_ptr<Pose> m_pose;
    std::shared_ptr<FlipShader> m_shader;
    bool m_glass = false, m_undecorated = false, m_glassOpened = false;
    bool m_active = true;
    unsigned m_order = 0;    // among the card's windows of this frame
    unsigned m_requests = 0; // Hyprland asks for the window and then, if it has blur, for the shape of that blur
    bool m_blur = false, m_blursPictures = false;
};
} // namespace Hyprflip
