// SPDX-License-Identifier: MIT
// Scoped temporary window rules for hidden card assembly: apps launched while
// building a card map silently on a private special workspace with no initial
// focus, no animations, and render_unfocused enabled so they paint before reveal.
#pragma once
#include <chrono>
#include <cstdint>
#include <expected>
#include <hyprland/src/desktop/DesktopTypes.hpp>
#include <hyprland/src/desktop/rule/Rule.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprutils/math/Vector2D.hpp>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace Hyprflip {
struct StageSlot {
    std::optional<Hyprutils::Math::Vector2D> size;
    std::string execToken;
    std::vector<std::string> classes;
    std::vector<std::string> webapps;
};

class StageManager {
  public:
    StageManager();
    ~StageManager();

    StageManager(const StageManager &) = delete;
    StageManager &operator=(const StageManager &) = delete;

    std::expected<void, std::string> start(const std::string &token, const std::string &workspace,
                                           uint32_t destWorkspace, uint32_t ttlSeconds,
                                           const std::vector<StageSlot> &slots);
    void end(const std::string &token, bool release);
    void reapply();
    void prune();
    void shutdown();

    bool isStageWorkspace(const PHLWORKSPACE &workspace) const;
    std::vector<std::string> activeWorkspaces() const;

  private:
    using Clock = std::chrono::steady_clock;
    struct Entry {
        std::string workspace;
        uint32_t destWorkspace = 0;
        bool floated = false;
        Clock::time_point until{};
        std::vector<SP<Desktop::Rule::IRule>> rules;
    };

    void releaseWorkspace(const std::string &workspace, uint32_t destWorkspace, bool floated);
    void armTimer();

    std::map<std::string, Entry> m_stages;
    SP<CEventLoopTimer> m_timer;
    bool m_stopping = false;
};
} // namespace Hyprflip
