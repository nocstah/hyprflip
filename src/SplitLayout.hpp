#pragma once
#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

namespace Hyprflip {
struct ExtentRange {
    double minimum;
    double maximum;
};

// Keep faces balanced when possible, but give each face the room its apps
// require. Whole-pixel boundaries avoid rounding a pane below its minimum.
inline std::optional<double> balancedSplit(double available, ExtentRange first, ExtentRange second) {
    if (!std::isfinite(available) || available <= 0 || !std::isfinite(first.minimum) || !std::isfinite(first.maximum) ||
        !std::isfinite(second.minimum) || !std::isfinite(second.maximum))
        return {};
    const double lower = std::ceil(std::max(first.minimum, available - second.maximum));
    const double upper = std::floor(std::min(first.maximum, available - second.minimum));
    if (!std::isfinite(lower) || !std::isfinite(upper) || !(lower <= upper))
        return {};
    return std::clamp(std::round(available / 2), lower, upper);
}
// Three or more faces side by side: equal shares, each clamped to its range,
// with what one face cannot take shared among the others. When the ranges
// cannot be met the shares still add up to the room there is; fits() refuses.
inline std::vector<double> sharedSplit(double available, const std::vector<ExtentRange> &ranges) {
    const size_t n = ranges.size();
    std::vector<double> extents(n, 0);
    std::vector<bool> fixed(n, false);
    if (!n)
        return extents;
    if (!std::isfinite(available) || available <= 0)
        return extents;
    std::vector<ExtentRange> safe(n);
    for (size_t i = 0; i < n; ++i) {
        const double minV = std::isfinite(ranges[i].minimum) ? std::max(0., ranges[i].minimum) : 0.;
        const double maxV =
            std::isfinite(ranges[i].maximum) ? std::max(minV, ranges[i].maximum) : std::max(minV, available);
        safe[i] = {minV, maxV};
    }
    double room = available;
    for (size_t pass = 0; pass < n; ++pass) {
        size_t open = 0;
        for (size_t i = 0; i < n; ++i)
            open += !fixed[i];
        if (!open)
            break;
        const double equal = room / open;
        bool changed = false;
        for (size_t i = 0; i < n; ++i) {
            if (fixed[i])
                continue;
            const double clamped = std::clamp(equal, safe[i].minimum, safe[i].maximum);
            if (clamped != equal) {
                extents[i] = clamped;
                fixed[i] = true;
                room -= clamped;
                changed = true;
            }
        }
        if (!changed) {
            for (size_t i = 0; i < n; ++i)
                if (!fixed[i])
                    extents[i] = equal;
            break;
        }
    }
    // Whole pixels summing to round(available), distributing rounding adjustments
    // across faces that have room within their [min, max] bounds before falling back.
    const double target = std::max(double(n), std::round(available));
    std::vector<double> lo(n, 1.), hi(n, 1.);
    double used = 0;
    for (size_t i = 0; i < n; ++i) {
        const double rawLo = std::max(1., std::ceil(safe[i].minimum));
        const double rawHi = std::floor(safe[i].maximum);
        if (rawLo <= rawHi) {
            lo[i] = rawLo;
            hi[i] = rawHi;
            extents[i] = std::clamp(std::round(extents[i]), rawLo, rawHi);
        } else {
            // Fractional equal bounds (e.g. min == max == 100.5): pin to whole pixel
            // rather than treating the face as unbounded.
            const double pinned = std::max(1., std::round(safe[i].minimum));
            lo[i] = hi[i] = pinned;
            extents[i] = pinned;
        }
        used += extents[i];
    }
    double diff = std::round(target - used);
    auto distribute = [&](const std::vector<double> &lows, const std::vector<double> &highs) {
        for (size_t pass = 0; pass < n && std::abs(diff) >= double(n); ++pass) {
            size_t open = 0;
            for (size_t i = 0; i < n; ++i)
                open += diff > 0 ? (extents[i] < highs[i]) : (extents[i] > lows[i]);
            if (!open)
                break;
            const double bulk = diff > 0 ? std::floor(diff / double(open)) : -std::floor((-diff) / double(open));
            if (bulk == 0)
                break;
            bool progressed = false;
            for (size_t i = 0; i < n && diff != 0; ++i) {
                const double slack = diff > 0 ? (highs[i] - extents[i]) : (extents[i] - lows[i]);
                if (slack <= 0)
                    continue;
                const double take = diff > 0 ? std::min(bulk, slack) : -std::min(-bulk, slack);
                extents[i] += take;
                diff -= take;
                progressed = true;
            }
            if (!progressed)
                break;
        }
        for (size_t iter = 0; iter < n && diff != 0; ++iter) {
            const double step = diff > 0 ? 1. : -1.;
            bool progressed = false;
            for (size_t i = 0; i < n && diff != 0; ++i) {
                const size_t idx = diff > 0 ? i : (n - 1 - i);
                const double candidate = extents[idx] + step;
                if (candidate >= lows[idx] && candidate <= highs[idx]) {
                    extents[idx] = candidate;
                    diff -= step;
                    progressed = true;
                }
            }
            if (!progressed)
                break;
        }
    };
    // Distribute bulk adjustments in O(n^2) passes before 1-pixel remainder steps so
    // extreme client min/max hints can never stall the compositor.
    distribute(lo, hi);
    if (diff < 0)
        distribute(std::vector<double>(n, 1.), hi);
    if (diff > 0)
        extents[n - 1] += diff;
    return extents;
}
} // namespace Hyprflip
