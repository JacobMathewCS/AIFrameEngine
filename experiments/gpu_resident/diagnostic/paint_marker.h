#pragma once
#include <cstddef>
#include <cstdint>

namespace ResidentProbe {
// Two 8-cell strips. One bright cell on top, its complement below. Source
// zero is the initial image; 1..6 are fixture paints; bit 7 is reserved.
constexpr unsigned PaintCount = 6, Cell = 8, Strip = Cell * 8;
constexpr uint8_t Level(unsigned paint, unsigned column, bool lower) noexcept {
    return ((paint == column) != lower) ? 192 : 32;
}

// Inspect the interior of every cell, not just a single pixel. BGRA8, row
// pitch in bytes. Never choose the nearest valid paint on damaged input.
inline int Decode(const uint8_t* data, size_t pitch, size_t bytes) noexcept {
    if (!data || pitch < Strip * 4 || pitch > bytes / (2 * Cell)) return -1;
    int id = -1;
    for (unsigned col = 0; col != 8; ++col) {
        const auto* first = data + 2 * pitch + (col * Cell + 2) * 4;
        const bool bright = first[0] >= 112;
        if (bright) {
            if (id >= 0 || col > PaintCount) return -1;
            id = static_cast<int>(col);
        }
        for (unsigned row = 0; row < 2; ++row) {
            const int target = (bright != (row != 0)) ? 192 : 32;
            for (unsigned y = 2; y < Cell - 2; ++y) {
                const auto* scan = data + (row * Cell + y) * pitch;
                for (unsigned x = 2; x < Cell - 2; ++x) {
                    const auto* pixel = scan + (col * Cell + x) * 4;
                    for (unsigned c = 0; c < 3; ++c)
                        if (pixel[c] < target - 8 || pixel[c] > target + 8) return -1;
                }
            }
        }
    }
    return id;
}
}