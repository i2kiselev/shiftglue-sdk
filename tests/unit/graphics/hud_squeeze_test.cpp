/**
 * @file        tests/unit/graphics/hud_squeeze_test.cpp
 *
 * @copyright   Copyright (c) 2026 i2kiselev
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/register_file.h>
#include <rex/graphics/util/draw.h>

using namespace rex::graphics;

namespace {
RegisterFile Target(xenos::ColorRenderTargetFormat format) {
  RegisterFile regs;
  reg::RB_COLOR_INFO info{};
  info.color_format = format;
  regs.values[XE_GPU_REG_RB_COLOR_INFO] = info.value;
  return regs;
}

reg::RB_DEPTHCONTROL Depth(bool stencil, bool z) {
  reg::RB_DEPTHCONTROL depth{};
  depth.stencil_enable = stencil;
  depth.z_enable = z;
  return depth;
}
}  // namespace

TEST_CASE("The HUD's colour draws are those through the front buffer's AS view",
          "[hud_squeeze]") {
  using enum xenos::ColorRenderTargetFormat;
  CHECK(draw_util::IsHudSqueezeDraw(Target(k_2_10_10_10_AS_10_10_10_10), 0xF, Depth(false, false)));
  CHECK_FALSE(draw_util::IsHudSqueezeDraw(Target(k_2_10_10_10), 0xF, Depth(false, false)));
  CHECK_FALSE(draw_util::IsHudSqueezeDraw(Target(k_8_8_8_8), 0xF, Depth(false, false)));
}

TEST_CASE("A UI text's stencil clip goes with the HUD through either front buffer view",
          "[hud_squeeze]") {
  using enum xenos::ColorRenderTargetFormat;
  CHECK(draw_util::IsHudSqueezeDraw(Target(k_2_10_10_10_AS_10_10_10_10), 0, Depth(true, false)));
  CHECK(draw_util::IsHudSqueezeDraw(Target(k_2_10_10_10), 0, Depth(true, false)));
  CHECK_FALSE(draw_util::IsHudSqueezeDraw(Target(k_2_10_10_10), 0, Depth(true, true)));
  CHECK_FALSE(draw_util::IsHudSqueezeDraw(Target(k_2_10_10_10), 0, Depth(false, false)));
  CHECK_FALSE(draw_util::IsHudSqueezeDraw(Target(k_8_8_8_8), 0, Depth(true, false)));
}
