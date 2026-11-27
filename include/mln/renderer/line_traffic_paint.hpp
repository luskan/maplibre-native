#pragma once

#include <mln/util/color.hpp>
#include <array>
#include <cstddef>

namespace mln {

// Widths are in logical pixels by road category. Insets are fractions of the full road width.
struct alignas(16) LineTrafficPaint {
    std::array<float, 20> widths{};
    float singleLaneScale = 1;
    float multiLaneScale = 1;
    float enabled = 0;
    float padding = 0;
    Color outline{0, 0, 0, 0};
    float monoInset = 0;
    float splitOuterInset = 0;
    float splitInnerInset = 0;
    float inverseTexelWidth = 1;
    // Traffic colors 1 to 8 of the line traffic code, two floats each. All zero means no colors.
    std::array<float, 16> palette{};

    // Packs the color like a data driven vertex color, index 0 is traffic color 1.
    void setPaletteColor(std::size_t index, const Color& color);
};
static_assert(sizeof(LineTrafficPaint) == 12 * 16);

} // namespace mln
