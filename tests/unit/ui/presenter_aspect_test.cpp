/**
 * @file        tests/unit/ui/presenter_aspect_test.cpp
 *
 * @copyright   Copyright (c) 2026 i2kiselev
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <rex/ui/present_aspect.h>

using rex::ui::ResolvePresentAspect;

TEST_CASE("No source aspect keeps the guest video mode's", "[presenter_aspect]") {
  uint32_t x = 0, y = 0;
  ResolvePresentAspect(16, 9, 0.0, x, y);
  CHECK(x == 16);
  CHECK(y == 9);
}

TEST_CASE("A source aspect replaces the guest's", "[presenter_aspect]") {
  uint32_t x = 0, y = 0;
  ResolvePresentAspect(16, 9, 1.6, x, y);
  CHECK(x == 16000);
  CHECK(y == 10000);
  ResolvePresentAspect(16, 9, 32.0 / 9.0, x, y);
  CHECK(double(x) / double(y) == Catch::Approx(32.0 / 9.0).margin(1e-4));
}
