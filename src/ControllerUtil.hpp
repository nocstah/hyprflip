// SPDX-License-Identifier: MIT
#pragma once
#include "FloatingCards.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Hyprflip::detail {
using namespace Desktop::View;

inline constexpr auto COVER_FACE =
    "This face is the card's cover and holds only that window. Add the app to another face, or as a new face.";

inline std::string address(PHLWINDOW w) {
    return w ? std::format("\"0x{:x}\"", reinterpret_cast<uintptr_t>(w.get())) : "null";
}

// A workspace the way the card actions take it: a number, name:<name>,
// special or special:<name>. Hyprland's relative forms (+1, e-1, previous)
// depend on the focus, so they are refused.
inline bool workspaceName(std::string_view text) {
    const auto name = [](std::string_view value) {
        return !value.empty() && value.size() <= 64 && std::ranges::all_of(value, [](unsigned char c) {
            return std::isalnum(c) || c == '-' || c == '_' || c == '.';
        });
    };
    if (text == "special")
        return true;
    if (text.starts_with("special:"))
        return name(text.substr(8));
    if (text.starts_with("name:"))
        return name(text.substr(5));
    uint32_t number = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
    return error == std::errc{} && end == text.data() + text.size() && number && number <= INT32_MAX;
}

// A card owner's name: one word of letters, digits, '.', '_' and '-', as panels show it.
inline bool ownerName(std::string_view value) {
    return !value.empty() && value.size() <= 32 && std::ranges::all_of(value, [](unsigned char c) {
        return std::isalnum(c) || c == '.' || c == '_' || c == '-';
    });
}

inline std::string quote(std::string_view value) {
    std::string out = "\"";
    for (unsigned char c : value) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += char(c);
        } else if (c < 32)
            out += std::format("\\u{:04x}", c);
        else
            out += char(c);
    }
    return out + '"';
}

// Cut to at most limit bytes without splitting a multi-byte UTF-8 sequence.
inline std::string truncateUtf8(std::string_view text, size_t limit) {
    size_t end = std::min(text.size(), limit);
    while (end > 0 && end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
        --end;
    return std::string(text.substr(0, end));
}

inline bool fits(PHLWINDOW w, Vector2D size) {
    if (!w)
        return false;
    auto min = w->minSize(), max = w->maxSize();
    return (!min || (size.x >= min->x && size.y >= min->y)) && (!max || (size.x <= max->x && size.y <= max->y));
}

// Says which limit an app's place breaks, naming the app and both sizes.
inline std::string sizeProblem(PHLWINDOW w, Vector2D size) {
    const std::string name = FloatingCards::appName(w);
    const auto px = [](double v) { return std::to_string(static_cast<long>(std::round(v))); };
    const auto min = w->minSize().value_or(Vector2D{1, 1}), max = w->maxSize().value_or(Vector2D{1e9, 1e9});
    if (size.x < min.x || size.y < min.y)
        return name + " needs at least " + px(min.x) + " x " + px(min.y) + " px, but its place in the card is " +
               px(size.x) + " x " + px(size.y) +
               ". Make the first window bigger, or open the card on a workspace with fewer windows.";
    return name + " can be at most " + px(max.x) + " x " + px(max.y) + " px, but its place in the card is " +
           px(size.x) + " x " + px(size.y) + ".";
}

inline bool sameBox(const CBox &a, const CBox &b) {
    return std::abs(a.x - b.x) < 1 && std::abs(a.y - b.y) < 1 && std::abs(a.w - b.w) < 1 && std::abs(a.h - b.h) < 1;
}

// Where a card's apps are drawn: its panes with their borders, as CardFrames
// outlines them. A tiled card's slot also holds the gaps_in it leaves towards
// its neighbours. A turn draws and clips the faces inside the box it is given,
// so in the slot a slide carried them into that gap and narrowed it.
inline CBox drawnBox(const std::vector<PHLWINDOWREF> &windows, const CBox &slot) {
    std::optional<CBox> drawn;
    for (const auto &ref : windows) {
        const auto w = ref.lock();
        if (!w)
            continue;
        const auto box = w->geometricBox(IGeometric::GEOMETRIC_GOAL).expand(w->presentation().borderSize());
        if (!drawn) {
            drawn = box;
            continue;
        }
        const double x = std::min(drawn->x, box.x), y = std::min(drawn->y, box.y);
        drawn = CBox{x, y, std::max(drawn->x + drawn->w, box.x + box.w) - x,
                     std::max(drawn->y + drawn->h, box.y + box.h) - y};
    }
    return drawn && drawn->w >= 1 && drawn->h >= 1 ? *drawn : slot;
}
} // namespace Hyprflip::detail
