// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <benchmark/benchmark.h>

#include <skity/skity.hpp>

#include "case/basic/example.hpp"
#include "src/render/sw/sw_raster.hpp"
#include "src/render/sw/sw_span_brush.hpp"
#include "src/render/sw/sw_stack_blur.hpp"

#ifdef SKITY_SW_ACCEL
#include "src/graphic/blend_mode_priv.hpp"
#include "src/graphic/color_priv.hpp"
#include "src/render/sw/accel/sw_accel.hpp"
#include "src/render/sw/sw_mipmap_chain.hpp"

// Scopes one A/B arm of the accelerator runtime switch; the global state is
// restored on exit so other benchmarks are unaffected.
class AccelToggle {
 public:
  explicit AccelToggle(bool enabled) : previous_(skity::sw_accel::IsEnabled()) {
    skity::sw_accel::SetEnabled(enabled);
  }
  ~AccelToggle() { skity::sw_accel::SetEnabled(previous_); }

 private:
  bool previous_;
};
#endif

static void RunExamplePremulScene(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  for (auto _ : state) {
    canvas->DrawPaint(paint);
    skity::example::basic::draw_canvas(canvas.get());
  }
}

static void BM_SWExamplePremulAlpha(benchmark::State& state) {
  RunExamplePremulScene(state);
}
BENCHMARK(BM_SWExamplePremulAlpha)->Unit(benchmark::kMicrosecond);

#ifdef SKITY_SW_ACCEL
// Same scene with the SIMD kernels disabled: the legacy scalar brush runs in
// the same binary. Compare against BM_SWExamplePremulAlpha for the
// accelerator's end-to-end effect (the scene still contains gradient and
// text draws which never take the solid-fill fast path).
static void BM_SWExamplePremulAlphaLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunExamplePremulScene(state);
}
BENCHMARK(BM_SWExamplePremulAlphaLegacy)->Unit(benchmark::kMicrosecond);

// The same scene on a kBGRA surface (the Windows-native layout): the
// accelerated run exercises the BGRA word-order kernels end to end.
static void RunExamplePremulSceneBGRA(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kPremul_AlphaType,
                       skity::ColorType::kBGRA);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  for (auto _ : state) {
    canvas->DrawPaint(paint);
    skity::example::basic::draw_canvas(canvas.get());
  }
}

static void BM_SWExamplePremulAlphaBGRA(benchmark::State& state) {
  RunExamplePremulSceneBGRA(state);
}
BENCHMARK(BM_SWExamplePremulAlphaBGRA)->Unit(benchmark::kMicrosecond);

static void BM_SWExamplePremulAlphaBGRALegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunExamplePremulSceneBGRA(state);
}
BENCHMARK(BM_SWExamplePremulAlphaBGRALegacy)->Unit(benchmark::kMicrosecond);
#endif

// Per-section breakdown of the example scene. Each section is drawn with the
// same transform as in draw_canvas, on the same premul target, so the times
// add up to the full scene and show where the software backend spends its
// time (and which draws the solid-fill accelerator can and cannot reach).
namespace {

using SectionFn = void (*)(skity::Canvas*);

template <SectionFn kSection, int32_t kTx, int32_t kTy>
void RunExampleSection(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  for (auto _ : state) {
    canvas->Save();
    canvas->Translate(static_cast<float>(kTx), static_cast<float>(kTy));
    kSection(canvas.get());
    canvas->Restore();
  }
}

}  // namespace

#define SKITY_BENCH_SECTION(name, fn, tx, ty)                         \
  static void BM_SWSection_##name(benchmark::State& state) {          \
    RunExampleSection<skity::example::basic::fn, tx, ty>(state);      \
  }                                                                   \
  BENCHMARK(BM_SWSection_##name)->Unit(benchmark::kMicrosecond);      \
  static void BM_SWSection_##name##_Legacy(benchmark::State& state) { \
    AccelToggle toggle(false);                                        \
    RunExampleSection<skity::example::basic::fn, tx, ty>(state);      \
  }                                                                   \
  BENCHMARK(BM_SWSection_##name##_Legacy)->Unit(benchmark::kMicrosecond);

#ifdef SKITY_SW_ACCEL
SKITY_BENCH_SECTION(BasicShapes, draw_basic_example, 0, 0)
SKITY_BENCH_SECTION(PathEffect, draw_path_effect_example, 300, 0)
SKITY_BENCH_SECTION(DashStroke, draw_dash_start_example, 0, 300)
SKITY_BENCH_SECTION(Text, draw_simple_text, 520, 0)
SKITY_BENCH_SECTION(Gradient, draw_linear_gradient_example, 400, 300)
SKITY_BENCH_SECTION(EvenOddFill, draw_even_odd_fill, 800, 0)
#endif

// Pure blend cost, isolated from rasterization: a fixed span list is pushed
// through FillSolidSpans, and through the per-pixel scalar blend the legacy
// brush performs (PorterDuffBlend on each pixel). Measures the kernels
// themselves rather than what fraction of a scene reaches them.
#ifdef SKITY_SW_ACCEL
namespace {

constexpr int32_t kBlendW = 1000;
constexpr int32_t kBlendH = 800;

std::vector<skity::Span> BlendBenchSpans() {
  // Long interior runs with a short AA-style tail, i.e. the span shape the
  // walker emits for an opaque shape edge.
  std::vector<skity::Span> spans;
  spans.reserve(kBlendH * 2);
  for (int32_t y = 0; y < kBlendH; y++) {
    spans.push_back(skity::Span{8, y, 980, 255});
    spans.push_back(skity::Span{988, y, 3, 128});
  }
  return spans;
}

template <bool kUseAccel, skity::BlendMode kMode, bool kOpaqueSrc>
void RunSolidBlend(benchmark::State& state) {
  std::vector<uint32_t> pixels(kBlendW * kBlendH);
  const std::vector<skity::Span> spans = BlendBenchSpans();
  // Half-transparent src keeps the blend arithmetic from being short-
  // circuited; opaque src exercises the common opaque-fill case.
  const uint32_t src_pm = kOpaqueSrc ? 0xff3366ccu : 0x803366ccu;
  uint8_t* base = reinterpret_cast<uint8_t*>(pixels.data());

  for (auto _ : state) {
    if constexpr (kUseAccel) {
      skity::sw_accel::FillSolidSpans(kMode, src_pm, base, kBlendW * 4, kBlendW,
                                      kBlendH, spans.data(), spans.size(),
                                      false);
    } else {
      for (const skity::Span& span : spans) {
        uint32_t* row =
            pixels.data() + static_cast<size_t>(span.y) * kBlendW + span.x;
        const uint32_t src =
            span.cover == 255
                ? src_pm
                : skity::PMColorMul(
                      src_pm, skity::ColorSetARGB(span.cover, span.cover,
                                                  span.cover, span.cover));
        for (int32_t i = 0; i < span.len; i++) {
          // Memory words are kRGBA; blend in the PMColor convention.
          row[i] = skity::PMColorSwapRB(
              skity::PorterDuffBlend(src, skity::PMColorSwapRB(row[i]), kMode));
        }
      }
    }
    // Passing an lvalue binds DoNotOptimize to the non-deprecated overload
    // and keeps the buffer writes observable across iterations.
    uint32_t* sink = pixels.data();
    benchmark::DoNotOptimize(sink);
    benchmark::ClobberMemory();
  }
  state.SetItemsProcessed(state.iterations() *
                          static_cast<int64_t>(spans.size()) * 983);
}

}  // namespace

#define SKITY_BENCH_BLEND(name, mode, opaque)                            \
  static void BM_SWSolidBlend_##name(benchmark::State& state) {          \
    RunSolidBlend<true, skity::BlendMode::mode, opaque>(state);          \
  }                                                                      \
  BENCHMARK(BM_SWSolidBlend_##name)->Unit(benchmark::kMicrosecond);      \
  static void BM_SWSolidBlend_##name##_Scalar(benchmark::State& state) { \
    RunSolidBlend<false, skity::BlendMode::mode, opaque>(state);         \
  }                                                                      \
  BENCHMARK(BM_SWSolidBlend_##name##_Scalar)->Unit(benchmark::kMicrosecond);

SKITY_BENCH_BLEND(SrcOver, kSrcOver, false)
SKITY_BENCH_BLEND(SrcOverOpaque, kSrcOver, true)
SKITY_BENCH_BLEND(SrcIn, kSrcIn, false)
SKITY_BENCH_BLEND(Modulate, kModulate, false)
SKITY_BENCH_BLEND(Overlay, kOverlay, false)
SKITY_BENCH_BLEND(ColorDodge, kColorDodge, false)
#endif

static void BM_SWExampleUnpremulAlpha(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kUnpremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  for (auto _ : state) {
    canvas->DrawPaint(paint);
    skity::example::basic::draw_canvas(canvas.get());
  }
}
BENCHMARK(BM_SWExampleUnpremulAlpha)->Unit(benchmark::kMicrosecond);

static void BM_SWExampleUnpremulAlphaWithClip(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kUnpremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  for (auto _ : state) {
    canvas->ClipRect(skity::Rect::MakeLTRB(100, 100, 200, 200));
    canvas->DrawPaint(paint);
    skity::example::basic::draw_canvas(canvas.get());
  }
}
BENCHMARK(BM_SWExampleUnpremulAlphaWithClip)->Unit(benchmark::kMicrosecond);

static void BM_SWRasterBigTriangle(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kUnpremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Path path;
  path.MoveTo(500, 0);
  path.LineTo(0, 800);
  path.LineTo(1000, 800);
  path.Close();

  for (auto _ : state) {
    skity::SWRaster raster;
    raster.RastePath(path, skity::Matrix{});
  }
}
BENCHMARK(BM_SWRasterBigTriangle)->Unit(benchmark::kMicrosecond);

static void BM_SWRasterStar(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kUnpremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Path star1;
  star1.MoveTo(100, 10);
  star1.LineTo(40, 180);
  star1.LineTo(190, 60);
  star1.LineTo(10, 60);
  star1.LineTo(160, 180);
  star1.Close();

  skity::Path star2 = star1;
  star2.SetFillType(skity::Path::PathFillType::kEvenOdd);

  for (auto _ : state) {
    skity::SWRaster raster1;
    raster1.RastePath(star1, skity::Matrix{});
    skity::SWRaster raster2;
    raster2.RastePath(star2, skity::Matrix{});
  }
}
BENCHMARK(BM_SWRasterStar)->Unit(benchmark::kMicrosecond);

static void BM_SWDrawBigImage(benchmark::State& state) {
  skity::Bitmap bitmap1(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas1 = skity::Canvas::MakeSoftwareCanvas(&bitmap1);

  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  canvas1->DrawPaint(paint);
  skity::example::basic::draw_canvas(canvas1.get());

  skity::Bitmap bitmap2(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas2 = skity::Canvas::MakeSoftwareCanvas(&bitmap2);
  std::shared_ptr<skity::Image> image =
      skity::Image::MakeImage(bitmap1.GetPixmap());

  for (auto _ : state) {
    canvas2->DrawImage(image,
                       skity::Rect::MakeWH(image->Width(), image->Height()));
  }
}
BENCHMARK(BM_SWDrawBigImage)->Unit(benchmark::kMicrosecond);

#ifdef SKITY_SW_ACCEL
static void BM_SWDrawBigImageLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  BM_SWDrawBigImage(state);
}
BENCHMARK(BM_SWDrawBigImageLegacy)->Unit(benchmark::kMicrosecond);

// 1:1 image blit onto a kBGRA surface from a kBGRA texture: same memcpy
// fast path, BGRA word order.
static void RunBigImageBGRA(benchmark::State& state) {
  skity::Bitmap bitmap1(1000, 800, skity::AlphaType::kPremul_AlphaType,
                        skity::ColorType::kBGRA);
  auto canvas1 = skity::Canvas::MakeSoftwareCanvas(&bitmap1);

  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  canvas1->DrawPaint(paint);
  skity::example::basic::draw_canvas(canvas1.get());

  skity::Bitmap bitmap2(1000, 800, skity::AlphaType::kPremul_AlphaType,
                        skity::ColorType::kBGRA);
  auto canvas2 = skity::Canvas::MakeSoftwareCanvas(&bitmap2);
  std::shared_ptr<skity::Image> image =
      skity::Image::MakeImage(bitmap1.GetPixmap());

  for (auto _ : state) {
    canvas2->DrawImage(image,
                       skity::Rect::MakeWH(image->Width(), image->Height()));
  }
}

static void BM_SWDrawBigImageBGRA(benchmark::State& state) {
  RunBigImageBGRA(state);
}
BENCHMARK(BM_SWDrawBigImageBGRA)->Unit(benchmark::kMicrosecond);

static void BM_SWDrawBigImageBGRALegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunBigImageBGRA(state);
}
BENCHMARK(BM_SWDrawBigImageBGRALegacy)->Unit(benchmark::kMicrosecond);

static void BM_SWDrawImageMultiply(benchmark::State& state) {
  skity::Bitmap bitmap1(512, 512, skity::AlphaType::kPremul_AlphaType);
  auto canvas1 = skity::Canvas::MakeSoftwareCanvas(&bitmap1);
  skity::Paint bg;
  bg.SetColor(skity::Color_WHITE);
  canvas1->DrawPaint(bg);
  skity::example::basic::draw_canvas(canvas1.get());

  skity::Bitmap bitmap2(512, 512, skity::AlphaType::kPremul_AlphaType);
  auto canvas2 = skity::Canvas::MakeSoftwareCanvas(&bitmap2);
  auto image = skity::Image::MakeImage(bitmap1.GetPixmap());
  skity::Paint paint;
  paint.SetBlendMode(skity::BlendMode::kMultiply);
  skity::SamplingOptions options{skity::FilterMode::kLinear,
                                 skity::MipmapMode::kNone};
  for (auto _ : state) {
    canvas2->DrawImage(image, skity::Rect::MakeWH(512.f, 512.f), options,
                       &paint);
  }
}
BENCHMARK(BM_SWDrawImageMultiply)->Unit(benchmark::kMicrosecond);

static void BM_SWDrawImageMultiplyLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  BM_SWDrawImageMultiply(state);
}
BENCHMARK(BM_SWDrawImageMultiplyLegacy)->Unit(benchmark::kMicrosecond);

static void BM_SWDrawImageColorFilterBlend(benchmark::State& state) {
  skity::Bitmap bitmap1(512, 512, skity::AlphaType::kPremul_AlphaType);
  auto canvas1 = skity::Canvas::MakeSoftwareCanvas(&bitmap1);
  skity::Paint bg;
  bg.SetColor(skity::Color_WHITE);
  canvas1->DrawPaint(bg);
  skity::example::basic::draw_canvas(canvas1.get());

  skity::Bitmap bitmap2(512, 512, skity::AlphaType::kPremul_AlphaType);
  auto canvas2 = skity::Canvas::MakeSoftwareCanvas(&bitmap2);
  auto image = skity::Image::MakeImage(bitmap1.GetPixmap());
  skity::Paint paint;
  paint.SetColorFilter(skity::ColorFilters::Blend(
      skity::ColorSetARGB(180, 60, 140, 220), skity::BlendMode::kSrcATop));
  for (auto _ : state) {
    canvas2->DrawImage(image, skity::Rect::MakeWH(512.f, 512.f), &paint);
  }
}
BENCHMARK(BM_SWDrawImageColorFilterBlend)->Unit(benchmark::kMicrosecond);

static void BM_SWDrawImageColorFilterBlendLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  BM_SWDrawImageColorFilterBlend(state);
}
BENCHMARK(BM_SWDrawImageColorFilterBlendLegacy)->Unit(benchmark::kMicrosecond);

static void BM_SWDrawGradientColorFilter(benchmark::State& state) {
  skity::Bitmap bitmap(400, 300, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Point pts[2] = {{0.f, 0.f, 0.f, 1.f}, {400.f, 300.f, 0.f, 1.f}};
  skity::Color4f cols[2] = {{1.f, 0.2f, 0.1f, 1.f}, {0.1f, 0.3f, 0.9f, 0.7f}};
  skity::Paint paint;
  paint.SetShader(skity::Shader::MakeLinear(pts, cols, nullptr, 2,
                                            skity::TileMode::kClamp));
  paint.SetColorFilter(skity::ColorFilters::Blend(
      skity::ColorSetARGB(180, 60, 140, 220), skity::BlendMode::kSrcATop));
  for (auto _ : state) {
    canvas->DrawRect(skity::Rect::MakeWH(400.f, 300.f), paint);
  }
}
BENCHMARK(BM_SWDrawGradientColorFilter)->Unit(benchmark::kMicrosecond);

static void BM_SWDrawGradientColorFilterLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  BM_SWDrawGradientColorFilter(state);
}
BENCHMARK(BM_SWDrawGradientColorFilterLegacy)->Unit(benchmark::kMicrosecond);
#endif

static void BM_SWDrawBigImageLinear(benchmark::State& state) {
  skity::Bitmap bitmap1(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas1 = skity::Canvas::MakeSoftwareCanvas(&bitmap1);

  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  canvas1->DrawPaint(paint);
  skity::example::basic::draw_canvas(canvas1.get());

  skity::Bitmap bitmap2(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas2 = skity::Canvas::MakeSoftwareCanvas(&bitmap2);
  std::shared_ptr<skity::Image> image =
      skity::Image::MakeImage(bitmap1.GetPixmap());

  skity::SamplingOptions options{skity::FilterMode::kLinear,
                                 skity::MipmapMode::kNone};

  for (auto _ : state) {
    canvas2->DrawImage(
        image, skity::Rect::MakeWH(image->Width(), image->Height()), options);
  }
}
BENCHMARK(BM_SWDrawBigImageLinear)->Unit(benchmark::kMicrosecond);

static void BM_SWDrawBigImageWithBlur(benchmark::State& state) {
  skity::Bitmap bitmap1(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas1 = skity::Canvas::MakeSoftwareCanvas(&bitmap1);

  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  canvas1->DrawPaint(paint);
  skity::example::basic::draw_canvas(canvas1.get());

  skity::Bitmap bitmap2(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas2 = skity::Canvas::MakeSoftwareCanvas(&bitmap2);
  std::shared_ptr<skity::Image> image =
      skity::Image::MakeImage(bitmap1.GetPixmap());
  auto mask_filter = skity::MaskFilter::MakeBlur(skity::BlurStyle::kNormal, 20);
  paint.SetMaskFilter(mask_filter);
  for (auto _ : state) {
    canvas2->DrawImage(
        image, skity::Rect::MakeWH(image->Width(), image->Height()), &paint);
  }
}
BENCHMARK(BM_SWDrawBigImageWithBlur)->Unit(benchmark::kMicrosecond);

#ifdef SKITY_SW_ACCEL
static void BM_SWDrawBigImageWithBlurLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  BM_SWDrawBigImageWithBlur(state);
}
BENCHMARK(BM_SWDrawBigImageWithBlurLegacy)->Unit(benchmark::kMicrosecond);

static void BM_SWStackBlur(benchmark::State& state) {
  auto* ctx = skity::SWContext::Get();
  const bool prev = ctx->ParallelEnabled();
  ctx->SetParallelEnabled(false);
  skity::Bitmap src(512, 512, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&src);
  skity::Paint bg;
  bg.SetColor(skity::Color_WHITE);
  canvas->DrawPaint(bg);
  skity::example::basic::draw_canvas(canvas.get());

  skity::Bitmap dst(512, 512, skity::AlphaType::kPremul_AlphaType);
  for (auto _ : state) {
    skity::SWStackBlur(&src, &dst, 20).Blur();
  }
  ctx->SetParallelEnabled(prev);
}
BENCHMARK(BM_SWStackBlur)->Unit(benchmark::kMicrosecond);

static void BM_SWStackBlurLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  BM_SWStackBlur(state);
}
BENCHMARK(BM_SWStackBlurLegacy)->Unit(benchmark::kMicrosecond);

static void BM_SWStackBlurParallel(benchmark::State& state) {
  auto* ctx = skity::SWContext::Get();
  const bool prev = ctx->ParallelEnabled();
  ctx->SetParallelEnabled(true);
  skity::Bitmap src(512, 512, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&src);
  skity::Paint bg;
  bg.SetColor(skity::Color_WHITE);
  canvas->DrawPaint(bg);
  skity::example::basic::draw_canvas(canvas.get());

  skity::Bitmap dst(512, 512, skity::AlphaType::kPremul_AlphaType);
  for (auto _ : state) {
    skity::SWStackBlur(&src, &dst, 20).Blur();
  }
  ctx->SetParallelEnabled(prev);
}
BENCHMARK(BM_SWStackBlurParallel)->Unit(benchmark::kMicrosecond);

// Morphology through the full MorphologyImageFilter::OnFilter chain: the
// draw rasterizes the enlarged bounds, runs the X pass into a temp bitmap
// and the Y pass into the result. Radius 3 rides the padded brute-force
// sweep, radius 15 the dyadic levels (past every vector length this repo
// builds); the Legacy twins run the scalar morph<> procs in the same binary.
static void RunMorphologyScene(benchmark::State& state, float radius,
                               bool dilate) {
  skity::Bitmap bitmap(256, 256, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint bg;
  bg.SetColor(skity::Color_WHITE);
  canvas->DrawPaint(bg);
  skity::Paint paint;
  paint.SetColor(skity::ColorSetARGB(255, 200, 40, 80));
  paint.SetImageFilter(dilate ? skity::ImageFilters::Dilate(radius, radius)
                              : skity::ImageFilters::Erode(radius, radius));
  for (auto _ : state) {
    canvas->DrawRect(skity::Rect::MakeXYWH(28, 28, 200, 200), paint);
  }
}

static void BM_SWMorphDilateR3(benchmark::State& state) {
  RunMorphologyScene(state, 3.f, true);
}
BENCHMARK(BM_SWMorphDilateR3)->Unit(benchmark::kMicrosecond);

static void BM_SWMorphDilateR3Legacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunMorphologyScene(state, 3.f, true);
}
BENCHMARK(BM_SWMorphDilateR3Legacy)->Unit(benchmark::kMicrosecond);

static void BM_SWMorphDilateR15(benchmark::State& state) {
  RunMorphologyScene(state, 15.f, true);
}
BENCHMARK(BM_SWMorphDilateR15)->Unit(benchmark::kMicrosecond);

static void BM_SWMorphDilateR15Legacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunMorphologyScene(state, 15.f, true);
}
BENCHMARK(BM_SWMorphDilateR15Legacy)->Unit(benchmark::kMicrosecond);

static void BM_SWMorphErodeR15(benchmark::State& state) {
  RunMorphologyScene(state, 15.f, false);
}
BENCHMARK(BM_SWMorphErodeR15)->Unit(benchmark::kMicrosecond);

static void BM_SWMorphErodeR15Legacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunMorphologyScene(state, 15.f, false);
}
BENCHMARK(BM_SWMorphErodeR15Legacy)->Unit(benchmark::kMicrosecond);

// Matrix color filter on an image draw: with the accelerator the filter is
// a SIMD row stage between the fetch and the blend; the Legacy twin runs
// the per-pixel FilterColor callback in the same binary.
static void RunImageColorFilterScene(benchmark::State& state) {
  skity::Bitmap bitmap(256, 256, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint bg;
  bg.SetColor(skity::Color_WHITE);
  canvas->DrawPaint(bg);
  skity::example::basic::draw_canvas(canvas.get());
  auto image = skity::Image::MakeImage(bitmap.GetPixmap());

  const float matrix[20] = {0.7f,  -0.2f, 0.1f,  0.f,  10.f,  -0.3f, 0.9f,
                            -0.1f, 0.f,   -20.f, 0.1f, -0.2f, 0.8f,  0.1f,
                            5.f,   0.f,   0.f,   0.f,  1.f,   0.f};
  skity::Paint paint;
  paint.SetColorFilter(skity::ColorFilters::Matrix(matrix));
  for (auto _ : state) {
    canvas->DrawImage(image, skity::Rect::MakeXYWH(28, 28, 200, 200),
                      skity::SamplingOptions{skity::FilterMode::kLinear,
                                             skity::MipmapMode::kNone},
                      &paint);
  }
}

static void BM_SWImageColorFilter(benchmark::State& state) {
  RunImageColorFilterScene(state);
}
BENCHMARK(BM_SWImageColorFilter)->Unit(benchmark::kMicrosecond);

static void BM_SWImageColorFilterLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunImageColorFilterScene(state);
}
BENCHMARK(BM_SWImageColorFilterLegacy)->Unit(benchmark::kMicrosecond);

// Texture -> target color-space conversion on the accelerated image path
// (P3-tagged premul image onto the default sRGB surface: decode + gamut +
// encode inside the fetch kernels); the Legacy twin runs the scalar sampler
// per pixel.
static void RunImageColorSpaceScene(benchmark::State& state) {
  constexpr int32_t kSize = 256;
  skity::Bitmap content(kSize, kSize, skity::AlphaType::kPremul_AlphaType);
  auto content_canvas = skity::Canvas::MakeSoftwareCanvas(&content);
  skity::Paint bg;
  bg.SetColor(skity::Color_WHITE);
  content_canvas->DrawPaint(bg);
  skity::example::basic::draw_canvas(content_canvas.get());

  auto pixmap = std::make_shared<skity::Pixmap>(
      kSize, kSize, skity::AlphaType::kPremul_AlphaType,
      skity::ColorType::kRGBA);
  memcpy(pixmap->WritableAddr(), content.GetPixelAddr(),
         static_cast<size_t>(kSize) * kSize * 4);
  pixmap->SetColorInfo(skity::AlphaType::kPremul_AlphaType,
                       skity::ColorType::kRGBA, skity::ColorSpace::DisplayP3());
  auto image = skity::Image::MakeImage(pixmap);

  skity::Bitmap bitmap(kSize, kSize, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint paint;
  for (auto _ : state) {
    canvas->DrawImage(image, skity::Rect::MakeXYWH(0, 0, kSize, kSize),
                      skity::SamplingOptions{skity::FilterMode::kLinear,
                                             skity::MipmapMode::kNone},
                      &paint);
  }
}

static void BM_SWImageColorSpaceTransform(benchmark::State& state) {
  RunImageColorSpaceScene(state);
}
BENCHMARK(BM_SWImageColorSpaceTransform)->Unit(benchmark::kMicrosecond);

static void BM_SWImageColorSpaceTransformLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunImageColorSpaceScene(state);
}
BENCHMARK(BM_SWImageColorSpaceTransformLegacy)->Unit(benchmark::kMicrosecond);
#endif

// Down-scaled linear sampling: the fetch costs per pixel, not per source
// image, so a half-size destination isolates the scaled-sampling path from
// the 1:1 blit measured by BM_SWDrawBigImageLinear.
static void BM_SWDrawImageScaledLinear(benchmark::State& state) {
  skity::Bitmap bitmap1(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas1 = skity::Canvas::MakeSoftwareCanvas(&bitmap1);

  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  canvas1->DrawPaint(paint);
  skity::example::basic::draw_canvas(canvas1.get());

  skity::Bitmap bitmap2(500, 400, skity::AlphaType::kPremul_AlphaType);
  auto canvas2 = skity::Canvas::MakeSoftwareCanvas(&bitmap2);
  std::shared_ptr<skity::Image> image =
      skity::Image::MakeImage(bitmap1.GetPixmap());
  skity::SamplingOptions options{skity::FilterMode::kLinear,
                                 skity::MipmapMode::kNone};

  for (auto _ : state) {
    canvas2->DrawImage(image, skity::Rect::MakeWH(500.f, 400.f), options);
  }
}
BENCHMARK(BM_SWDrawImageScaledLinear)->Unit(benchmark::kMicrosecond);

#ifdef SKITY_SW_ACCEL
// Same scaled draw with the SIMD fetch/blend kernels disabled: the legacy
// scalar sampler + per-pixel blend runs in the same binary. Compare against
// BM_SWDrawImageScaledLinear for the accelerator's end-to-end effect.
static void BM_SWDrawImageScaledLinearLegacy(benchmark::State& state) {
  skity::Bitmap bitmap1(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas1 = skity::Canvas::MakeSoftwareCanvas(&bitmap1);

  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  canvas1->DrawPaint(paint);
  skity::example::basic::draw_canvas(canvas1.get());

  skity::Bitmap bitmap2(500, 400, skity::AlphaType::kPremul_AlphaType);
  auto canvas2 = skity::Canvas::MakeSoftwareCanvas(&bitmap2);
  std::shared_ptr<skity::Image> image =
      skity::Image::MakeImage(bitmap1.GetPixmap());
  skity::SamplingOptions options{skity::FilterMode::kLinear,
                                 skity::MipmapMode::kNone};

  AccelToggle toggle(false);
  for (auto _ : state) {
    canvas2->DrawImage(image, skity::Rect::MakeWH(500.f, 400.f), options);
  }
}
BENCHMARK(BM_SWDrawImageScaledLinearLegacy)->Unit(benchmark::kMicrosecond);
#endif

// Per-draw overhead: ten thousand small shapes stress the fixed cost of one
// draw call (state stack, path conversion, rasterizer setup, brush
// construction, span materialization) rather than pixel throughput.
static void BM_SWDrawManySmallRects(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint paint;
  paint.SetColor(skity::Color_BLUE);
  paint.SetAntiAlias(true);

  constexpr int kRows = 100;
  constexpr int kCols = 100;
  std::vector<skity::Rect> rects;
  rects.reserve(kRows * kCols);
  for (int r = 0; r < kRows; r++) {
    for (int c = 0; c < kCols; c++) {
      rects.push_back(skity::Rect::MakeXYWH(
          static_cast<float>(c * 10), static_cast<float>(r * 8), 6.f, 5.f));
    }
  }

  for (auto _ : state) {
    for (const skity::Rect& rect : rects) {
      canvas->DrawRect(rect, paint);
    }
  }
  state.SetItemsProcessed(state.iterations() * kRows * kCols);
}
BENCHMARK(BM_SWDrawManySmallRects)->Unit(benchmark::kMicrosecond);

static void BM_SWDrawManySmallRectsBGRA(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kPremul_AlphaType,
                       skity::ColorType::kBGRA);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint paint;
  paint.SetColor(skity::Color_BLUE);
  paint.SetAntiAlias(true);

  constexpr int kRows = 100;
  constexpr int kCols = 100;
  std::vector<skity::Rect> rects;
  rects.reserve(kRows * kCols);
  for (int r = 0; r < kRows; r++) {
    for (int c = 0; c < kCols; c++) {
      rects.push_back(skity::Rect::MakeXYWH(
          static_cast<float>(c * 10), static_cast<float>(r * 8), 6.f, 5.f));
    }
  }

  for (auto _ : state) {
    for (const skity::Rect& rect : rects) {
      canvas->DrawRect(rect, paint);
    }
  }
  state.SetItemsProcessed(state.iterations() * kRows * kCols);
}
BENCHMARK(BM_SWDrawManySmallRectsBGRA)->Unit(benchmark::kMicrosecond);

// Text through the legacy path-rasterization pipeline (M2-2 replaces it with
// the A8 glyph atlas): per-glyph path load, path rasterization and mask
// blending at a steady state, with the scaler cache warm.
static void BM_SWDrawTextBlobFill(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  auto typeface = skity::Typeface::GetDefaultTypeface();
  if (typeface == nullptr) {
    state.SkipWithError("no default typeface on this host");
    return;
  }

  skity::Paint paint;
  paint.SetTypeface(typeface);
  paint.SetTextSize(24.f);
  paint.SetAntiAlias(true);
  paint.SetColor(skity::Color_BLACK);

  skity::TextBlobBuilder builder;
  auto blob =
      builder.BuildTextBlob("Hello software renderer, bench 0123", paint);
  if (!blob) {
    state.SkipWithError("text blob build failed");
    return;
  }

  for (auto _ : state) {
    canvas->DrawTextBlob(blob.get(), 20.f, 64.f, paint);
  }
}
BENCHMARK(BM_SWDrawTextBlobFill)->Unit(benchmark::kMicrosecond);

// Text filled with a gradient / image shader or a color filter: the accel
// arm rides the glyph atlas masks with a GlyphShaderPlan (per-pixel fetch
// under the mask coverage) or the folded constant, the legacy arm renders
// the same paints through the path pipeline.
static void RunTextBlobGradientScene(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  auto typeface = skity::Typeface::GetDefaultTypeface();
  if (typeface == nullptr) {
    state.SkipWithError("no default typeface on this host");
    return;
  }

  skity::Paint paint;
  paint.SetTypeface(typeface);
  paint.SetTextSize(24.f);
  paint.SetAntiAlias(true);
  skity::Point pts[] = {{20.f, 40.f, 0.f, 1.f}, {900.f, 700.f, 0.f, 1.f}};
  skity::Vec4 colors[] = {
      skity::Vec4{0.95f, 0.05f, 0.15f, 1.f},
      skity::Vec4{0.05f, 0.85f, 0.35f, 1.f},
      skity::Vec4{0.15f, 0.25f, 0.95f, 1.f},
  };
  paint.SetShader(skity::Shader::MakeLinear(pts, colors, nullptr, 3,
                                            skity::TileMode::kClamp, 0));

  skity::TextBlobBuilder builder;
  auto blob =
      builder.BuildTextBlob("Hello software renderer, bench 0123", paint);
  if (!blob) {
    state.SkipWithError("text blob build failed");
    return;
  }

  for (auto _ : state) {
    canvas->DrawTextBlob(blob.get(), 20.f, 64.f, paint);
  }
}

static void BM_SWDrawTextBlobGradient(benchmark::State& state) {
  RunTextBlobGradientScene(state);
}
BENCHMARK(BM_SWDrawTextBlobGradient)->Unit(benchmark::kMicrosecond);

#ifdef SKITY_SW_ACCEL
static void BM_SWDrawTextBlobGradientLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunTextBlobGradientScene(state);
}
BENCHMARK(BM_SWDrawTextBlobGradientLegacy)->Unit(benchmark::kMicrosecond);
#endif

static void RunTextBlobColorFilterScene(benchmark::State& state) {
  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  auto typeface = skity::Typeface::GetDefaultTypeface();
  if (typeface == nullptr) {
    state.SkipWithError("no default typeface on this host");
    return;
  }

  skity::Paint paint;
  paint.SetTypeface(typeface);
  paint.SetTextSize(24.f);
  paint.SetAntiAlias(true);
  paint.SetColor(skity::Color_BLACK);
  paint.SetColorFilter(skity::ColorFilters::Blend(
      skity::ColorSetARGB(255, 40, 200, 120), skity::BlendMode::kSrcOver));

  skity::TextBlobBuilder builder;
  auto blob =
      builder.BuildTextBlob("Hello software renderer, bench 0123", paint);
  if (!blob) {
    state.SkipWithError("text blob build failed");
    return;
  }

  for (auto _ : state) {
    canvas->DrawTextBlob(blob.get(), 20.f, 64.f, paint);
  }
}

static void BM_SWDrawTextBlobColorFilter(benchmark::State& state) {
  RunTextBlobColorFilterScene(state);
}
BENCHMARK(BM_SWDrawTextBlobColorFilter)->Unit(benchmark::kMicrosecond);

#ifdef SKITY_SW_ACCEL
static void BM_SWDrawTextBlobColorFilterLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunTextBlobColorFilterScene(state);
}
BENCHMARK(BM_SWDrawTextBlobColorFilterLegacy)->Unit(benchmark::kMicrosecond);
#endif

class GradientSpanTest : public skity::GradientColorBrush {
 public:
  GradientSpanTest(skity::Shader::GradientInfo info,
                   skity::Shader::GradientType type)
      : GradientColorBrush(std::vector<skity::Span>{}, nullptr, nullptr,
                           skity::BlendMode::kDefault, std::move(info), type,
                           1.f) {}

  ~GradientSpanTest() override = default;

  void TestLoop(float x, float y) { this->CalculateColor(x, y); }
};

static void BM_SWGradientSpanBrush(benchmark::State& state) {
  skity::Vec4 colors[] = {
      skity::Vec4{0.f, 1.f, 1.f, 0.f},
      skity::Vec4{0.f, 0.f, 1.f, 1.f},
      skity::Vec4{1.f, 0.f, 0.f, 1.f},
  };
  float positions[] = {0.f, 0.65f, 1.f};

  float blockX = 100.f;
  float blockY = 100.f;

  std::vector<skity::Point> pts = {
      skity::Point{blockX, blockY, 0.f, 1.f},
      skity::Point{blockX + 50, blockY + 100, 0.f, 1.f},
  };

  auto lgs = skity::Shader::MakeLinear(pts.data(), colors, positions, 3,
                                       skity::TileMode::kClamp);

  skity::Shader::GradientInfo info;

  auto type = lgs->AsGradient(&info);

  GradientSpanTest test_brush(info, type);

  for (auto _ : state) {
    for (size_t i = 0; i < 500 * 500; i++) {
      test_brush.TestLoop(105.f, 105.f);
    }
  }
}

BENCHMARK(BM_SWGradientSpanBrush)->Unit(benchmark::kMicrosecond);

// Full-screen gradient fill under an advanced blend mode: rides the staged
// path (fetch kernels into dense color rows, then the per-pixel-src
// engines). The _Legacy arm runs the scalar gradient brush chain in the same
// binary for the end-to-end comparison.
#ifdef SKITY_SW_ACCEL
static void BM_SWDrawGradientMultiply(benchmark::State& state) {
  skity::Bitmap bitmap(400, 300, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);

  skity::Paint bg;
  bg.SetColor(skity::ColorSetARGB(255, 200, 180, 160));
  canvas->DrawPaint(bg);

  skity::Vec4 colors[] = {
      skity::Vec4{0.9f, 0.1f, 0.2f, 1.f},
      skity::Vec4{0.1f, 0.8f, 0.3f, 0.7f},
      skity::Vec4{0.2f, 0.3f, 0.9f, 1.f},
  };
  skity::Point pts[] = {
      skity::Point{0.f, 0.f, 0.f, 1.f},
      skity::Point{400.f, 300.f, 0.f, 1.f},
  };
  skity::Paint paint;
  paint.SetBlendMode(skity::BlendMode::kMultiply);
  paint.SetShader(skity::Shader::MakeLinear(pts, colors, nullptr, 3,
                                            skity::TileMode::kClamp));

  for (auto _ : state) {
    canvas->DrawRect(skity::Rect::MakeWH(400.f, 300.f), paint);
  }
}
BENCHMARK(BM_SWDrawGradientMultiply)->Unit(benchmark::kMicrosecond);

// Sweep and conical gradients end to end: the accel arm runs the vector
// Atan2 / conical quadratic kernels through the 512-entry LUT, the legacy
// arm the scalar per-pixel chain (AccelToggle(false)). The fullscreen rect
// pins the per-pixel fetch cost without clip or band effects.
static void RunGradientAngularScene(benchmark::State& state, bool accel,
                                    bool sweep) {
  skity::Bitmap bitmap(400, 300, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Vec4 colors[] = {
      skity::Vec4{0.9f, 0.1f, 0.2f, 1.f},
      skity::Vec4{0.1f, 0.8f, 0.3f, 0.7f},
      skity::Vec4{0.2f, 0.3f, 0.9f, 1.f},
  };
  skity::Paint paint;
  paint.SetAntiAlias(true);
  if (sweep) {
    paint.SetShader(skity::Shader::MakeSweep(200.f, 150.f, 45.f, 315.f, colors,
                                             nullptr, 3,
                                             skity::TileMode::kClamp));
  } else {
    paint.SetShader(skity::Shader::MakeTwoPointConical(
        skity::Point{120.f, 100.f, 0.f, 1.f}, 10.f,
        skity::Point{240.f, 200.f, 0.f, 1.f}, 260.f, colors, nullptr, 3,
        skity::TileMode::kClamp, 0));
  }
  AccelToggle toggle(accel);
  for (auto _ : state) {
    canvas->DrawRect(skity::Rect::MakeWH(400.f, 300.f), paint);
    benchmark::ClobberMemory();
  }
  long painted = 0;
  for (uint32_t y = 0; y < bitmap.Height(); y++)
    for (uint32_t x = 0; x < bitmap.Width(); x++)
      if (bitmap.GetPixel(x, y) != 0) painted++;
  state.SetLabel(std::string(accel ? "accel " : "legacy ") +
                 std::to_string(painted));
}

static void BM_SWDrawSweepGradient(benchmark::State& state) {
  RunGradientAngularScene(state, true, true);
}

static void BM_SWDrawSweepGradientLegacy(benchmark::State& state) {
  RunGradientAngularScene(state, false, true);
}

static void BM_SWDrawConicalGradient(benchmark::State& state) {
  RunGradientAngularScene(state, true, false);
}

static void BM_SWDrawConicalGradientLegacy(benchmark::State& state) {
  RunGradientAngularScene(state, false, false);
}

static void BM_SWDrawGradientMultiplyLegacy(benchmark::State& state) {
  skity::Bitmap bitmap(400, 300, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);

  skity::Paint bg;
  bg.SetColor(skity::ColorSetARGB(255, 200, 180, 160));
  canvas->DrawPaint(bg);

  skity::Vec4 colors[] = {
      skity::Vec4{0.9f, 0.1f, 0.2f, 1.f},
      skity::Vec4{0.1f, 0.8f, 0.3f, 0.7f},
      skity::Vec4{0.2f, 0.3f, 0.9f, 1.f},
  };
  skity::Point pts[] = {
      skity::Point{0.f, 0.f, 0.f, 1.f},
      skity::Point{400.f, 300.f, 0.f, 1.f},
  };
  skity::Paint paint;
  paint.SetBlendMode(skity::BlendMode::kMultiply);
  paint.SetShader(skity::Shader::MakeLinear(pts, colors, nullptr, 3,
                                            skity::TileMode::kClamp));

  AccelToggle toggle(false);
  for (auto _ : state) {
    canvas->DrawRect(skity::Rect::MakeWH(400.f, 300.f), paint);
  }
}
BENCHMARK(BM_SWDrawGradientMultiplyLegacy)->Unit(benchmark::kMicrosecond);
BENCHMARK(BM_SWDrawSweepGradient)->Unit(benchmark::kMicrosecond);
BENCHMARK(BM_SWDrawSweepGradientLegacy)->Unit(benchmark::kMicrosecond);
BENCHMARK(BM_SWDrawConicalGradient)->Unit(benchmark::kMicrosecond);
BENCHMARK(BM_SWDrawConicalGradientLegacy)->Unit(benchmark::kMicrosecond);
#endif

// ---------------------------------------------------------------------------
// M4 band parallelism calibration
// ---------------------------------------------------------------------------

// Scopes one arm of the band-parallelism switch; parallel state and thread
// budget are restored on exit.
class ParallelToggle {
 public:
  explicit ParallelToggle(bool enabled) {
    previous_ = skity::SWContext::Get()->ParallelEnabled();
    previous_threads_ = skity::SWContext::Get()->ThreadCount();
    previous_area_ = skity::SWContext::Get()->MinParallelDrawArea();
    skity::SWContext::Get()->SetParallelEnabled(enabled);
    // A fixed admission area so the sweep measures the executor, not the
    // caller's threshold tuning.
    skity::SWContext::Get()->SetMinParallelDrawArea(4096);
  }
  ~ParallelToggle() {
    skity::SWContext::Get()->SetParallelEnabled(previous_);
    skity::SWContext::Get()->SetThreadCount(previous_threads_);
    skity::SWContext::Get()->SetMinParallelDrawArea(previous_area_);
  }

 private:
  bool previous_ = false;
  uint32_t previous_threads_ = 0;
  uint32_t previous_area_ = 0;
};

namespace {

void MakeSweepTriangle(skity::Path* path, float side) {
  path->MoveTo(side * 0.05f, side * 0.95f);
  path->LineTo(side * 0.95f, side * 0.93f);
  path->LineTo(side * 0.45f, side * 0.05f);
  path->Close();
}

// One antialiased solid triangle covering ~ the full side x side surface:
// long straight edges crossing every band boundary, no shader (the solid
// kernel consumes spans per row), the canonical admission shape.
void RunBandSweep(benchmark::State& state, bool parallel, bool curves) {
  const int side = static_cast<int>(state.range(0));
  skity::Bitmap bitmap(side, side, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Path path;
  if (curves) {
    path.AddCircle(side * 0.5f, side * 0.5f, side * 0.48f);
  } else {
    MakeSweepTriangle(&path, static_cast<float>(side));
  }
  skity::Paint paint;
  paint.SetAntiAlias(true);
  paint.SetColor(skity::ColorSetARGB(220, 200, 40, 90));

  ParallelToggle toggle(parallel);
  for (auto _ : state) {
    canvas->DrawPath(path, paint);
    benchmark::ClobberMemory();
  }
  long painted = 0;
  for (uint32_t y = 0; y < bitmap.Height(); y++)
    for (uint32_t x = 0; x < bitmap.Width(); x++)
      if (bitmap.GetPixel(x, y) != 0) painted++;
  state.SetLabel((parallel ? "band-parallel " : "serial ") +
                 std::to_string(painted));
}

void BM_SWBandSweepSerial(benchmark::State& state) {
  RunBandSweep(state, false, false);
}

void BM_SWBandSweepParallel(benchmark::State& state) {
  RunBandSweep(state, true, false);
}

void BM_SWBandSweepCurveSerial(benchmark::State& state) {
  RunBandSweep(state, false, true);
}

void BM_SWBandSweepCurveParallel(benchmark::State& state) {
  RunBandSweep(state, true, true);
}

// DisplayList replay batching: a recorded frame of ten thousand small rects
// (each far below the per-draw admission) is replayed through
// DisplayList::Draw. Inside a playback scope the batch aggregates the tiny
// draws into one parallel dispatch; without it every draw blends serially
// on the replay thread. This is the many-small-draws case the per-draw
// blend-band executor cannot reach.
void RunDisplayListSmallRects(benchmark::State& state, bool parallel) {
  constexpr int kRows = 100;
  constexpr int kCols = 100;
  skity::PictureRecorder recorder;
  skity::DisplayListBuildOptions options;
  recorder.BeginRecording(skity::Rect::MakeWH(1000.f, 800.f), options);
  auto recording = recorder.GetRecordingCanvas();
  skity::Paint paint;
  paint.SetColor(skity::Color_BLUE);
  paint.SetAntiAlias(true);
  for (int r = 0; r < kRows; r++) {
    for (int c = 0; c < kCols; c++) {
      recording->DrawRect(
          skity::Rect::MakeXYWH(static_cast<float>(c * 10),
                                static_cast<float>(r * 8), 6.f, 5.f),
          paint);
    }
  }
  auto display_list = recorder.FinishRecording();

  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  ParallelToggle toggle(parallel);
  for (auto _ : state) {
    display_list->Draw(canvas.get());
    benchmark::ClobberMemory();
  }
  long painted = 0;
  for (uint32_t y = 0; y < bitmap.Height(); y++)
    for (uint32_t x = 0; x < bitmap.Width(); x++)
      if (bitmap.GetPixel(x, y) != 0) painted++;
  state.SetLabel((parallel ? "dl-batch " : "dl-serial ") +
                 std::to_string(painted));
}

void BM_SWDisplayListSmallRectsSerial(benchmark::State& state) {
  RunDisplayListSmallRects(state, false);
}

void BM_SWDisplayListSmallRectsParallel(benchmark::State& state) {
  RunDisplayListSmallRects(state, true);
}

// A mixed frame: one fullscreen translucent background (the oversized task
// the flush scheduler row-splits), a grid of small solid rects, small
// gradient rects and a text run - the shape mix of a UI frame.
void RunDisplayListMixedFrame(benchmark::State& state, bool parallel) {
  skity::PictureRecorder recorder;
  skity::DisplayListBuildOptions options;
  recorder.BeginRecording(skity::Rect::MakeWH(1000.f, 800.f), options);
  auto recording = recorder.GetRecordingCanvas();

  skity::Paint bg;
  bg.SetAntiAlias(true);
  bg.SetColor(skity::ColorSetARGB(90, 30, 60, 120));
  recording->DrawRect(skity::Rect::MakeWH(1000.f, 800.f), bg);

  skity::Paint solid;
  solid.SetAntiAlias(true);
  solid.SetColor(skity::ColorSetARGB(200, 200, 40, 90));
  for (int r = 0; r < 60; r++) {
    for (int c = 0; c < 80; c++) {
      recording->DrawRect(
          skity::Rect::MakeXYWH(static_cast<float>(c * 12),
                                static_cast<float>(r * 13), 6.f, 5.f),
          solid);
    }
  }

  const skity::Vec4 colors[] = {
      skity::Vec4{0.9f, 0.2f, 0.3f, 1.f},
      skity::Vec4{0.2f, 0.9f, 0.4f, 0.7f},
      skity::Vec4{0.3f, 0.3f, 0.9f, 1.f},
  };
  skity::Paint gradient;
  gradient.SetAntiAlias(true);
  for (int i = 0; i < 40; i++) {
    skity::Rect rect =
        skity::Rect::MakeXYWH(20.f + i * 24.f, 780.f, 14.f, 16.f);
    skity::Point pts[] = {
        {rect.Left(), rect.Top(), 0.f, 1.f},
        {rect.Right(), rect.Bottom(), 0.f, 1.f},
    };
    gradient.SetShader(skity::Shader::MakeLinear(pts, colors, nullptr, 3,
                                                 skity::TileMode::kClamp, 0));
    recording->DrawRect(rect, gradient);
  }

  if (auto typeface = skity::Typeface::GetDefaultTypeface()) {
    skity::Paint text_paint;
    text_paint.SetAntiAlias(true);
    text_paint.SetTypeface(typeface);
    text_paint.SetTextSize(20.f);
    text_paint.SetColor(skity::Color_BLACK);
    auto blob = skity::TextBlobBuilder().BuildTextBlob(
        "dl batch frame text 0123456789", text_paint);
    if (blob) {
      recording->DrawTextBlob(blob.get(), 10.f, 60.f, text_paint);
      recording->DrawTextBlob(blob.get(), 10.f, 100.f, text_paint);
    }
  }
  auto display_list = recorder.FinishRecording();

  skity::Bitmap bitmap(1000, 800, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  ParallelToggle toggle(parallel);
  for (auto _ : state) {
    display_list->Draw(canvas.get());
    benchmark::ClobberMemory();
  }
  long painted = 0;
  for (uint32_t y = 0; y < bitmap.Height(); y++)
    for (uint32_t x = 0; x < bitmap.Width(); x++)
      if (bitmap.GetPixel(x, y) != 0) painted++;
  state.SetLabel((parallel ? "dl-batch " : "dl-serial ") +
                 std::to_string(painted));
}

void BM_SWDisplayListMixedFrameSerial(benchmark::State& state) {
  RunDisplayListMixedFrame(state, false);
}

void BM_SWDisplayListMixedFrameParallel(benchmark::State& state) {
  RunDisplayListMixedFrame(state, true);
}

#ifdef SKITY_SW_ACCEL
void RunPathClippedShapes(benchmark::State& state, bool accel_enabled) {
  AccelToggle toggle(accel_enabled);
  skity::Bitmap bitmap(512, 512, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Path clip_path;
  clip_path.AddCircle(256.f, 256.f, 200.f);
  skity::Path star;
  star.SetFillType(skity::Path::PathFillType::kEvenOdd);
  star.MoveTo(256.f, 36.f);
  star.LineTo(120.f, 460.f);
  star.LineTo(460.f, 180.f);
  star.LineTo(52.f, 180.f);
  star.LineTo(392.f, 460.f);
  star.Close();

  skity::Paint paint;
  paint.SetAntiAlias(true);
  paint.SetColor(skity::ColorSetARGB(180, 60, 130, 220));
  canvas->Save();
  canvas->ClipPath(clip_path);
  for (auto _ : state) {
    canvas->DrawPath(star, paint);
    benchmark::ClobberMemory();
  }
  canvas->Restore();
}

void BM_SWDrawPathClippedShapes(benchmark::State& state) {
  RunPathClippedShapes(state, true);
}

void BM_SWDrawPathClippedShapesLegacy(benchmark::State& state) {
  RunPathClippedShapes(state, false);
}

void RunPathClippedText(benchmark::State& state, bool accel_enabled) {
  AccelToggle toggle(accel_enabled);
  auto typeface = skity::Typeface::GetDefaultTypeface();
  if (!typeface) {
    state.SkipWithError("no default typeface");
    return;
  }
  skity::Bitmap bitmap(640, 200, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint paint;
  paint.SetTypeface(typeface);
  paint.SetTextSize(28.f);
  paint.SetAntiAlias(true);
  paint.SetColor(skity::ColorSetARGB(230, 20, 30, 50));
  auto blob = skity::TextBlobBuilder().BuildTextBlob(
      "Path-clipped text benchmark 0123456789", paint);
  if (!blob) {
    state.SkipWithError("text blob build failed");
    return;
  }
  skity::Path clip_path;
  clip_path.AddRRect(skity::RRect::MakeRectXY(
      skity::Rect::MakeXYWH(12.f, 12.f, 616.f, 176.f), 32.f, 32.f));
  canvas->Save();
  canvas->ClipPath(clip_path);
  for (auto _ : state) {
    canvas->DrawTextBlob(blob.get(), 20.f, 80.f, paint);
    canvas->DrawTextBlob(blob.get(), 20.f, 140.f, paint);
    benchmark::ClobberMemory();
  }
  canvas->Restore();
}

void BM_SWDrawPathClippedText(benchmark::State& state) {
  RunPathClippedText(state, true);
}

void BM_SWDrawPathClippedTextLegacy(benchmark::State& state) {
  RunPathClippedText(state, false);
}
#endif

}  // namespace

BENCHMARK(BM_SWBandSweepSerial)
    ->Unit(benchmark::kMicrosecond)
    ->Arg(64)
    ->Arg(128)
    ->Arg(256)
    ->Arg(512)
    ->Arg(1024)
    ->Arg(1920);
BENCHMARK(BM_SWBandSweepParallel)
    ->Unit(benchmark::kMicrosecond)
    ->Arg(64)
    ->Arg(128)
    ->Arg(256)
    ->Arg(512)
    ->Arg(1024)
    ->Arg(1920);
BENCHMARK(BM_SWBandSweepCurveSerial)
    ->Unit(benchmark::kMicrosecond)
    ->Arg(256)
    ->Arg(512)
    ->Arg(1024)
    ->Arg(1920);
BENCHMARK(BM_SWBandSweepCurveParallel)
    ->Unit(benchmark::kMicrosecond)
    ->Arg(256)
    ->Arg(512)
    ->Arg(1024)
    ->Arg(1920);
BENCHMARK(BM_SWDisplayListSmallRectsSerial)->Unit(benchmark::kMicrosecond);
BENCHMARK(BM_SWDisplayListSmallRectsParallel)->Unit(benchmark::kMicrosecond);
BENCHMARK(BM_SWDisplayListMixedFrameSerial)->Unit(benchmark::kMicrosecond);
BENCHMARK(BM_SWDisplayListMixedFrameParallel)->Unit(benchmark::kMicrosecond);
#ifdef SKITY_SW_ACCEL
BENCHMARK(BM_SWDrawPathClippedShapes)->Unit(benchmark::kMicrosecond);
BENCHMARK(BM_SWDrawPathClippedShapesLegacy)->Unit(benchmark::kMicrosecond);
BENCHMARK(BM_SWDrawPathClippedText)->Unit(benchmark::kMicrosecond);
BENCHMARK(BM_SWDrawPathClippedTextLegacy)->Unit(benchmark::kMicrosecond);
#endif

// The one-time cost of building a full mip chain for a fresh image (the
// first minified draw after MakeMipmappedImage): SWMipmapCache::Acquire
// walks every level through BuildNextLevel, now kernel-driven. The cache
// is cleared each iteration so the build is never served from the LRU.
#ifdef SKITY_SW_ACCEL
static void RunMipmapChainBuild(benchmark::State& state) {
  const int32_t size = static_cast<int32_t>(state.range(0));
  auto pixmap = std::make_shared<skity::Pixmap>(
      size, size, skity::AlphaType::kPremul_AlphaType, skity::ColorType::kRGBA);
  uint8_t* p = static_cast<uint8_t*>(pixmap->WritableAddr());
  uint32_t rng = 0x9e3779b9u;
  for (size_t i = 0; i < static_cast<size_t>(size) * size * 4; i++) {
    rng = rng * 1664525u + 1013904223u;
    p[i] = static_cast<uint8_t>(rng >> 24);
  }
  for (auto _ : state) {
    auto chain = skity::SWMipmapCache::Get()->Acquire(pixmap);
    benchmark::DoNotOptimize(chain);
    skity::SWMipmapCache::Get()->Clear();
  }
}

// Trilinear mip draw: the fetch samples both levels per pixel and blends
// the quantized pair inside the kernel (kLinear filter + kLinear mip).
static void RunImageTrilinearScene(benchmark::State& state) {
  constexpr int32_t kSrc = 512;
  constexpr int32_t kDst = 70;
  skity::Bitmap content(kSrc, kSrc, skity::AlphaType::kPremul_AlphaType);
  auto content_canvas = skity::Canvas::MakeSoftwareCanvas(&content);
  skity::Paint bg;
  bg.SetColor(skity::Color_WHITE);
  content_canvas->DrawPaint(bg);
  skity::example::basic::draw_canvas(content_canvas.get());

  auto pixmap = std::make_shared<skity::Pixmap>(
      kSrc, kSrc, skity::AlphaType::kPremul_AlphaType, skity::ColorType::kRGBA);
  memcpy(pixmap->WritableAddr(), content.GetPixelAddr(),
         static_cast<size_t>(kSrc) * kSrc * 4);
  const auto image = skity::Image::MakeMipmappedImage(pixmap);

  skity::Bitmap bitmap(kDst, kDst, skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  skity::Paint paint;
  for (auto _ : state) {
    canvas->DrawImage(image, skity::Rect::MakeWH(kDst, kDst),
                      skity::SamplingOptions{skity::FilterMode::kLinear,
                                             skity::MipmapMode::kLinear},
                      &paint);
  }
}

static void BM_SWImageTrilinearDraw(benchmark::State& state) {
  RunImageTrilinearScene(state);
}
BENCHMARK(BM_SWImageTrilinearDraw)->Unit(benchmark::kMicrosecond);

static void BM_SWImageTrilinearDrawLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunImageTrilinearScene(state);
}
BENCHMARK(BM_SWImageTrilinearDrawLegacy)->Unit(benchmark::kMicrosecond);

static void BM_SWMipmapChainBuild(benchmark::State& state) {
  RunMipmapChainBuild(state);
}
BENCHMARK(BM_SWMipmapChainBuild)
    ->Unit(benchmark::kMicrosecond)
    ->Arg(512)
    ->Arg(1024);

static void BM_SWMipmapChainBuildLegacy(benchmark::State& state) {
  AccelToggle toggle(false);
  RunMipmapChainBuild(state);
}
BENCHMARK(BM_SWMipmapChainBuildLegacy)
    ->Unit(benchmark::kMicrosecond)
    ->Arg(512)
    ->Arg(1024);
#endif
