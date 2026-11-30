// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Playback-scope batching on the software canvas: replaying a DisplayList
// defers each captureable draw's blend into a pending batch (scan output +
// resolved brush + draw-time clip snapshot) flushed at overlap, watermark
// and scope-end boundaries. Three arms must be byte-identical (0 tolerance):
// direct immediate drawing, DisplayList replay with parallel disabled, and
// the same replay with the capture-task batching active.

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <skity/effect/shader.hpp>
#include <skity/graphic/bitmap.hpp>
#include <skity/graphic/paint.hpp>
#include <skity/recorder/display_list.hpp>
#include <skity/recorder/picture_recorder.hpp>
#include <skity/render/canvas.hpp>
#include <skity/render/sw_context.hpp>
#include <skity/text/font.hpp>
#include <skity/text/text_blob.hpp>
#include <vector>

namespace {

constexpr uint32_t kW = 320;
constexpr uint32_t kH = 240;

// RAII over the parallel switch + thread count, mirroring
// sw_band_parallel_test.cc's helper for this translation unit.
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
  uint32_t previous_threads_ = 0;
};

uint32_t MaxChannelDiff(uint32_t a, uint32_t b) {
  uint32_t diff = 0;
  for (uint32_t shift = 0; shift < 32; shift += 8) {
    diff = std::max(diff, ((a >> shift) & 0xFF) > ((b >> shift) & 0xFF)
                              ? ((a >> shift) & 0xFF) - ((b >> shift) & 0xFF)
                              : ((b >> shift) & 0xFF) - ((a >> shift) & 0xFF));
  }
  return diff;
}

long PaintedPixels(skity::Bitmap& bitmap) {
  long painted = 0;
  for (uint32_t y = 0; y < bitmap.Height(); y++) {
    for (uint32_t x = 0; x < bitmap.Width(); x++) {
      if (bitmap.GetPixel(x, y) != 0) {
        painted++;
      }
    }
  }
  return painted;
}

enum class RenderPath { kImmediate, kDisplayListSerial, kDisplayListParallel };

void RenderScene(skity::Bitmap& bitmap, RenderPath path,
                 const std::function<void(skity::Canvas*)>& scene) {
  if (path == RenderPath::kImmediate) {
    ParallelSwitchScope scope(false);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
    scene(canvas.get());
    return;
  }
  skity::PictureRecorder recorder;
  skity::DisplayListBuildOptions options;
  options.build_rtree = true;
  recorder.BeginRecording(skity::Rect::MakeWH(kW, kH), options);
  scene(recorder.GetRecordingCanvas());
  auto display_list = recorder.FinishRecording();
  ASSERT_TRUE(display_list);
  {
    ParallelSwitchScope scope(path == RenderPath::kDisplayListParallel);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
    display_list->Draw(canvas.get());
  }
}

// Renders the scene through all three paths and requires byte equality.
// The DL-parallel vs DL-serial comparison pins the batching's bit-exactness;
// the DL-parallel vs immediate comparison pins replay semantics (a captured
// batch must blend exactly like op-by-op drawing).
void CompareThreeWays(const std::function<void(skity::Canvas*)>& scene,
                      const char* what) {
  skity::Bitmap immediate(kW, kH, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap dl_serial(kW, kH, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap dl_parallel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  RenderScene(immediate, RenderPath::kImmediate, scene);
  RenderScene(dl_serial, RenderPath::kDisplayListSerial, scene);
  RenderScene(dl_parallel, RenderPath::kDisplayListParallel, scene);

  const long painted = PaintedPixels(immediate);
  EXPECT_GT(painted, static_cast<long>(kW) * static_cast<long>(kH) / 480)
      << what << ": scene is expected to paint a non-trivial area";

  for (uint32_t y = 0; y < kH; y++) {
    for (uint32_t x = 0; x < kW; x++) {
      const uint32_t sp = immediate.GetPixel(x, y);
      const uint32_t dp = dl_parallel.GetPixel(x, y);
      EXPECT_LE(MaxChannelDiff(sp, dp), 0u)
          << what << ": immediate vs dl-parallel mismatch at (" << x << ", "
          << y << ") serial=" << std::hex << sp << " parallel=" << dp;
      const uint32_t sp2 = dl_serial.GetPixel(x, y);
      EXPECT_LE(MaxChannelDiff(sp2, dp), 0u)
          << what << ": dl-serial vs dl-parallel mismatch at (" << x << ", "
          << y << ") serial=" << std::hex << sp2 << " parallel=" << dp;
    }
  }
  EXPECT_EQ(PaintedPixels(dl_parallel), painted)
      << what << ": painted pixel sets diverge";
}

std::unique_ptr<skity::DisplayList> BuildSmallRectList() {
  skity::PictureRecorder recorder;
  skity::DisplayListBuildOptions options;
  options.build_rtree = true;
  recorder.BeginRecording(skity::Rect::MakeWH(kW, kH), options);
  auto canvas = recorder.GetRecordingCanvas();

  skity::Paint paint;
  paint.SetAntiAlias(true);
  paint.SetColor(skity::ColorSetARGB(200, 200, 40, 90));
  // 300 rects of ~30 px2 each: far below the per-draw admission, so only the
  // aggregate flush gate can batch them.
  for (int r = 0; r < 15; r++) {
    for (int c = 0; c < 20; c++) {
      canvas->DrawRect(
          skity::Rect::MakeXYWH(8.f + c * 16.f, 6.f + r * 15.f, 6.f, 5.f),
          paint);
    }
  }
  return recorder.FinishRecording();
}

void SceneManySmallRects(skity::Canvas* canvas) {
  auto display_list = BuildSmallRectList();
  display_list->Draw(canvas);
}

std::unique_ptr<skity::DisplayList> BuildMixedFrame() {
  skity::PictureRecorder recorder;
  skity::DisplayListBuildOptions options;
  options.build_rtree = true;
  recorder.BeginRecording(skity::Rect::MakeWH(kW, kH), options);
  auto canvas = recorder.GetRecordingCanvas();

  // Fullscreen translucent background: the oversized task the flush
  // scheduler row-splits.
  skity::Paint bg;
  bg.SetAntiAlias(true);
  bg.SetColor(skity::ColorSetARGB(90, 30, 60, 120));
  canvas->DrawRect(skity::Rect::MakeWH(kW, kH), bg);

  // A grid of small solid rects.
  skity::Paint solid;
  solid.SetAntiAlias(true);
  solid.SetColor(skity::ColorSetARGB(200, 200, 40, 90));
  for (int r = 0; r < 10; r++) {
    for (int c = 0; c < 16; c++) {
      canvas->DrawRect(
          skity::Rect::MakeXYWH(6.f + c * 20.f, 4.f + r * 18.f, 7.f, 6.f),
          solid);
    }
  }

  // Small gradient rects.
  const skity::Vec4 colors[] = {
      skity::Vec4{0.9f, 0.2f, 0.3f, 1.f},
      skity::Vec4{0.2f, 0.9f, 0.4f, 0.7f},
      skity::Vec4{0.3f, 0.3f, 0.9f, 1.f},
  };
  skity::Paint gradient;
  gradient.SetAntiAlias(true);
  skity::Point pts[] = {{0.f, 0.f, 0.f, 1.f}, {1.f, 1.f, 0.f, 1.f}};
  gradient.SetShader(skity::Shader::MakeLinear(pts, colors, nullptr, 3,
                                               skity::TileMode::kClamp, 0));
  for (int i = 0; i < 12; i++) {
    skity::Rect rect = skity::Rect::MakeXYWH(20.f + i * 24.f, 190.f, 14.f, 30.f);
    skity::Point local[] = {
        {rect.Left(), rect.Top(), 0.f, 1.f},
        {rect.Right(), rect.Bottom(), 0.f, 1.f},
    };
    gradient.SetShader(skity::Shader::MakeLinear(
        local, colors, nullptr, 3, skity::TileMode::kClamp, 0));
    canvas->DrawRect(rect, gradient);
  }

  // A small image draw (pixmap shader task).
  skity::Bitmap tile(8, 8, skity::AlphaType::kPremul_AlphaType);
  for (uint32_t y = 0; y < tile.Height(); y++) {
    for (uint32_t x = 0; x < tile.Width(); x++) {
      tile.SetPixel(x, y, skity::ColorSetARGB(255, (x * 32) & 0xFF,
                                              (y * 32) & 0xFF, 160));
    }
  }
  auto image = skity::Image::MakeImage(tile.GetPixmap());
  skity::Paint image_paint;
  image_paint.SetAntiAlias(true);
  canvas->DrawImage(image, skity::Rect::MakeXYWH(240.f, 120.f, 48.f, 48.f),
                    &image_paint);

  // Gradient-filled text: the glyph mask path is ineligible, so the run
  // flushes and goes through the per-glyph path pipeline.
  auto typeface = skity::Typeface::GetDefaultTypeface();
  if (typeface) {
    skity::Paint text_paint;
    text_paint.SetAntiAlias(true);
    text_paint.SetTypeface(typeface);
    text_paint.SetTextSize(20.f);
    skity::Point text_pts[] = {{10.f, 0.f, 0.f, 1.f}, {300.f, 0.f, 0.f, 1.f}};
    text_paint.SetShader(skity::Shader::MakeLinear(
        text_pts, colors, nullptr, 3, skity::TileMode::kClamp, 0));
    auto blob = skity::TextBlobBuilder().BuildTextBlob("skity DL", text_paint);
    if (blob) {
      canvas->DrawTextBlob(blob.get(), 10.f, 160.f, text_paint);
    }
  }

  return recorder.FinishRecording();
}

void SceneMixedFrame(skity::Canvas* canvas) {
  auto display_list = BuildMixedFrame();
  display_list->Draw(canvas);
}

void SceneOverlappingTranslucent(skity::Canvas* canvas) {
  skity::Paint paint;
  paint.SetAntiAlias(true);
  paint.SetColor(skity::ColorSetARGB(100, 220, 60, 60));
  skity::Path a;
  a.MoveTo(20.f, 200.f);
  a.LineTo(160.f, 220.f);
  a.LineTo(90.f, 20.f);
  a.Close();
  canvas->DrawPath(a, paint);
  // Overlaps a: forces a flush boundary between the two captures.
  paint.SetColor(skity::ColorSetARGB(100, 60, 220, 60));
  skity::Path b;
  b.MoveTo(60.f, 210.f);
  b.LineTo(210.f, 40.f);
  b.LineTo(220.f, 220.f);
  b.Close();
  canvas->DrawPath(b, paint);
  // Overlaps both.
  paint.SetColor(skity::ColorSetARGB(100, 60, 60, 220));
  skity::Path c;
  c.AddCircle(130.f, 120.f, 80.f);
  canvas->DrawPath(c, paint);
  // Small draws after the big overlapping trio: the last flush boundary.
  paint.SetColor(skity::ColorSetARGB(220, 250, 240, 40));
  for (int i = 0; i < 12; i++) {
    canvas->DrawRect(
        skity::Rect::MakeXYWH(228.f + (i % 3) * 30.f, 20.f + i * 18.f, 6.f,
                              5.f),
        paint);
  }
}

void SceneSaveLayerInsideList(skity::Canvas* canvas) {
  skity::Paint paint;
  paint.SetAntiAlias(true);
  paint.SetColor(skity::ColorSetARGB(200, 200, 40, 90));
  // Captured before the layer.
  for (int i = 0; i < 8; i++) {
    canvas->DrawRect(
        skity::Rect::MakeXYWH(10.f + i * 38.f, 10.f, 7.f, 6.f), paint);
  }
  // A translucent layer: content lands in the layer bitmap, the composite
  // blit is itself a capture candidate.
  skity::Paint layer_paint;
  layer_paint.SetAlphaF(0.6f);
  const int save = canvas->Save();
  canvas->SaveLayer(skity::Rect::MakeXYWH(40.f, 60.f, 200.f, 140.f),
                    layer_paint);
  skity::Path blob_path;
  blob_path.AddCircle(110.f, 110.f, 50.f);
  canvas->DrawPath(blob_path, paint);
  paint.SetColor(skity::ColorSetARGB(200, 40, 90, 200));
  for (int i = 0; i < 6; i++) {
    canvas->DrawRect(
        skity::Rect::MakeXYWH(60.f + i * 24.f, 130.f + i * 4.f, 8.f, 8.f),
        paint);
  }
  canvas->RestoreToCount(save);
  // Captured after the composite blit.
  paint.SetColor(skity::ColorSetARGB(220, 250, 240, 40));
  for (int i = 0; i < 8; i++) {
    canvas->DrawRect(
        skity::Rect::MakeXYWH(10.f + i * 38.f, 218.f, 7.f, 6.f), paint);
  }
}

void SceneClipChangesInsideList(skity::Canvas* canvas) {
  skity::Paint paint;
  paint.SetAntiAlias(true);
  paint.SetColor(skity::ColorSetARGB(200, 200, 40, 90));
  // A fractional clip builds a run-encoded RasterClip: the captured tasks
  // of this scope must compose it per row exactly like immediate blending.
  canvas->Save();
  canvas->ClipRect(skity::Rect::MakeXYWH(30.5f, 20.25f, 180.f, 90.f));
  for (int i = 0; i < 10; i++) {
    canvas->DrawRect(
        skity::Rect::MakeXYWH(20.f + i * 28.f, 15.f, 9.f, 80.f), paint);
  }
  canvas->Restore();
  // A path clip: same, with a non-rect clip shape.
  canvas->Save();
  skity::Path clip_path;
  clip_path.AddCircle(160.f, 160.f, 70.f);
  canvas->ClipPath(clip_path);
  skity::Path blob_path;
  blob_path.AddCircle(160.f, 160.f, 65.f);
  canvas->DrawPath(blob_path, paint);
  canvas->Restore();
  // Text under a run-encoded clip exercises staged clip rows in the
  // deferred glyph tasks.
  canvas->Save();
  canvas->ClipRect(skity::Rect::MakeXYWH(20.5f, 200.75f, 280.f, 30.f));
  auto typeface = skity::Typeface::GetDefaultTypeface();
  if (typeface) {
    skity::Paint text_paint;
    text_paint.SetAntiAlias(true);
    text_paint.SetTypeface(typeface);
    text_paint.SetTextSize(18.f);
    text_paint.SetColor(skity::Color_BLACK);
    auto blob =
        skity::TextBlobBuilder().BuildTextBlob("clipped glyphs", text_paint);
    if (blob) {
      canvas->DrawTextBlob(blob.get(), 24.f, 222.f, text_paint);
    }
  }
  canvas->Restore();
}

std::unique_ptr<skity::DisplayList> BuildTextAndShapesList() {
  skity::PictureRecorder recorder;
  skity::DisplayListBuildOptions options;
  options.build_rtree = true;
  recorder.BeginRecording(skity::Rect::MakeWH(kW, kH), options);
  auto canvas = recorder.GetRecordingCanvas();

  auto typeface = skity::Typeface::GetDefaultTypeface();
  EXPECT_TRUE(typeface) << "glyph-mask task coverage requires a typeface";
  if (!typeface) {
    return nullptr;
  }
  skity::Paint text_paint;
  text_paint.SetAntiAlias(true);
  text_paint.SetTypeface(typeface);
  text_paint.SetTextSize(22.f);
  text_paint.SetColor(skity::Color_BLACK);
  auto blob = skity::TextBlobBuilder().BuildTextBlob(
      "glyph batches over shapes", text_paint);
  EXPECT_TRUE(blob);
  if (!blob) {
    return nullptr;
  }
  canvas->DrawTextBlob(blob.get(), 8.f, 40.f, text_paint);

  // Shapes overlapping the text ink: glyph tasks flush against them.
  skity::Paint paint;
  paint.SetAntiAlias(true);
  paint.SetColor(skity::ColorSetARGB(120, 40, 200, 120));
  canvas->DrawRect(skity::Rect::MakeXYWH(60.f, 20.f, 90.f, 30.f), paint);
  canvas->DrawRect(skity::Rect::MakeXYWH(150.f, 20.f, 90.f, 30.f), paint);

  // A second text run and more shapes after it.
  canvas->DrawTextBlob(blob.get(), 8.f, 90.f, text_paint);
  paint.SetColor(skity::ColorSetARGB(200, 200, 40, 90));
  for (int i = 0; i < 10; i++) {
    canvas->DrawRect(
        skity::Rect::MakeXYWH(12.f + i * 30.f, 110.f + i * 12.f, 6.f, 5.f),
        paint);
  }
  return recorder.FinishRecording();
}

void SceneTextAndShapes(skity::Canvas* canvas) {
  auto display_list = BuildTextAndShapesList();
  ASSERT_TRUE(display_list);
  display_list->Draw(canvas);
}

}  // namespace

TEST(SWDisplayListBatch, ManySmallRectsMatchesImmediateAndSerial) {
  CompareThreeWays(SceneManySmallRects, "many small rects");
}

TEST(SWDisplayListBatch, MixedFrameMatchesImmediateAndSerial) {
  CompareThreeWays(SceneMixedFrame, "mixed frame");
}

TEST(SWDisplayListBatch, OverlappingTranslucentDrawsMatch) {
  CompareThreeWays(SceneOverlappingTranslucent, "overlapping translucent");
}

TEST(SWDisplayListBatch, SaveLayerInsideListMatches) {
  CompareThreeWays(SceneSaveLayerInsideList, "save layer inside list");
}

TEST(SWDisplayListBatch, ClipChangesInsideListMatch) {
  CompareThreeWays(SceneClipChangesInsideList, "clip changes inside list");
}

TEST(SWDisplayListBatch, TextRunsMatch) {
  CompareThreeWays(SceneTextAndShapes, "text and shapes");
}

TEST(SWDisplayListBatch, CullRectReplayMatches) {
  auto display_list = BuildSmallRectList();
  const skity::Rect cull = skity::Rect::MakeXYWH(60.f, 40.f, 120.f, 100.f);

  skity::Bitmap serial(kW, kH, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap parallel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  {
    ParallelSwitchScope scope(false);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(&serial);
    display_list->Draw(canvas.get(), cull);
  }
  {
    ParallelSwitchScope scope(true);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(&parallel);
    display_list->Draw(canvas.get(), cull);
  }
  for (uint32_t y = 0; y < kH; y++) {
    for (uint32_t x = 0; x < kW; x++) {
      const uint32_t sp = serial.GetPixel(x, y);
      const uint32_t dp = parallel.GetPixel(x, y);
      EXPECT_LE(MaxChannelDiff(sp, dp), 0u)
          << "cull replay mismatch at (" << x << ", " << y << ")";
    }
  }
  EXPECT_GT(PaintedPixels(parallel), 0L);
}

TEST(SWDisplayListBatch, GatesKeepBatchOutputIdentical) {
  auto display_list = BuildTextAndShapesList();

  skity::Bitmap reference(kW, kH, skity::AlphaType::kPremul_AlphaType);
  {
    ParallelSwitchScope scope(false);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(&reference);
    display_list->Draw(canvas.get());
  }

  // The batch flush runs serially when the executor is unavailable or the
  // aggregate admission fails; output must be identical in every case.
  const struct {
    const char* what;
    bool parallel;
    uint32_t threads;
    uint32_t min_area;
  } cases[] = {
      {"parallel disabled", false, 8, 4096},
      {"single thread", true, 1, 4096},
      {"aggregate below admission", true, 8, 1u << 28},
  };
  for (const auto& c : cases) {
    skity::Bitmap bitmap(kW, kH, skity::AlphaType::kPremul_AlphaType);
    {
      ParallelSwitchScope scope(c.parallel);
      skity::SWContext::Get()->SetThreadCount(c.threads);
      const uint32_t previous_area =
          skity::SWContext::Get()->MinParallelDrawArea();
      skity::SWContext::Get()->SetMinParallelDrawArea(c.min_area);
      auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
      display_list->Draw(canvas.get());
      skity::SWContext::Get()->SetMinParallelDrawArea(previous_area);
    }
    for (uint32_t y = 0; y < kH; y++) {
      for (uint32_t x = 0; x < kW; x++) {
        const uint32_t sp = reference.GetPixel(x, y);
        const uint32_t dp = bitmap.GetPixel(x, y);
        EXPECT_LE(MaxChannelDiff(sp, dp), 0u)
            << c.what << " mismatch at (" << x << ", " << y << ")";
      }
    }
  }
}
