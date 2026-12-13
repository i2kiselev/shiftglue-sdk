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

#include <catch2/catch_approx.hpp>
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

TEST_CASE("The wide manufacturer carousel clip retains its 115-pixel left inset", "[hud_squeeze]") {
  draw_util::Scissor wide{{115, 256}, {1164, 256}};
  CHECK(draw_util::ExpandFm4ManufacturerCarouselScissor(wide, 115, 1279, 1280, 2.0));
  CHECK(wide.offset[0] == 58);
  CHECK(wide.extent[0] == 1221);
  CHECK(wide.offset[1] == 256);
  CHECK(wide.extent[1] == 256);
  draw_util::Scissor minimap{{27, 0}, {193, 100}};
  CHECK_FALSE(draw_util::ExpandFm4ManufacturerCarouselScissor(minimap, 27, 220, 1280, 2.0));
  CHECK(minimap.offset[0] == 27);
  CHECK(minimap.extent[0] == 193);
  draw_util::Scissor subclip{{200, 256}, {800, 256}};
  CHECK_FALSE(draw_util::ExpandFm4ManufacturerCarouselScissor(subclip, 115, 1279, 1280, 2.0));
  CHECK(subclip.extent[0] == 800);
}

TEST_CASE("The wide carousel aligns with the full-canvas selection without resizing cells", "[hud_squeeze]") {
  for (const uint32_t resolution_scale : {1u, 2u}) {
    draw_util::ViewportInfo viewport{};
    viewport.xy_offset[0] = 115 * resolution_scale;
    viewport.xy_extent[0] = 1164 * resolution_scale;
    viewport.ndc_scale[0] = 0.5f;
    draw_util::ReframeFm4ManufacturerCarouselViewportX(viewport, resolution_scale, 2.0);
    CHECK(viewport.xy_offset[0] == 0);
    CHECK(viewport.xy_extent[0] == 1280 * resolution_scale);
    const auto pixel = [&](float position) {
      const float ndc = viewport.ndc_scale[0] * position + viewport.ndc_offset[0];
      return float(viewport.xy_extent[0]) * (ndc + 1.0f) * 0.5f / float(resolution_scale);
    };
    CHECK(pixel(0.0f) == Catch::Approx(668.5f));
    CHECK(pixel(0.5f) - pixel(-0.5f) == Catch::Approx(291.0f));
  }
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

TEST_CASE("FM4 picker tiles retain their shared vertical boundaries", "[hud_squeeze]") {
  for (const float top : {0.f, -256.f, -512.f}) {
    RegisterFile regs = ControlY(top, 720);
    regs.values[XE_GPU_REG_PA_CL_VPORT_XSCALE] = std::bit_cast<uint32_t>(582.f);
    regs.values[XE_GPU_REG_PA_CL_VPORT_XOFFSET] = std::bit_cast<uint32_t>(697.f);
    float begin, end;
    CHECK_FALSE(draw_util::GetHudControlViewportY(regs, begin, end));
    regs.values[XE_GPU_REG_PA_CL_VPORT_YSCALE] = std::bit_cast<uint32_t>(100.f);
    CHECK(draw_util::GetHudControlViewportY(regs, begin, end));
  }
}

TEST_CASE("A flipped viewport has the same y span", "[hud_squeeze]") {
  float top = 0, bottom = 0;
  REQUIRE(draw_util::GetHudControlViewportY(ControlY(100, -200), top, bottom));
  CHECK(top == 100.0f);
  CHECK(bottom == 300.0f);
}

TEST_CASE("Vert+ gives the same text position in every clipped tile", "[hud_squeeze]") {
  const auto screen_row = [](int32_t tile_top, uint32_t resolution_scale) {
    RegisterFile regs = ControlY(0.0f, -720.0f);
    reg::PA_SU_SC_MODE_CNTL mode{};
    mode.vtx_window_offset_enable = 1;
    regs.values[XE_GPU_REG_PA_SU_SC_MODE_CNTL] = mode.value;
    reg::PA_SC_WINDOW_OFFSET offset{};
    offset.window_y_offset = -tile_top;
    regs.values[XE_GPU_REG_PA_SC_WINDOW_OFFSET] = offset.value;
    draw_util::ViewportInfo viewport{};
    draw_util::GetHostViewportInfo(regs, resolution_scale, resolution_scale, false, 16384, 16384,
                                  true, Depth(false, false), false, false, false, viewport);
    draw_util::SqueezeHudViewportY(regs, viewport, 1.0 / 0.9);
    const float ndc_y = viewport.ndc_scale[1] / 3.0f + viewport.ndc_offset[1];
    return float(tile_top) + (float(viewport.xy_offset[1]) +
                             float(viewport.xy_extent[1]) * (ndc_y + 1.0f) * 0.5f) /
                                 float(resolution_scale);
  };
  for (uint32_t scale : {1u, 2u}) {
    CHECK(screen_row(256, scale) == Catch::Approx(screen_row(0, scale)).margin(0.001f));
    CHECK(screen_row(512, scale) == Catch::Approx(screen_row(0, scale)).margin(0.001f));
  }
}

TEST_CASE("No y span without a control viewport", "[hud_squeeze]") {
  RegisterFile regs = ControlY(100, 200);
  regs.values[XE_GPU_REG_PA_CL_VPORT_XSCALE] = std::bit_cast<uint32_t>(640.0f);
  regs.values[XE_GPU_REG_PA_CL_VPORT_XOFFSET] = std::bit_cast<uint32_t>(640.0f);
  float top = 0, bottom = 0;
  CHECK_FALSE(draw_util::GetHudControlViewportY(regs, top, bottom));
}
