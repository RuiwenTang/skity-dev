// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Band-parallel rasterization: the same draw rendered as N disjoint y-bands
// must match the serial render. Serial band 0 is bit-identical by
// construction (same edge prefix, same start semantics); edges crossing a
// band boundary resume from an exact linear interpolation (lines) or a
// segment replay (quads), which can differ from the serial scan's relative
// x accumulation by a fixed-point LSB - so the main assertion allows a
// +/-1 per-channel difference there, and the fuzz matrix pins it down.

#include <gtest/gtest.h>

#include <cstdlib>
#include <skity/effect/shader.hpp>
#include <skity/graphic/bitmap.hpp>
#include <skity/graphic/paint.hpp>
#include <skity/render/canvas.hpp>
#include <skity/render/sw_context.hpp>

namespace {

constexpr int32_t kW = 800;
constexpr int32_t kH = 600;

class ParallelSwitchScope {
 public:
  explicit ParallelSwitchScope(bool enabled) {
    previous_ = skity::SWContext::Get()->ParallelEnabled();
    previous_threads_ = skity::SWContext::Get()->ThreadCount();
    skity::SWContext::Get()->SetParallelEnabled(enabled);
  }
  ~ParallelSwitchScope() {
    skity::SWContext::Get()->SetParallelEnabled(previous_);
    skity::SWContext::Get()->SetThreadCount(previous_threads_);
  }

  ParallelSwitchScope(const ParallelSwitchScope&) = delete;
  ParallelSwitchScope& operator=(const ParallelSwitchScope&) = delete;

 private:
  bool previous_ = false;
  uint32_t previous_threads_ = 8;
};

int32_t MaxChannelDiff(uint32_t a, uint32_t b) {
  int32_t max_diff = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    const int32_t diff = static_cast<int32_t>((a >> shift) & 0xff) -
                         static_cast<int32_t>((b >> shift) & 0xff);
    max_diff = std::max(max_diff, diff < 0 ? -diff : diff);
  }
  return max_diff;
}

uint32_t NextRandom(uint32_t& state) {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

skity::Path MakeBigTriangle() {
  skity::Path path;
  path.MoveTo(40.f, 580.f);
  path.LineTo(760.f, 590.f);
  path.LineTo(380.f, 20.f);
  path.Close();
  return path;
}

skity::Path MakeStar() {
  // Ten-point star: long straight edges plus a large y extent.
  skity::Path path;
  for (int i = 0; i < 10; i++) {
    float angle = static_cast<float>(i) * 36.f * 3.1415926f / 180.f;
    float radius = (i % 2 == 0) ? 290.f : 120.f;
    float x = 400.f + radius * std::sin(angle);
    float y = 300.f - radius * std::cos(angle);
    if (i == 0) {
      path.MoveTo(x, y);
    } else {
      path.LineTo(x, y);
    }
  }
  path.Close();
  return path;
}

skity::Path MakeWavyQuadBlob() {
  // Self-intersecting quad-heavy shape: exercises the quad segment replay.
  skity::Path path;
  for (int i = 0; i < 24; i++) {
    float t0 = static_cast<float>(i) / 24.f;
    float t1 = static_cast<float>(i + 1) / 24.f;
    float y0 = 20.f + 560.f * t0;
    float y1 = 20.f + 560.f * t1;
    path.MoveTo(80.f + 200.f * std::sin(t0 * 12.5f), y0);
    path.QuadTo(400.f + 300.f * std::sin(t0 * 7.f), (y0 + y1) * 0.5f,
                720.f - 200.f * std::sin(t1 * 9.f), y1);
  }
  return path;
}

skity::Path MakeBigCircle() {
  // Conic circle: the standard curve-dense workload (conics are quaded by
  // the rasterizer's front end); blend-band parallelism covers it too.
  skity::Path path;
  path.AddCircle(400.f, 300.f, 280.f);
  return path;
}

void DrawScene(skity::Canvas* canvas, const skity::Path& path, int scene) {
  skity::Paint paint;
  paint.SetAntiAlias(true);
  switch (scene) {
    case 0: {  // solid
      paint.SetColor(skity::ColorSetARGB(220, 200, 40, 90));
      canvas->DrawPath(path, paint);
      break;
    }
    case 1: {  // linear gradient
      const skity::Vec4 colors[] = {
          skity::Vec4{0.9f, 0.2f, 0.3f, 1.f},
          skity::Vec4{0.2f, 0.9f, 0.4f, 0.7f},
          skity::Vec4{0.3f, 0.3f, 0.9f, 1.f},
      };
      skity::Point pts[] = {{100.f, 50.f, 0.f, 1.f}, {700.f, 550.f, 0.f, 1.f}};
      paint.SetShader(skity::Shader::MakeLinear(pts, colors, nullptr, 3,
                                                skity::TileMode::kClamp, 0));
      canvas->DrawPath(path, paint);
      break;
    }
    default: {  // translucent solid, heavy AA edges
      paint.SetColor(skity::ColorSetARGB(120, 40, 200, 120));
      canvas->DrawPath(path, paint);
      break;
    }
  }
}

// Renders the scene twice - once with the parallel switch off (serial
// reference) and once with it on - and compares every pixel.
void CompareSerialVsParallel(const skity::Path& path, int scene,
                             uint32_t threads, int max_allowed_diff,
                             const char* what) {
  skity::Bitmap serial(kW, kH, skity::AlphaType::kPremul_AlphaType);
  {
    ParallelSwitchScope scope(false);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(&serial);
    ASSERT_TRUE(canvas);
    DrawScene(canvas.get(), path, scene);
  }

  skity::Bitmap parallel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  {
    ParallelSwitchScope scope(true);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(&parallel);
    ASSERT_TRUE(canvas);
    DrawScene(canvas.get(), path, scene);
  }

  const uint32_t* sp = reinterpret_cast<const uint32_t*>(serial.GetPixelAddr());
  const uint32_t* pp =
      reinterpret_cast<const uint32_t*>(parallel.GetPixelAddr());
  int64_t differing = 0;
  int64_t painted = 0;
  int64_t parallel_painted = 0;
  for (size_t i = 0; i < static_cast<size_t>(kW) * kH; i++) {
    if (sp[i] != 0) {
      painted++;
    }
    if (pp[i] != 0) {
      parallel_painted++;
    }
    if (sp[i] == pp[i]) {
      continue;
    }
    differing++;
    EXPECT_LE(MaxChannelDiff(sp[i], pp[i]), max_allowed_diff)
        << what << " pixel " << i << " (x " << (i % kW) << ", y " << (i / kW)
        << ") serial " << std::hex << sp[i] << " parallel " << pp[i];
  }
  // Non-vacuous guard: the scene must have painted something, and the two
  // arms must have painted the exact same pixel set (coverage differences
  // beyond the per-channel tolerance would already have failed above).
  EXPECT_GT(painted, static_cast<int64_t>(kW) * kH / 480)
      << what << " scene did not paint";
  EXPECT_EQ(painted, parallel_painted)
      << what << " painted-pixel counts diverged";
}

}  // namespace

TEST(SWBandParallel, MatchesSerialOnLargeShapes) {
  ParallelSwitchScope scope(true);
  // Threads fixed high; PartitionBands clamps by kMinBandRows anyway.
  skity::SWContext::Get()->SetThreadCount(8);

  for (uint32_t threads : {2u, 3u, 8u}) {
    skity::SWContext::Get()->SetThreadCount(threads);
    CompareSerialVsParallel(MakeBigTriangle(), 0, threads, 0, "triangle/solid");
    CompareSerialVsParallel(MakeStar(), 1, threads, 0, "star/gradient");
    CompareSerialVsParallel(MakeWavyQuadBlob(), 2, threads, 0, "quads/aa");
    CompareSerialVsParallel(MakeBigCircle(), 0, threads, 0, "circle/solid");
    CompareSerialVsParallel(MakeBigCircle(), 1, threads, 0, "circle/gradient");
  }
}

TEST(SWBandParallel, FuzzRandomPathsMatchSerial) {
  ParallelSwitchScope scope(true);
  skity::SWContext::Get()->SetThreadCount(4);

  uint32_t state = 0x20261130u;
  for (int round = 0; round < 40; round++) {
    // Random polygon mixing lines and quads.
    skity::Path path;
    int points = 3 + static_cast<int>(NextRandom(state) % 9);
    for (int i = 0; i < points; i++) {
      float x = 40.f + static_cast<float>(NextRandom(state) % 720);
      float y = 20.f + static_cast<float>(NextRandom(state) % 560);
      if (i == 0) {
        path.MoveTo(x, y);
      } else if (NextRandom(state) % 3 == 0) {
        float cx = 40.f + static_cast<float>(NextRandom(state) % 720);
        float cy = 20.f + static_cast<float>(NextRandom(state) % 560);
        path.QuadTo(cx, cy, x, y);
      } else {
        path.LineTo(x, y);
      }
    }
    path.Close();

    int scene = static_cast<int>(NextRandom(state) % 3);
    CompareSerialVsParallel(path, scene, 4, 0, "fuzz");
  }
}

TEST(SWBandParallel, GateKeepsSmallDrawsAndDisabledSwitchSerial) {
  // Below the area threshold the draw must not take the parallel path at
  // all; output correctness is all this test can (and needs to) assert.
  skity::SWContext::Get()->SetMinParallelDrawArea(kW * kH * 2);
  {
    ParallelSwitchScope scope(true);
    skity::SWContext::Get()->SetThreadCount(8);
    skity::Bitmap bitmap(kW, kH, skity::AlphaType::kPremul_AlphaType);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
    ASSERT_TRUE(canvas);
    skity::Paint paint;
    paint.SetAntiAlias(true);
    paint.SetColor(skity::Color_RED);
    canvas->DrawRect(skity::Rect::MakeXYWH(10.f, 10.f, 700.f, 500.f), paint);
    EXPECT_EQ(skity::Color_RED, bitmap.GetPixel(100, 100));
  }
  skity::SWContext::Get()->SetMinParallelDrawArea(0);  // restore default

  // Switch off: same draw, serial path, still correct.
  {
    ParallelSwitchScope scope(false);
    skity::Bitmap bitmap(kW, kH, skity::AlphaType::kPremul_AlphaType);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
    ASSERT_TRUE(canvas);
    skity::Paint paint;
    paint.SetAntiAlias(true);
    paint.SetColor(skity::Color_RED);
    canvas->DrawRect(skity::Rect::MakeXYWH(10.f, 10.f, 700.f, 500.f), paint);
    EXPECT_EQ(skity::Color_RED, bitmap.GetPixel(100, 100));
  }
}
