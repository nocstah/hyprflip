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
#include <hyprland/src/render/decorations/DecorationPositioner.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Hyprflip::detail {
using namespace Desktop::View;

inline constexpr auto COVER_FACE =
    "This face is the card's cover and holds only that window. Add the app to another face, or as a new face.";
inline constexpr auto COVER_ONLY_WINDOW =
    "This window can only act as a card cover and cannot join a manual card.";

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

inline double jsonNumber(double value) { return std::isfinite(value) ? value : 0.0; }

inline std::string quote(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 2);
    out += '"';
    size_t i = 0;
    while (i < value.size()) {
        const auto byte = [&](size_t k) { return static_cast<unsigned char>(value[k]); };
        const unsigned char c = byte(i);
        if (c < 0x80) {
            if (c == '"' || c == '\\') {
                out += '\\';
                out += char(c);
            } else if (c < 32) {
                out += std::format("\\u{:04x}", c);
            } else {
                out += char(c);
            }
            ++i;
            continue;
        }
        const size_t length = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        bool valid = length && i + length <= value.size();
        for (size_t k = 1; valid && k < length; ++k)
            valid = (byte(i + k) & 0xc0) == 0x80;
        if (valid && length == 3)
            valid = !(c == 0xe0 && byte(i + 1) < 0xa0) && !(c == 0xed && byte(i + 1) >= 0xa0);
        if (valid && length == 4)
            valid = !(c == 0xf0 && byte(i + 1) < 0x90) && !(c == 0xf4 && byte(i + 1) >= 0x90);
        if (valid) {
            out.append(value.substr(i, length));
            i += length;
        } else {
            out += "\xef\xbf\xbd";
            ++i;
        }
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

// Percent-decode a single IPC token; rejects control characters (including NUL/CR/LF).
inline std::optional<std::string> percentDecodeStrict(std::string_view encoded, size_t maxBytes = 512) {
    std::string decoded;
    decoded.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); ++i) {
        unsigned byte = static_cast<unsigned char>(encoded[i]);
        if (encoded[i] == '%') {
            if (i + 2 >= encoded.size() || !std::isxdigit(static_cast<unsigned char>(encoded[i + 1])) ||
                !std::isxdigit(static_cast<unsigned char>(encoded[i + 2])))
                return std::nullopt;
            const auto [end, ec] = std::from_chars(encoded.data() + i + 1, encoded.data() + i + 3, byte, 16);
            if (ec != std::errc{} || end != encoded.data() + i + 3)
                return std::nullopt;
            i += 2;
        }
        if (byte < 32 || byte == 127 || decoded.size() >= maxBytes)
            return std::nullopt;
        decoded += static_cast<char>(byte);
    }
    return decoded;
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

inline CBox unionBox(const CBox &a, const CBox &b) {
    const double x = std::min(a.x, b.x), y = std::min(a.y, b.y);
    return {x, y, std::max(a.x + a.w, b.x + b.w) - x, std::max(a.y + a.h, b.y + b.h) - y};
}

// A window's solid drawn area: its content box plus reserved and part-of-window
// decorations (such as borders and titlebars like Omarchy's Hyprbar), without
// non-solid outer extents like drop shadows.
inline CBox windowDrawnBox(const PHLWINDOW &w, IGeometric::eGeometricValueType mode = IGeometric::GEOMETRIC_GOAL) {
    if (!w)
        return {};
    const auto geom = w->geometricBox(mode);
    auto box = unionBox(geom.copy().expand(w->presentation().borderSize()),
                        geom.copy().addExtents(w->getFullWindowReservedArea()));
    if (g_pDecorationPositioner) {
        const auto current = w->geometricBox(IGeometric::GEOMETRIC_CURRENT);
        const auto included = g_pDecorationPositioner->getBoxWithIncludedDecos(w);
        if (included.w >= 1 && included.h >= 1) {
            const SBoxExtents ext{
                {std::max(0.0, current.x - included.x), std::max(0.0, current.y - included.y)},
                {std::max(0.0, (included.x + included.w) - (current.x + current.w)),
                 std::max(0.0, (included.y + included.h) - (current.y + current.h))}};
            box = unionBox(box, geom.copy().addExtents(ext));
        }
    }
    return box;
}

// Where a card's apps are drawn: its panes with their borders and attached
// titlebars, as CardFrames outlines them. A tiled card's slot also holds the
// gaps_in it leaves towards its neighbours. A turn draws and clips the faces
// inside the box it is given, so in the slot a slide carried them into that gap
// and narrowed it.
inline CBox drawnBox(const std::vector<PHLWINDOWREF> &windows, const CBox &slot) {
    std::optional<CBox> drawn;
    for (const auto &ref : windows) {
        const auto w = ref.lock();
        if (!w)
            continue;
        const auto box = windowDrawnBox(w, IGeometric::GEOMETRIC_GOAL);
        drawn = drawn ? unionBox(*drawn, box) : box;
    }
    return drawn && drawn->w >= 1 && drawn->h >= 1 ? *drawn : slot;
}
} // namespace Hyprflip::detail
