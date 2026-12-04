// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#include <skity/graphic/bitmap.hpp>
#include <skity/graphic/image.hpp>
#include <skity/graphic/sampling_options.hpp>
#include <skity/io/pixmap.hpp>
#include <skity/render/canvas.hpp>

#include "src/geometry/geometry.hpp"
#include "src/graphic/bitmap_sampler.hpp"
#include "src/graphic/color_priv.hpp"
#include "src/render/sw/sw_mipmap_chain.hpp"

namespace {

// Dense 2px-cell checkerboard: minifying it without mips produces moire.
std::shared_ptr<skity::Pixmap> MakeCheckerPixmap(uint32_t size) {
  auto pixmap = std::make_shared<skity::Pixmap>(
      size, size, skity::AlphaType::kPremul_AlphaType, skity::ColorType::kRGBA);
  uint8_t* bytes = static_cast<uint8_t*>(pixmap->WritableAddr());
  for (uint32_t y = 0; y < size; y++) {
    for (uint32_t x = 0; x < size; x++) {
      const bool red = ((x / 2) + (y / 2)) % 2 == 0;
      uint8_t* px = bytes + (static_cast<size_t>(y) * size + x) * 4;
      px[0] = red ? 255 : 0;  // R
      px[1] = 0;              // G
      px[2] = red ? 0 : 255;  // B
      px[3] = 255;            // A
    }
  }
  return pixmap;
}

std::shared_ptr<skity::Pixmap> MakeGradientPixmap(uint32_t w, uint32_t h) {
  auto pixmap = std::make_shared<skity::Pixmap>(
      w, h, skity::AlphaType::kPremul_AlphaType, skity::ColorType::kRGBA);
  uint8_t* bytes = static_cast<uint8_t*>(pixmap->WritableAddr());
  for (uint32_t y = 0; y < h; y++) {
    for (uint32_t x = 0; x < w; x++) {
      uint8_t* px = bytes + (static_cast<size_t>(y) * w + x) * 4;
      px[0] = static_cast<uint8_t>((x * 7) & 0xff);
      px[1] = static_cast<uint8_t>((y * 13) & 0xff);
      px[2] = static_cast<uint8_t>(((x + y) * 3) & 0xff);
      px[3] = static_cast<uint8_t>(((x * 5 + y * 11) % 155) + 100);
    }
  }
  return pixmap;
}

// Renders one image draw at an exact scale and returns the surface words.
std::vector<uint32_t> DrawToWords(
    int32_t canvas_w, int32_t canvas_h, const std::shared_ptr<skity::Image>& image,
    const skity::Rect& dst, const skity::SamplingOptions& sampling) {
  skity::Bitmap bitmap(static_cast<uint32_t>(canvas_w),
                       static_cast<uint32_t>(canvas_h),
                       skity::AlphaType::kPremul_AlphaType);
  auto canvas = skity::Canvas::MakeSoftwareCanvas(&bitmap);
  canvas->DrawImage(image, dst, sampling, nullptr);
  const uint32_t* words =
      reinterpret_cast<const uint32_t*>(bitmap.GetPixelAddr());
  return std::vector<uint32_t>(words, words + static_cast<size_t>(canvas_w) *
                                                      canvas_h);
}

size_t CountDifferingPixels(const std::vector<uint32_t>& a,
                            const std::vector<uint32_t>& b) {
  size_t diff = 0;
  for (size_t i = 0; i < a.size() && i < b.size(); i++) {
    if (a[i] != b[i]) {
      diff++;
    }
  }
  return diff;
}

skity::Color PixmapGetPixel(const skity::Pixmap& pixmap, uint32_t x,
                            uint32_t y) {
  const uint8_t* p = pixmap.Addr8(x, y);
  return pixmap.GetColorType() == skity::ColorType::kBGRA
             ? skity::ColorSetARGB(p[3], p[2], p[1], p[0])
             : skity::ColorSetARGB(p[3], p[0], p[1], p[2]);
}

}  // namespace

TEST(SWMipmap, MaxLevelFormula) {
  EXPECT_EQ(skity::SWMipmapMaxLevel(1, 1), 1u);
  EXPECT_EQ(skity::SWMipmapMaxLevel(2, 1), 2u);
  EXPECT_EQ(skity::SWMipmapMaxLevel(64, 64), 7u);
  EXPECT_EQ(skity::SWMipmapMaxLevel(65, 8), 7u);  // 65 -> 32 -> ... -> 1
  EXPECT_EQ(skity::SWMipmapMaxLevel(129, 8), 8u);
  EXPECT_EQ(skity::SWMipmapMaxLevel(8, 129), 8u);
}

TEST(SWMipmap, ChainSupportedGate) {
  auto rgba = std::make_shared<skity::Pixmap>(
      8, 8, skity::AlphaType::kPremul_AlphaType, skity::ColorType::kRGBA);
  auto bgra = std::make_shared<skity::Pixmap>(
      8, 8, skity::AlphaType::kOpaque_AlphaType, skity::ColorType::kBGRA);
  auto unpremul = std::make_shared<skity::Pixmap>(
      8, 8, skity::AlphaType::kUnpremul_AlphaType, skity::ColorType::kRGBA);
  auto rgb565 = std::make_shared<skity::Pixmap>(
      8, 8, skity::AlphaType::kPremul_AlphaType, skity::ColorType::kRGB565);
  auto tiny = std::make_shared<skity::Pixmap>(
      1, 1, skity::AlphaType::kPremul_AlphaType, skity::ColorType::kRGBA);
  EXPECT_TRUE(skity::SWMipmapChainSupported(*rgba));
  EXPECT_TRUE(skity::SWMipmapChainSupported(*bgra));
  EXPECT_FALSE(skity::SWMipmapChainSupported(*unpremul));
  EXPECT_FALSE(skity::SWMipmapChainSupported(*rgb565));
  EXPECT_FALSE(skity::SWMipmapChainSupported(*tiny));
}

TEST(SWMipmap, BoxGeneratorValues) {
  // 4x4 with hand-computable 2x2 blocks: level 1 averages each block,
  // level 2 averages level 1's 2x1 (clamped) cells.
  skity::Bitmap bmp(4, 4, skity::AlphaType::kPremul_AlphaType,
                    skity::ColorType::kRGBA);
  bmp.SetPixel(0, 0, skity::ColorSetARGB(255, 255, 0, 0));
  bmp.SetPixel(1, 0, skity::ColorSetARGB(255, 100, 0, 0));
  bmp.SetPixel(0, 1, skity::ColorSetARGB(255, 200, 0, 0));
  bmp.SetPixel(1, 1, skity::ColorSetARGB(255, 0, 0, 0));
  bmp.SetPixel(2, 2, skity::ColorSetARGB(255, 10, 20, 30));
  bmp.SetPixel(3, 2, skity::ColorSetARGB(255, 30, 40, 50));
  bmp.SetPixel(2, 3, skity::ColorSetARGB(255, 50, 60, 70));
  bmp.SetPixel(3, 3, skity::ColorSetARGB(255, 70, 80, 90));
  skity::SWMipmapCache::Get()->Clear();
  auto chain = skity::SWMipmapCache::Get()->Acquire(bmp.GetPixmap());
  ASSERT_TRUE(chain != nullptr);
  ASSERT_EQ(chain->levels.size(), 3u);  // 4x4 -> 2x2 -> 1x1
  EXPECT_EQ(chain->levels[1]->Width(), 2u);
  EXPECT_EQ(chain->levels[1]->Height(), 2u);
  EXPECT_EQ(chain->levels[2]->Width(), 1u);
  EXPECT_EQ(chain->levels[2]->Height(), 1u);
  // Block (0,0): R = (255+100+200+0+2)>>2 = 139, A stays 255.
  EXPECT_EQ(PixmapGetPixel(*chain->levels[1], 0, 0),
            skity::ColorSetARGB(255, 139, 0, 0));
  // Block (1,1): ((10+30+50+70)+2)>>2 = 40, G 50, B 60.
  EXPECT_EQ(PixmapGetPixel(*chain->levels[1], 1, 1),
            skity::ColorSetARGB(255, 40, 50, 60));
  // Level 2 averages level 1's four cells (the 2x2 taps clamp nowhere):
  // A = (255+0+0+255+2)>>2 = 128, R = (139+0+0+40+2)>>2 = 45,
  // G = (0+0+0+50+2)>>2 = 13, B = (0+0+0+60+2)>>2 = 15.
  EXPECT_EQ(PixmapGetPixel(*chain->levels[2], 0, 0),
            skity::ColorSetARGB(128, 45, 13, 15));

  // Odd edge: 5x3 -> 2x1 - the odd column (x=4) and row (y=2) drop, like
  // the driver generators.
  skity::Bitmap odd(5, 3, skity::AlphaType::kPremul_AlphaType,
                    skity::ColorType::kRGBA);
  for (uint32_t y = 0; y < 3; y++) {
    for (uint32_t x = 0; x < 5; x++) {
      odd.SetPixel(x, y, skity::ColorSetARGB(255, x * 50, y * 80, 7));
    }
  }
  auto odd_chain = skity::SWMipmapCache::Get()->Acquire(odd.GetPixmap());
  ASSERT_TRUE(odd_chain != nullptr);
  ASSERT_EQ(odd_chain->levels[1]->Width(), 2u);
  ASSERT_EQ(odd_chain->levels[1]->Height(), 1u);
  // (0,0) taps x 0,1 / y 0,1: R = (0+50+0+50+2)>>2 = 25,
  // G = (0+0+80+80+2)>>2 = 40.
  EXPECT_EQ(PixmapGetPixel(*odd_chain->levels[1], 0, 0),
            skity::ColorSetARGB(255, 25, 40, 7));
  // (1,0) taps x 2,3 / y 0,1: R = (100+150+100+150+2)>>2 = 125.
  EXPECT_EQ(PixmapGetPixel(*odd_chain->levels[1], 1, 0),
            skity::ColorSetARGB(255, 125, 40, 7));
  skity::SWMipmapCache::Get()->Clear();
}

TEST(SWMipmap, CacheReuseAndInvalidation) {
  skity::SWMipmapCache::Get()->Clear();
  auto pixmap = MakeGradientPixmap(16, 16);
  auto first = skity::SWMipmapCache::Get()->Acquire(pixmap);
  ASSERT_TRUE(first != nullptr);
  EXPECT_EQ(skity::SWMipmapCache::Get()->EntryCountForTest(), 1u);
  auto second = skity::SWMipmapCache::Get()->Acquire(pixmap);
  EXPECT_EQ(first.get(), second.get());
  EXPECT_EQ(skity::SWMipmapCache::Get()->EntryCountForTest(), 1u);

  // Mutated pixels answer a new generation id: a fresh chain, no stale reuse.
  pixmap->NotifyPixelsChanged();
  auto rebuilt = skity::SWMipmapCache::Get()->Acquire(pixmap);
  EXPECT_NE(first.get(), rebuilt.get());
  EXPECT_EQ(skity::SWMipmapCache::Get()->EntryCountForTest(), 2u);

  // Unsupported pixmaps never enter the cache.
  auto unpremul = std::make_shared<skity::Pixmap>(
      16, 16, skity::AlphaType::kUnpremul_AlphaType, skity::ColorType::kRGBA);
  EXPECT_TRUE(skity::SWMipmapCache::Get()->Acquire(unpremul) == nullptr);
  EXPECT_EQ(skity::SWMipmapCache::Get()->EntryCountForTest(), 2u);

  skity::SWMipmapCache::Get()->Clear();
  EXPECT_EQ(skity::SWMipmapCache::Get()->EntryCountForTest(), 0u);
}

TEST(SWMipmap, LodSelection) {
  using skity::MipmapMode;
  const uint32_t w = 64;
  const uint32_t h = 64;
  const uint32_t max_level = 7;
  // 4x minification: device = local * 0.25, so points_to_unit = Scale(4/w).
  const skity::Matrix min4 = skity::Matrix::Scale(4.f / w, 4.f / h);
  auto lod = skity::SWMipmapSelectLevels(min4, w, h, MipmapMode::kNearest,
                                         max_level);
  EXPECT_EQ(lod.level, 2u);
  EXPECT_FALSE(lod.trilinear);

  // 6x minification nearest: log2(6) = 2.585 -> round -> 3.
  const skity::Matrix min6 = skity::Matrix::Scale(6.f / w, 6.f / h);
  lod = skity::SWMipmapSelectLevels(min6, w, h, MipmapMode::kNearest, max_level);
  EXPECT_EQ(lod.level, 3u);

  // 6x linear: floor(2.585) = 2, fraction 0.585, second level 3.
  lod = skity::SWMipmapSelectLevels(min6, w, h, MipmapMode::kLinear, max_level);
  EXPECT_EQ(lod.level, 2u);
  EXPECT_EQ(lod.second_level, 3u);
  EXPECT_TRUE(lod.trilinear);
  EXPECT_NEAR(lod.fraction, 0.585f, 0.01f);

  // Chain top clamp: a 256x minify clamps to the last level pair.
  const skity::Matrix min256 = skity::Matrix::Scale(256.f / w, 256.f / h);
  lod = skity::SWMipmapSelectLevels(min256, w, h, MipmapMode::kNearest,
                                    max_level);
  EXPECT_EQ(lod.level, 6u);
  lod = skity::SWMipmapSelectLevels(min256, w, h, MipmapMode::kLinear,
                                    max_level);
  EXPECT_EQ(lod.level, 5u);
  EXPECT_EQ(lod.second_level, 6u);
  EXPECT_FLOAT_EQ(lod.fraction, 1.f);

  // Magnification and 1:1 stay on the base level.
  const skity::Matrix mag2 = skity::Matrix::Scale(0.5f / w, 0.5f / h);
  lod = skity::SWMipmapSelectLevels(mag2, w, h, MipmapMode::kLinear, max_level);
  EXPECT_EQ(lod.level, 0u);
  EXPECT_FALSE(lod.trilinear);
  const skity::Matrix identity = skity::Matrix::Scale(1.f / w, 1.f / h);
  lod = skity::SWMipmapSelectLevels(identity, w, h, MipmapMode::kNearest,
                                    max_level);
  EXPECT_EQ(lod.level, 0u);

  // kNone never leaves the base level, and rotation+skew footprints use the
  // larger axis: a 45deg rotation of the 4x-minify footprint keeps both
  // axis gradients at 4.
  lod = skity::SWMipmapSelectLevels(min4, w, h, MipmapMode::kNone, max_level);
  EXPECT_EQ(lod.level, 0u);
  skity::Matrix rot = skity::Matrix::RotateDeg(45.f) *
                      skity::Matrix::Scale(4.f / w, 4.f / h);
  lod = skity::SWMipmapSelectLevels(rot, w, h, MipmapMode::kNearest, max_level);
  EXPECT_EQ(lod.level, 2u);
}

TEST(SWMipmap, MakeMipmappedImageFlag) {
  auto pixmap = MakeCheckerPixmap(8);
  EXPECT_FALSE(skity::Image::MakeImage(pixmap)->IsMipmapped());
  EXPECT_TRUE(skity::Image::MakeMipmappedImage(pixmap)->IsMipmapped());
  // A plain hardware image stays unflagged at the Image level.
  EXPECT_FALSE(skity::Image::MakeImage(pixmap, nullptr)->IsMipmapped());
}

TEST(SWMipmap, CanvasNearestPickDiffersFromBaseAndStaysPutWithoutFlag) {
  constexpr int32_t kDst = 16;
  auto checker = MakeCheckerPixmap(64);
  const skity::Rect dst = skity::Rect::MakeWH(kDst, kDst);
  const skity::SamplingOptions bilinear{skity::FilterMode::kLinear,
                                        skity::MipmapMode::kNone};
  const skity::SamplingOptions bilinear_mip{skity::FilterMode::kLinear,
                                            skity::MipmapMode::kNearest};

  // Without the opt-in flag, kNearest mip requests render the base level
  // bit-for-bit (the memory cost stays explicit).
  const auto plain_base = DrawToWords(kDst, kDst,
                                       skity::Image::MakeImage(checker), dst,
                                       bilinear_mip);
  const auto plain_none = DrawToWords(kDst, kDst,
                                       skity::Image::MakeImage(checker), dst,
                                       bilinear);
  EXPECT_EQ(CountDifferingPixels(plain_base, plain_none), 0u);

  // With the flag, the minified draw samples a smaller level: the moire
  // pattern of the base-level minification must change.
  const auto mipped = DrawToWords(kDst, kDst,
                                  skity::Image::MakeMipmappedImage(checker),
                                  dst, bilinear_mip);
  const auto base = DrawToWords(kDst, kDst,
                                skity::Image::MakeMipmappedImage(checker), dst,
                                bilinear);
  EXPECT_GT(CountDifferingPixels(mipped, base), 0u);

  // Magnification never leaves the base level, flag or not.
  const auto mag_mip = DrawToWords(
      128, 128, skity::Image::MakeMipmappedImage(checker),
      skity::Rect::MakeWH(128, 128), bilinear_mip);
  const auto mag_none = DrawToWords(
      128, 128, skity::Image::MakeMipmappedImage(checker),
      skity::Rect::MakeWH(128, 128), bilinear);
  EXPECT_EQ(CountDifferingPixels(mag_mip, mag_none), 0u);
}

TEST(SWMipmap, TrilinearMatchesManualTwoLevelBlend) {
  // 8x8 drawn into 3x3: log2(8/3) = 1.415 -> level 1 blended with level 2
  // (fraction 0.415), both fetched with the draw's bilinear filter.
  constexpr int32_t kSrc = 8;
  constexpr int32_t kDst = 3;
  skity::SWMipmapCache::Get()->Clear();
  auto pixmap = MakeGradientPixmap(kSrc, kSrc);
  const skity::SamplingOptions sampling{skity::FilterMode::kLinear,
                                        skity::MipmapMode::kLinear};
  const auto rendered = DrawToWords(kDst, kDst,
                                    skity::Image::MakeMipmappedImage(pixmap),
                                    skity::Rect::MakeWH(kDst, kDst), sampling);

  // Manual reference: resolve the pair, fetch both levels through the real
  // samplers at each pixel center, and blend with the same WeightedSum the
  // brush applies (premul domain; SrcOver onto transparent = the color).
  // The points_to_unit chain mirrors OnDrawImageRect + MakeBrushDescriptor
  // so the LOD arithmetic lands on the identical floats.
  skity::Matrix local_matrix = skity::Matrix::Translate(0.f, 0.f) *
                               skity::Matrix::Scale(
                                   static_cast<float>(kDst) / kSrc,
                                   static_cast<float>(kDst) / kSrc);
  skity::Matrix inverse;
  local_matrix.Invert(&inverse);
  const skity::Matrix points_to_unit =
      skity::Matrix::Scale(1.f / kSrc, 1.f / kSrc) * inverse;
  const auto selection = skity::ResolveSWImageMipmap(
      pixmap, /*image_mipmapped=*/true, sampling, points_to_unit);
  ASSERT_TRUE(selection.level != nullptr);
  ASSERT_TRUE(selection.second_level != nullptr);
  EXPECT_GT(selection.fraction, 0.f);
  skity::Bitmap level1(selection.level);
  skity::Bitmap level2(selection.second_level);
  skity::BitmapSampler sampler1(level1, sampling, skity::TileMode::kClamp,
                                skity::TileMode::kClamp);
  skity::BitmapSampler sampler2(level2, sampling, skity::TileMode::kClamp,
                                skity::TileMode::kClamp);
  const auto weight = static_cast<uint32_t>(selection.fraction * 255.f + 0.5f);
  for (int32_t y = 0; y < kDst; y++) {
    for (int32_t x = 0; x < kDst; x++) {
      // Same float expression the scalar brush runs (MapPoint over the
      // device pixel center), so the bilinear weights land bit-identical.
      const skity::Vec2 uv{
          (x + 0.5f) * points_to_unit.GetScaleX() +
              (y + 0.5f) * points_to_unit.GetSkewX() +
              points_to_unit.GetTranslateX(),
          (x + 0.5f) * points_to_unit.GetSkewY() +
              (y + 0.5f) * points_to_unit.GetScaleY() +
              points_to_unit.GetTranslateY()};
      const skity::Color c1 = sampler1.GetColor(uv);
      const skity::Color c2 = sampler2.GetColor(uv);
      const skity::Color expect =
          skity::PMColorWeightedSum(c1, 255u - weight, c2, weight);
      EXPECT_EQ(rendered[y * kDst + x], skity::PMColorSwapRB(expect))
          << "pixel " << x << "," << y;
    }
  }
  skity::SWMipmapCache::Get()->Clear();
}
