#pragma once
#include <cstdint>
#include <limits>

// Unmodified WGC timestamp and the clock sampled immediately upon reading it.
// Snapshot provenance/content must be established separately by the caller.
namespace ResidentSourceTiming {
constexpr int64_t Lifetime = 2000000, MinGap = 200000;
constexpr bool Valid(int64_t stamp) noexcept {
    return stamp > 0 && stamp <= (std::numeric_limits<int64_t>::max)() - Lifetime;
}
constexpr bool Fresh(int64_t stamp, int64_t observed) noexcept {
    return Valid(stamp) && stamp <= observed && observed - stamp < Lifetime;
}
constexpr bool Pair(int64_t a, int64_t b, int64_t observed) noexcept {
    return Fresh(a, observed) && Fresh(b, observed) && b - a >= MinGap;
}
}