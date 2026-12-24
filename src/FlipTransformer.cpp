#include "FlipTransformer.hpp"
#include "ControllerUtil.hpp"
#include "Timeline.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <hyprland/src/config/ConfigManager.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/output/MonitorResources.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <ranges>

namespace Hyprflip {
namespace {
constexpr const char *VERTEX = R"glsl(#version 300 es
precision highp float;
out vec2 local;
out vec2 screenUV;
uniform mat3 boxToClip;
uniform mat3 outputToClip;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    screenUV = p;
    // Affine output mapping belongs at the vertices, not at every pixel.
    local = ((inverse(boxToClip) * outputToClip * vec3(p, 1.0)).xy - 0.5) * 2.0;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)glsl";
constexpr const char *FRAGMENT = R"glsl(#version 300 es
precision highp float;
in vec2 local;
in vec2 screenUV;
out vec4 color;
uniform sampler2D source; // this window, drawn at its resting place
uniform mat3 sampleToClip;
uniform vec4 clipBounds; // what `source` holds of the window, its drop shadow included, in card coordinates
uniform sampler2D backdrop; // the window's glass, likewise at its resting place
uniform mat3 backdropToClip;
uniform int useBackdrop;
uniform vec4 pane; // the window without its border, which is where its glass lies, in card coordinates: min, max
uniform vec2 corner; // the pane's corner radius in pixels, its rounding power
uniform float rim; // pixels along the pane's resting edge that its glass is not taken from
uniform vec2 halfCard; // half the card in pixels
uniform int mode;
uniform vec3 rotation; // cosine, sine, bounded projection scale
uniform float perspective;
uniform float progress; // of a slide or reveal, whose faces do not turn
uniform float aspect;
uniform float spacing; // from one face of a slide to the next, in half cards
uniform vec3 places; // of this window's face and of the pictures of other faces, as Pose::place gives them
uniform sampler2D picture;
uniform sampler2D secondPicture;
uniform mat3 pictureToClip;
uniform int pictures;
uniform int last; // the face's last window, which draws the pictures too
uniform int blurShape; // asked for the shape of the window's blur: white where the background is blurred

vec2 textureAt(mat3 toClip, vec2 point) { return (toClip * vec3(point * 0.5 + 0.5, 1.0)).xy * 0.5 + 0.5; }
// How much of a pixel this window's pane covers, with Hyprland's corners.
// A turning card has pixels of another size than the screen's.
float paneCover(vec2 point, bool turning) {
    vec2 middle = (pane.xy + pane.zw) * 0.5 * halfCard, extent = (pane.zw - pane.xy) * 0.5 * halfCard;
    vec2 q = abs(point * halfCard - middle) - extent + corner.x;
    vec2 m = max(q, vec2(0.0));
    float d = pow(pow(m.x, corner.y) + pow(m.y, corner.y), 1.0 / corner.y) + min(max(q.x, q.y), 0.0) - corner.x;
    return clamp(0.5 - d / (turning ? max(fwidth(d), 0.00001) : 1.0), 0.0, 1.0);
}
float hash(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
float field(vec2 p) {
    vec2 cell = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash(cell), hash(cell + vec2(1.0, 0.0)), f.x),
               mix(hash(cell + vec2(0.0, 1.0)), hash(cell + vec2(1.0, 1.0)), f.x), f.y);
}
bool beyond() { return any(greaterThan(abs(local), vec2(1.0))); }
// The portal's opening: how far a pixel lies outside it, and its bright ring.
vec2 portal(float e) {
    vec2 radial = local * vec2(aspect, 1.0);
    float maximum = length(vec2(aspect, 1.0));
    float delta = length(radial) / maximum - mix(-0.06, 1.06, e);
    return vec2(delta, exp(-delta * delta * 900.0) * sin(progress * 3.14159265));
}
// A face of a slide or reveal at this pixel: the point of it that shows here,
// and its share of the pixel. The shares of all faces add up to one wherever
// they lie. Beyond the card there is only their shadow, which stands still and
// blends over from one face to the next.
vec3 placed(float place, float e) {
    if (mode == 2 || mode == 7) {
        // The faces stand in a row, and the card slides along it: the next face
        // comes in from the right, the one before from the left.
        if (beyond()) return vec3(local, max(1.0 - abs(place), 0.0));
        vec2 point = local - vec2(place * spacing, 0.0);
        return vec3(point, abs(point.x) <= 1.0 ? 1.0 : 0.0);
    }
    bool comes = place > 0.5;
    vec2 point = local;
    float reveal = e;
    if (!beyond() && mode == 4) {
        // A stable, smoothly interpolated field: reversing retraces it,
        // with no time-varying noise or separate seams between panes.
        float n = field((local * 0.5 + 0.5) * vec2(22.0 * aspect, 22.0));
        reveal = smoothstep(n - 0.08, n + 0.08, mix(-0.08, 1.08, e));
    } else if (!beyond() && mode == 5) {
        vec2 opening = portal(e);
        reveal = 1.0 - smoothstep(-0.04, 0.04, opening.x);
        if (comes) point /= 1.0 + 0.025 * opening.y;
    }
    return vec3(point, comes ? reveal : 1.0 - reveal);
}
vec4 pictured(sampler2D face, float place, float e) {
    vec3 at = placed(place, e);
    vec4 c = texture(face, textureAt(pictureToClip, at.xy));
    // Hyprland blurs behind all that a picture shows, and never beside the card.
    if (blurShape == 1) c = vec4(beyond() ? 0.0 : clamp(c.a * 8.0, 0.0, 1.0));
    return c * at.z;
}
void main() {
    if (mode == -1) { color = beyond() ? vec4(0.0) : texture(source, textureAt(sampleToClip, local)); return; }
    // Where the window has glass, which hides what the picture shows behind it.
    if (mode == -3) { color = vec4(paneCover(local, false)); return; }
    // That glass. Blending keeps it under what is there already.
    if (mode == -2) { color = vec4(texture(backdrop, screenUV).rgb, 1.0) * paneCover(local, false); return; }
    color = vec4(0.0);
    bool turning = mode < 2;
    float t = clamp(progress, 0.0, 1.0);
    float e = t * t * t * (t * (6.0 * t - 15.0) + 10.0);
    vec2 axis = mode == 1 ? local.yx : local;
    float c = rotation.x, s = rotation.y, k = rotation.z;
    if (turning && c < 0.00001) return;
    float divisor = k * c - axis.x * s;
    float x = axis.x * perspective / max(divisor, 0.00001);
    float y = axis.y * (perspective + x * s) / k;
    vec3 own = turning ? vec3(mode == 1 ? vec2(y, x) : vec2(x, y), 1.0) : placed(places.x, e);
    vec2 point = own.xy;
    vec2 sampleUV = textureAt(sampleToClip, point);
    // Derivatives must be evaluated before divergent clipping. Four subpixel
    // samples calm text/edge shimmer during minification, on both the color
    // pass and the compositor's blur matte. No temporal smearing or snapshots.
    vec2 dx = dFdx(sampleUV) * (0.25 * abs(s)), dy = dFdy(sampleUV) * (0.25 * abs(s));
    vec2 pixel = turning ? max(fwidth(point), vec2(0.00001)) : 1.0 / halfCard;
    vec2 edge = clamp(min(point - clipBounds.xy, clipBounds.zw - point) / pixel + 0.5, 0.0, 1.0);
    float inside = paneCover(point, turning);
    if (turning && (divisor <= 0.00001 || perspective + x * s <= 0.00001)) return;
    float cover = edge.x * edge.y * own.z;
    if (cover > 0.0) {
        if (turning)
            color = (texture(source, clamp(sampleUV + dx + dy, vec2(0.0), vec2(1.0)))
                   + texture(source, clamp(sampleUV + dx - dy, vec2(0.0), vec2(1.0)))
                   + texture(source, clamp(sampleUV - dx + dy, vec2(0.0), vec2(1.0)))
                   + texture(source, clamp(sampleUV - dx - dy, vec2(0.0), vec2(1.0)))) * (0.25 * cover);
        else
            color = texture(source, clamp(sampleUV, vec2(0.0), vec2(1.0))) * cover;
        // Behind the see-through pixels lies the window's own glass, as Hyprglass
        // drew it for this frame: a turn begins and ends on the picture at rest.
        // On a sliding face it goes along. A turning one shows what is behind it
        // where that is: the glass is read at the pixel's own place and stands
        // still. Where the pane passes beyond its resting place, or a bright rim
        // would stay behind there, it continues mirrored. Each pane of a face
        // moves the whole card, so fill only this window's own; a pane drawn
        // later would otherwise cover the ones before it. Its border and shadow
        // lie on the desktop itself, as at rest.
        if (useBackdrop == 1) {
            vec2 low = pane.xy + rim / halfCard, high = pane.zw - rim / halfCard;
            vec2 place = turning ? clamp(2.0 * clamp(local, low, high) - local, low, high) : point;
            vec4 glass = vec4(texture(backdrop, textureAt(backdropToClip, place)).rgb, 1.0);
            color += glass * max(cover * inside - color.a, 0.0);
        }
    }
    if (pictures > 0) {
        vec4 others = pictured(picture, places.y, e);
        if (pictures > 1) others += pictured(secondPicture, places.z, e);
        // The last window of the face lays the pictures over it. The windows
        // before are drawn stronger by what those will cover: together every
        // face then has its share, whatever lies behind the card.
        if (last == 1) color += others;
        else if (blurShape == 0) color /= max(1.0 - others.a, 0.0001);
        if (mode == 5 && !beyond()) color.rgb *= 1.0 + 0.045 * portal(e).y;
    }
    // A single light field in card coordinates, shared by every pane. Fade it
    // out at rest and keep alpha untouched so the blur matte and transparent
    // margins retain the same coverage. This adds no texture samples or pass.
    float depth = s * s;
    float light = 1.0 - depth * (0.065 + 0.035 * clamp(x, -1.0, 1.0) * s);
    color.rgb *= light;
}
)glsl";

constexpr const char *PREVIEW_VERTEX = R"glsl(#version 300 es
precision highp float;
uniform mat3 targetToClip;
uniform mat3 sourceToClip;
out vec2 unit;
out vec2 uv;
void main() {
    const vec2 corners[6] = vec2[6](vec2(0, 0), vec2(1, 0), vec2(0, 1), vec2(0, 1), vec2(1, 0), vec2(1, 1));
    unit = corners[gl_VertexID];
    gl_Position = vec4((targetToClip * vec3(unit, 1.0)).xy, 0.0, 1.0);
    uv = (sourceToClip * vec3(unit, 1.0)).xy * 0.5 + 0.5;
}
)glsl";
constexpr const char *PREVIEW_FRAGMENT = R"glsl(#version 300 es
precision highp float;
in vec2 unit;
in vec2 uv;
out vec4 color;
uniform sampler2D face;
uniform float alpha;
uniform vec2 size;
uniform float radius;
void main() {
    vec2 p = abs(unit - 0.5) * size;
    vec2 q = p - (size * 0.5 - vec2(radius));
    float d = length(max(q, 0.0)) - radius;
    float mask = clamp(0.5 - d, 0.0, 1.0);
    color = texture(face, clamp(uv, 0.0, 1.0)) * (alpha * mask);
}
)glsl";
// The texture units of the flip shader, and every one that GLState saves and restores.
enum Unit : GLenum { SOURCE, PICTURE, SECOND_PICTURE, BACKDROP, SAVED_UNITS };

GLuint compile(GLenum type, const char *source, std::string &error) {
    GLuint s = glCreateShader(type);
    if (!s) {
        error = "glCreateShader failed";
        return 0;
    }
    glShaderSource(s, 1, &source, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        std::array<char, 2048> log{};
        glGetShaderInfoLog(s, log.size(), nullptr, log.data());
        error = log.data();
        glDeleteShader(s);
        return 0;
    }
    return s;
}

// Restore real GL state, including bindings, so Hyprland's state caches remain valid.
struct GLState {
    GLint program, vao, activeTexture, texture[SAVED_UNITS], sampler[SAVED_UNITS], readFramebuffer;
    GLint blendSrcRGB, blendDstRGB, blendSrcAlpha, blendDstAlpha, blendEqRGB, blendEqAlpha;
    GLboolean blend, scissor, depth, stencil, cull, depthMask, colorMask[4];
    GLState() {
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFramebuffer);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
        for (unsigned i = 0; i < SAVED_UNITS; ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture[i]);
            glGetIntegerv(GL_SAMPLER_BINDING, &sampler[i]);
        }
        glGetIntegerv(GL_BLEND_SRC_RGB, &blendSrcRGB);
        glGetIntegerv(GL_BLEND_DST_RGB, &blendDstRGB);
        glGetIntegerv(GL_BLEND_SRC_ALPHA, &blendSrcAlpha);
        glGetIntegerv(GL_BLEND_DST_ALPHA, &blendDstAlpha);
        glGetIntegerv(GL_BLEND_EQUATION_RGB, &blendEqRGB);
        glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &blendEqAlpha);
        blend = glIsEnabled(GL_BLEND);
        scissor = glIsEnabled(GL_SCISSOR_TEST);
        depth = glIsEnabled(GL_DEPTH_TEST);
        stencil = glIsEnabled(GL_STENCIL_TEST);
        cull = glIsEnabled(GL_CULL_FACE);
        glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
    }
    ~GLState() {
        glUseProgram(program);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, readFramebuffer);
        glDepthMask(depthMask);
        glBindVertexArray(vao);
        for (unsigned i = 0; i < SAVED_UNITS; ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, texture[i]);
            glBindSampler(i, sampler[i]);
        }
        glBlendFuncSeparate(blendSrcRGB, blendDstRGB, blendSrcAlpha, blendDstAlpha);
        glBlendEquationSeparate(blendEqRGB, blendEqAlpha);
        glActiveTexture(activeTexture);
        for (const auto &[flag, enabled] : {std::pair{GL_BLEND, blend},
                                            {GL_SCISSOR_TEST, scissor},
                                            {GL_DEPTH_TEST, depth},
                                            {GL_STENCIL_TEST, stencil},
                                            {GL_CULL_FACE, cull}})
            enabled ? glEnable(flag) : glDisable(flag);
        glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
    }
};

void plainDrawing() {
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}
void bindTexture(GLint sampler, Unit unit, const SP<Render::IFramebuffer> &buffer) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, buffer->getTexture()->m_texID);
    glBindSampler(unit, 0);
    glUniform1i(sampler, GLint(unit));
}
// Maps the unit square to `box` of a buffer in flat pixels, in clip space.
void setMatrix(GLint uniform, const CBox &box, const Vector2D &buffer) {
    const auto matrix = Mat3x3::outputProjection(buffer, HYPRUTILS_TRANSFORM_NORMAL)
                            .projectBox(box, HYPRUTILS_TRANSFORM_NORMAL)
                            .copy()
                            .transpose();
    glUniformMatrix3fv(uniform, 1, GL_FALSE, matrix.getMatrix().data());
}

// A window's box in layout coordinates, as pixels of the monitor's own buffers.
CBox monitorPixels(const CBox &box, const PHLWINDOW &w, const PHLMONITOR &monitor) {
    Vector2D offset = w->presentation().floatingOffset() - monitor->m_position;
    if (w->m_workspace && !(w->m_state & Desktop::View::WINDOW_STATE_PINNED))
        offset += w->m_workspace->m_renderOffset->value();
    return box.copy().translate(offset).scale(monitor->m_scale);
}
// All that Hyprglass may paint for a window: its glass, and the pixels around it
// that it samples.
CBox glassArea(const PHLWINDOW &w, const PHLMONITOR &monitor) {
    if (!w || !monitor)
        return {};
    const auto drawn = detail::windowDrawnBox(w, Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    return monitorPixels(detail::unionBox(w->getFullWindowBoundingBox(), drawn), w, monitor).expand(64);
}
// The window without its border, where Hyprglass paints its glass.
CBox glassPane(const PHLWINDOW &w, const PHLMONITOR &monitor) {
    if (!w || !monitor)
        return {};
    return monitorPixels(w->getWindowMainSurfaceBox(), w, monitor).round();
}
// How wide a bright edge Hyprglass gives this pane: its own options, a part of
// the smaller side or logical pixels, read in place as the plugin may reload.
double glassEdge(const CBox &pane, double scale) {
    const auto option = [](const char *name) {
        const auto value = Config::mgr()->getConfigValue(name);
        return value.dataptr && value.type && *value.type == typeid(Config::FLOAT)
                   ? double(**reinterpret_cast<Config::FLOAT *const *>(value.dataptr))
                   : 0.0;
    };
    const double side = std::min(pane.w, pane.h), pixels = option("plugin:hyprglass:edge_thickness_px") * scale;
    return std::clamp(pixels > 0 ? pixels : option("plugin:hyprglass:edge_thickness") * side, 0.0, side / 4);
}
} // namespace

FlipShader::~FlipShader() {
    if (!program && !previewProgram && !vao)
        return;
    if (g_pHyprRenderer && g_pHyprRenderer->glBackend()) {
        g_pHyprRenderer->glBackend()->makeEGLCurrent();
        if (program)
            glDeleteProgram(program);
        if (previewProgram)
            glDeleteProgram(previewProgram);
        if (vao)
            glDeleteVertexArrays(1, &vao);
    }
}

bool FlipShader::initialize(std::string &error) {
    if (program)
        return true;
    GLuint vert = compile(GL_VERTEX_SHADER, VERTEX, error);
    if (!vert)
        return false;
    GLuint frag = compile(GL_FRAGMENT_SHADER, FRAGMENT, error);
    if (!frag) {
        glDeleteShader(vert);
        return false;
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, vert);
    glAttachShader(p, frag);
    glLinkProgram(p);
    glDeleteShader(vert);
    glDeleteShader(frag);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        std::array<char, 2048> log{};
        glGetProgramInfoLog(p, log.size(), nullptr, log.data());
        error = log.data();
        glDeleteProgram(p);
        return false;
    }
    program = p;
    glGenVertexArrays(1, &vao);
    std::string previewError;
    GLuint pv = compile(GL_VERTEX_SHADER, PREVIEW_VERTEX, previewError);
    GLuint pf = pv ? compile(GL_FRAGMENT_SHADER, PREVIEW_FRAGMENT, previewError) : 0;
    if (pv && pf) {
        previewProgram = glCreateProgram();
        glAttachShader(previewProgram, pv);
        glAttachShader(previewProgram, pf);
        glLinkProgram(previewProgram);
        glGetProgramiv(previewProgram, GL_LINK_STATUS, &ok);
        if (!ok) {
            glDeleteProgram(previewProgram);
            previewProgram = 0;
        }
    }
    if (pv)
        glDeleteShader(pv);
    if (pf)
        glDeleteShader(pf);
    if (previewProgram) {
        previewTarget = glGetUniformLocation(previewProgram, "targetToClip");
        previewSource = glGetUniformLocation(previewProgram, "sourceToClip");
        previewTexture = glGetUniformLocation(previewProgram, "face");
        previewAlpha = glGetUniformLocation(previewProgram, "alpha");
        previewSize = glGetUniformLocation(previewProgram, "size");
        previewRadius = glGetUniformLocation(previewProgram, "radius");
    }
    matrix = glGetUniformLocation(p, "boxToClip");
    composite = glGetUniformLocation(p, "outputToClip");
    source = glGetUniformLocation(p, "source");
    sampleMatrix = glGetUniformLocation(p, "sampleToClip");
    clipBounds = glGetUniformLocation(p, "clipBounds");
    backdrop = glGetUniformLocation(p, "backdrop");
    backdropMatrix = glGetUniformLocation(p, "backdropToClip");
    useBackdrop = glGetUniformLocation(p, "useBackdrop");
    pane = glGetUniformLocation(p, "pane");
    corner = glGetUniformLocation(p, "corner");
    rim = glGetUniformLocation(p, "rim");
    halfCard = glGetUniformLocation(p, "halfCard");
    mode = glGetUniformLocation(p, "mode");
    rotation = glGetUniformLocation(p, "rotation");
    perspective = glGetUniformLocation(p, "perspective");
    progress = glGetUniformLocation(p, "progress");
    aspect = glGetUniformLocation(p, "aspect");
    spacing = glGetUniformLocation(p, "spacing");
    places = glGetUniformLocation(p, "places");
    picture = glGetUniformLocation(p, "picture");
    secondPicture = glGetUniformLocation(p, "secondPicture");
    pictureMatrix = glGetUniformLocation(p, "pictureToClip");
    pictures = glGetUniformLocation(p, "pictures");
    last = glGetUniformLocation(p, "last");
    blurShape = glGetUniformLocation(p, "blurShape");
    return true;
}

SP<Render::IFramebuffer> FlipShader::captureFace(const std::vector<PHLWINDOW> &windows, PHLMONITOR monitor,
                                                 std::string &error, bool now) {
    if (!monitor || !g_pHyprRenderer || !g_pHyprRenderer->glBackend()) {
        error = "Monitor or OpenGL backend unavailable";
        return nullptr;
    }
    g_pHyprRenderer->glBackend()->makeEGLCurrent();
    if (!initialize(error))
        return nullptr;
    SP<Render::IFramebuffer> face;
    for (const auto &window : windows) {
        if (!window) {
            error = "A face could not be captured";
            return nullptr;
        }
        const auto paneFB = [&] {
            std::optional<RestingLook> look;
            if (!now)
                look.emplace(window);
            return g_pHyprRenderer->makeSnapshotFB(window);
        }();
        if (!paneFB || !paneFB->isAllocated() || !paneFB->getTexture()) {
            error = "A face could not be captured";
            return nullptr;
        }
        if (!face) {
            face = paneFB;
            continue;
        }
        CRegion damage{0, 0, monitor->m_transformedSize.x, monitor->m_transformedSize.y};
        if (!g_pHyprRenderer->beginFullFakeRender(monitor, damage, face)) {
            error = "Could not compose the card face";
            return nullptr;
        }
        lay(paneFB, {{}, paneFB->m_size}, face, TurnGlass::of(window) ? window : nullptr);
        g_pHyprRenderer->endRender();
    }
    return face;
}

void FlipShader::drawPreview(Render::CRenderContext &ctx, const SP<Render::IFramebuffer> &face, CBox from, CBox to,
                             float alpha, float radius) {
    if (!previewProgram || !face || !face->getTexture())
        return;
    auto &render = ctx.m_data;
    const CBox size = to;
    render.renderModif.applyToBox(from);
    render.renderModif.applyToBox(to);
    const auto target = g_pHyprRenderer->projectBoxToTarget(ctx, to, HYPRUTILS_TRANSFORM_NORMAL).copy().transpose();
    // Face snapshots live in flat monitor-local pixels (face->m_size == monitor->m_transformedSize),
    // independent of any monitor rotation applied to the output target.
    const auto source = Mat3x3::outputProjection(face->m_size, HYPRUTILS_TRANSFORM_NORMAL)
                            .projectBox(from, HYPRUTILS_TRANSFORM_NORMAL)
                            .copy()
                            .transpose();
    GLState state;
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glUseProgram(previewProgram);
    glBindVertexArray(vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, face->getTexture()->m_texID);
    glBindSampler(0, 0);
    glUniform1i(previewTexture, 0);
    glUniform1f(previewAlpha, alpha);
    glUniform2f(previewSize, size.w, size.h);
    glUniform1f(previewRadius, radius);
    glUniformMatrix3fv(previewTarget, 1, GL_FALSE, target.getMatrix().data());
    glUniformMatrix3fv(previewSource, 1, GL_FALSE, source.getMatrix().data());
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

void FlipShader::outline(const PHLWINDOW &window, const PHLMONITOR &monitor, const CBox &card) const {
    if (!window || !monitor)
        return;
    const auto own = glassPane(window, monitor);
    const Vector2D half = Vector2D{std::max(1.0, card.w), std::max(1.0, card.h)} / 2.0;
    const auto low = (own.pos() - card.pos()) / half - Vector2D{1, 1}, high = low + own.size() / half;
    glUniform4f(pane, low.x, low.y, high.x, high.y);
    glUniform2f(halfCard, half.x, half.y);
    auto &look = window->presentation();
    const bool square = look.rounding() <= 0 ||
                        Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_FULLSCREEN;
    glUniform2f(corner, square ? 0.F : look.rounding() * monitor->m_scale, std::max(1.F, look.roundingPower()));
}

void FlipShader::lay(const SP<Render::IFramebuffer> &window, const CBox &box, const SP<Render::IFramebuffer> &to,
                     const PHLWINDOW &glazed) const {
    if (!program || !window || !window->getTexture() || !to || box.w < 1 || box.h < 1 || to->m_size.x < 1 ||
        to->m_size.y < 1)
        return;
    GLState state;
    plainDrawing();
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glUseProgram(program);
    glBindVertexArray(vao);
    const CBox all{{}, to->m_size};
    setMatrix(composite, all, to->m_size);
    if (const auto monitor = glazed ? glazed->m_monitor.lock() : nullptr) {
        glBlendFunc(GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
        glUniform1i(mode, -3);
        outline(glazed, monitor, all);
        setMatrix(matrix, all, to->m_size);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    bindTexture(source, SOURCE, window);
    glUniform1i(mode, -1);
    setMatrix(matrix, box, to->m_size);
    setMatrix(sampleMatrix, {{}, box.size()}, box.size());
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

void FlipShader::underlay(Render::CRenderContext &ctx, const Pose &pose, const SP<Render::IFramebuffer> &face,
                          const SP<Render::IFramebuffer> &glass, const PHLWINDOW &window) {
    const auto monitor = ctx.m_data.pMonitor.lock();
    std::string error;
    if (!monitor || !face->getTexture() || !glass->getTexture() || !initialize(error))
        return;
    const auto drawn = detail::windowDrawnBox(window, Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    const auto card = monitorPixels(pose.containerBox.value_or(drawn), window, monitor);
    GLState state;
    auto guard = g_pHyprRenderer->bindTempFB(ctx, face);
    plainDrawing();
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE_MINUS_DST_ALPHA, GL_ONE); // under what the picture shows
    glUseProgram(program);
    glBindVertexArray(vao);
    bindTexture(backdrop, BACKDROP, glass);
    glUniform1i(mode, -2);
    outline(window, monitor, card);
    setMatrix(matrix, card, face->m_size);
    setMatrix(composite, {{}, face->m_size}, face->m_size);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

Pose::~Pose() {
    const bool hasFB =
        !outputs.empty() || std::ranges::any_of(faces, [](const auto &face) { return bool(face.picture); });
    if (hasFB && g_pHyprRenderer && g_pHyprRenderer->glBackend())
        g_pHyprRenderer->glBackend()->makeEGLCurrent();
    outputs.clear();
    faces = {};
}

float Pose::place(unsigned face) const {
    const double done = eased(std::clamp(double(progress), 0.0, 1.0));
    if (mode == Transition::Slide)
        return float((face ? 1.0 - done : -done) * direction);
    if (mode != Transition::Strip)
        return float(face);
    // Offsets wrap the short way round; a face wraps only while it is out of sight.
    const double n = count, ahead = face - (from + done * travel) + n / 2;
    return float(ahead - n * std::floor(ahead / n) - n / 2);
}

FlipTransformer::FlipTransformer(PHLWINDOW window, std::shared_ptr<Pose> pose, std::shared_ptr<FlipShader> shader,
                                 bool glass)
    : m_window(window), m_pose(std::move(pose)), m_shader(std::move(shader)), m_glass(glass) {}

void FlipTransformer::preWindowRender(Render::CRenderContext &ctx, CSurfacePassElement::SRenderData *data) {
    const auto w = m_window.lock();
    const auto monitor = w ? w->m_monitor.lock() : nullptr;
    m_glassOpened = false;
    if (!w || !monitor || m_pose->failed || ctx.m_renderingSnapshot)
        return;
    m_requests = 0;
    m_blur = w->shouldBlur(data->workspacePresentation);
    m_blursPictures = m_blur && !std::exchange(m_pose->blurs, m_pose->blurs || m_blur);
    m_order = m_pose->queued++;
    if (m_order == 0)
        glaze(ctx, data->workspacePresentation);
    if (!m_glass)
        return;
    // Hyprland draws no decorations in fullscreen, and Hyprglass paints there as
    // the window's drawing begins, which is ahead of this.
    m_undecorated = Fullscreen::controller()->getFullscreenModes(w).internal == Fullscreen::FSMODE_FULLSCREEN;
    if (m_undecorated)
        m_pose->glass->paint(ctx, w, glassArea(w, monitor), data->workspacePresentation);
    else {
        m_pose->glass->open(w, glassArea(w, monitor), data->alpha * data->fadeAlpha, data->workspacePresentation);
        m_glassOpened = true;
    }
}

// Called once the window's decorations are queued, and right before the window.
void FlipTransformer::amendTransformedRenderData(Render::CRenderContext &ctx, const CBox &, SMotionBlurData *,
                                                 const Render::SWindowRenderPresentation &) {
    if (std::exchange(m_glassOpened, false))
        m_pose->glass->close();
}

// A picture holds no glass. Hyprglass paints it once for each of its windows,
// in the scene as for a window at rest, and it goes under the picture. A flip
// has no pictures: its other face brings its own glass once it comes into view.
void FlipTransformer::glaze(Render::CRenderContext &ctx, const Render::SWindowRenderPresentation &presentation) {
    for (unsigned i = 0; i < m_pose->faces.size(); ++i)
        for (unsigned j = 0; j < m_pose->faces[i].panes.size(); ++j) {
            const auto &pane = m_pose->faces[i].panes[j];
            const auto w = pane.window.lock();
            const auto monitor = w ? w->m_monitor.lock() : nullptr;
            if (!pane.glass || i == m_pose->live || !w || !monitor)
                continue;
            if (!snapshots(m_pose->mode)) {
                m_pose->glass->announce(ctx, w, presentation);
                m_pose->faces[i].panes[j].glass = false;
                continue;
            }
            m_pose->glass->paint(ctx, w, glassArea(w, monitor), presentation,
                                 [pose = m_pose, shader = m_shader, i, j](auto &passCtx, const auto &glass) {
                                     auto &face = pose->faces[i];
                                     if (j >= face.panes.size())
                                         return;
                                     if (const auto pw = face.panes[j].window.lock(); pw && face.picture)
                                         shader->underlay(passCtx, *pose, face.picture, glass, pw);
                                     face.panes[j].glass = false;
                                 });
        }
}

// The face in view, as this frame shows it at rest. The picture it had from the
// start of the turn only served if this frame would never have come.
void FlipTransformer::leavePicture(Render::CRenderContext &ctx, const Render::SWindowTransformBuffer &in,
                                   const SP<Render::IFramebuffer> &glass, const PHLWINDOW &window) {
    auto &face = m_pose->faces[m_pose->live];
    const auto pane = std::ranges::find(face.panes, m_window, &Pose::Pane::window);
    if (!face.picture || !face.picture->getTexture() || pane == face.panes.end())
        return;
    {
        auto guard = g_pHyprRenderer->bindTempFB(ctx, face.picture);
        if (m_order == 0) {
            const GLState state;
            plainDrawing();
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        m_shader->lay(in.framebuffer, in.box, face.picture, m_glass ? window : nullptr);
    }
    pane->glass = m_glass && !glass;
    if (glass)
        m_shader->underlay(ctx, *m_pose, face.picture, glass, window);
}

CBox FlipTransformer::transformedExtents(const CBox &currentBox) const {
    if (!m_active)
        return currentBox;
    const auto w = m_window.lock();
    const auto monitor = w ? w->m_monitor.lock() : nullptr;
    if (!monitor)
        return currentBox;
    return {0, 0, monitor->m_size.x, monitor->m_size.y};
}

SP<Render::IFramebuffer> FlipTransformer::outputBuffer(Render::CRenderContext &ctx, const CBox &outBox,
                                                       const SP<Render::IFramebuffer> &in) {
    if (!std::isfinite(outBox.w) || !std::isfinite(outBox.h))
        return nullptr;
    const int w = int(std::lround(outBox.w)), h = int(std::lround(outBox.h));
    if (w <= 0 || h <= 0)
        return nullptr;
    for (auto &fb : m_pose->outputs) {
        if (!fb || fb.strongRef() > 1)
            continue;
        if (!fb->isAllocated() || std::lround(fb->m_size.x) != w || std::lround(fb->m_size.y) != h ||
            fb->m_drmFormat != DRM_FORMAT_ABGR8888) {
            if (!fb->alloc(w, h, DRM_FORMAT_ABGR8888))
                continue;
        }
        fb->setImageDescription(in->imageDescription());
        return fb;
    }
    constexpr size_t MAX_OUTPUTS = CONTAINER_MAX_PANES * 2 + 2;
    if (m_pose->outputs.size() < MAX_OUTPUTS) {
        auto fb = g_pHyprRenderer->createFB("Hyprflip flip");
        if (fb && fb->alloc(w, h, DRM_FORMAT_ABGR8888)) {
            fb->setImageDescription(in->imageDescription());
            m_pose->outputs.push_back(fb);
            return fb;
        }
    }
    return g_pHyprRenderer->getWorkBuffer(ctx, outBox.size());
}

Render::SWindowTransformBuffer FlipTransformer::transform(Render::CRenderContext &ctx,
                                                          const Render::SWindowTransformBuffer &in,
                                                          const Render::SWindowTransformContext &context) {
    const auto w = m_window.lock();
    if (!w || !in.framebuffer || m_pose->failed)
        return in;
    auto &render = ctx.m_data;
    auto monitor = context.monitor.lock();
    if (!monitor)
        monitor = render.pMonitor.lock();
    if (!monitor || !monitor->resources() || !in.framebuffer->getTexture() || in.box.w < 1 || in.box.h < 1)
        return in;
    const bool shape = m_blur && m_requests++ % 2;
    CBox outBox = Render::pixelBoxForLogical(context.outputBox, monitor->m_scale);
    if (outBox.empty())
        outBox = {0, 0, monitor->m_transformedSize.x, monitor->m_transformedSize.y};
    if (outBox.w < 1 || outBox.h < 1)
        return in;
    GLState state;
    if (!m_shader->initialize(m_pose->error)) {
        m_pose->failed = true;
        return in;
    }
    const auto out = outputBuffer(ctx, outBox, in.framebuffer);
    if (!out) {
        m_pose->error = "No compositor work buffer available";
        m_pose->failed = true;
        return in;
    }
    const CBox drawn = detail::windowDrawnBox(w, Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    CBox box = monitorPixels(m_pose->containerBox.value_or(drawn), w, monitor);
    const auto glass = m_glass && !shape ? m_pose->glass->take() : nullptr;
    if (m_glass && !shape && !ctx.m_renderingCapture)
        ++(glass ? m_pose->glassDrawn : m_pose->glassMissed);
    if (m_pose->leaving && !shape && !ctx.m_renderingCapture)
        leavePicture(ctx, in, glass, w);
    render.renderModif.applyToBox(box);
    // The other faces in sight. The card has room for two at most.
    std::array<SP<Render::IFramebuffer>, 2> pictures;
    std::array<float, 3> places{m_pose->place(m_pose->live), 0, 0};
    unsigned count = 0;
    for (unsigned i = 0; snapshots(m_pose->mode) && i < m_pose->count; ++i) {
        const auto &picture = m_pose->faces[i].picture;
        const float place = m_pose->place(i);
        if (i == m_pose->live || !picture || !picture->getTexture() || count == pictures.size() ||
            (slides(m_pose->mode) && std::abs(place) >= 1.F))
            continue;
        places[count + 1] = place;
        pictures[count++] = picture;
    }
    auto guard = g_pHyprRenderer->bindTempFB(ctx, out);
    plainDrawing();
    glUseProgram(m_shader->program);
    glBindVertexArray(m_shader->vao);
    // drawTransformedWindow enters transform() with ctx projected for the
    // window's work buffer (in.box). The output, the pictures and the glass are
    // all flat monitor pixels, whatever the monitor's rotation.
    setMatrix(m_shader->matrix, box.copy().translate(-outBox.pos()), outBox.size());
    setMatrix(m_shader->composite, {{}, outBox.size()}, outBox.size());
    bindTexture(m_shader->source, SOURCE, in.framebuffer);
    setMatrix(m_shader->sampleMatrix, box.copy().translate(-in.box.pos()), in.box.size());
    // Keep the rotation pivot and perspective anchored on the solid card
    // (`box`, including borders and titlebars) while allowing outer
    // decorations rendered into `in.framebuffer` (e.g. floating drop
    // shadows) to rotate smoothly with the card instead of popping.
    const Vector2D half = Vector2D{std::max(1.0, box.w), std::max(1.0, box.h)} / 2.0;
    const auto low = (in.box.pos() - box.pos()) / half - Vector2D{1, 1}, high = low + in.box.size() / half;
    glUniform4f(m_shader->clipBounds, float(low.x), float(low.y), float(high.x), float(high.y));
    m_shader->outline(w, monitor, box);
    const float angle = snapshots(m_pose->mode) ? 0.F : m_pose->angle, sine = std::sin(angle);
    glUniform1i(m_shader->useBackdrop, glass ? 1 : 0);
    if (glass) {
        bindTexture(m_shader->backdrop, BACKDROP, glass);
        setMatrix(m_shader->backdropMatrix, box, glass->m_size);
        // At rest the whole glass shows. Its edge gives way as the card leaves.
        glUniform1f(m_shader->rim,
                    glassEdge(glassPane(w, monitor), monitor->m_scale) * std::min(1.F, std::abs(sine) * 6.F));
    }
    if (count) {
        bindTexture(m_shader->picture, PICTURE, pictures[0]);
        bindTexture(m_shader->secondPicture, SECOND_PICTURE, pictures[count - 1]);
        setMatrix(m_shader->pictureMatrix, box, pictures[0]->m_size);
    }
    glUniform1i(m_shader->pictures, GLint(count));
    glUniform3f(m_shader->places, places[0], places[1], places[2]);
    glUniform1f(m_shader->spacing, m_pose->mode == Transition::Strip ? 2.04F : 2.F); // a small gap between faces
    glUniform1i(m_shader->last, shape ? m_blursPictures : m_order + 1 == m_pose->queued);
    glUniform1i(m_shader->blurShape, shape);
    glUniform1i(m_shader->mode, static_cast<int>(m_pose->mode));
    glUniform1f(m_shader->progress, m_pose->progress);
    glUniform1f(m_shader->aspect, box.w / std::max(1.0, box.h));
    glUniform3f(m_shader->rotation, std::cos(angle), sine, projectionScale(sine, m_pose->perspective, m_pose->retreat));
    glUniform1f(m_shader->perspective, m_pose->perspective);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    return {.framebuffer = out, .box = outBox, .success = true};
}
} // namespace Hyprflip
