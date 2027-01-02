// SPDX-License-Identifier: MIT
#include "AccentColor.hpp"
#include "Controller.hpp"
#include "ControllerUtil.hpp"
#include "FloatingCards.hpp"
#include "Reveal.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <hyprland/src/desktop/rule/windowRule/WindowRuleApplicator.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/Group.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowGroupMembership.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <sstream>

namespace Hyprflip {
using Clock = std::chrono::steady_clock;
using namespace Desktop::View;
using namespace detail;

// Rebuild a native card from the description the installer saved from
// status before reloading the plugin:
//   <tiled|floating> <active> <unfolded> <x> <y> <w> <h>
//   front <horizontal|vertical> <focused> <address:ratio>...
//   back  <horizontal|vertical> <focused> <address:ratio>...    required without a cover
//   [face <horizontal|vertical> <focused> <address:ratio>...]  each further face, up to CONTAINER_MAX_FACES (six)
//   [name <face from 1> <percent-encoded name>]...
// A quiet restore whose apps are all on one special workspace builds the card there, parked.
//   [cover <0x address>]   a window to cover the card with: it joins as an extra face after the card's own, and the
//                          card shows it, as card <id> cover does. A covered card may have one face of its own.
//                          In a quiet restore, cover may combine with [on <workspace>] and/or [stage <token>]
//                          (never reveal) to pull staged apps directly under the cover without flashing them.
Result Controller::restore(const std::string &arguments) {
    std::istringstream input(arguments);
    std::string mode, token;
    ContainerSnapshot snapshot;
    input >> mode;
    const bool quiet = mode == "quiet";
    if (quiet)
        input >> mode;
    if (!(input >> snapshot.active >> snapshot.unfolded >> snapshot.x >> snapshot.y >> snapshot.width >>
          snapshot.height) ||
        (mode != "tiled" && mode != "floating") || snapshot.active >= CONTAINER_MAX_FACES || snapshot.unfolded > 1 ||
        !std::isfinite(snapshot.x) || !std::isfinite(snapshot.y) || !std::isfinite(snapshot.width) ||
        !std::isfinite(snapshot.height) || snapshot.width < 0 || snapshot.height < 0)
        return {false, "Use restore [quiet] <tiled|floating> <active> <unfolded> <x> <y> <w> <h> front ... back ... "
                       "[face ...] [cover <0xaddr>] [owner <name>]"};
    unsigned faces = 2;
    int side = -1;
    bool sawFront = false, sawBack = false, sawFaces = false;
    std::optional<uintptr_t> coverAddress;
    std::optional<uint32_t> destWorkspace;
    std::optional<int64_t> gapOverride;
    bool doReveal = false;
    std::string coverText, owner, stageToken;
    const auto parse = [](const std::string &text, uintptr_t &value) {
        if (!text.starts_with("0x"))
            return false;
        const auto [end, error] = std::from_chars(text.data() + 2, text.data() + text.size(), value, 16);
        return error == std::errc{} && end == text.data() + text.size();
    };
    std::array<std::string, CONTAINER_MAX_FACES> names;
    while (input >> token) {
        if (token == "name") {
            // name <face from 1> <name, percent-encoded so it is one word>
            unsigned face = 0;
            std::string encoded, decoded;
            if (!(input >> face >> encoded) || !face || face > CONTAINER_MAX_FACES)
                return {false, "Use name <face> <percent-encoded name> in a card description."};
            for (size_t i = 0; i < encoded.size(); ++i) {
                unsigned byte = static_cast<unsigned char>(encoded[i]);
                if (encoded[i] == '%' && i + 2 < encoded.size() &&
                    std::isxdigit(static_cast<unsigned char>(encoded[i + 1])) &&
                    std::isxdigit(static_cast<unsigned char>(encoded[i + 2]))) {
                    const auto [end, ec] = std::from_chars(encoded.data() + i + 1, encoded.data() + i + 3, byte, 16);
                    if (ec == std::errc{} && end == encoded.data() + i + 3)
                        i += 2;
                    else
                        byte = static_cast<unsigned char>(encoded[i]);
                }
                if (byte == '\n' || byte == '\r' || byte == '\t')
                    decoded += ' ';
                else if (byte >= 32 && byte != 127)
                    decoded += static_cast<char>(byte);
            }
            names[face - 1] = truncateUtf8(decoded, CONTAINER_NAME_SIZE - 1);
            continue;
        }
        if (token == "owner") {
            // At most once, after the faces, before or after the cover: the card is marked from its first frame.
            if (!owner.empty() || !sawFaces || !(input >> owner) || !ownerName(owner))
                return {false, "Use owner <name> once, after the faces, in a card description (letters, digits, '.', "
                               "'_' or '-', at most 32)."};
            side = -1;
            continue;
        }
        if (token == "gap") {
            std::string gapText;
            int64_t parsed = -1;
            if (gapOverride || !sawFaces || !(input >> gapText))
                return {false, "Use gap <0..128> once, after the faces, in a card description."};
            const auto [end, ec] = std::from_chars(gapText.data(), gapText.data() + gapText.size(), parsed);
            if (ec != std::errc{} || end != gapText.data() + gapText.size() || parsed < 0 || parsed > 128)
                return {false, "Use gap <0..128> once, after the faces, in a card description."};
            gapOverride = parsed;
            side = -1;
            continue;
        }
        if (token == "cover") {
            // At most once, after the faces: no app follows it.
            uintptr_t value = 0;
            if (coverAddress || !sawFaces || !(input >> coverText) || !parse(coverText, value))
                return {false, "Use cover <0x address> once, after the faces, in a card description."};
            coverAddress = value;
            side = -1;
            continue;
        }
        if (token == "on") {
            uint32_t ws = 0;
            std::string wsText;
            if (!quiet || destWorkspace || !sawFaces || !(input >> wsText))
                return {false, "Use on <workspace> once, after the faces, in a quiet card description."};
            const auto [end, ec] = std::from_chars(wsText.data(), wsText.data() + wsText.size(), ws);
            if (ec != std::errc{} || end != wsText.data() + wsText.size() || !ws || ws > INT32_MAX)
                return {false, "Use on <workspace> with a positive workspace number."};
            destWorkspace = ws;
            side = -1;
            continue;
        }
        if (token == "reveal") {
            if (!quiet || doReveal || !sawFaces)
                return {false, "Use reveal once, after the faces, in a quiet card description."};
            doReveal = true;
            side = -1;
            continue;
        }
        if (token == "stage") {
            std::string tok;
            const auto valid = [](std::string_view v) {
                return !v.empty() && v.size() <= 64 &&
                       std::ranges::all_of(v, [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; });
            };
            if (!quiet || !stageToken.empty() || !sawFaces || !(input >> tok) || !valid(tok))
                return {false, "Use stage <token> once, after the faces, in a quiet card description."};
            stageToken = std::move(tok);
            side = -1;
            continue;
        }
        if (token == "front" || token == "back" || token == "face") {
            // The cover comes last: a face after it would put apps in a card the line already closed.
            if (coverAddress)
                return {false, "Use cover <0x address> once, after the faces, in a card description."};
            if (!owner.empty())
                return {false, "Use owner <name> once, after the faces, in a card description (letters, digits, '.', "
                               "'_' or '-', at most 32)."};
            if (gapOverride)
                return {false, "Use gap <0..128> once, after the faces, in a card description."};
            if (destWorkspace || doReveal || !stageToken.empty())
                return {false, "Place on <workspace>, reveal and stage after the faces in a card description."};
            if ((token == "front" && sawFront) || (token == "back" && sawBack))
                return {false, "Each face may appear only once in a card description."};
            // A further face comes after the back: before it, its number would be taken from the back's.
            if (token == "face" && !sawBack)
                return {false, "Each face needs an axis and a focused app address."};
            if (token == "face" && faces >= CONTAINER_MAX_FACES)
                return {false, "A card has at most " + std::to_string(CONTAINER_MAX_FACES) + " faces."};
            sawFaces = true;
            sawFront |= token == "front";
            sawBack |= token == "back";
            side = token == "front" ? 0 : token == "back" ? 1 : faces++;
            std::string axis, focused;
            if (!(input >> axis >> focused) || (axis != "horizontal" && axis != "vertical") ||
                !parse(focused, snapshot.focused[side]))
                return {false, "Each face needs an axis and a focused app address."};
            snapshot.vertical[side] = axis == "vertical";
            continue;
        }
        const auto colon = token.find(':');
        uintptr_t window = 0;
        double ratio = 0;
        if (side < 0 || colon == std::string::npos || snapshot.count[side] >= CONTAINER_MAX_PANES ||
            !parse(token.substr(0, colon), window))
            return {false, "Invalid app in the card description."};
        const auto text = token.substr(colon + 1);
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), ratio);
        if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(ratio) || ratio <= 0)
            return {false, "Invalid app proportion in the card description."};
        snapshot.windows[side][snapshot.count[side]] = window;
        snapshot.ratios[side][snapshot.count[side]++] = ratio;
    }
    // The card's own faces: two or more, or one under a cover.
    const unsigned own = coverAddress && !sawBack ? 1 : faces;
    const unsigned active = snapshot.active;
    if (coverAddress) {
        if (doReveal)
            return {false, "A covered card does not take reveal."};
        if (own + 1 > CONTAINER_MAX_FACES)
            return {false, "A card has at most " + std::to_string(CONTAINER_MAX_FACES) + " faces, its cover included."};
        if (snapshot.unfolded)
            return {false, "Fold the card before covering it."};
        if (mode != "tiled")
            return {false, "A covered card is restored tiled."};
    }
    for (unsigned s = 0; s < own; ++s)
        names[s].copy(snapshot.names[s], CONTAINER_NAME_SIZE - 1);
    for (unsigned s = 0; s < own; ++s)
        if (!snapshot.count[s])
            return {false, own > 2 || coverAddress ? "Every face of a card needs an app."
                                                   : "A card needs apps on both faces."};
    if (active >= own)
        return {false, "The shown face is not one of the card's faces."};
    std::vector<PHLWINDOW> apps;
    for (unsigned s = 0; s < own; ++s)
        for (unsigned i = 0; i < snapshot.count[s]; ++i)
            for (const auto &w : Desktop::windowState()->windows())
                if (reinterpret_cast<uintptr_t>(w.get()) == snapshot.windows[s][i]) {
                    if (isCoverOnly(w))
                        return {false, COVER_ONLY_WINDOW};
                    if (find(w))
                        return {false, "An app in that card already belongs to another card."};
                    apps.push_back(w);
                }
    PHLWINDOW cover;
    unsigned coverAt = own;
    bool parked = false;
    bool allowStageSpecial = false;
    bool coverStaged = false;
    if (coverAddress) {
        // The checks card <id> cover makes, with its sentences.
        for (const auto &candidate : Desktop::windowState()->windows())
            if (reinterpret_cast<uintptr_t>(candidate.get()) == *coverAddress && candidate->mapped())
                cover = candidate;
        if (!cover)
            return {false, "No window has address " + coverText + "."};
        if (std::ranges::contains(apps, cover))
            return {false, "That window is already on one of the card's faces."};
        if (find(cover) || cover->grouping().group())
            return {false, "That window is already in a card, pair or group. Release it first."};
        if (Fullscreen::controller()->isFullscreen(cover))
            return {false, "Leave fullscreen before covering a card with that window."};
        const auto space = cover->m_workspace;
        if (!space || space->type() == Workspace::eWorkspaceType::SPECIAL)
            return {false, "Bring the card back from its special workspace before covering it."};
        if (destWorkspace && space->numberedID() != *destWorkspace)
            return {false, "Move the window to the card's workspace before covering the card with it."};
        coverStaged = quiet && (!stageToken.empty() || destWorkspace.has_value());
        if (coverStaged) {
            m_stages.prune();
            for (const auto &w : apps)
                if (w->mapped() && w->m_workspace && w->m_workspace->type() == Workspace::eWorkspaceType::SPECIAL) {
                    if (!m_stages.isStageWorkspace(w->m_workspace))
                        return {false, "Unhide the parked app before assembling this card."};
                    allowStageSpecial = true;
                }
        } else {
            // The apps come to the cover's workspace first, earlier in the same batch.
            for (const auto &w : apps)
                if (w->mapped() && w->m_workspace != space)
                    return {false, "Move the window to the card's workspace before covering the card with it."};
        }
        if (auto problem = unavailable(cover); !problem.empty())
            return {false, problem};
        // The cover is the last face, alone, and the card shows it from its first frame.
        snapshot.windows[coverAt][0] = *coverAddress;
        snapshot.ratios[coverAt][0] = 1;
        snapshot.count[coverAt] = 1;
        snapshot.focused[coverAt] = *coverAddress;
        snapshot.vertical[coverAt] = false;
        std::fill(std::begin(snapshot.names[coverAt]), std::end(snapshot.names[coverAt]), '\0');
        const auto coverName = truncateUtf8(FloatingCards::appName(cover), CONTAINER_NAME_SIZE - 1);
        coverName.copy(snapshot.names[coverAt], CONTAINER_NAME_SIZE - 1);
        snapshot.active = coverAt;
        apps.push_back(cover);
    }
    snapshot.faces = coverAddress ? own + 1 : own;
    // A card parked out of sight, as an update puts it back: a quiet restore builds it on its special workspace
    // when every app is on that one workspace (unless assembling onto a numbered destination with on <ws>).
    // A cover never goes along out of sight.
    if (quiet && !cover && !apps.empty()) {
        if (destWorkspace) {
            m_stages.prune();
            for (const auto &w : apps)
                if (w->m_workspace && w->m_workspace->type() == Workspace::eWorkspaceType::SPECIAL) {
                    if (!m_stages.isStageWorkspace(w->m_workspace))
                        return {false, "Unhide the parked app before assembling this card."};
                    allowStageSpecial = true;
                }
        } else {
            const auto space = apps.front()->m_workspace;
            parked = space && space->type() == Workspace::eWorkspaceType::SPECIAL &&
                     std::ranges::all_of(apps, [&](const PHLWINDOW &w) { return w->m_workspace == space; });
        }
    }
    if (quiet ? scriptBusy(apps) : inputBusy())
        return {false, "Finish the active grab or drag before restoring a card."};
    if (!FloatingCards::canCreate(snapshot, mode == "floating"))
        return {false, FloatingCards::fitProblem(snapshot, mode == "floating")};
    // A quiet restore leaves the focus alone, unless it is on one of the card's
    // apps or its cover: it then goes to the shown side, never staying on a hidden one.
    const auto focused = reinterpret_cast<uintptr_t>(Desktop::focusState()->window().get());
    bool member = false;
    for (unsigned s = 0; s < snapshot.faces; ++s)
        for (unsigned i = 0; i < snapshot.count[s]; ++i)
            member |= focused && snapshot.windows[s][i] == focused;
    const bool stagedAssembly = destWorkspace.has_value() || doReveal || coverStaged;
    std::vector<PHLWINDOW> wasLocal;
    bool anyArriving = false;
    std::vector<std::pair<PHLWINDOW, std::optional<bool>>> savedNoAnim;
    if (stagedAssembly) {
        if (doReveal) {
            for (const auto &w : apps) {
                const bool local = destWorkspace ? (w->m_workspace && w->m_workspace->numberedID() == *destWorkspace)
                                                 : (w->m_workspace && w->m_workspace->visible());
                if (local)
                    wasLocal.push_back(w);
            }
            std::vector<PHLWINDOW> plannedVisible;
            for (unsigned s = 0; s < snapshot.faces; ++s)
                if (snapshot.unfolded || s == snapshot.active)
                    for (unsigned i = 0; i < snapshot.count[s]; ++i)
                        for (const auto &w : apps)
                            if (reinterpret_cast<uintptr_t>(w.get()) == snapshot.windows[s][i])
                                plannedVisible.push_back(w);
            anyArriving = std::ranges::any_of(plannedVisible,
                                              [&](const PHLWINDOW &w) { return !std::ranges::contains(wasLocal, w); });
            // Hold a snapshot of a local tile that is about to be replaced by arriving panes,
            // so its space does not flash wallpaper while the arriving panes paint at their new size.
            if (anyArriving && m_frames) {
                auto localAnchor = std::ranges::find_if(wasLocal, [&](const PHLWINDOW &w) {
                    return w->m_workspace && w->m_workspace->visible() && !std::ranges::contains(plannedVisible, w);
                });
                if (localAnchor != wasLocal.end())
                    m_frames->capture([&]() { Reveal::hold({*localAnchor}, {.whole = false, .extraTop = 0}); });
            }
        }
        for (const auto &w : apps) {
            auto &noAnim = w->m_ruleApplicator->noAnim();
            std::optional<bool> prev;
            if (noAnim.hasValue() && noAnim.getPriority() == Desktop::Types::PRIORITY_SET_PROP)
                prev = noAnim.value();
            savedNoAnim.emplace_back(w, prev);
            noAnim.set(true, Desktop::Types::PRIORITY_SET_PROP);
        }
    }
    const auto restoreNoAnim = [&](const PHLWINDOW &w, std::optional<bool> prev) {
        auto &noAnim = w->m_ruleApplicator->noAnim();
        if (prev)
            noAnim.set(*prev, Desktop::Types::PRIORITY_SET_PROP);
        else
            noAnim.unset(Desktop::Types::PRIORITY_SET_PROP);
    };
    const uint32_t createDest =
        destWorkspace.value_or(coverStaged && cover->m_workspace ? cover->m_workspace->numberedID().value_or(0) : 0);
    uint64_t id = 0, pairID = 0;
    {
        const ScopedMutating guard(m_mutating);
        // A covered card is founded on its cover, so it takes the cover's tile exactly.
        id = FloatingCards::create(snapshot, mode == "floating", !quiet || member, cover ? coverAt : 0, parked,
                                   createDest, allowStageSpecial);
        pairID = id ? m_nextID++ : 0;
        if (id) {
            m_pairs.push_back(Pair{.id = pairID,
                                   .containerID = id,
                                   .providerEpoch = FloatingCards::EPOCH,
                                   .owner = owner,
                                   .gap = gapOverride});
            if (cover) {
                // As card <id> cover leaves it: the cover shown, the requested face to return to.
                auto &p = m_pairs.back();
                p.cover = cover;
                if (const auto s = state(p))
                    p.uncoverTo = s->focused[active];
                remember(p, active, coverAt);
            }
        }
    }
    if (id && !stageToken.empty())
        m_stages.end(stageToken, false);
    if (id && !stagedAssembly && gapOverride)
        syncFrames();
    if (stagedAssembly) {
        for (const auto &w : apps) {
            w->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_ON_WORKSPACE);
            w->presentation().alpha(WINDOW_ALPHA_MOVE_FROM_WORKSPACE)->setValueAndWarp(1.F);
        }
        if (id)
            syncFrames();
        bool revealed = false;
        std::vector<PHLWINDOW> shown;
        if (id && doReveal && anyArriving) {
            if (auto *p = pairID ? find(pairID) : nullptr)
                if (const auto s = state(*p)) {
                    for (unsigned faceIdx = 0; faceIdx < s->count; ++faceIdx)
                        if (s->unfolded || faceIdx == s->active)
                            shown.insert(shown.end(), s->faces[faceIdx].begin(), s->faces[faceIdx].end());
                    if (!std::ranges::any_of(
                            shown, [](const PHLWINDOW &w) { return Fullscreen::controller()->isFullscreen(w); })) {
                        const Reveal::Card whole{.whole = true, .extraTop = p->frame ? CardFrames::headerHeight() : 0};
                        revealed = Reveal::reveal(shown, 1.F, whole, Reveal::Slide::None, false, true);
                    }
                }
        }
        for (const auto &[w, prev] : savedNoAnim)
            if (!revealed || !std::ranges::contains(shown, w))
                restoreNoAnim(w, prev);
    }
    if (cover)
        if (auto *p = pairID ? find(pairID) : nullptr) {
            damage(*p);
            if (m_frames)
                m_frames->refresh(true);
        }
    if (!id) {
        const auto why = FloatingCards::fitProblem(snapshot, mode == "floating");
        return {false, why.empty() ? "The card could not be restored; its apps stay open." : why};
    }
    return {true, "ok"};
}
std::string Controller::status() {
    reconcile();
    std::string json =
        "{\"version\":\"" HYPRFLIP_VERSION "\",\"loaded_file\":" + m_loadedFile +
        ",\"marked\":" + address(m_marked.lock()) +
        ",\"transition\":" + quote(name(transition(m_settings.transition->value()).value_or(Transition::Flip))) +
        ",\"transition_modes\":[\"flip\",\"vertical\",\"slide\",\"fade\",\"dissolve\",\"portal\",\"instant\"]" +
        ",\"capture_ms\":" + std::format("{}", jsonNumber(m_captureMs)) +
        // What the last turn did with Hyprglass's glass. A window that missed it in a frame has flickered.
        std::format(",\"turn_glass\":{{\"drawn\":{},\"missed\":{}}}", m_glassDrawn, m_glassMissed) +
        ",\"card_frame\":false" + ",\"card_gap\":" + std::to_string(m_settings.cardGap->value()) +
        ",\"accent_ring\":" + (m_settings.accentRing->value() ? "true" : "false") +
        ",\"nearby_card\":" + (m_settings.nearbyCard->value() ? "true" : "false") + ",\"accent_color\":" +
        quote(parseAccent(m_settings.accentColor->value()) ? m_settings.accentColor->value() : "") +
        ",\"fullscreen_divider\":" + std::to_string(m_settings.fullscreenDivider->value()) + ",\"divider_color\":" +
        quote(parseAccent(m_settings.dividerColor->value()) ? m_settings.dividerColor->value() : "") +
        ",\"drag_to_add\":" + (m_settings.dragToAdd->value() ? "true" : "false") +
        ",\"fullscreen_focus\":" + (FloatingCards::focusShared() ? "true" : "false") +
        ",\"drop_targets\":" + (m_drop ? m_drop->status() : "[]") + ",\"animating\":" + (m_turn ? "true" : "false") +
        ",\"peek_available\":true,\"peeking\":" + (m_peek ? "true" : "false") +
        ",\"progress\":" + std::format("{}", jsonNumber(m_turn ? m_turn->timeline.progress() : 0.0)) +
        ",\"swiping\":" + (m_turn && m_turn->dragging ? "true" : "false") +
        ",\"last_fallback\":" + quote(m_lastFallback) + ",\"pairs\":[";
    bool first = true;
    for (const auto &p : m_pairs) {
        if (p.containerID)
            continue;
        const auto g = p.group.lock();
        if (!first)
            json += ',';
        first = false;
        json += std::format("{{\"id\":{},\"front\":{},\"back\":{},\"current\":{}}}", p.id, address(p.windows[0].lock()),
                            address(p.windows[1].lock()), address(g ? g->current() : nullptr));
    }
    json += "],\"containers\":[";
    first = true;
    for (const auto &p : m_pairs) {
        if (!p.containerID)
            continue;
        auto s = state(p);
        if (!s)
            continue;
        if (!first)
            json += ',';
        first = false;
        // Faces are the card's own: a cover's face is left out of every list and number.
        const auto coverAt = coverFace(p, *s);
        const auto own = ownFaces(*s, coverAt);
        const auto shown = own[reportedFace(p, *s)];
        json += std::format(
            "{{\"id\":{},\"active\":{},\"unfolded\":{},\"current\":{},\"cover\":{},\"covered\":{},"
            "\"owner\":{},\"gap\":{},\"box\":[{},{},{},{}],\"faces\":[",
            p.id, reportedFace(p, *s), s->unfolded ? "true" : "false", address(s->focused[shown]),
            coverAt ? address(s->faces[*coverAt][0]) : "null", coverAt && s->active == *coverAt ? "true" : "false",
            p.owner.empty() ? "null" : quote(p.owner), p.gap ? std::to_string(*p.gap) : "null",
            jsonNumber(s->geometry.x), jsonNumber(s->geometry.y), jsonNumber(s->geometry.w),
            jsonNumber(s->geometry.h));
        for (unsigned i = 0; i < own.size(); ++i) {
            if (i)
                json += ',';
            json += '[';
            bool firstWindow = true;
            for (const auto &w : s->faces[own[i]]) {
                if (!firstWindow)
                    json += ',';
                firstWindow = false;
                json += address(w);
            }
            json += ']';
        }
        json += "],\"names\":[";
        for (unsigned i = 0; i < own.size(); ++i)
            json += (i ? "," : "") + quote(s->names[own[i]]);
        json += "],\"native_group\":" + std::string(p.providerEpoch == FloatingCards::EPOCH ? "true" : "false") +
                ",\"fullscreen\":" +
                std::string(
                    std::ranges::any_of(s->windows(),
                                        [](const auto &w) { return Fullscreen::controller()->isFullscreen(w.lock()); })
                        ? "true"
                        : "false") +
                ",\"floating\":" + std::string(s->focused[s->active]->isFloating() ? "true" : "false");
        const auto space = s->focused[s->active]->m_workspace;
        const bool special = space && space->type() == Workspace::eWorkspaceType::SPECIAL;
        const int64_t spaceId = space && space->numberedID() ? static_cast<int64_t>(*space->numberedID()) : 0;
        const std::string spaceName = space ? (special ? space->addressableName() : space->displayName()) : "";
        json += ",\"workspace\":{\"id\":" + std::to_string(spaceId) + ",\"name\":" + quote(spaceName) +
                ",\"special\":" + (special ? "true" : "false") + "},\"layouts\":[";
        for (const unsigned side : own) {
            if (side != own.front())
                json += ',';
            json += "{\"axis\":" + quote(s->vertical[side] ? "vertical" : "horizontal") +
                    ",\"focused\":" + address(s->focused[side]) + ",\"ratios\":[";
            for (unsigned i = 0; i < s->faces[side].size(); ++i) {
                if (i)
                    json += ',';
                json += std::format("{}", jsonNumber(s->ratios[side][i]));
            }
            json += "]}";
        }
        json += "]}";
    }
    std::erase_if(m_dropzones, [](const auto &entry) {
        const auto a = entry.second.anchor.lock();
        return !a || !a->mapped();
    });
    std::string registeredDropzones = "[";
    bool firstDz = true;
    for (const auto &[id, dz] : m_dropzones) {
        const auto anchor = dz.anchor.lock();
        if (!anchor || !anchor->mapped())
            continue;
        if (!firstDz)
            registeredDropzones += ',';
        firstDz = false;
        if (dz.screen)
            registeredDropzones += std::format("{{\"id\":{},\"window\":{},\"screen\":true,\"label\":{}}}", quote(id),
                                               address(anchor), quote(dz.label));
        else
            registeredDropzones += std::format("{{\"id\":{},\"window\":{},\"box\":[{},{},{},{}],\"label\":{}}}",
                                               quote(id), address(anchor), jsonNumber(dz.x), jsonNumber(dz.y),
                                               jsonNumber(dz.w), jsonNumber(dz.h), quote(dz.label));
    }
    registeredDropzones += ']';
    std::string stageWorkspaces = "[";
    bool firstStage = true;
    for (const auto &ws : m_stages.activeWorkspaces()) {
        if (!firstStage)
            stageWorkspaces += ',';
        firstStage = false;
        stageWorkspaces += quote(ws);
    }
    stageWorkspaces += ']';
    return json + "],\"card_frames\":" + (m_frames ? m_frames->status() : "[]") +
           ",\"card_rings\":" + (m_frames ? m_frames->rings() : "[]") +
           ",\"card_dividers\":" + (m_frames ? m_frames->dividers() : "[]") +
           ",\"native_cards\":true,\"floating_cards\":true,\"workspace_protection\":true,\"container_provider\":true" +
           ",\"layout_controls\":true,\"repair_cards\":true,\"card_ungroup\":true,\"card_cover\":true,"
           "\"restore_cover\":true,\"restore_parked\":true,\"card_owner\":true,\"card_gap_override\":true,"
           "\"pane_replacement\":true,"
           "\"dropzones\":true,\"dropzone_screen\":true,\"registered_dropzones\":" +
           registeredDropzones + ",\"card_attach\":true,\"stage\":true,\"stage_cover\":true,\"reveal_ready\":true" +
           ",\"stage_workspaces\":" + stageWorkspaces +
           ",\"reveal\":true,\"reveal_slide\":true,\"reveal_still\":true,\"last_slide_wait_ms\":" +
           (Reveal::lastSlideWait() ? std::to_string(static_cast<long>(std::lround(*Reveal::lastSlideWait())))
                                    : "null") +
           ",\"container_max_panes\":" + std::to_string(CONTAINER_MAX_PANES) +
           ",\"container_max_faces\":" + std::to_string(CONTAINER_MAX_FACES) +
           ",\"close_reasons\":" + std::string(m_closeWatch.complete() ? "true" : "false") +
           ",\"closes\":" + m_closes.json(Clock::now(), m_closeWatch.complete(), m_closeWatch) +
           ",\"switcher\":" + m_switcher->status() +
           ",\"switch_pending\":" + (m_switch && !m_switch->open ? "true" : "false") +
           ",\"card_picker\":true,\"picker\":" + (m_picker ? m_picker->status() : "{\"active\":false}") + "}";
}
} // namespace Hyprflip
