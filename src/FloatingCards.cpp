#include "FloatingCards.hpp"
#include "FunctionHook.hpp"
#include "SplitLayout.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <hyprland/src/config/shared/workspace/WorkspaceRuleManager.hpp>
#include <hyprland/src/config/values/types/CssGapValue.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/Group.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowGroupMembership.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/helpers/MiscFunctions.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/layout/target/WindowGroupTarget.hpp>
#include <hyprland/src/layout/target/WindowTarget.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/decorations/DecorationPositioner.hpp>
#include <hyprland/src/render/decorations/IHyprWindowDecoration.hpp>
#include <hyprland/src/state/WorkspaceState.hpp>
#include <hyprland/src/state/workspace/Resolver.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <map>
#include <memory>
#include <numeric>
#include <unordered_map>
#include <utility>

namespace Hyprflip::FloatingCards {
using namespace Desktop::View;
using namespace Layout;
namespace {
struct Card;
std::map<uint64_t, std::shared_ptr<Card>> cards;
uint64_t nextID = 1;
PHLWINDOW resolve(uintptr_t address) {
    for (const auto &w : Desktop::windowState()->windows())
        if (reinterpret_cast<uintptr_t>(w.get()) == address && w->mapped())
            return w;
    return nullptr;
}
uintptr_t addr(PHLWINDOW w) { return reinterpret_cast<uintptr_t>(w.get()); }

// Total solid frame extents around a floating window's content rectangle:
// borders plus reserved/included decorations (such as hyprbars titlebars).
// `getBoxWithIncludedDecos` already includes borders when present, so combine
// with `borderSize()` and `getWindowDecorationReserved` via max (never double-adding).
SBoxExtents floatingFrame(const PHLWINDOW &w, bool active) {
    if (!active || !w || Fullscreen::controller()->isFullscreen(w))
        return {};
    const double b = std::max(0.0, static_cast<double>(w->presentation().borderSize()));
    SBoxExtents ext{{b, b}, {b, b}};
    const auto full = w->getFullWindowReservedArea();
    ext.topLeft.x = std::max(ext.topLeft.x, full.topLeft.x);
    ext.topLeft.y = std::max(ext.topLeft.y, full.topLeft.y);
    ext.bottomRight.x = std::max(ext.bottomRight.x, full.bottomRight.x);
    ext.bottomRight.y = std::max(ext.bottomRight.y, full.bottomRight.y);
    if (g_pDecorationPositioner) {
        const auto res = g_pDecorationPositioner->getWindowDecorationReserved(w);
        ext.topLeft.x = std::max(ext.topLeft.x, res.topLeft.x);
        ext.topLeft.y = std::max(ext.topLeft.y, res.topLeft.y);
        ext.bottomRight.x = std::max(ext.bottomRight.x, res.bottomRight.x);
        ext.bottomRight.y = std::max(ext.bottomRight.y, res.bottomRight.y);
        const auto current = w->geometricBox(IGeometric::GEOMETRIC_CURRENT);
        const auto included = g_pDecorationPositioner->getBoxWithIncludedDecos(w);
        if (included.w >= 1 && included.h >= 1) {
            ext.topLeft.x = std::max(ext.topLeft.x, current.x - included.x);
            ext.topLeft.y = std::max(ext.topLeft.y, current.y - included.y);
            ext.bottomRight.x = std::max(ext.bottomRight.x, (included.x + included.w) - (current.x + current.w));
            ext.bottomRight.y = std::max(ext.bottomRight.y, (included.y + included.h) - (current.y + current.h));
        }
    }
    return ext;
}

// Decoration overhang beyond borderSize (e.g. a 30px titlebar above the card's
// outer logical box, which already accounts for borderSize).
SBoxExtents floatingDeco(const PHLWINDOW &w, bool active) {
    if (!active || !w || Fullscreen::controller()->isFullscreen(w))
        return {};
    const double b = std::max(0.0, static_cast<double>(w->presentation().borderSize()));
    const auto frame = floatingFrame(w, true);
    return {
        {std::max(0.0, frame.topLeft.x - b), std::max(0.0, frame.topLeft.y - b)},
        {std::max(0.0, frame.bottomRight.x - b), std::max(0.0, frame.bottomRight.y - b)},
    };
}

// Hyprland's tiled window target: gaps_in on every edge that does not touch
// the work area (gaps_out is already outside it).
CBox withInnerGaps(CBox box, const CBox &area, PHLWORKSPACE workspace) {
    static auto value = CConfigValue<Config::IComplexConfigValue>("general:gaps_in");
    const auto rule = workspace ? Config::workspaceRuleMgr()->getWorkspaceRuleFor(workspace) : std::nullopt;
    auto g =
        rule.and_then([](auto r) { return r.m_gapsIn; }).value_or(*static_cast<Config::CCssGapData *>(value.ptr()));
    const auto sticks = [](double a, double b) { return std::abs(a - b) < 2; };
    const double left = sticks(box.x, area.x) ? 0 : g.m_left;
    const double top = sticks(box.y, area.y) ? 0 : g.m_top;
    const double right = sticks(box.x + box.w, area.x + area.w) ? 0 : g.m_right;
    const double bottom = sticks(box.y + box.h, area.y + area.h) ? 0 : g.m_bottom;
    return {box.x + left, box.y + top, std::max(1.0, box.w - left - right), std::max(1.0, box.h - top - bottom)};
}
HANDLE plugin = nullptr;
CFunctionHook *focusHook = nullptr, *hitHook = nullptr, *setPosHook = nullptr, *assignSpaceHook = nullptr,
              *desiredGeomHook = nullptr, *recalcHook = nullptr;

// Only the core-owned CGroup target enters a layout. PaneTarget hooks intercept
// CWindowTarget operations for card members to turn the group's outer geometry
// into a pane rectangle without replacing CWindow's private m_target.
struct PaneTarget {
    SP<CWindowTarget> original;
    std::weak_ptr<Card> card;
    // The layout's last box for this pane went unused: its card was parked (setPositionGlobal).
    bool kept = false;

    static SP<PaneTarget> create(SP<CWindowTarget> original, const std::shared_ptr<Card> &card);
    PHLWINDOW window() const { return original ? original->window() : nullptr; }
    void warpPositionSize() {
        if (original)
            original->warpPositionSize();
    }
    void damageEntire() {
        if (original)
            original->damageEntire();
    }
    void setPositionGlobal(CWindowTarget *self, const STargetBox &box, uint8_t flags);
    void assignToSpace(CWindowTarget *self, const SP<CSpace> &space, std::optional<Vector2D> focal);
    void recalc(ITarget *self);
    std::expected<SGeometryRequested, eGeometryFailure> desiredGeometry(CWindowTarget *self);
};
std::unordered_map<ITarget *, SP<PaneTarget>> paneMap;

SP<PaneTarget> PaneTarget::create(SP<CWindowTarget> original, const std::shared_ptr<Card> &card) {
    auto p = makeShared<PaneTarget>();
    p->original = std::move(original);
    p->card = card;
    if (p->original)
        paneMap[p->original.get()] = p;
    return p;
}
void unregisterPane(const SP<PaneTarget> &p) {
    if (!p || !p->original)
        return;
    if (const auto it = paneMap.find(p->original.get()); it != paneMap.end() && it->second == p)
        paneMap.erase(it);
}
using SetPositionGlobalFn = void (*)(CWindowTarget *, const STargetBox &, uint8_t);
using AssignToSpaceFn = void (*)(CWindowTarget *, const SP<CSpace> &, std::optional<Vector2D>);
using DesiredGeometryFn = std::expected<SGeometryRequested, eGeometryFailure> (*)(CWindowTarget *);
using RecalcFn = void (*)(ITarget *);

void callOrigSetPositionGlobal(CWindowTarget *self, const STargetBox &box, uint8_t flags) {
    if (setPosHook)
        reinterpret_cast<SetPositionGlobalFn>(setPosHook->m_original)(self, box, flags);
    else
        self->setPositionGlobal(box, flags);
}
void callOrigRecalc(ITarget *self) {
    if (recalcHook)
        reinterpret_cast<RecalcFn>(recalcHook->m_original)(self);
    else
        self->recalc();
}

void paneSetPositionGlobal(CWindowTarget *self, const STargetBox &box, uint8_t flags) {
    if (const auto it = paneMap.find(self); it != paneMap.end()) {
        auto p = it->second;
        p->setPositionGlobal(self, box, flags);
        return;
    }
    callOrigSetPositionGlobal(self, box, flags);
}
void paneAssignToSpace(CWindowTarget *self, const SP<CSpace> &space, std::optional<Vector2D> focal) {
    if (const auto it = paneMap.find(self); it != paneMap.end()) {
        auto p = it->second;
        p->assignToSpace(self, space, focal);
        return;
    }
    if (assignSpaceHook && assignSpaceHook->m_original)
        reinterpret_cast<AssignToSpaceFn>(assignSpaceHook->m_original)(self, space, focal);
}
std::expected<SGeometryRequested, eGeometryFailure> paneDesiredGeometry(CWindowTarget *self) {
    if (const auto it = paneMap.find(self); it != paneMap.end()) {
        auto p = it->second;
        return p->desiredGeometry(self);
    }
    if (desiredGeomHook && desiredGeomHook->m_original)
        return reinterpret_cast<DesiredGeometryFn>(desiredGeomHook->m_original)(self);
    auto box = self->position();
    return SGeometryRequested{box.size().clamp({40, 40}), box.pos()};
}
void paneRecalc(ITarget *self) {
    if (const auto it = paneMap.find(self); it != paneMap.end()) {
        auto p = it->second;
        p->recalc(self);
        return;
    }
    callOrigRecalc(self);
}
struct Card {
    // Faces 0..count-1 are in use; the rest stay empty.
    std::array<std::vector<PHLWINDOWREF>, CONTAINER_MAX_FACES> faces;
    std::array<PHLWINDOWREF, CONTAINER_MAX_FACES> focused;
    std::array<bool, CONTAINER_MAX_FACES> vertical{};
    std::array<std::vector<double>, CONTAINER_MAX_FACES> ratios;
    unsigned count = 2;
    std::array<std::string, CONTAINER_MAX_FACES> names;
    std::map<uintptr_t, SP<PaneTarget>> targets;
    SP<CGroup> group;
    unsigned active = 0;
    bool unfolded = false, unfoldVertical = false, alive = true, adjusting = false, changing = false, deferring = false;
    bool proposedFloating = false;
    CBox initial;
    double header = 0;
    double gapOverride = -1;
    double divider = FULLSCREEN_DIVIDER;

    double gap(bool isVertical) const {
        // Fullscreen panes meet at a thin divider that CardFrames paints.
        if (bare())
            return divider;
        if (gapOverride >= 0)
            return gapOverride;
        static auto value = CConfigValue<Config::IComplexConfigValue>("general:gaps_in");
        const auto firstWin = faces[0].empty() ? nullptr : faces[0][0].lock();
        const auto workspace = group ? group->target()->workspace() : (firstWin ? firstWin->m_workspace : nullptr);
        const auto rule = workspace ? Config::workspaceRuleMgr()->getWorkspaceRuleFor(workspace) : std::nullopt;
        auto g =
            rule.and_then([](auto r) { return r.m_gapsIn; }).value_or(*static_cast<Config::CCssGapData *>(value.ptr()));
        return std::max<int64_t>(0, isVertical ? g.m_top + g.m_bottom : g.m_left + g.m_right);
    }

    // Hyprland keeps one fullscreen member: the group's current window. The
    // whole visible card then fills that member's fullscreen area.
    PHLWINDOW fullscreen() const {
        for (const auto &[_, p] : targets)
            if (auto w = p->window(); w && Fullscreen::controller()->isFullscreen(w))
                return w;
        return nullptr;
    }
    // Set while this card hands fullscreen to another member. Hyprland clears
    // the old member before setting the new one; keep the fullscreen layout
    // across that gap so apps never receive their tiled size mid-transfer.
    std::optional<CBox> held;
    bool bare() const { return held || fullscreen(); }
    // Borders, rounding and shadows would double up at the divider. Remove
    // them at layout priority, so explicit window rules still win.
    // A card fullscreen (Controller's fullscreen action) fills the screen
    // without telling apps, so browsers keep their toolbars. Hyprland keeps
    // app and compositor fullscreen in sync unless syncFullscreen is off.
    bool flat = false, quiet = false;
    static void style(PHLWINDOW w, bool flat, bool quiet) {
        auto &rules = *w->m_ruleApplicator;
        constexpr auto LAYOUT = Desktop::Types::PRIORITY_LAYOUT;
        if (flat) {
            rules.borderSize().set(0, LAYOUT);
            rules.rounding().set(0, LAYOUT);
            rules.noShadow().set(true, LAYOUT);
        } else {
            rules.borderSize().unset(LAYOUT);
            rules.rounding().unset(LAYOUT);
            rules.noShadow().unset(LAYOUT);
        }
        if (quiet)
            rules.syncFullscreen().set(false, LAYOUT);
        else
            rules.syncFullscreen().unset(LAYOUT);
        w->presentation().refreshValues();
    }
    void restyle(bool nextFlat, bool nextQuiet) {
        if (flat == nextFlat && quiet == nextQuiet)
            return;
        flat = nextFlat;
        quiet = nextQuiet;
        for (const auto &[_, p] : targets)
            if (auto w = p->window())
                style(w, flat, quiet);
    }
    void current(PHLWINDOW w) {
        const auto previous = held;
        held = fullscreenBox();
        group->setCurrent(w);
        held = previous;
    }
    // Joining or leaving a fullscreen group moves Hyprland's fullscreen onto
    // the wrong window before the pane target exists. Leave fullscreen with
    // the layout held, change membership, then return on the focused pane.
    template <class F> bool keepFullscreen(F change) {
        auto window = fullscreen();
        if (!window)
            return change();
        const auto modes = Fullscreen::controller()->getFullscreenModes(window);
        const auto previous = held;
        held = fullscreenBox();
        Fullscreen::controller()->setFullscreenMode(window, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
        const bool ok = change();
        auto next = alive && group ? focused[active].lock() : nullptr;
        if (next && group->current() != next)
            current(next);
        if (next)
            Fullscreen::controller()->setFullscreenMode(next, modes.internal, modes.client);
        held = previous;
        return ok;
    }
    std::optional<CBox> fullscreenBox() const {
        if (held)
            return held;
        auto w = fullscreen();
        if (!w || !w->m_workspace || !w->m_workspace->m_monitor || !w->m_workspace->space())
            return {};
        if (Fullscreen::controller()->getFullscreenModes(w).internal == Fullscreen::FSMODE_MAXIMIZED)
            return w->m_workspace->space()->workArea(w->isFloating());
        return w->m_workspace->m_monitor->logicalBox();
    }
    std::optional<unsigned> side(PHLWINDOW w) const {
        for (unsigned s = 0; s < count; ++s)
            if (std::ranges::find(faces[s], w) != faces[s].end())
                return s;
        return {};
    }
    // The group's target reads its current window with no bounds check, and
    // a group toggle (SUPER+G) can empty the group while the card still holds
    // it. Ask only while the group has a current window.
    bool floats() const {
        return group && group->size() && group->getCurrentIdx() < group->size() && group->current() &&
               group->target()->floating();
    }
    bool useFloatingDeco() const { return !bare() && (group ? floats() : proposedFloating); }
    SBoxExtents faceOuterPad(unsigned s) const {
        if (!useFloatingDeco() || s >= count || faces[s].empty())
            return {};
        SBoxExtents pad{};
        if (vertical[s]) {
            pad.topLeft.y = floatingDeco(faces[s].front().lock(), true).topLeft.y;
            pad.bottomRight.y = floatingDeco(faces[s].back().lock(), true).bottomRight.y;
            for (const auto &ref : faces[s]) {
                const auto d = floatingDeco(ref.lock(), true);
                pad.topLeft.x = std::max(pad.topLeft.x, d.topLeft.x);
                pad.bottomRight.x = std::max(pad.bottomRight.x, d.bottomRight.x);
            }
        } else {
            pad.topLeft.x = floatingDeco(faces[s].front().lock(), true).topLeft.x;
            pad.bottomRight.x = floatingDeco(faces[s].back().lock(), true).bottomRight.x;
            for (const auto &ref : faces[s]) {
                const auto d = floatingDeco(ref.lock(), true);
                pad.topLeft.y = std::max(pad.topLeft.y, d.topLeft.y);
                pad.bottomRight.y = std::max(pad.bottomRight.y, d.bottomRight.y);
            }
        }
        return pad;
    }
    SBoxExtents cardOuterPad() const {
        if (!useFloatingDeco() || !count)
            return {};
        SBoxExtents pad{};
        if (unfoldVertical) {
            pad.topLeft.y = faceOuterPad(0).topLeft.y;
            pad.bottomRight.y = faceOuterPad(count - 1).bottomRight.y;
            for (unsigned s = 0; s < count; ++s) {
                const auto fp = faceOuterPad(s);
                pad.topLeft.x = std::max(pad.topLeft.x, fp.topLeft.x);
                pad.bottomRight.x = std::max(pad.bottomRight.x, fp.bottomRight.x);
            }
        } else {
            pad.topLeft.x = faceOuterPad(0).topLeft.x;
            pad.bottomRight.x = faceOuterPad(count - 1).bottomRight.x;
            for (unsigned s = 0; s < count; ++s) {
                const auto fp = faceOuterPad(s);
                pad.topLeft.y = std::max(pad.topLeft.y, fp.topLeft.y);
                pad.bottomRight.y = std::max(pad.bottomRight.y, fp.bottomRight.y);
            }
        }
        return pad;
    }
    bool valid() const {
        if (!alive || !group || count < 2 || count > CONTAINER_MAX_FACES || group->size() != targets.size())
            return false;
        for (unsigned s = 0; s < count; ++s)
            if (faces[s].empty())
                return false;
        for (const auto &[_, p] : targets) {
            auto w = p->window();
            if (!w || !w->mapped() || w->grouping().group() != group || w->windowTarget() != p->original ||
                !paneMap.contains(p->original.get()))
                return false;
        }
        return true;
    }
    bool preferVerticalUnfold() const {
        bool rows = false, columns = false;
        for (unsigned side = 0; side < count; ++side)
            if (faces[side].size() >= 3)
                (vertical[side] ? columns : rows) = true;
        return rows && !columns;
    }
    struct FaceLimits {
        Vector2D minimum{1, 1};
        Vector2D maximum{1e9, 1e9};
    };
    std::array<FaceLimits, CONTAINER_MAX_FACES> faceLimits() const {
        std::array<FaceLimits, CONTAINER_MAX_FACES> limits;
        const bool floatDeco = useFloatingDeco();
        for (unsigned s = 0; s < count; ++s) {
            for (unsigned i = 0; i < faces[s].size(); ++i) {
                auto w = faces[s][i].lock();
                if (!w)
                    continue;
                const double border = 2. * w->presentation().borderSize();
                const auto deco = floatingDeco(w, floatDeco);
                const Vector2D frame{border + deco.topLeft.x + deco.bottomRight.x,
                                     border + deco.topLeft.y + deco.bottomRight.y};
                auto min = w->minSize().value_or(Vector2D{40, 40}) + frame;
                auto max = w->maxSize().value_or(Vector2D{1e9, 1e9}) + frame;
                if (vertical[s]) {
                    min.y /= ratios[s][i];
                    max.y /= ratios[s][i];
                } else {
                    min.x /= ratios[s][i];
                    max.x /= ratios[s][i];
                }
                limits[s].minimum.x = std::max(limits[s].minimum.x, min.x);
                limits[s].minimum.y = std::max(limits[s].minimum.y, min.y);
                limits[s].maximum.x = std::min(limits[s].maximum.x, max.x);
                limits[s].maximum.y = std::min(limits[s].maximum.y, max.y);
            }
            const double gaps = gap(vertical[s]) * (faces[s].size() - 1);
            (vertical[s] ? limits[s].minimum.y : limits[s].minimum.x) += gaps;
            (vertical[s] ? limits[s].maximum.y : limits[s].maximum.x) += gaps;
        }
        return limits;
    }
    CBox faceBox(CBox box, unsigned s) const {
        // Floating targets place outer decorations (e.g. titlebars) outside the
        // group's logical box; expand to the drawn envelope before splitting into
        // faces/panes so stacked panes reserve their titlebars without overlapping.
        box.addExtents(unfolded ? cardOuterPad() : faceOuterPad(s));
        // Card frames are hidden while fullscreen, so the header space is too.
        const double top = bare() ? 0 : header;
        box.y += top;
        box.h = std::max(1., box.h - top);
        if (unfolded) {
            const auto limits = faceLimits();
            const double gutter = gap(unfoldVertical);
            const auto range = [&](unsigned side) {
                return ExtentRange{unfoldVertical ? limits[side].minimum.y : limits[side].minimum.x,
                                   unfoldVertical ? limits[side].maximum.y : limits[side].maximum.x};
            };
            const double share = std::max(1., (unfoldVertical ? box.h : box.w) - gutter * (count - 1));
            std::vector<double> extents;
            if (count == 2) {
                const double first = balancedSplit(share, range(0), range(1)).value_or(share / 2);
                extents = {first, share - first};
            } else {
                std::vector<ExtentRange> ranges;
                for (unsigned f = 0; f < count; ++f)
                    ranges.push_back(range(f));
                extents = sharedSplit(share, ranges);
            }
            double start = 0;
            for (unsigned f = 0; f < s; ++f)
                start += extents[f] + gutter;
            if (unfoldVertical) {
                box.y += std::round(start);
                box.h = std::round(start + extents[s]) - std::round(start);
            } else {
                box.x += std::round(start);
                box.w = std::round(start + extents[s]) - std::round(start);
            }
        }
        return box;
    }
    CBox paneBoxFromFace(CBox box, unsigned s, unsigned index) const {
        const auto n = faces[s].size();
        const double space = std::max(1., (vertical[s] ? box.h : box.w) - gap(vertical[s]) * (n - 1));
        double start = 0;
        for (unsigned i = 0; i < index; ++i)
            start += ratios[s][i] * space + gap(vertical[s]);
        const double extent = ratios[s][index] * space;
        if (vertical[s]) {
            box.y += std::round(start);
            box.h = std::max(1., std::round(start + extent) - std::round(start));
        } else {
            box.x += std::round(start);
            box.w = std::max(1., std::round(start + extent) - std::round(start));
        }
        return box;
    }
    CBox paneBox(CBox outer, unsigned s, unsigned index) const { return paneBoxFromFace(faceBox(outer, s), s, index); }
    Vector2D minimum() const {
        const auto limits = faceLimits();
        const double top = bare() ? 0 : header;
        // Folded, the card needs room for its biggest face; unfolded, for all of them in a row.
        double x = 0, y = 0;
        if (unfolded) {
            for (unsigned s = 0; s < count; ++s) {
                const auto m = limits[s].minimum;
                x = !unfoldVertical ? x + std::ceil(m.x) : std::max(x, m.x);
                y = unfoldVertical ? y + std::ceil(m.y) : std::max(y, m.y);
            }
            (unfoldVertical ? y : x) += gap(unfoldVertical) * (count - 1);
            const auto pad = cardOuterPad();
            x = std::max(1., x - (pad.topLeft.x + pad.bottomRight.x));
            y = std::max(1., y - (pad.topLeft.y + pad.bottomRight.y));
        } else {
            for (unsigned s = 0; s < count; ++s) {
                const auto m = limits[s].minimum;
                const auto pad = faceOuterPad(s);
                x = std::max(x, std::max(1., m.x - (pad.topLeft.x + pad.bottomRight.x)));
                y = std::max(y, std::max(1., m.y - (pad.topLeft.y + pad.bottomRight.y)));
            }
        }
        return {x, y + top};
    }
    bool fits(CBox box) const {
        const bool floatDeco = useFloatingDeco();
        std::vector<double> unfoldedExtents;
        CBox unfoldedOuter = box;
        double unfoldedGutter = 0;
        if (unfolded) {
            unfoldedOuter.addExtents(cardOuterPad());
            const double top = bare() ? 0 : header;
            unfoldedOuter.y += top;
            unfoldedOuter.h = std::max(1., unfoldedOuter.h - top);
            const auto limits = faceLimits();
            unfoldedGutter = gap(unfoldVertical);
            const auto range = [&](unsigned side) {
                return ExtentRange{unfoldVertical ? limits[side].minimum.y : limits[side].minimum.x,
                                   unfoldVertical ? limits[side].maximum.y : limits[side].maximum.x};
            };
            const double share =
                std::max(1., (unfoldVertical ? unfoldedOuter.h : unfoldedOuter.w) - unfoldedGutter * (count - 1));
            if (count == 2) {
                const double first = balancedSplit(share, range(0), range(1)).value_or(share / 2);
                unfoldedExtents = {first, share - first};
            } else {
                std::vector<ExtentRange> ranges;
                ranges.reserve(count);
                for (unsigned f = 0; f < count; ++f)
                    ranges.push_back(range(f));
                unfoldedExtents = sharedSplit(share, ranges);
            }
        }
        double start = 0;
        for (unsigned s = 0; s < count; ++s) {
            CBox fbox = unfolded ? unfoldedOuter : faceBox(box, s);
            if (unfolded) {
                if (unfoldVertical) {
                    fbox.y += std::round(start);
                    fbox.h = std::round(start + unfoldedExtents[s]) - std::round(start);
                } else {
                    fbox.x += std::round(start);
                    fbox.w = std::round(start + unfoldedExtents[s]) - std::round(start);
                }
                start += unfoldedExtents[s] + unfoldedGutter;
            }
            for (unsigned i = 0; i < faces[s].size(); ++i) {
                auto w = faces[s][i].lock();
                if (!w)
                    return false;
                auto size = paneBoxFromFace(fbox, s, i).size();
                const auto border = w->presentation().borderSize();
                const auto deco = floatingDeco(w, floatDeco);
                size -= Vector2D{2. * border + deco.topLeft.x + deco.bottomRight.x,
                                 2. * border + deco.topLeft.y + deco.bottomRight.y};
                auto min = w->minSize().value_or(Vector2D{1, 1});
                auto max = w->maxSize().value_or(Vector2D{1e9, 1e9});
                if (size.x < min.x || size.y < min.y || size.x > max.x || size.y > max.y)
                    return false;
            }
        }
        return true;
    }
    // Takes face s out, already emptied of its last app's target, and keeps
    // the active face pointing at the same face where it can.
    void removeFace(unsigned s) {
        for (unsigned f = s; f + 1 < count; ++f) {
            faces[f] = std::move(faces[f + 1]);
            focused[f] = focused[f + 1];
            vertical[f] = vertical[f + 1];
            ratios[f] = std::move(ratios[f + 1]);
            names[f] = std::move(names[f + 1]);
        }
        --count;
        names[count].clear();
        faces[count].clear();
        ratios[count].clear();
        focused[count] = {};
        vertical[count] = false;
        if (active > s || active >= count)
            active = active == 0 ? 0 : active - 1;
    }
    void visibility() {
        if (!alive || changing)
            return;
        for (unsigned s = 0; s < count; ++s)
            for (auto &ref : faces[s])
                if (auto w = ref.lock()) {
                    const bool shown = unfolded || s == active;
                    w->setInputBlocked(FOCUS_BLOCK_GROUP_INACTIVE, !shown);
                    w->presentation().alpha(WINDOW_ALPHA_LAYOUT)->setValueAndWarp(shown ? 1.F : 0.F);
                }
    }
    // Focus raises only the focused window's own target, which is a pane
    // inside the card. Raise every app of a floating card together (hidden
    // face first, focused app last), so a turn never passes behind another
    // window that sits between its faces.
    void raise() {
        if (!alive || !floats())
            return;
        std::vector<PHLWINDOW> order;
        order.reserve(targets.size());
        const auto activeWin = focused[active].lock();
        for (unsigned step = 1; step <= count; ++step)
            for (auto &ref : faces[(active + step) % count])
                if (auto w = ref.lock(); w && w != activeWin)
                    order.push_back(w);
        if (activeWin)
            order.push_back(activeWin);
        for (const auto &w : order)
            Desktop::windowState()->raise(w);
    }
    void decos() {
        for (const auto &[_, p] : targets)
            if (auto w = p->window()) {
                std::vector<IHyprWindowDecoration *> remove;
                for (const auto &d : w->presentation().decorations())
                    if (d->getDecorationType() == DECORATION_GROUPBAR)
                        remove.push_back(d.get());
                for (auto d : remove)
                    w->presentation().removeDecoration(d);
            }
    }
    void refresh() {
        if (!alive || !group || !group->size() || changing)
            return;
        // Edits may have updated the group's logical box. Let the tiled
        // algorithm restore its visual slot (including outer/neighbor gaps)
        // before splitting it into panes.
        if (!floats() && group->target()->space())
            group->target()->space()->recalculate();
        else
            group->target()->recalc();
        visibility();
        for (const auto &[_, p] : targets) {
            p->warpPositionSize();
            p->damageEntire();
        }
    }
    void restore(PHLWINDOW w) {
        auto it = targets.find(addr(w));
        if (it == targets.end())
            return;
        unregisterPane(it->second);
        if (flat || quiet)
            style(w, false, false);
        targets.erase(it);
    }
    void dissolve() {
        if (!alive)
            return;
        alive = false;
        auto copy = targets;
        for (auto &[_, p] : copy)
            if (auto w = p->window())
                restore(w);
        if (group && group->size()) {
            group->setLocked(false);
            group->destroy();
        }
        group.reset();
    }
    ~Card() { dissolve(); }
};
void PaneTarget::assignToSpace(CWindowTarget *self, const SP<CSpace> &space, std::optional<Vector2D> focal) {
    // Native group removal can happen outside our dispatcher. Release the hook
    // entry before the real window target enters any layout on its own, while
    // keeping it intact if the window is still in the card's group.
    const auto c = card.lock();
    const auto w = window();
    if (!c || (!c->changing && (!c->alive || !w || w->grouping().group() != c->group)))
        paneMap.erase(self);
    if (assignSpaceHook && assignSpaceHook->m_original)
        reinterpret_cast<AssignToSpaceFn>(assignSpaceHook->m_original)(self, space, focal);
}
void PaneTarget::setPositionGlobal(CWindowTarget *self, const STargetBox &box, uint8_t flags) {
    auto c = card.lock();
    if (c && c->deferring)
        return;
    auto w = window();
    if (!c || !c->alive || !w || w->grouping().group() != c->group || c->changing) {
        callOrigSetPositionGlobal(self, box, flags);
        return;
    }
    auto side = c->side(w);
    if (!side)
        return;
    // While fullscreen, every member lays out inside the fullscreen area,
    // whichever box a caller passes (the layout's tile, or Hyprland's group
    // fullscreen transfer, which reuses another member's pane).
    const auto full = c->fullscreenBox();
    // A parked card (on a special workspace no monitor shows) keeps each app
    // at the size it had on screen. Nobody sees it there, and an app told
    // another size redraws for it, then again on its way back, which a reveal
    // waits for. The card's own workspace, as a move has already set it.
    const auto where = c->group ? c->group->target()->workspace() : nullptr;
    const bool whereSpecial = where && where->type() == Workspace::eWorkspaceType::SPECIAL;
    if (!full && whereSpecial && !where->visible()) {
        kept = true;
        c->visibility();
        return;
    }
    CBox outer = full ? *full : box.visualBox.empty() ? box.logicalBox : box.visualBox;
    // A tiled layout leaves the visual slot empty and lets Hyprland's window
    // target add gaps_in on inner edges. Panes pass an explicit slot, which
    // skips that step, so apply the same inset to the card first.
    if (!full && !self->floating() && box.visualBox.empty() && self->space())
        outer = withInnerGaps(outer, self->space()->workArea(), w->m_workspace);
    if (self->floating() && !full && !c->adjusting) {
        auto min = c->minimum();
        if (outer.w < min.x || outer.h < min.y) {
            c->adjusting = true;
            outer.w = std::max(outer.w, min.x);
            outer.h = std::max(outer.h, min.y);
            c->group->target()->setPositionGlobal({.logicalBox = outer, .visualBox = {}}, flags);
            c->adjusting = false;
            return;
        }
    }
    auto index = std::ranges::find(c->faces[*side], w) - c->faces[*side].begin();
    auto pane = c->paneBox(outer, *side, index);
    const bool fullscreen = Fullscreen::controller()->isFullscreen(w);
    // Tiled window targets inset their visual slot by the window's border and
    // reserved decorations (such as titlebars). Floating targets accept a
    // content rectangle directly, so apply the same inset here so stacked panes
    // reserve room for their titlebars and keep the exact configured gap.
    if (self->floating() && !fullscreen) {
        const auto frame = floatingFrame(w, true);
        pane.x += frame.topLeft.x;
        pane.y += frame.topLeft.y;
        pane.w = std::max(1.0, pane.w - frame.topLeft.x - frame.bottomRight.x);
        pane.h = std::max(1.0, pane.h - frame.topLeft.y - frame.bottomRight.y);
    }
    // Hyprland ignores fullscreen geometry it did not queue itself. This pane
    // is the fullscreen member's place in the card, so let it through.
    if (fullscreen)
        Fullscreen::controller()->m_windowPosSettingQueued = true;
    callOrigSetPositionGlobal(self, {pane, pane}, flags);
    // Its special workspace shown, a parked card is laid out there at once,
    // as it was when parked cards took that layout unseen.
    if (std::exchange(kept, false) && whereSpecial)
        self->warpPositionSize();
    c->visibility();
}
void PaneTarget::recalc(ITarget *self) {
    if (auto c = card.lock(); c && c->alive && c->group && !c->changing)
        c->group->target()->recalc();
    else
        callOrigRecalc(self);
}
std::expected<SGeometryRequested, eGeometryFailure> PaneTarget::desiredGeometry(CWindowTarget *self) {
    if (auto c = card.lock(); c && c->alive) {
        auto box = c->group ? c->group->target()->position() : c->initial;
        if (box.w < 1 || box.h < 1)
            box = c->initial;
        return SGeometryRequested{box.size(), box.pos()};
    }
    auto box = self->position();
    return SGeometryRequested{box.size().clamp({40, 40}), box.pos()};
}
std::shared_ptr<Card> get(uint64_t id) {
    auto it = cards.find(id);
    return it == cards.end() ? nullptr : it->second;
}
bool supports(uintptr_t address) {
    auto w = resolve(address);
    return w && !w->grouping().group() && w->m_workspace &&
           w->m_workspace->type() != Workspace::eWorkspaceType::SPECIAL && !Fullscreen::controller()->isFullscreen(w);
}
bool inspect(uint64_t id, ContainerSnapshot *out) {
    auto c = get(id);
    if (!c || !out || !c->valid())
        return false;
    *out = {};
    out->active = c->active;
    out->unfolded = c->unfolded;
    auto box = c->group->target()->position();
    out->x = box.x;
    out->y = box.y;
    out->width = box.w;
    out->height = box.h;
    out->faces = c->count;
    for (unsigned s = 0; s < c->count; ++s) {
        out->count[s] = c->faces[s].size();
        out->focused[s] = addr(c->focused[s].lock());
        out->vertical[s] = c->vertical[s];
        c->names[s].copy(out->names[s], CONTAINER_NAME_SIZE - 1);
        for (unsigned i = 0; i < c->faces[s].size(); ++i) {
            out->windows[s][i] = addr(c->faces[s][i].lock());
            out->ratios[s][i] = c->ratios[s][i];
        }
    }
    return true;
}
} // namespace
bool name(uint64_t id, unsigned side, const std::string &value) {
    auto c = get(id);
    if (!c || !c->valid() || side >= c->count)
        return false;
    size_t end = std::min(value.size(), size_t(CONTAINER_NAME_SIZE - 1));
    while (end && (static_cast<unsigned char>(value[end]) & 0xC0) == 0x80)
        --end;
    c->names[side] = value.substr(0, end);
    return true;
}
namespace {
bool select(uint64_t id, uint32_t side, bool focus) {
    auto c = get(id);
    if (!c || !c->valid() || side >= c->count)
        return false;
    const auto target = c->focused[side].lock();
    if (!target)
        return false;
    c->active = side;
    c->current(target);
    c->visibility();
    c->raise();
    if (focus)
        Desktop::focusState()->fullWindowFocus(target, Desktop::FOCUS_REASON_KEYBIND);
    return true;
}
bool dissolve(uint64_t id) {
    auto c = get(id);
    if (!c)
        return false;
    c->dissolve();
    cards.erase(id);
    return true;
}
// The keyboard goes to the attached app only with focus; with show false, the
// card keeps its currently visible face (e.g. a cover stays in front).
bool attachTo(uint64_t id, uintptr_t address, uint32_t side, bool vertical, bool focus, bool show = true,
              bool crossWorkspace = false) {
    auto c = get(id);
    auto w = resolve(address);
    const auto usable = [&](uintptr_t addr) {
        if (supports(addr))
            return true;
        if (!crossWorkspace)
            return false;
        auto candidate = resolve(addr);
        return candidate && !candidate->grouping().group() && candidate->m_workspace &&
               candidate->m_workspace->type() == Workspace::eWorkspaceType::SPECIAL &&
               !Fullscreen::controller()->isFullscreen(candidate);
    };
    if (!c || !c->valid() || !usable(address) || side > c->count || side >= CONTAINER_MAX_FACES ||
        c->faces[side].size() >= CONTAINER_MAX_PANES ||
        (!crossWorkspace && w->m_workspace != c->group->target()->workspace()))
        return false;
    // One past the last face starts a new face holding just this app.
    const bool added = side == c->count;
    if (added) {
        c->names[side].clear();
        c->faces[side].clear();
        c->ratios[side].clear();
        c->vertical[side] = false;
        c->count++;
    }
    auto oldRatios = c->ratios[side];
    auto oldVertical = c->vertical[side];
    c->faces[side].push_back(w);
    const double addedShare = 1. / c->faces[side].size();
    for (auto &weight : c->ratios[side])
        weight *= 1. - addedShare;
    c->ratios[side].push_back(addedShare);
    if (oldRatios.size() == 1)
        c->vertical[side] = vertical;
    const auto fullBox = c->fullscreenBox();
    const bool fullscreen = fullBox.has_value();
    auto box = fullscreen ? *fullBox : c->group->target()->position();
    // A fullscreen card keeps its fullscreen area; a floating one grows to fit.
    const bool floating = c->floats() && !fullscreen;
    if (floating) {
        auto min = c->minimum();
        box.w = std::max(box.w, min.x);
        box.h = std::max(box.h, min.y);
    }
    // A tiled incoming window still occupies its own layout slot. Grouping
    // removes that slot and can enlarge the card, so Controller::attach checks
    // the resulting pane sizes and rolls back if they do not fit.
    if ((w->grouping().rules() & GROUP_DENY) || ((floating || fullscreen) && !c->fits(box))) {
        c->faces[side].pop_back();
        c->ratios[side] = oldRatios;
        c->vertical[side] = oldVertical;
        if (added)
            c->count--;
        return false;
    }
    return c->keepFullscreen([&] {
        c->changing = true;
        c->group->add(w);
        auto p = PaneTarget::create(w->windowTarget(), c);
        c->targets[address] = p;
        if (c->flat || c->quiet)
            Card::style(w, c->flat, c->quiet);
        c->focused[side] = w;
        const unsigned visible = show ? side : c->active;
        c->active = visible;
        c->changing = false;
        c->decos();
        if (floating)
            c->group->target()->setPositionGlobal({.logicalBox = box, .visualBox = {}});
        c->refresh();
        select(id, visible, focus);
        return true;
    });
}
bool attach(uint64_t id, uintptr_t address, uint32_t side, bool vertical) {
    return attachTo(id, address, side, vertical, true, true);
}
bool release(uint64_t id, uintptr_t address) {
    auto c = get(id);
    auto w = resolve(address);
    auto s = c ? c->side(w) : std::nullopt;
    if (!s || !c->valid())
        return false;
    // The last app of a face takes the face with it; a card keeps at least two.
    if (c->faces[*s].size() == 1 && c->count <= 2)
        return dissolve(id);
    const bool drop = c->faces[*s].size() == 1;
    // The keyboard stays where it was: on the released app when it had it, so
    // the app just taken out is the one you are using, else where the user left it.
    // A fullscreen card stays fullscreen over the released app, and Hyprland
    // drops the keyboard from a window under fullscreen, leaving no window
    // focused: there the keyboard goes to the face the card shows.
    const auto had = Desktop::focusState()->window();
    const bool fullscreen = c->fullscreen() != nullptr;
    return c->keepFullscreen([&] {
        c->changing = true;
        c->restore(w);
        c->group->remove(w);
        if (drop) {
            c->removeFace(*s);
        } else {
            const auto index = std::ranges::find(c->faces[*s], w) - c->faces[*s].begin();
            c->faces[*s].erase(c->faces[*s].begin() + index);
            c->ratios[*s].erase(c->ratios[*s].begin() + index);
            double total = 0;
            for (const auto weight : c->ratios[*s])
                total += weight;
            for (auto &weight : c->ratios[*s])
                weight = total > 0 ? weight / total : 1. / c->ratios[*s].size();
            if (c->focused[*s] == w)
                c->focused[*s] = c->faces[*s][0];
        }
        c->changing = false;
        c->refresh();
        select(id, c->active, had == w && fullscreen);
        if (had == w && !fullscreen)
            Desktop::focusState()->fullWindowFocus(w, Desktop::FOCUS_REASON_KEYBIND);
        else if (had && c->side(had))
            Desktop::focusState()->fullWindowFocus(had, Desktop::FOCUS_REASON_KEYBIND);
        return true;
    });
}
bool workspace(uint64_t id, uint32_t destination, bool follow) {
    return moveTo(id, std::to_string(destination), follow);
}
bool move(uint64_t id, uint32_t dir) {
    auto c = get(id);
    if (!c || !c->valid())
        return false;
    if (c->floats()) {
        Vector2D delta{dir == 'r' ? 40. : dir == 'l' ? -40. : 0., dir == 'd' ? 40. : dir == 'u' ? -40. : 0.};
        g_layoutManager->moveTarget(delta, c->group->target());
    } else
        g_layoutManager->moveInDirection(c->group->target(), std::string(1, char(dir)));
    return true;
}
bool unfold(uint64_t id, bool value) {
    auto c = get(id);
    if (!c || !c->valid())
        return false;
    const bool previous = c->unfolded, previousAxis = c->unfoldVertical;
    c->unfolded = value;
    if (value)
        c->unfoldVertical = c->preferVerticalUnfold();
    auto sizedBox = [&]() {
        auto box = c->fullscreenBox().value_or(c->group->target()->position());
        const auto min = c->minimum();
        if (c->floats() && !c->bare()) {
            box.w = std::max(box.w, min.x);
            box.h = std::max(box.h, min.y);
        }
        return box;
    };
    auto box = sizedBox();
    if (value && !c->fits(box)) {
        c->unfoldVertical = !c->unfoldVertical;
        box = sizedBox();
    }
    if (!c->fits(box)) {
        c->unfolded = previous;
        c->unfoldVertical = previousAxis;
        return false;
    }
    if (!c->bare())
        c->group->target()->setPositionGlobal({.logicalBox = box, .visualBox = {}});
    c->refresh();
    return true;
}
bool arrange(uint64_t id, uint32_t side, bool vertical, uint32_t count, const uintptr_t *windows,
             const double *ratios) {
    auto c = get(id);
    if (!c || !c->valid() || side >= c->count || count != c->faces[side].size() || !windows || !ratios)
        return false;
    auto before = c->faces[side];
    auto old = c->ratios[side];
    auto axis = c->vertical[side];
    std::vector<PHLWINDOWREF> ordered;
    std::vector<double> weights;
    double sum = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto w = resolve(windows[i]);
        if (std::ranges::find(before, w) == before.end() || std::ranges::find(ordered, w) != ordered.end() ||
            !std::isfinite(ratios[i]) || ratios[i] <= 0)
            return false;
        ordered.push_back(w);
        weights.push_back(ratios[i]);
        sum += ratios[i];
    }
    for (auto &weight : weights)
        weight /= sum;
    c->faces[side] = ordered;
    c->ratios[side] = weights;
    c->vertical[side] = vertical;
    auto box = c->fullscreenBox().value_or(c->group->target()->position());
    auto min = c->minimum();
    if (c->floats() && !c->bare()) {
        box.w = std::max(box.w, min.x);
        box.h = std::max(box.h, min.y);
    }
    if (!c->fits(box)) {
        c->faces[side] = before;
        c->ratios[side] = old;
        c->vertical[side] = axis;
        return false;
    }
    if (!c->bare())
        c->group->target()->setPositionGlobal({.logicalBox = box, .visualBox = {}});
    c->refresh();
    return true;
}
// Moves an app of face `side` to face `other`. The card follows it there.
bool toFace(uint64_t id, const std::shared_ptr<Card> &c, PHLWINDOW w, unsigned side, unsigned other) {
    if (other == side || other >= c->count || c->faces[side].size() < 2 ||
        c->faces[other].size() >= CONTAINER_MAX_PANES)
        return false;
    auto faces = c->faces;
    auto ratios = c->ratios;
    const auto had = Desktop::focusState()->window();
    const bool inside = had && c->side(had).has_value();
    // The panes left behind keep their proportions among themselves; the
    // moved one joins the other face with an equal share, as an attach gives.
    const auto index = std::ranges::find(c->faces[side], w) - c->faces[side].begin();
    c->faces[side].erase(c->faces[side].begin() + index);
    c->ratios[side].erase(c->ratios[side].begin() + index);
    const double rest = std::accumulate(c->ratios[side].begin(), c->ratios[side].end(), 0.);
    for (auto &weight : c->ratios[side])
        weight = rest > 0 ? weight / rest : 1. / c->ratios[side].size();
    c->faces[other].push_back(w);
    const double share = 1. / c->faces[other].size();
    for (auto &weight : c->ratios[other])
        weight *= 1. - share;
    c->ratios[other].push_back(share);
    if (!c->fits(c->fullscreenBox().value_or(c->group->target()->position()))) {
        c->faces = std::move(faces);
        c->ratios = std::move(ratios);
        return false;
    }
    if (c->focused[side] == w)
        c->focused[side] = c->faces[side][0];
    c->focused[other] = w;
    c->refresh();
    // The card follows the pane onto the other face, with the keyboard if it was in the card.
    select(id, other, inside);
    return true;
}
bool edit(uint64_t id, uintptr_t address, ContainerEdit op) {
    auto c = get(id);
    auto w = resolve(address);
    auto side = c ? c->side(w) : std::nullopt;
    if (!side || !c->valid())
        return false;
    if (op == ContainerEdit::OtherSide)
        // The next face round: the other one on a two-face card.
        return toFace(id, c, w, *side, (*side + 1) % c->count);
    std::array<uintptr_t, CONTAINER_MAX_PANES> windows{};
    std::array<double, CONTAINER_MAX_PANES> weights{};
    for (unsigned i = 0; i < c->faces[*side].size(); ++i) {
        windows[i] = addr(c->faces[*side][i].lock());
        weights[i] = op == ContainerEdit::Balance ? 1. : c->ratios[*side][i];
    }
    return arrange(id, *side, op == ContainerEdit::Balance ? c->vertical[*side] : op == ContainerEdit::Vertical,
                   c->faces[*side].size(), windows.data(), weights.data());
}
bool replace(uint64_t id, uintptr_t outgoing, uintptr_t incoming) {
    auto c = get(id);
    auto old = resolve(outgoing);
    auto next = resolve(incoming);
    auto s = c ? c->side(old) : std::nullopt;
    if (!s || !c->valid() || !supports(incoming) || next->m_workspace != old->m_workspace)
        return false;
    // A tiled replacement leaves a tile behind, and the outgoing app takes it:
    // the two exchange places and the card keeps its own. One that could not
    // fit there is refused before anything moves.
    const bool exchange = !c->floats() && !c->bare() && !next->isFloating() && next->windowTarget();
    const CBox cardBox = c->group->target()->position();
    if (exchange) {
        const CBox slot = next->windowTarget()->position();
        const double border = 2. * old->presentation().borderSize();
        if (const auto min = old->minSize(); min && (min->x + border > slot.w + .5 || min->y + border > slot.h + .5))
            return false;
    }
    auto it = std::ranges::find(c->faces[*s], old);
    *it = next;
    if (!c->fits(c->fullscreenBox().value_or(c->group->target()->position()))) {
        *it = old;
        return false;
    }
    const auto had = Desktop::focusState()->window();
    return c->keepFullscreen([&] {
        c->changing = true;
        // A tiled exchange takes the outgoing app out first, so it gets a tile
        // of its own, trades that tile for the incoming app's, and only then
        // groups the incoming app: its borrowed tile closes, the card gets its
        // whole place back, and the outgoing app sits where the other one was.
        if (exchange) {
            c->restore(old);
            c->group->remove(old);
            if (old->windowTarget() && next->windowTarget())
                g_layoutManager->switchTargets(old->windowTarget(), next->windowTarget(), false);
        }
        c->group->add(next);
        auto p = PaneTarget::create(next->windowTarget(), c);
        c->targets[incoming] = p;
        if (c->flat || c->quiet)
            Card::style(next, c->flat, c->quiet);
        if (!exchange) {
            c->restore(old);
            c->group->remove(old);
        }
        if (c->focused[*s] == old)
            c->focused[*s] = next;
        c->changing = false;
        c->decos();
        c->refresh();
        // The card's own tile is the one it had; dwindle can still have nudged
        // the split it shares while the tiles traded, so put its size back.
        if (exchange) {
            auto now = c->group->target()->position();
            for (const bool across : {true, false}) {
                const double want = across ? cardBox.w : cardBox.h, have = across ? now.w : now.h;
                if (std::abs(want - have) <= 1)
                    continue;
                const auto along = [&](double d) { return across ? Vector2D{d, 0.} : Vector2D{0., d}; };
                g_layoutManager->resizeTarget(along(want - have), c->group->target());
                now = c->group->target()->position();
                const double after = across ? now.w : now.h;
                // A split on the left or top grows the card the other way: the same step, reversed, lands it.
                if (std::abs(want - after) > std::abs(want - have) + 1) {
                    g_layoutManager->resizeTarget(along(after - want), c->group->target());
                    now = c->group->target()->position();
                }
            }
            c->refresh();
        }
        const bool inside = had && (had == old || c->side(had).has_value());
        select(id, c->active, inside);
        return true;
    });
}
uint64_t pair(uintptr_t a, uintptr_t b) {
    auto w = resolve(a);
    if (!w)
        return 0;
    auto box = w->getWindowMainSurfaceBox();
    ContainerSnapshot s;
    s.count[0] = s.count[1] = 1;
    s.windows[0][0] = a;
    s.windows[1][0] = b;
    s.focused[0] = a;
    s.focused[1] = b;
    s.ratios[0][0] = s.ratios[1][0] = 1;
    s.x = box.x;
    s.y = box.y;
    s.width = box.w;
    s.height = box.h;
    return create(s, w->isFloating());
}
void animating(uint64_t, bool) {}
const ContainerAPI API{CONTAINER_ABI_VERSION,
                       sizeof(ContainerAPI),
                       EPOCH,
                       supports,
                       pair,
                       inspect,
                       select,
                       attach,
                       release,
                       dissolve,
                       workspace,
                       move,
                       unfold,
                       edit,
                       arrange,
                       replace,
                       animating};
} // namespace
namespace {
// The workspace a destination names, made on the origin's monitor when it is not there yet.
PHLWORKSPACE destinationWorkspace(const std::string &destination, const PHLWORKSPACE &origin) {
    const auto spec = State::Workspace::resolver()->getWorkspaceTargetFromString(destination);
    if (!spec.valid() || !origin)
        return nullptr;
    auto target = State::workspaceState()->find(spec);
    if (!target) {
        target = State::workspaceState()->create(spec, origin->m_monitor.lock());
        if (target)
            target->ready();
    }
    return target;
}
} // namespace
bool moveWindowTo(PHLWINDOW w, const std::string &destination) {
    if (!w || !w->mapped() || !w->windowTarget() || w->grouping().group())
        return false;
    const auto target = destinationWorkspace(destination, w->m_workspace);
    if (!target || !target->space())
        return false;
    if (target != w->m_workspace)
        w->windowTarget()->assignToSpace(target->space());
    return true;
}
bool moveTo(uint64_t id, const std::string &destination, bool follow) {
    auto c = get(id);
    if (!c || !c->valid())
        return false;
    auto origin = c->group->target()->workspace();
    auto target = destinationWorkspace(destination, origin);
    if (!target || !target->space())
        return false;
    const auto focused = Desktop::focusState()->window();
    const bool inside = focused && c->side(focused).has_value();
    if (target != origin) {
        c->group->target()->assignToSpace(target->space());
        c->refresh();
    }
    if (follow) {
        if (target->m_monitor) {
            if (target->type() == Workspace::eWorkspaceType::SPECIAL)
                target->m_monitor->setSpecialWorkspace(target);
            else
                target->m_monitor->changeWorkspace(target);
        }
        select(id, c->active, true);
    } else if (inside && target != origin)
        Desktop::focusState()->fullWindowFocus(origin->getFocusCandidate(), Desktop::FOCUS_REASON_KEYBIND);
    return true;
}
const ContainerAPI *api() { return &API; }
bool attachFace(uint64_t id, uintptr_t window, bool focus) {
    auto c = get(id);
    return c && c->valid() && attachTo(id, window, c->count, false, focus, true);
}
bool attachSilent(uint64_t id, uintptr_t window, uint32_t side, bool vertical, bool show, bool crossWorkspace) {
    auto c = get(id);
    return c && c->valid() && attachTo(id, window, side, vertical, false, show, crossWorkspace);
}
bool moveToFace(uint64_t id, uintptr_t window, unsigned side) {
    auto c = get(id);
    auto w = resolve(window);
    auto from = c ? c->side(w) : std::nullopt;
    return from && c->valid() && toFace(id, c, w, *from, side);
}
namespace {
// Describes the card a snapshot asks for, without touching any window. False
// when an app is gone, appears twice or has no share of its face.
bool propose(const ContainerSnapshot &snapshot, Card &proposed, bool floating = false) {
    proposed.unfolded = snapshot.unfolded;
    proposed.proposedFloating = floating;
    if (snapshot.faces < 2 || snapshot.faces > CONTAINER_MAX_FACES)
        return false;
    proposed.count = snapshot.faces;
    for (unsigned s = 0; s < proposed.count; ++s) {
        if (!snapshot.count[s] || snapshot.count[s] > CONTAINER_MAX_PANES)
            return false;
        proposed.vertical[s] = snapshot.vertical[s];
        for (unsigned i = 0; i < snapshot.count[s]; ++i) {
            auto w = resolve(snapshot.windows[s][i]);
            if (!w || !std::isfinite(snapshot.ratios[s][i]) || snapshot.ratios[s][i] <= 0 || proposed.side(w))
                return false;
            proposed.faces[s].push_back(w);
            proposed.ratios[s].push_back(snapshot.ratios[s][i]);
        }
        const double sum = std::accumulate(proposed.ratios[s].begin(), proposed.ratios[s].end(), 0.);
        for (auto &r : proposed.ratios[s])
            r /= sum;
    }
    proposed.unfoldVertical = proposed.preferVerticalUnfold();
    return true;
}
// Where a floating card may go: its front app's screen, less bars and gaps.
std::optional<CBox> floatingArea(const PHLWINDOW &w) {
    if (!w || !w->m_workspace || !w->m_workspace->space())
        return {};
    return w->m_workspace->space()->workArea(true);
}
} // namespace
std::string appName(const PHLWINDOW &w) {
    // The app, never the title: a title can say what the user is reading, and
    // these messages reach notifications and other programs.
    std::string name = w ? w->metadata().appID() : "";
    // A reverse-domain id says the app last: com.anthropic.Claude is Claude.
    if (name.find('.') != std::string::npos && name.find_first_of("-_ ") == std::string::npos)
        name = name.substr(name.rfind('.') + 1);
    if (name.size() > 40) {
        size_t end = 40;
        while (end && (static_cast<unsigned char>(name[end]) & 0xC0) == 0x80)
            --end;
        name = name.substr(0, end) + "…";
    }
    return name.empty() ? "An app" : name;
}
bool canCreate(const ContainerSnapshot &snapshot, bool floating) {
    Card proposed;
    if (!propose(snapshot, proposed, floating))
        return false;
    auto minimum = proposed.minimum();
    return proposed.fits(
        {snapshot.x, snapshot.y, std::max(snapshot.width, minimum.x), std::max(snapshot.height, minimum.y)});
}
std::string fitProblem(const ContainerSnapshot &snapshot, bool floating) {
    Card proposed;
    if (!propose(snapshot, proposed, floating))
        return "An app in that card closed or appears twice; the others stay open.";
    const auto minimum = proposed.minimum();
    const auto area = floatingArea(proposed.faces[0][0].lock());
    const CBox room = floating && area ? *area : CBox{snapshot.x, snapshot.y, snapshot.width, snapshot.height};
    // The pane that asks the most of the card, measured against the room there is.
    PHLWINDOW app;
    bool across = true;
    double worst = 0, needed = 0, own = 0;
    for (unsigned s = 0; s < proposed.count; ++s)
        for (unsigned i = 0; i < proposed.faces[s].size(); ++i) {
            const auto w = proposed.faces[s][i].lock();
            if (!w)
                continue;
            const double border = 2. * w->presentation().borderSize();
            const auto deco = floatingDeco(w, floating);
            const auto min = w->minSize().value_or(Vector2D{1, 1}) +
                             Vector2D{border + deco.topLeft.x + deco.bottomRight.x,
                                      border + deco.topLeft.y + deco.bottomRight.y};
            const double gaps = proposed.gap(proposed.vertical[s]) * (proposed.faces[s].size() - 1);
            const double x = proposed.vertical[s] ? min.x : min.x / proposed.ratios[s][i] + gaps;
            const double y = proposed.vertical[s] ? min.y / proposed.ratios[s][i] + gaps : min.y;
            for (const bool horizontal : {true, false}) {
                const double share = (horizontal ? x : y) / std::max(1., horizontal ? room.w : room.h);
                if (share > worst) {
                    worst = share, app = w, across = horizontal;
                    needed = horizontal ? x : y, own = horizontal ? min.x : min.y;
                }
            }
        }
    // Nothing asks for more than there is: another limit refused it, such as an
    // app's maximum size. Naming a minimum here would send the person after the wrong thing.
    if (!app || worst <= 1.)
        return "Those apps no longer fit in one card; they stay open as separate windows.";
    const auto px = [](double v) { return std::to_string(static_cast<long>(std::ceil(v))); };
    const std::string name = appName(app), dimension = across ? "wide" : "tall";
    const double available = across ? room.w : room.h;
    if (floating && area && (minimum.x > area->w + .5 || minimum.y > area->h + .5))
        return name + " needs at least " + px(own) + " px, so this card would have to be " + px(needed) + " px " +
               dimension + ", and the screen has " + px(available) + ". Put fewer apps side by side, or give " + name +
               " a bigger share.";
    return name + " needs at least " + px(own) + " px, and its part of this card is only " +
           px(own * available / std::max(1., needed)) + " px " + dimension +
           ". Float the card or close a window on this workspace, then open it again.";
}
uint64_t create(const ContainerSnapshot &snapshot, bool floating, bool focus, unsigned root, bool parked,
                uint32_t destWorkspace, bool allowSpecial) {
    // An app a card may take: as supports() says, or with parked/allowSpecial, one on a special workspace too.
    const bool specialAllowed = parked || allowSpecial;
    const auto usable = [specialAllowed](uintptr_t address) {
        if (supports(address))
            return true;
        const auto w = specialAllowed ? resolve(address) : nullptr;
        return w && !w->grouping().group() && w->m_workspace &&
               w->m_workspace->type() == Workspace::eWorkspaceType::SPECIAL &&
               !Fullscreen::controller()->isFullscreen(w);
    };
    if (!canCreate(snapshot, floating) || root >= snapshot.faces)
        return 0;
    auto c = std::make_shared<Card>();
    c->proposedFloating = floating;
    c->initial = {snapshot.x, snapshot.y, snapshot.width, snapshot.height};
    if (snapshot.faces < 2 || snapshot.faces > CONTAINER_MAX_FACES)
        return 0;
    c->count = snapshot.faces;
    c->active = std::min(snapshot.active, c->count - 1);
    c->unfolded = snapshot.unfolded;
    for (unsigned s = 0; s < c->count; ++s) {
        if (!snapshot.count[s] || snapshot.count[s] > CONTAINER_MAX_PANES)
            return 0;
        c->vertical[s] = snapshot.vertical[s];
        c->names[s] = std::string(snapshot.names[s], strnlen(snapshot.names[s], CONTAINER_NAME_SIZE));
        for (unsigned i = 0; i < snapshot.count[s]; ++i) {
            if (!usable(snapshot.windows[s][i]))
                return 0;
            auto w = resolve(snapshot.windows[s][i]);
            if (c->side(w))
                return 0;
            c->faces[s].push_back(w);
            c->ratios[s].push_back(snapshot.ratios[s][i] > 0 ? snapshot.ratios[s][i] : 1. / snapshot.count[s]);
        }
        double sum = std::accumulate(c->ratios[s].begin(), c->ratios[s].end(), 0.);
        for (auto &r : c->ratios[s])
            r /= sum;
        auto w = resolve(snapshot.focused[s]);
        c->focused[s] = c->side(w) == s ? w : c->faces[s][0].lock();
    }
    c->unfoldVertical = c->preferVerticalUnfold();
    auto min = c->minimum();
    const bool wider = c->initial.w < min.x, taller = c->initial.h < min.y;
    c->initial.w = std::max(c->initial.w, min.x);
    c->initial.h = std::max(c->initial.h, min.y);
    // A floating card that has to grow to fit its apps grows on its screen, and
    // is refused when it could not fit there; fitProblem says which app is too
    // big. One that fits as given stays exactly where it was asked to be, as an
    // update puts back, on whichever monitor that is.
    if (floating && (wider || taller)) {
        std::optional<CBox> area;
        if (destWorkspace) {
            const auto spec = State::Workspace::resolver()->getWorkspaceTargetFromString(std::to_string(destWorkspace));
            if (const auto destWs = spec.valid() ? State::workspaceState()->find(spec) : nullptr;
                destWs && destWs->space())
                area = destWs->space()->workArea(true);
        }
        if (!area)
            area = floatingArea(c->faces[0][0].lock());
        if (area) {
            const auto pad = c->unfolded ? c->cardOuterPad() : c->faceOuterPad(c->active);
            if ((wider && min.x + pad.topLeft.x + pad.bottomRight.x > area->w + .5) ||
                (taller && min.y + pad.topLeft.y + pad.bottomRight.y > area->h + .5))
                return 0;
            if (wider)
                c->initial.x = std::clamp(c->initial.x, area->x + pad.topLeft.x,
                                          std::max(area->x + pad.topLeft.x,
                                                   area->x + area->w - c->initial.w - pad.bottomRight.x));
            if (taller)
                c->initial.y = std::clamp(c->initial.y, area->y + pad.topLeft.y,
                                          std::max(area->y + pad.topLeft.y,
                                                   area->y + area->h - c->initial.h - pad.bottomRight.y));
        }
    }
    if (!c->fits(c->initial))
        return 0;
    // Pick the anchor that founds the CGroup: when assembling onto a numbered
    // destination workspace, prefer a member already on that workspace so its
    // tile stays in place; otherwise found on face root off-screen and move the
    // completed card onto destWorkspace as a single unit.
    PHLWINDOW front = c->faces[root][0].lock();
    bool anchorOnDest = false;
    if (destWorkspace) {
        for (unsigned step = 0; step < c->count && !anchorOnDest; ++step) {
            const unsigned s = (root + step) % c->count;
            for (const auto &ref : c->faces[s])
                if (auto w = ref.lock(); w && w->m_workspace && w->m_workspace->numberedID() == destWorkspace) {
                    front = w;
                    anchorOnDest = true;
                    break;
                }
        }
    }
    if (destWorkspace || allowSpecial) {
        // Reject any member that prohibits grouping before touching any window.
        for (unsigned s = 0; s < c->count; ++s)
            for (const auto &ref : c->faces[s])
                if (auto w = ref.lock(); !w || (w->grouping().rules() & GROUP_DENY))
                    return 0;
    }
    c->changing = true;
    // When building a card off-screen or from pre-sized staged windows, suppress
    // intermediate group/float configures until the card reaches its destination
    // space and mode so each pane receives only its final geometry.
    const bool deferTile = destWorkspace && !anchorOnDest && !floating && front->isFloating();
    const bool flippedFloat = !deferTile && front->isFloating() != floating;
    c->deferring = destWorkspace != 0 || allowSpecial;
    if (flippedFloat && front->layoutTarget())
        g_layoutManager->changeFloatingMode(front->layoutTarget());
    c->group = CGroup::create({front});
    c->targets[addr(front)] = PaneTarget::create(front->windowTarget(), c);
    for (unsigned s = 0; s < c->count; ++s)
        for (auto &ref : c->faces[s]) {
            auto w = ref.lock();
            if (w == front)
                continue;
            if (!w->grouping().canBeGroupedInto(c->group)) {
                c->deferring = false;
                c->dissolve();
                if (flippedFloat && front->isFloating() == floating && front->layoutTarget())
                    g_layoutManager->changeFloatingMode(front->layoutTarget());
                return 0;
            }
            c->targets[addr(w)] = PaneTarget::create(w->windowTarget(), c);
            c->group->add(w);
        }
    c->group->setLocked(true);
    c->changing = false;
    c->decos();
    auto id = nextID++;
    cards.emplace(id, c);
    if (destWorkspace && !anchorOnDest)
        if (auto dest = destinationWorkspace(std::to_string(destWorkspace), front->m_workspace);
            dest && dest != c->group->target()->workspace())
            c->group->target()->assignToSpace(dest->space());
    c->deferring = false;
    if (deferTile && c->group->target()->floating())
        g_layoutManager->changeFloatingMode(c->group->target());
    if (floating)
        c->group->target()->setPositionGlobal({.logicalBox = c->initial, .visualBox = {}});
    select(id, c->active, focus);
    c->refresh();
    return id;
}
bool closing(PHLWINDOW w, bool spare) {
    for (auto &[id, c] : cards)
        if (auto s = c->side(w)) {
            // The last app of a face releases the others, unless its face is one
            // the card can do without (the cover's, or any face of a covered
            // card that keeps two faces): then only that face goes.
            const bool drop = spare && c->faces[*s].size() == 1 && c->count > 2;
            if (c->faces[*s].size() == 1 && !drop) {
                dissolve(id);
                return false;
            }
            const bool shown = c->active == *s;
            c->changing = true;
            c->restore(w);
            if (c->group)
                c->group->remove(w, Math::DIRECTION_DEFAULT, CGroup::REMOVE_FROM_GROUP_REASON_UNMAP_WINDOW);
            if (drop)
                c->removeFace(*s);
            else {
                std::erase(c->faces[*s], w);
                c->ratios[*s].assign(c->faces[*s].size(), 1. / c->faces[*s].size());
                if (c->focused[*s] == w)
                    c->focused[*s] = c->faces[*s][0];
            }
            c->changing = false;
            if (drop && c->valid())
                if (auto cur = c->focused[c->active].lock())
                    c->current(cur);
            c->refresh();
            return drop && shown;
        }
    return false;
}
void focused(PHLWINDOW w) {
    for (auto &[_, c] : cards)
        if (auto s = c->side(w); s && !c->changing) {
            c->focused[*s] = w;
            c->active = *s;
            // Pointer focus bypasses fullWindowFocus. Keep fullscreen on the
            // focused pane so the fullscreen toggle acts on the whole card.
            if (auto current = c->fullscreen(); current && current != w && c->valid())
                c->current(w);
            c->visibility();
            c->raise();
            return;
        }
}
namespace {
// Hyprland treats focusing a non-fullscreen window under fullscreen as leaving
// or stealing fullscreen (misc:on_focus_under_fullscreen). Inside one card,
// hand fullscreen to the pane first: the group transfer keeps the card whole.
void share(PHLWINDOW w) {
    if (!w || !w->m_workspace)
        return;
    for (auto &[_, c] : cards)
        if (c->side(w)) {
            auto current = c->fullscreen();
            if (c->valid() && !c->changing && current && current != w)
                c->current(w);
            return;
        }
}
using FullWindowFocus = void (*)(Desktop::CFocusState *, PHLWINDOW, Desktop::eFocusReason, SP<CWLSurfaceResource>,
                                 bool);
void focusWithin(Desktop::CFocusState *self, PHLWINDOW w, Desktop::eFocusReason reason, SP<CWLSurfaceResource> surface,
                 bool cycle) {
    const auto *hook = focusHook;
    share(w);
    if (hook && hook->m_original)
        reinterpret_cast<FullWindowFocus>(hook->m_original)(self, w, reason, surface, cycle);
}
// Under fullscreen, Hyprland sends the pointer to the fullscreen window
// wherever it is. In a fullscreen card, send it to the pane under the pointer.
using WindowAt = PHLWINDOW (*)(const Desktop::CViewHitTester *, const Vector2D &, uint16_t, PHLWINDOW);
PHLWINDOW windowWithin(const Desktop::CViewHitTester *self, const Vector2D &pos, uint16_t properties,
                       PHLWINDOW ignore) {
    const auto *hook = hitHook;
    if (!hook || !hook->m_original)
        return nullptr;
    auto found = reinterpret_cast<WindowAt>(hook->m_original)(self, pos, properties, ignore);
    if (!found || found->isFloating() || !Fullscreen::controller()->isFullscreen(found))
        return found;
    for (auto &[_, c] : cards)
        if (c->side(found)) {
            if (!c->valid())
                return found;
            for (unsigned s = 0; s < c->count; ++s)
                for (auto &ref : c->faces[s])
                    if (auto w = ref.lock(); w && w != ignore && (c->unfolded || s == c->active) && w->acceptsInput() &&
                                             w->getWindowBoxUnified(properties).containsPoint(pos))
                        return w;
            return found;
        }
    return found;
}
} // namespace
void install(void *handle) {
    if (plugin)
        shutdown();
    plugin = handle;
    focusHook = hookFunction(handle, "fullWindowFocus", "Desktop::CFocusState::fullWindowFocus(",
                             reinterpret_cast<void *>(&focusWithin));
    hitHook =
        hookFunction(handle, "windowAt", "Desktop::CViewHitTester::windowAt(", reinterpret_cast<void *>(&windowWithin));
    setPosHook = hookFunction(handle, "setPositionGlobal", "Layout::CWindowTarget::setPositionGlobal(",
                              reinterpret_cast<void *>(&paneSetPositionGlobal));
    assignSpaceHook = hookFunction(handle, "assignToSpace", "Layout::CWindowTarget::assignToSpace(",
                                   reinterpret_cast<void *>(&paneAssignToSpace));
    desiredGeomHook = hookFunction(handle, "desiredGeometry", "Layout::CWindowTarget::desiredGeometry(",
                                   reinterpret_cast<void *>(&paneDesiredGeometry));
    recalcHook = hookFunction(handle, "recalc", "Layout::ITarget::recalc(", reinterpret_cast<void *>(&paneRecalc));
}
bool focusShared() { return focusHook && hitHook; }
void fullscreened(PHLWINDOW w) {
    // A pane fullscreened directly may not be the group's current window.
    // Make it current so layouts see the card as fullscreen.
    for (auto &[_, c] : cards)
        if (auto s = c->side(w)) {
            if (c->valid())
                c->restyle(c->bare(), c->quiet && c->bare());
            if (c->valid() && !c->changing && Fullscreen::controller()->isFullscreen(w) && c->group->current() != w) {
                c->focused[*s] = w;
                c->active = *s;
                c->current(w);
                c->visibility();
            }
            return;
        }
}
bool toggle(uint64_t id) {
    auto c = get(id);
    if (!c || !c->valid())
        return false;
    g_layoutManager->changeFloatingMode(c->group->target());
    c->refresh();
    return true;
}
bool setStyle(uint64_t id, double header, double gap, double divider) {
    auto c = get(id);
    if (!c || !c->valid() || !std::isfinite(header) || header < 0 || header > 64 || !std::isfinite(gap) || gap < -1 ||
        gap > 128 || !std::isfinite(divider) || divider < 0 || divider > 16)
        return false;
    if (c->header != header || c->gapOverride != gap || c->divider != divider) {
        c->header = header;
        c->gapOverride = gap;
        c->divider = divider;
        c->refresh();
    }
    return true;
}
bool place(uint64_t id, CBox box) {
    auto c = get(id);
    if (!c || !c->valid() || !c->floats() || c->bare() || !std::isfinite(box.x) || !std::isfinite(box.y) ||
        !std::isfinite(box.w) || !std::isfinite(box.h) || box.w < 1 || box.h < 1)
        return false;
    const auto min = c->minimum();
    box.w = std::max(box.w, min.x);
    box.h = std::max(box.h, min.y);
    c->group->target()->setPositionGlobal({.logicalBox = box, .visualBox = {}});
    c->refresh();
    return true;
}
bool fullscreen(uint64_t id) {
    auto c = get(id);
    if (!c || !c->valid())
        return false;
    if (auto window = c->fullscreen()) {
        Fullscreen::controller()->setFullscreenMode(window, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
        return true;
    }
    auto w = c->focused[c->active].lock();
    if (!w)
        return false;
    // Quiet first: with sync on, Hyprland would tell the app it is fullscreen.
    c->restyle(c->flat, true);
    if (c->group->current() != w)
        c->current(w);
    Fullscreen::controller()->setFullscreenMode(w, Fullscreen::FSMODE_FULLSCREEN, Fullscreen::FSMODE_NONE);
    if (!c->fullscreen())
        c->restyle(c->flat, false);
    return c->fullscreen() != nullptr;
}
void shutdown() {
    for (auto &[_, c] : cards)
        c->dissolve();
    cards.clear();
    paneMap.clear();
    for (auto *h : {focusHook, hitHook, setPosHook, assignSpaceHook, desiredGeomHook, recalcHook})
        if (h)
            HyprlandAPI::removeFunctionHook(plugin, h);
    focusHook = hitHook = setPosHook = assignSpaceHook = desiredGeomHook = recalcHook = nullptr;
    plugin = nullptr;
}
} // namespace Hyprflip::FloatingCards
