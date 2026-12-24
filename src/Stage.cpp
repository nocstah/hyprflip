// SPDX-License-Identifier: MIT
#include "Stage.hpp"
#include "FloatingCards.hpp"
#include <algorithm>
#include <cmath>
#include <hyprland/src/desktop/rule/Engine.hpp>
#include <hyprland/src/desktop/rule/windowRule/WindowRule.hpp>
#include <hyprland/src/desktop/rule/windowRule/WindowRuleApplicator.hpp>
#include <hyprland/src/desktop/rule/windowRule/WindowRuleEffectContainer.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowGroupMembership.hpp>
#include <hyprland/src/helpers/math/Expression.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <string_view>

namespace Hyprflip {
namespace {
constexpr size_t MAX_STAGES = 8;

std::string escapeRegex(std::string_view text) {
    static constexpr std::string_view META = R"(\.+*?()|[]{}^$)";
    std::string out;
    out.reserve(text.size() + 8);
    for (char ch : text) {
        if (META.find(ch) != std::string_view::npos)
            out += '\\';
        out += ch;
    }
    return out;
}

std::string classPattern(const std::vector<std::string> &classes, const std::vector<std::string> &webapps) {
    if (classes.empty() && webapps.empty())
        return {};
    std::string pattern = "^(?:";
    bool first = true;
    for (const auto &cls : classes) {
        if (!first)
            pattern += '|';
        first = false;
        pattern += escapeRegex(cls);
    }
    for (const auto &site : webapps) {
        if (!first)
            pattern += '|';
        first = false;
        pattern += "(?:brave|chrome|chromium|google-chrome|msedge|microsoft-edge|vivaldi|opera|helium)-";
        pattern += escapeRegex(site);
    }
    pattern += ")$";
    return pattern;
}

std::expected<void, std::string> addCaptureEffects(const SP<Desktop::Rule::CWindowRule> &rule,
                                                   const std::string &workspace,
                                                   const std::optional<Hyprutils::Math::Vector2D> &size) {
    using namespace Desktop::Rule;
    // Static map-time effects only: already-mapped windows of the same class
    // on visible workspaces are never touched.
    if (auto res = rule->addEffect(WINDOW_RULE_EFFECT_WORKSPACE, workspace + " silent"); !res)
        return std::unexpected("Could not configure staging workspace rule: " + res.error());
    if (auto res = rule->addEffect(WINDOW_RULE_EFFECT_NOINITIALFOCUS, "true"); !res)
        return std::unexpected("Could not configure staging no_initial_focus rule: " + res.error());
    if (auto res = rule->addEffect(WINDOW_RULE_EFFECT_SUPPRESSEVENT, "activate activatefocus"); !res)
        return std::unexpected("Could not configure staging suppress_event rule: " + res.error());
    if (size) {
        const auto w = std::max<long>(100, std::lround(size->x));
        const auto h = std::max<long>(100, std::lround(size->y));
        // Floating at the predicted final pane size avoids O(N^2) dwindle resize
        // storms on the stage workspace and lets each app paint once at its exact
        // destination size before reveal.
        if (auto res = rule->addEffect(WINDOW_RULE_EFFECT_FLOAT, "true"); !res)
            return std::unexpected("Could not configure staging float rule: " + res.error());
        if (auto res =
                rule->addEffect(WINDOW_RULE_EFFECT_SIZE, Math::SExpressionVec2{std::to_string(w), std::to_string(h)});
            !res)
            return std::unexpected("Could not configure staging size rule: " + res.error());
    }
    return {};
}

// Re-evaluate ON_WORKSPACE dynamic rules only for windows actually sitting on
// this private stage workspace, rather than rescanning every desktop window.
void updateStageWorkspaceWindows(const std::string &workspace) {
    for (const auto &w : Desktop::windowState()->windows())
        if (w && w->mapped() && w->m_workspace && w->m_workspace->type() == Workspace::eWorkspaceType::SPECIAL &&
            w->m_workspace->addressableName() == workspace)
            w->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_ON_WORKSPACE);
}

bool userRuleFloats(const PHLWINDOW &w) {
    auto engine = Desktop::Rule::ruleEngine();
    if (!engine)
        return false;
    bool wanted = false;
    for (const auto &base : engine->rules()) {
        if (!base || base->type() != Desktop::Rule::RULE_TYPE_WINDOW)
            continue;
        auto rule = reinterpretPointerCast<Desktop::Rule::CWindowRule>(base);
        if (!rule->effectsSet().contains(Desktop::Rule::WINDOW_RULE_EFFECT_FLOAT) &&
            !rule->effectsSet().contains(Desktop::Rule::WINDOW_RULE_EFFECT_TILE))
            continue;
        if (!rule->matches(w, false))
            continue;
        for (const auto &eff : rule->effects()) {
            if (eff.key == Desktop::Rule::WINDOW_RULE_EFFECT_FLOAT) {
                if (const auto *val = std::get_if<bool>(&eff.value))
                    wanted = *val;
                else
                    wanted = true;
            } else if (eff.key == Desktop::Rule::WINDOW_RULE_EFFECT_TILE) {
                wanted = false;
            }
        }
    }
    return wanted;
}
} // namespace

StageManager::StageManager() {
    m_timer = makeShared<CEventLoopTimer>(std::nullopt, [this](SP<CEventLoopTimer>, void *) { prune(); }, nullptr);
    g_pEventLoopManager->addTimer(m_timer);
}

StageManager::~StageManager() { shutdown(); }

std::expected<void, std::string> StageManager::start(const std::string &token, const std::string &workspace,
                                                     uint32_t destWorkspace, uint32_t ttlSeconds,
                                                     const std::vector<StageSlot> &slots) {
    using namespace Desktop::Rule;
    prune();
    if (m_stages.contains(token))
        end(token, false);
    if (m_stages.size() >= MAX_STAGES)
        return std::unexpected("Too many staging sessions are active.");

    std::vector<SP<IRule>> rules;
    bool floated = false;
    for (size_t idx = 0; idx < slots.size(); ++idx) {
        const auto &slot = slots[idx];
        const std::string suffix = token + "-" + std::to_string(idx);
        floated |= slot.size.has_value();
        const auto pattern = classPattern(slot.classes, slot.webapps);
        if (!pattern.empty()) {
            auto initialRule = makeShared<CWindowRule>("hyprflip-stage-ic-" + suffix);
            initialRule->registerMatch(RULE_PROP_INITIAL_CLASS, pattern);
            if (auto res = addCaptureEffects(initialRule, workspace, slot.size); !res)
                return res;
            rules.push_back(initialRule);

            auto classRule = makeShared<CWindowRule>("hyprflip-stage-c-" + suffix);
            classRule->registerMatch(RULE_PROP_CLASS, pattern);
            if (auto res = addCaptureEffects(classRule, workspace, slot.size); !res)
                return res;
            rules.push_back(classRule);
        }
        if (!slot.execToken.empty()) {
            auto execRule = makeShared<CWindowRule>("hyprflip-stage-exec-" + suffix);
            execRule->markAsExecRule(slot.execToken, 0, true);
            execRule->registerMatch(RULE_PROP_EXEC_TOKEN, "^" + escapeRegex(slot.execToken) + "$");
            if (auto res = addCaptureEffects(execRule, workspace, slot.size); !res)
                return res;
            rules.push_back(execRule);
        }
    }
    // Dynamic effects apply strictly while a window sits on this private stage
    // workspace; moving the window or card off the stage restores the user's rules.
    auto stageRule = makeShared<CWindowRule>("hyprflip-stage-ws-" + token);
    stageRule->registerMatch(RULE_PROP_ON_WORKSPACE, workspace);
    if (auto res = stageRule->addEffect(WINDOW_RULE_EFFECT_NO_ANIM, "true"); !res)
        return std::unexpected("Could not configure staging no_anim rule: " + res.error());
    if (auto res = stageRule->addEffect(WINDOW_RULE_EFFECT_FOCUS_ON_ACTIVATE, "false"); !res)
        return std::unexpected("Could not configure staging focus_on_activate rule: " + res.error());
    if (auto res = stageRule->addEffect(WINDOW_RULE_EFFECT_RENDER_UNFOCUSED, "true"); !res)
        return std::unexpected("Could not configure staging render_unfocused rule: " + res.error());
    rules.push_back(stageRule);

    auto engine = ruleEngine();
    if (!engine)
        return std::unexpected("Hyprland's window rule engine is unavailable.");
    for (const auto &rule : rules) {
        SP<IRule> copy = rule;
        engine->registerRule(std::move(copy));
    }
    updateStageWorkspaceWindows(workspace);

    m_stages[token] = Entry{
        .workspace = workspace,
        .destWorkspace = destWorkspace,
        .floated = floated,
        .until = Clock::now() + std::chrono::seconds(ttlSeconds),
        .rules = std::move(rules),
    };
    armTimer();
    return {};
}

void StageManager::end(const std::string &token, bool release) {
    const auto it = m_stages.find(token);
    if (it == m_stages.end())
        return;
    Entry entry = std::move(it->second);
    m_stages.erase(it);
    if (auto engine = Desktop::Rule::ruleEngine()) {
        for (const auto &rule : entry.rules)
            engine->unregisterRule(rule);
    }
    updateStageWorkspaceWindows(entry.workspace);
    const bool workspaceStillActive =
        std::ranges::any_of(m_stages, [&](const auto &pair) { return pair.second.workspace == entry.workspace; });
    if (release && entry.destWorkspace && !workspaceStillActive)
        releaseWorkspace(entry.workspace, entry.destWorkspace, entry.floated);
    armTimer();
}

void StageManager::reapply() {
    if (m_stopping)
        return;
    prune();
    if (m_stages.empty())
        return;
    auto engine = Desktop::Rule::ruleEngine();
    if (!engine)
        return;
    for (const auto &[_, entry] : m_stages) {
        bool added = false;
        const auto &existing = engine->rules();
        for (const auto &rule : entry.rules)
            if (std::ranges::find(existing, rule) == existing.end()) {
                SP<Desktop::Rule::IRule> copy = rule;
                engine->registerRule(std::move(copy));
                added = true;
            }
        if (added)
            updateStageWorkspaceWindows(entry.workspace);
    }
}

void StageManager::prune() {
    if (m_stopping || m_stages.empty())
        return;
    const auto now = Clock::now();
    std::vector<std::string> expired;
    for (const auto &[token, entry] : m_stages)
        if (entry.until <= now)
            expired.push_back(token);
    for (const auto &token : expired)
        end(token, true);
    armTimer();
}

void StageManager::shutdown() {
    if (m_stopping)
        return;
    m_stopping = true;
    if (m_timer) {
        m_timer->cancel();
        g_pEventLoopManager->removeTimer(m_timer);
        m_timer.reset();
    }
    std::vector<std::string> tokens;
    tokens.reserve(m_stages.size());
    for (const auto &[token, _] : m_stages)
        tokens.push_back(token);
    for (const auto &token : tokens)
        end(token, true);
}

bool StageManager::isStageWorkspace(const PHLWORKSPACE &workspace) const {
    if (!workspace || workspace->type() != Workspace::eWorkspaceType::SPECIAL)
        return false;
    const auto now = Clock::now();
    const auto name = workspace->addressableName();
    return std::ranges::any_of(
        m_stages, [&](const auto &pair) { return pair.second.until > now && pair.second.workspace == name; });
}

std::vector<std::string> StageManager::activeWorkspaces() const {
    const auto now = Clock::now();
    std::vector<std::string> workspaces;
    for (const auto &[_, entry] : m_stages)
        if (entry.until > now && !std::ranges::contains(workspaces, entry.workspace))
            workspaces.push_back(entry.workspace);
    return workspaces;
}

void StageManager::releaseWorkspace(const std::string &workspace, uint32_t destWorkspace, bool floated) {
    const std::string destination = std::to_string(destWorkspace);
    std::vector<PHLWINDOW> stranded;
    for (const auto &w : Desktop::windowState()->windows())
        if (w && w->mapped() && w->m_workspace && w->m_workspace->type() == Workspace::eWorkspaceType::SPECIAL &&
            w->m_workspace->addressableName() == workspace && !w->grouping().group())
            stranded.push_back(w);
    for (const auto &w : stranded) {
        if (floated && w->isFloating() && w->layoutTarget() && !userRuleFloats(w))
            g_layoutManager->changeFloatingMode(w->layoutTarget());
        FloatingCards::moveWindowTo(w, destination);
    }
}

void StageManager::armTimer() {
    if (!m_timer || m_stopping)
        return;
    if (m_stages.empty()) {
        m_timer->updateTimeout(std::nullopt);
        return;
    }
    auto earliest = m_stages.begin()->second.until;
    for (const auto &[_, entry] : m_stages)
        earliest = std::min(earliest, entry.until);
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(earliest - Clock::now());
    m_timer->updateTimeout(std::max(remaining, std::chrono::milliseconds(50)));
}
} // namespace Hyprflip
