/**
 * @file        tests/unit/ui/upscaler_mip_bias_test.cpp
 *
 * @copyright   Copyright (c) 2026 i2kiselev
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <rex/ui/upscaler.h>

using Catch::Approx;
using rex::ui::TemporalUpscalerCutOutWithoutMipBias;
using rex::ui::TemporalUpscalerMipBias;
using rex::ui::TemporalUpscalerOutputSize;
using rex::ui::TemporalUpscalerJitterPhases;

TEST_CASE("A temporal upscale never shrinks either input axis", "[temporal_output]") {
  CHECK(TemporalUpscalerOutputSize(1280, 720, 1920, 540) ==
        std::pair<uint32_t, uint32_t>{1920, 720});
  CHECK(TemporalUpscalerOutputSize(1280, 720, 960, 1080) ==
        std::pair<uint32_t, uint32_t>{1280, 1080});
  CHECK(TemporalUpscalerOutputSize(1280, 720, 960, 540) ==
        std::pair<uint32_t, uint32_t>{1280, 720});
}

TEST_CASE("Native and larger temporal targets keep their size", "[temporal_output]") {
  CHECK(TemporalUpscalerOutputSize(1280, 720, 1280, 720) ==
        std::pair<uint32_t, uint32_t>{1280, 720});
  CHECK(TemporalUpscalerOutputSize(1280, 720, 2520, 1080) ==
        std::pair<uint32_t, uint32_t>{2520, 1080});
  CHECK(TemporalUpscalerOutputSize(1280, 720, 1920, 720) ==
        std::pair<uint32_t, uint32_t>{1920, 720});
}

TEST_CASE("Failed or pending temporal dispatches request no jitter", "[temporal_output]") {
  CHECK(TemporalUpscalerJitterPhases(false, 1280, 1920) == 0);
  CHECK(TemporalUpscalerJitterPhases(false, 1280, 2520) == 0);
  CHECK(TemporalUpscalerJitterPhases(false, 1280, 1280) == 0);
}

TEST_CASE("Successful temporal dispatches retain the Halton sequence length", "[temporal_output]") {
  CHECK(TemporalUpscalerJitterPhases(true, 1280, 1920) == 18);
  CHECK(TemporalUpscalerJitterPhases(true, 1280, 1280) == 8);
  CHECK(TemporalUpscalerJitterPhases(true, 1280, 2520) == 32);
  CHECK(TemporalUpscalerJitterPhases(true, 0, 1920) == 0);
}

TEST_CASE("The mip bias picks the output size's mips", "[mip_bias]") {
  CHECK(TemporalUpscalerMipBias(1280, 2560, 0.0f) == Approx(-1.0f));
  CHECK(TemporalUpscalerMipBias(1280, 3840, 0.0f) == Approx(-1.585f).margin(0.001f));
  CHECK(TemporalUpscalerMipBias(2560, 2560, 0.0f) == Approx(0.0f));
}

TEST_CASE("The mip bias offset adds to it, even without an upscale", "[mip_bias]") {
  CHECK(TemporalUpscalerMipBias(1280, 2560, -1.0f) == Approx(-2.0f));
  CHECK(TemporalUpscalerMipBias(2560, 2560, -1.0f) == Approx(-1.0f));
  CHECK(TemporalUpscalerMipBias(1280, 2560, 0.5f) == Approx(-0.5f));
}

TEST_CASE("A render larger than the output keeps the mips the game asks for", "[mip_bias]") {
  CHECK(TemporalUpscalerMipBias(5120, 2560, 0.0f) == Approx(0.0f));
}

TEST_CASE("Alpha to coverage cut-outs sample without an upscaler's bias", "[mip_bias]") {
  CHECK(TemporalUpscalerCutOutWithoutMipBias(true, true, -1.0f));
  CHECK_FALSE(TemporalUpscalerCutOutWithoutMipBias(false, true, -1.0f));
  CHECK_FALSE(TemporalUpscalerCutOutWithoutMipBias(true, false, -1.0f));
  CHECK_FALSE(TemporalUpscalerCutOutWithoutMipBias(true, true, 0.0f));
}
