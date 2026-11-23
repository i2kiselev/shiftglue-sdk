/**
 * @file        tests/unit/graphics/hud_squeeze_test.cpp
 *
 * @copyright   Copyright (c) 2026 i2kiselev
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <bit>
#include <cmath>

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

// A 1280-wide target with a clipped draw into the viewport x .. x + width.
RegisterFile Control(float x, float width, bool clip = true) {
  RegisterFile regs;
  reg::RB_SURFACE_INFO surface{};
  surface.surface_pitch = 1280;
  regs.values[XE_GPU_REG_RB_SURFACE_INFO] = surface.value;
  reg::PA_CL_VTE_CNTL vte{};
  vte.vport_x_scale_ena = 1;
  vte.vport_x_offset_ena = 1;
  regs.values[XE_GPU_REG_PA_CL_VTE_CNTL] = vte.value;
  reg::PA_CL_CLIP_CNTL clip_cntl{};
  clip_cntl.clip_disable = !clip;
  regs.values[XE_GPU_REG_PA_CL_CLIP_CNTL] = clip_cntl.value;
  regs.values[XE_GPU_REG_PA_CL_VPORT_XSCALE] = std::bit_cast<uint32_t>(0.5f * width);
  regs.values[XE_GPU_REG_PA_CL_VPORT_XOFFSET] = std::bit_cast<uint32_t>(x + 0.5f * width);
  return regs;
}

// Control() with the viewport's y span top .. top + height; a negative height flips its y scale.
RegisterFile ControlY(float top, float height) {
  RegisterFile regs = Control(27, 193);
  reg::PA_CL_VTE_CNTL vte = regs.Get<reg::PA_CL_VTE_CNTL>();
  vte.vport_y_scale_ena = 1;
  vte.vport_y_offset_ena = 1;
  regs.values[XE_GPU_REG_PA_CL_VTE_CNTL] = vte.value;
  regs.values[XE_GPU_REG_PA_CL_VPORT_YSCALE] = std::bit_cast<uint32_t>(0.5f * height);
  regs.values[XE_GPU_REG_PA_CL_VPORT_YOFFSET] =
      std::bit_cast<uint32_t>(top + 0.5f * std::abs(height));
  return regs;
}

draw_util::Scissor SqueezedScissor(float x, float width, uint32_t scissor_x,
                                   uint32_t scissor_width) {
  float left = 0, right = 0;
  REQUIRE(draw_util::GetHudControlViewportX(Control(x, width), left, right));
  draw_util::Scissor scissor{{scissor_x, 0}, {scissor_width, 100}};
  draw_util::SqueezeHudControlScissorX(scissor, left, right, 2.0);
  return scissor;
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

TEST_CASE("Only a clipped viewport narrower than the target is a HUD control's", "[hud_squeeze]") {
  float left = 0, right = 0;
  CHECK(draw_util::GetHudControlViewportX(Control(27, 193), left, right));
  CHECK(left == 27.0f);
  CHECK(right == 220.0f);
  CHECK_FALSE(draw_util::GetHudControlViewportX(Control(0, 1280), left, right));
  CHECK_FALSE(draw_util::GetHudControlViewportX(Control(27, 193, false), left, right));
}

TEST_CASE("A HUD control's scissor is squeezed about its viewport's centre", "[hud_squeeze]") {
  // FM4's minimap at 21:9: scissor = viewport, the map 96.5 wide about 123.5.
  const draw_util::Scissor minimap = SqueezedScissor(27, 193, 27, 193);
  CHECK(minimap.offset[0] == 75);
  CHECK(minimap.extent[0] == 97);
  CHECK(minimap.extent[1] == 100);
  // A scissor inside the viewport narrows with it.
  const draw_util::Scissor inner = SqueezedScissor(0, 400, 100, 200);
  CHECK(inner.offset[0] == 150);
  CHECK(inner.extent[0] == 100);
  // A scissor wider than the viewport: the viewport bounds the draw.
  const draw_util::Scissor wide = SqueezedScissor(27, 193, 0, 1280);
  CHECK(wide.offset[0] == 75);
  CHECK(wide.extent[0] == 97);
}

TEST_CASE("A HUD control's scissor squeezes about its viewport vertically", "[hud_squeeze]") {
  float top = 0, bottom = 0;
  REQUIRE(draw_util::GetHudControlViewportY(ControlY(100, 200), top, bottom));
  CHECK(top == 100.0f);
  CHECK(bottom == 300.0f);
  draw_util::Scissor scissor{{0, 120}, {100, 160}};
  draw_util::SqueezeHudControlScissorY(scissor, top, bottom, 1.25);
  // About 200: 120..280 becomes 136..264.
  CHECK(scissor.offset[1] == 136);
  CHECK(scissor.extent[1] == 128);
  CHECK(scissor.offset[0] == 0);
  CHECK(scissor.extent[0] == 100);
}

TEST_CASE("A flipped viewport has the same y span", "[hud_squeeze]") {
  float top = 0, bottom = 0;
  REQUIRE(draw_util::GetHudControlViewportY(ControlY(100, -200), top, bottom));
  CHECK(top == 100.0f);
  CHECK(bottom == 300.0f);
}

TEST_CASE("No y span without a control viewport", "[hud_squeeze]") {
  RegisterFile regs = ControlY(100, 200);
  regs.values[XE_GPU_REG_PA_CL_VPORT_XSCALE] = std::bit_cast<uint32_t>(640.0f);
  regs.values[XE_GPU_REG_PA_CL_VPORT_XOFFSET] = std::bit_cast<uint32_t>(640.0f);
  float top = 0, bottom = 0;
  CHECK_FALSE(draw_util::GetHudControlViewportY(regs, top, bottom));
}
