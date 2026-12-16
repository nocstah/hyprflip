#include "FlipTransformer.hpp"
#include "ControllerUtil.hpp"
#include "Timeline.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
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
uniform sampler2D source;
uniform sampler2D secondSource;
uniform sampler2D thirdSource;
uniform sampler2D fourthSource;
uniform sampler2D fifthSource;
uniform sampler2D sixthSource;
uniform int faceCount;
uniform float spinFrom;
uniform float travel;
uniform int present;
uniform sampler2D backdrop;
uniform int useBackdrop;
uniform vec4 pane; // this window's own rectangle in card coordinates: min, max
uniform vec4 clipBounds; // live transform source bounds in card coordinates (includes drop shadow)
uniform int mode;
uniform float progress;
uniform float direction;
uniform float aspect;
uniform mat3 boxToClip;
uniform mat3 sampleToClip;
uniform mat3 backdropToClip;
uniform vec3 rotation; // cosine, sine, bounded projection scale
uniform float perspective;
vec4 sampleFace(sampler2D face, vec2 p) {
    vec2 uv = (sampleToClip * vec3(p * 0.5 + 0.5, 1.0)).xy * 0.5 + 0.5;
    if (any(greaterThan(abs(p), vec2(1.0))) || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
        return vec4(0.0);
    return texture(face, uv);
}
float hash(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
float field(vec2 p) {
    vec2 cell = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash(cell), hash(cell + vec2(1.0, 0.0)), f.x),
               mix(hash(cell + vec2(0.0, 1.0)), hash(cell + vec2(1.0, 1.0)), f.x), f.y);
}
// GLSL ES 3.00 indexes sampler arrays only with constants, so the faces are a chain.
vec4 faceAt(int i, vec2 p) {
    if (i == 0) return sampleFace(source, p);
    if (i == 1) return sampleFace(secondSource, p);
    if (i == 2) return sampleFace(thirdSource, p);
    if (i == 3) return sampleFace(fourthSource, p);
    if (i == 4) return sampleFace(fifthSource, p);
    return sampleFace(sixthSource, p);
}
// The faces stand in a row with a small gap, and the card slides along it:
// the next face comes in from the right, the one before from the left. A
// face more than one step away slides past the ones between. Offsets wrap the
// short way round; a face wraps only while it is outside the card.
vec4 strip(float e) {
    const float gap = 0.04;
    float n = float(faceCount);
    float position = spinFrom + e * travel;
    vec4 result = vec4(0.0);
    for (int i = 0; i < 6; ++i) {
        if (i >= faceCount) break;
        if ((present & (1 << i)) == 0) continue;
        float offset = mod(float(i) - position + n * 0.5, n) - n * 0.5;
        vec2 p = local - vec2(offset * (2.0 + gap), 0.0);
        if (abs(p.x) <= 1.0) result += faceAt(i, p);
    }
    return result;
}
void main() {
    if (mode == -1) { color = texture(source, screenUV); return; }
    // Blur matte for a snapshot transition: Hyprland blurs where red is 1.
    if (mode == -2) { color = vec4(vec3(clamp(texture(source, screenUV).a * 8.0, 0.0, 1.0)), 1.0); return; }
    color = vec4(0.0);
    if (mode >= 2) {
        if (any(greaterThan(abs(local), vec2(1.0)))) return;
        float t = clamp(progress, 0.0, 1.0);
        float e = t * t * t * (t * (6.0 * t - 15.0) + 10.0);
        if (mode == 7) { color = strip(e); return; }
        if (t <= 0.0) { color = sampleFace(source, local); return; }
        if (t >= 1.0) { color = sampleFace(secondSource, local); return; }
        if (mode == 2) {
            color = sampleFace(source, local + vec2(2.0 * e * direction, 0.0))
                  + sampleFace(secondSource, local - vec2(2.0 * (1.0-e) * direction, 0.0));
        } else if (mode == 3) {
            color = mix(sampleFace(source, local), sampleFace(secondSource, local), e);
        } else if (mode == 4) {
            // A stable, smoothly interpolated field: reversing retraces it,
            // with no time-varying noise or separate seams between panes.
            float n = field((local * 0.5 + 0.5) * vec2(22.0 * aspect, 22.0));
            float reveal = smoothstep(n - 0.08, n + 0.08, mix(-0.08, 1.08, e));
            color = mix(sampleFace(source, local), sampleFace(secondSource, local), reveal);
        } else {
            vec2 radial = local * vec2(aspect, 1.0);
            float maximum = length(vec2(aspect, 1.0));
            float radius = mix(-0.06, 1.06, e) * maximum;
            float delta = (length(radial) - radius) / maximum;
            float reveal = 1.0 - smoothstep(-0.04, 0.04, delta);
            float ring = exp(-delta * delta * 900.0) * sin(t * 3.14159265);
            color = mix(sampleFace(source, local), sampleFace(secondSource, local / (1.0 + 0.025 * ring)), reveal);
            color.rgb *= 1.0 + 0.045 * ring;
        }
        return;
    }
    vec2 axis = mode == 1 ? local.yx : local;
    float c = rotation.x, s = rotation.y, k = rotation.z;
    if (c < 0.00001) return;
    float divisor = k * c - axis.x * s;
    float x = axis.x * perspective / max(divisor, 0.00001);
    float y = axis.y * (perspective + x * s) / k;
    vec2 point = mode == 1 ? vec2(y, x) : vec2(x, y);
    vec2 sampleUV = (sampleToClip * vec3(point * 0.5 + 0.5, 1.0)).xy * 0.5 + 0.5;
    // Derivatives must be evaluated before divergent clipping. Four subpixel
    // samples calm text/edge shimmer during minification, on both the color
    // pass and the compositor's blur matte. No temporal smearing or snapshots.
    vec2 dx = dFdx(sampleUV) * (0.25 * abs(s)), dy = dFdy(sampleUV) * (0.25 * abs(s));
    vec2 edge = clamp(min(point - clipBounds.xy, clipBounds.zw - point) / max(fwidth(point), vec2(0.00001)) + 0.5,
                      0.0, 1.0);
    vec2 inside = clamp(min(point - pane.xy, pane.zw - point) / max(fwidth(point), vec2(0.00001)) + 0.5, 0.0, 1.0);
    if (divisor <= 0.00001 || perspective + x * s <= 0.00001 || edge.x * edge.y <= 0.0) return;
    float cover = edge.x * edge.y;
    color = (texture(source, clamp(sampleUV + dx + dy, vec2(0.0), vec2(1.0)))
           + texture(source, clamp(sampleUV + dx - dy, vec2(0.0), vec2(1.0)))
           + texture(source, clamp(sampleUV - dx + dy, vec2(0.0), vec2(1.0)))
           + texture(source, clamp(sampleUV - dx - dy, vec2(0.0), vec2(1.0)))) * (0.25 * cover);
    // Glass faces lose their backdrop while turning. Put Hyprland's cached
    // xray blur behind the covered pixels instead: one lookup, no blur pass.
    // Each pane of a face turns the whole card, so frost only this window's
    // own pane; a pane drawn later would otherwise cover the ones before it.
    if (useBackdrop == 1) {
        vec2 backdropUV = (backdropToClip * vec3(screenUV, 1.0)).xy * 0.5 + 0.5;
        color += vec4(texture(backdrop, backdropUV).rgb, 1.0) * max(cover * inside.x * inside.y - color.a, 0.0);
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
// The flip shader's sampler for each face, and the texture unit it reads.
constexpr std::array<const char *, 6> FACE_SAMPLERS{"source",       "secondSource", "thirdSource",
                                                    "fourthSource", "fifthSource",  "sixthSource"};
constexpr std::array<GLenum, 6> FACE_UNITS{0, 1, 3, 4, 5, 6}; // unit 2 stays the glass backdrop
static_assert(
    FACE_SAMPLERS.size() == CONTAINER_MAX_FACES && FACE_UNITS.size() == CONTAINER_MAX_FACES,
    "the flip shader samples exactly CONTAINER_MAX_FACES faces: extend FRAGMENT, FACE_SAMPLERS and FACE_UNITS");
// Every unit GLState saves and restores: the faces' and the backdrop's.
constexpr unsigned SAVED_UNITS = 7;
static_assert(FACE_UNITS[0] == 0 && std::ranges::max(FACE_UNITS) < SAVED_UNITS && SAVED_UNITS > 2,
              "face 0 reads unit 0, and GLState restores every unit a face or the backdrop uses");

GLuint compile(GLenum type, const char *source, std::string &error) {
    GLuint s = glCreateShader(type);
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

// A face snapshot shows the face as it looks once it is turned to: every app
// at its focused opacity, undimmed and done fading in. Captured as they are, an
// app still fading in after it opened or came from another workspace, or any
// app on a hidden face when inactive_opacity or dim_inactive is set, stays dark
// in the switcher for as long as it is open. Only the drawn values change, and
// only for the snapshot: each animation carries on from where it was.
class RestingLook {
  public:
    explicit RestingLook(const PHLWINDOW &window) : m_window(window) {
        using namespace Desktop::View;
        static auto activeOpacity = CConfigValue<Config::FLOAT>("decoration:active_opacity");
        static auto fullscreenOpacity = CConfigValue<Config::FLOAT>("decoration:fullscreen_opacity");
        auto &pres = window->presentation();
        hold(pres.alpha(WINDOW_ALPHA_FADE), pres.alpha(WINDOW_ALPHA_FADE)->goal());
        hold(pres.alpha(WINDOW_ALPHA_MOVE_FROM_WORKSPACE), pres.alpha(WINDOW_ALPHA_MOVE_FROM_WORKSPACE)->goal());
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
        if (m_changedDim && m_window)
            m_window->presentation().warpDimPercent(m_dim);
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
    bool m_changedDim = false;
    std::vector<std::pair<PHLANIMVAR<float> *, float>> m_held;
};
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
    sampleMatrix = glGetUniformLocation(p, "sampleToClip");
    backdropMatrix = glGetUniformLocation(p, "backdropToClip");
    rotation = glGetUniformLocation(p, "rotation");
    perspective = glGetUniformLocation(p, "perspective");
    for (unsigned i = 0; i < FACE_SAMPLERS.size(); ++i)
        faceTexture[i] = glGetUniformLocation(p, FACE_SAMPLERS[i]);
    faceCount = glGetUniformLocation(p, "faceCount");
    from = glGetUniformLocation(p, "spinFrom");
    travel = glGetUniformLocation(p, "travel");
    present = glGetUniformLocation(p, "present");
    mode = glGetUniformLocation(p, "mode");
    progress = glGetUniformLocation(p, "progress");
    direction = glGetUniformLocation(p, "direction");
    aspect = glGetUniformLocation(p, "aspect");
    backdrop = glGetUniformLocation(p, "backdrop");
    useBackdrop = glGetUniformLocation(p, "useBackdrop");
    pane = glGetUniformLocation(p, "pane");
    clipBounds = glGetUniformLocation(p, "clipBounds");
    return true;
}

SP<Render::IFramebuffer> FlipShader::captureFace(const std::vector<PHLWINDOW> &windows, PHLMONITOR monitor,
                                                 std::string &error) {
    g_pHyprRenderer->glBackend()->makeEGLCurrent();
    if (!initialize(error))
        return nullptr;
    SP<Render::IFramebuffer> face;
    for (const auto &window : windows) {
        const auto pane = [&] {
            const RestingLook look(window);
            return g_pHyprRenderer->makeSnapshotFB(window);
        }();
        if (!pane || !pane->isAllocated() || !pane->getTexture()) {
            error = "A face could not be captured";
            return nullptr;
        }
        if (!face) {
            face = pane;
            continue;
        }
        CRegion damage{0, 0, monitor->m_transformedSize.x, monitor->m_transformedSize.y};
        if (!g_pHyprRenderer->beginFullFakeRender(monitor, damage, face)) {
            error = "Could not compose the card face";
            return nullptr;
        }
        {
            GLState state;
            glEnable(GL_BLEND);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_STENCIL_TEST);
            glDisable(GL_CULL_FACE);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glUseProgram(program);
            glBindVertexArray(vao);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, pane->getTexture()->m_texID);
            glBindSampler(0, 0);
            glUniform1i(faceTexture[0], 0);
            glUniform1i(mode, -1);
            const std::array<float, 9> identity{1, 0, 0, 0, 1, 0, 0, 0, 1};
            glUniformMatrix3fv(matrix, 1, GL_FALSE, identity.data());
            glUniformMatrix3fv(composite, 1, GL_FALSE, identity.data());
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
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

Pose::~Pose() {
    const bool hasFB = composite || matte || !outputs.empty() ||
                       std::ranges::any_of(faces, [](const auto &fb) { return bool(fb); });
    if (hasFB && g_pHyprRenderer && g_pHyprRenderer->glBackend())
        g_pHyprRenderer->glBackend()->makeEGLCurrent();
    outputs.clear();
    matte.reset();
    composite.reset();
    faces = {};
}

FlipTransformer::FlipTransformer(PHLWINDOW window, std::shared_ptr<Pose> pose, std::shared_ptr<FlipShader> shader,
                                 bool glass)
    : m_window(window), m_pose(std::move(pose)), m_shader(std::move(shader)), m_glass(glass) {}

void FlipTransformer::preWindowRender(Render::CRenderContext &, CSurfacePassElement::SRenderData *data) {
    if (snapshots(m_pose->mode) && !m_pose->failed) {
        // The leader draws the cached whole card; other panes draw nothing,
        // and zero alpha also turns off their own backdrop blur. The leader
        // keeps its alpha, which is its blur strength, and serves a matte
        // shaped like the composite, so the background stays blurred.
        if (m_pose->leader != m_window)
            data->fadeAlpha = 0;
        else
            m_pose->contentDrawn = false;
        data->decorate = false;
    }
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

SP<Render::IFramebuffer> FlipTransformer::matte(Render::CRenderContext &ctx) {
    if (!m_pose->composite || !m_pose->composite->getTexture())
        return nullptr;
    if (!m_pose->matte) {
        m_pose->matte = g_pHyprRenderer->createFB("Hyprflip transition matte");
        if (!m_pose->matte->alloc(m_pose->composite->m_size.x, m_pose->composite->m_size.y, DRM_FORMAT_ABGR8888)) {
            m_pose->matte.reset();
            return nullptr;
        }
    }
    GLState state;
    auto guard = g_pHyprRenderer->bindTempFB(ctx, m_pose->matte);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(m_shader->program);
    glBindVertexArray(m_shader->vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_pose->composite->getTexture()->m_texID);
    glBindSampler(0, 0);
    glUniform1i(m_shader->faceTexture[0], 0);
    glUniform1i(m_shader->mode, -2);
    const std::array<float, 9> identity{1, 0, 0, 0, 1, 0, 0, 0, 1};
    glUniformMatrix3fv(m_shader->matrix, 1, GL_FALSE, identity.data());
    glUniformMatrix3fv(m_shader->composite, 1, GL_FALSE, identity.data());
    glDrawArrays(GL_TRIANGLES, 0, 3);
    return m_pose->matte;
}

SP<Render::IFramebuffer> FlipTransformer::outputBuffer(Render::CRenderContext &ctx, const CBox &outBox,
                                                       const SP<Render::IFramebuffer> &in) {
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
    const auto monitor = context.monitor.lock() ? context.monitor.lock() : render.pMonitor.lock();
    if (!monitor || !monitor->resources() || !in.framebuffer->getTexture())
        return in;
    const bool snapshot = snapshots(m_pose->mode);
    if (snapshot && m_pose->leader != w)
        return in; // already cleared and rendered with zero alpha
    CBox outBox = Render::pixelBoxForLogical(context.outputBox, monitor->m_scale);
    if (outBox.empty())
        outBox = {0, 0, monitor->m_transformedSize.x, monitor->m_transformedSize.y};
    if (snapshot && m_pose->contentDrawn && m_pose->composite) {
        // The second request this frame is Hyprland's blur matte.
        if (auto m = this->matte(ctx))
            return {.framebuffer = m, .box = outBox, .success = true};
        return in;
    }
    if (snapshot && !m_pose->dirty && m_pose->composite) {
        m_pose->contentDrawn = true;
        return {.framebuffer = m_pose->composite, .box = outBox, .success = true};
    }
    GLState state;
    if (!m_shader->initialize(m_pose->error)) {
        m_pose->failed = true;
        return in;
    }
    if (snapshot && !m_pose->composite) {
        m_pose->composite = g_pHyprRenderer->createFB("Hyprflip transition");
        if (!m_pose->composite->alloc(outBox.w, outBox.h, DRM_FORMAT_ABGR8888)) {
            m_pose->error = "Could not allocate the card transition";
            m_pose->failed = true;
            return in;
        }
        m_pose->composite->setImageDescription(in.framebuffer->imageDescription());
    }
    auto out = snapshot ? m_pose->composite : outputBuffer(ctx, outBox, in.framebuffer);
    if (!out) {
        m_pose->error = "No compositor work buffer available";
        m_pose->failed = true;
        return in;
    }
    CBox box = m_pose->containerBox.value_or(detail::windowDrawnBox(w, Desktop::View::IGeometric::GEOMETRIC_CURRENT));
    Vector2D offset = w->presentation().floatingOffset() - monitor->m_position;
    if (w->m_workspace && !(w->m_state & Desktop::View::WINDOW_STATE_PINNED))
        offset += w->m_workspace->m_renderOffset->value();
    box.translate(offset).scale(monitor->m_scale);
    render.renderModif.applyToBox(box);
    // A slide along three or more faces captures only the faces it shows.
    SP<Render::IFramebuffer> any;
    for (const auto &face : m_pose->faces)
        if (face && !any)
            any = face;
    if (snapshot && !any) {
        m_pose->failed = true;
        return in;
    }
    const auto &blur = monitor->resources()->m_blurFB;
    const bool backdrop = m_glass && !snapshot && blur && blur->getTexture();
    // Snapshots (makeSnapshotFB) and the cached blur backdrop live in flat
    // monitor-local pixels (m_transformedSize), while drawTransformedWindow
    // enters transform() with ctx projected for the window work buffer (in.box).
    const auto snapshotSize = any ? any->m_size : monitor->m_transformedSize;
    const auto snapshotSample = Mat3x3::outputProjection(snapshotSize, HYPRUTILS_TRANSFORM_NORMAL)
                                    .projectBox(box, HYPRUTILS_TRANSFORM_NORMAL)
                                    .copy()
                                    .transpose();
    const auto backdropSize = blur ? blur->m_size : monitor->m_transformedSize;
    const auto backdropProj = Mat3x3::outputProjection(backdropSize, HYPRUTILS_TRANSFORM_NORMAL)
                                  .projectBox(outBox, HYPRUTILS_TRANSFORM_NORMAL)
                                  .copy()
                                  .transpose();
    auto guard = g_pHyprRenderer->bindTempFB(ctx, out);
    const auto flatOut = Mat3x3::outputProjection(outBox.size(), HYPRUTILS_TRANSFORM_NORMAL);
    const auto matrix =
        flatOut.projectBox(box.copy().translate(-outBox.pos()), HYPRUTILS_TRANSFORM_NORMAL).copy().transpose();
    const auto composite =
        flatOut.projectBox(CBox{0, 0, outBox.w, outBox.h}, HYPRUTILS_TRANSFORM_NORMAL).copy().transpose();
    const auto sample = snapshot ? snapshotSample
                                 : Mat3x3::outputProjection(in.box.size(), HYPRUTILS_TRANSFORM_NORMAL)
                                       .projectBox(box.copy().translate(-in.box.pos()), HYPRUTILS_TRANSFORM_NORMAL)
                                       .copy()
                                       .transpose();
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(m_shader->program);
    glBindVertexArray(m_shader->vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D,
                  (snapshot ? (m_pose->faces[0] ? m_pose->faces[0] : any) : in.framebuffer)->getTexture()->m_texID);
    glBindSampler(0, 0);
    glUniform1i(m_shader->faceTexture[0], 0);
    if (snapshot) {
        // Units 0, 1, 3, 4, 5 and 6 hold faces; unit 2 is the glass backdrop.
        for (unsigned i = 1; i < FACE_UNITS.size(); ++i) {
            const auto &face = m_pose->faces[i] ? m_pose->faces[i] : any;
            const GLenum unit = FACE_UNITS[i];
            glActiveTexture(GL_TEXTURE0 + unit);
            glBindTexture(GL_TEXTURE_2D, face->getTexture()->m_texID);
            glBindSampler(unit, 0);
            glUniform1i(m_shader->faceTexture[i], GLint(unit));
        }
    }
    glUniform1i(m_shader->faceCount, m_pose->count);
    glUniform1f(m_shader->from, m_pose->from);
    glUniform1f(m_shader->travel, m_pose->travel);
    glUniform1i(m_shader->present, int(m_pose->present));
    if (backdrop) {
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, blur->getTexture()->m_texID);
        glBindSampler(2, 0);
        glUniform1i(m_shader->backdrop, 2);
    }
    glUniform1i(m_shader->useBackdrop, backdrop ? 1 : 0);
    if (backdrop) {
        const CBox card =
            m_pose->containerBox.value_or(detail::windowDrawnBox(w, Desktop::View::IGeometric::GEOMETRIC_CURRENT));
        const CBox own = detail::windowDrawnBox(w, Desktop::View::IGeometric::GEOMETRIC_CURRENT);
        const Vector2D extent{std::max(1.0, card.w), std::max(1.0, card.h)};
        const auto corner = [&card, &extent](Vector2D p) { return (p - card.pos()) / extent * 2.0 - Vector2D{1, 1}; };
        const auto low = corner(own.pos()), high = corner(own.pos() + own.size());
        glUniform4f(m_shader->pane, low.x, low.y, high.x, high.y);
    }
    if (!snapshot) {
        // Keep the rotation pivot and perspective anchored on the solid card
        // (`box`, including borders and titlebars) while allowing outer
        // decorations rendered into `in.framebuffer` (e.g. floating drop
        // shadows) to rotate smoothly with the card instead of popping.
        const Vector2D boxExtent{std::max(1.0, box.w), std::max(1.0, box.h)};
        const auto toCard = [&box, &boxExtent](Vector2D p) { return (p - box.pos()) / boxExtent * 2.0 - Vector2D{1, 1}; };
        const auto low = toCard(in.box.pos()), high = toCard(in.box.pos() + in.box.size());
        glUniform4f(m_shader->clipBounds, float(low.x), float(low.y), float(high.x), float(high.y));
    } else {
        glUniform4f(m_shader->clipBounds, -1.F, -1.F, 1.F, 1.F);
    }
    glUniform1i(m_shader->mode, static_cast<int>(m_pose->mode));
    glUniform1f(m_shader->progress, m_pose->progress);
    glUniform1f(m_shader->direction, m_pose->direction);
    glUniform1f(m_shader->aspect, box.w / std::max(1.0, box.h));
    glUniformMatrix3fv(m_shader->matrix, 1, GL_FALSE, matrix.getMatrix().data());
    glUniformMatrix3fv(m_shader->composite, 1, GL_FALSE, composite.getMatrix().data());
    glUniformMatrix3fv(m_shader->sampleMatrix, 1, GL_FALSE, sample.getMatrix().data());
    glUniformMatrix3fv(m_shader->backdropMatrix, 1, GL_FALSE, backdropProj.getMatrix().data());
    const float sine = std::sin(m_pose->angle);
    glUniform3f(m_shader->rotation, std::cos(m_pose->angle), sine,
                projectionScale(sine, m_pose->perspective, m_pose->retreat));
    glUniform1f(m_shader->perspective, m_pose->perspective);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    m_pose->dirty = false;
    if (snapshot)
        m_pose->contentDrawn = true;
    return {.framebuffer = out, .box = outBox, .success = true};
}
} // namespace Hyprflip
