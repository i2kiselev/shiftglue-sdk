#pragma once
/**
 * @file        rex/ui/present_aspect.h
 *
 * @copyright   Copyright (c) 2026 i2kiselev
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cmath>
#include <cstdint>

namespace rex::ui {

// present_source_aspect: the aspect the presenter fits the guest frame to the window by, as an
// integer pair; 0 or less keeps the guest video mode's.
inline void ResolvePresentAspect(uint32_t guest_x, uint32_t guest_y, double source_aspect,
                                 uint32_t& x, uint32_t& y) {
  if (source_aspect <= 0.0) {
    x = guest_x;
    y = guest_y;
    return;
  }
  y = 10000;
  x = uint32_t(std::lround(source_aspect * y));
}

}  // namespace rex::ui
