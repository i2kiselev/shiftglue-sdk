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
#include <rex/ui/presenter.h>
#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context.h>
#include <rex/cvar.h>

#include <algorithm>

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

namespace {
class PaintFlowContext final : public rex::ui::WindowedAppContext {
  void NotifyUILoopOfPendingFunctions() override {}
  void PlatformQuitFromUIThread() override {}
};

class PaintFlowWindow final : public rex::ui::Window {
 public:
  explicit PaintFlowWindow(PaintFlowContext& context) : Window(context, "", 1, 1) {}
  ~PaintFlowWindow() override { EnterDestructor(); }

 private:
  bool OpenImpl() override { return true; }
  void RequestCloseImpl() override {}
  std::unique_ptr<rex::ui::Surface> CreateSurfaceImpl(rex::ui::Surface::TypeFlags) override {
    return nullptr;
  }
  void RequestPaintImpl() override {}
};

class PaintFlowSurface final : public rex::ui::Surface {
 public:
  PaintFlowSurface(uint32_t width, uint32_t height) : width_(width), height_(height) {}
  TypeIndex GetType() const override { return kTypeIndex_Win32Hwnd; }

 private:
  bool GetSizeImpl(uint32_t& width, uint32_t& height) const override {
    width = width_;
    height = height_;
    return true;
  }
  uint32_t width_, height_;
};

class PaintFlowPresenter final : public rex::ui::Presenter {
 public:
  using Presenter::ConsumeGuestOutput;
  using Presenter::GuestOutputPaintEffect;
  using Presenter::GuestOutputPaintFlow;
  using Presenter::GuestOutputProperties;
  using Presenter::GetGuestOutputPaintFlow;

  PaintFlowPresenter(PaintFlowWindow& window, PaintFlowSurface& surface) : Presenter(nullptr) {
    SetWindowSurfaceFromUIThread(&window, &surface);
  }
  ~PaintFlowPresenter() override { SetWindowSurfaceFromUIThread(nullptr, nullptr); }
  rex::ui::Surface::TypeFlags GetSupportedSurfaceTypes() const override {
    return rex::ui::Surface::kTypeFlag_Win32Hwnd;
  }
  bool CaptureGuestOutput(rex::ui::RawImage&) override { return false; }

 private:
  SurfacePaintConnectResult ConnectOrReconnectPaintingToSurfaceFromUIThread(
      rex::ui::Surface&, uint32_t, uint32_t, bool, bool& implicit_vsync) override {
    implicit_vsync = false;
    return SurfacePaintConnectResult::kSuccess;
  }
  void DisconnectPaintingFromSurfaceFromUIThreadImpl() override {}
  bool RefreshGuestOutputImpl(uint32_t, uint32_t, uint32_t,
                             std::function<bool(GuestOutputRefreshContext&)> refresh, bool& bpc) override {
    struct Context : GuestOutputRefreshContext {
      explicit Context(bool& bpc) : GuestOutputRefreshContext(bpc) {}
    } context(bpc);
    return refresh(context);
  }
  PaintResult PaintAndPresentImpl(bool) override { return PaintResult::kNotPresented; }
};

using PaintConfig = rex::ui::Presenter::GuestOutputPaintConfig;
using PaintEffect = PaintFlowPresenter::GuestOutputPaintEffect;

PaintFlowPresenter::GuestOutputPaintFlow PaintFlow(
    uint32_t input_width, uint32_t input_height, uint32_t output_width, uint32_t output_height,
    PaintConfig::Effect effect = PaintConfig::Effect::kDlss,
    PaintConfig::FsrQualityMode quality = PaintConfig::FsrQualityMode::kAuto,
    bool supersample = false) {
  struct RestoreFlags {
    std::string aspect = rex::cvar::GetFlagByName("present_source_aspect");
    std::string supersample = rex::cvar::GetFlagByName("present_upscaler_supersample_temp");
    ~RestoreFlags() {
      rex::cvar::SetFlagByName("present_source_aspect", aspect);
      rex::cvar::SetFlagByName("present_upscaler_supersample_temp", supersample);
    }
  } restore;
  REQUIRE(rex::cvar::SetFlagByName("present_source_aspect", "0"));
  REQUIRE(rex::cvar::SetFlagByName("present_upscaler_supersample_temp", supersample ? "true" : "false"));
  PaintFlowContext context;
  PaintFlowWindow window(context);
  PaintFlowSurface surface(output_width, output_height);
  PaintFlowPresenter presenter(window, surface);
  PaintFlowPresenter::GuestOutputProperties properties;
  properties.frontbuffer_width = input_width;
  properties.frontbuffer_height = input_height;
  properties.display_aspect_ratio_x = output_width;
  properties.display_aspect_ratio_y = output_height;
  PaintConfig config;
  config.SetEffect(effect);
  config.SetFsrQualityMode(quality);
  config.SetUpscalerSharpness(0.0f);
  return presenter.GetGuestOutputPaintFlow(properties, output_width, output_height, 16384, 16384,
                                           config);
}

bool HasEasuPass(const PaintFlowPresenter::GuestOutputPaintFlow& flow) {
  return std::find(flow.effects.begin(), flow.effects.begin() + flow.effect_count,
                   PaintEffect::kFsrEasu) != flow.effects.begin() + flow.effect_count;
}
}  // namespace

TEST_CASE("Repainting a queued image keeps its source aspect", "[presenter_aspect]") {
  struct Restore {
    std::string aspect = rex::cvar::GetFlagByName("present_source_aspect");
    ~Restore() { rex::cvar::SetFlagByName("present_source_aspect", aspect); }
  } restore;
  PaintFlowContext context;
  PaintFlowWindow window(context);
  PaintFlowSurface surface(1280, 800);
  PaintFlowPresenter presenter(window, surface);
  auto paint_y = [&]() {
    uint32_t index;
    PaintFlowPresenter::GuestOutputProperties properties;
    auto lock = presenter.ConsumeGuestOutput(index, &properties, nullptr);
    return presenter.GetGuestOutputPaintFlow(properties, 1280, 800, 16384, 16384, {}).output_y;
  };
  REQUIRE(rex::cvar::SetFlagByName("present_source_aspect", "0"));
  REQUIRE(presenter.RefreshGuestOutput(1280, 720, 16, 9, [](auto&) { return true; }));
  CHECK(paint_y() == 40);
  REQUIRE(rex::cvar::SetFlagByName("present_source_aspect", "1.6"));
  CHECK(paint_y() == 40);
  REQUIRE(presenter.RefreshGuestOutput(1280, 720, 16, 9, [](auto&) { return true; }, 0.0));
  CHECK(paint_y() == 40);
  REQUIRE(presenter.RefreshGuestOutput(1280, 720, 16, 9, [](auto&) { return true; }));
  CHECK(paint_y() == 0);
  REQUIRE(rex::cvar::SetFlagByName("present_source_aspect", "0"));
  CHECK(paint_y() == 0);
  REQUIRE(presenter.RefreshGuestOutput(1280, 720, 16, 9, [](auto&) { return true; }, 1.6));
  CHECK(paint_y() == 0);
  REQUIRE(presenter.RefreshGuestOutput(1280, 720, 16, 9, [](auto&) { return true; }, 21.0 / 9.0));
  CHECK(paint_y() == 125);
  REQUIRE(presenter.RefreshGuestOutput(1280, 720, 16, 9, [](auto&) { return true; }));
  CHECK(paint_y() == 40);
}

TEST_CASE("Temporal scaling rejects a target smaller on either axis", "[temporal_flow]") {
  for (const auto effect : {PaintConfig::Effect::kDlss, PaintConfig::Effect::kFsr2,
                            PaintConfig::Effect::kFsr3, PaintConfig::Effect::kFsr4}) {
    for (const auto size : {std::pair{1920u, 540u}, std::pair{960u, 1080u},
                            std::pair{1920u, 719u}, std::pair{1279u, 1080u},
                            std::pair{960u, 540u}}) {
      CAPTURE(int(effect), size.first, size.second);
      const auto flow = PaintFlow(1280, 720, size.first, size.second, effect);
      CHECK_FALSE(HasEasuPass(flow));
      REQUIRE(flow.effect_count > 0);
      CHECK(flow.effects[0] == PaintEffect::kCasResample);
      CHECK(flow.effect_output_sizes[flow.effect_count - 1] == size);
    }
  }
  CHECK_FALSE(HasEasuPass(PaintFlow(2560, 1440, 3440, 1080)));
}

TEST_CASE("Temporal scaling keeps native AA and fitting upscales", "[temporal_flow]") {
  for (const auto size : {std::pair{1280u, 720u}, std::pair{1920u, 720u},
                          std::pair{1280u, 1080u}, std::pair{2520u, 1080u},
                          std::pair{3840u, 2160u}}) {
    CAPTURE(size.first, size.second);
    const auto flow = PaintFlow(1280, 720, size.first, size.second);
    REQUIRE(HasEasuPass(flow));
    CHECK(flow.effects[0] == PaintEffect::kFsrEasu);
    CHECK(flow.effect_output_sizes[0] == size);
    CHECK(flow.effect_output_sizes[flow.effect_count - 1] == size);
  }
}

TEST_CASE("Spatial FSR still handles mixed-axis scaling", "[temporal_flow]") {
  const auto flow = PaintFlow(1280, 720, 1920, 540, PaintConfig::Effect::kFsr);
  REQUIRE(HasEasuPass(flow));
  CHECK(flow.effects[0] == PaintEffect::kFsrEasu);
  CHECK(flow.effect_output_sizes[flow.effect_count - 1] == std::pair{1920u, 540u});
}

TEST_CASE("An explicit quality mode keeps its prepared temporal input", "[temporal_flow]") {
  const auto flow = PaintFlow(1280, 720, 1920, 540, PaintConfig::Effect::kDlss,
                              PaintConfig::FsrQualityMode::kQuality);
  REQUIRE(flow.effect_count >= 3);
  CHECK(flow.effects[0] == PaintEffect::kCasResample);
  CHECK(flow.effect_output_sizes[0] == std::pair{1280u, 360u});
  CHECK(flow.effects[1] == PaintEffect::kFsrEasu);
  CHECK(flow.effect_output_sizes[1] == std::pair{1920u, 540u});
}

TEST_CASE("Explicit temporal supersampling remains at the input size", "[temporal_flow]") {
  const auto flow = PaintFlow(1280, 720, 1920, 540, PaintConfig::Effect::kDlss,
                              PaintConfig::FsrQualityMode::kAuto, true);
  REQUIRE(HasEasuPass(flow));
  CHECK(flow.effects[0] == PaintEffect::kFsrEasu);
  CHECK(flow.effect_output_sizes[0] == std::pair{1280u, 720u});
  CHECK(flow.effect_output_sizes[flow.effect_count - 1] == std::pair{1920u, 540u});
}
