// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_RENDER_SW_SW_RENDER_TARGET_HPP
#define SRC_RENDER_SW_SW_RENDER_TARGET_HPP

#include <skity/graphic/bitmap.hpp>
#include <skity/graphic/blend_mode.hpp>
#include <skity/macros.hpp>

namespace skity {

class SWRenderTarget {
 public:
  explicit SWRenderTarget(Bitmap* bitmap)
      : bitmap_(bitmap),
        pixel_addr_(bitmap && !bitmap->read_only_ ? bitmap->GetPixelAddr()
                                                  : nullptr) {}

  static bool IsWritable(const Bitmap* bitmap) {
    return bitmap != nullptr && !bitmap->read_only_;
  }

  // blend pixel with premultiplied color
  void BlendPixel(uint32_t x, uint32_t y, Color color,
                  BlendMode blend = BlendMode::kDefault,
                  uint8_t coverage = 255);

  void BlendPixel(uint32_t x, uint32_t y, Color4f color,
                  BlendMode blend = BlendMode::kDefault);

  void BlendPixelH(uint32_t x, uint32_t y, const PMColor* pm_colors,
                   uint32_t len, BlendMode blend = BlendMode::kDefault,
                   uint8_t coverage = 255);

  void BlendPixelH(uint32_t x, uint32_t y, PMColor pm_color, uint32_t len,
                   BlendMode blend = BlendMode::kDefault,
                   uint8_t coverage = 255);

 private:
  bool FastBlend(uint32_t x, uint32_t y, Color color, BlendMode blend);

  Bitmap* bitmap_;
  uint8_t* pixel_addr_;
};

// Scalar glyph-mask blend: the mask byte is the write-side coverage and the
// global alpha is the color-level opacity - kSrcOver keeps the folded fast
// form (algebraically identical), every other mode blends at full source
// then interpolates the result with the destination. The accelerated
// BlendMaskRect must match it; the rect must already be clipped to the
// surface, and the surface must be premul ColorType::kRGBA or kBGRA (the
// caller gates eligibility; dst_bgra selects the memory word order).
void BlendGlyphMaskRect(const uint8_t* mask, size_t mask_stride, int32_t x,
                        int32_t y, int32_t width, int32_t height,
                        uint8_t* dst_base, size_t row_bytes, int32_t dst_width,
                        int32_t dst_height, PMColor src_pm,
                        uint8_t global_alpha, BlendMode blend,
                        bool dst_bgra = false);

}  // namespace skity

#endif  // SRC_RENDER_SW_SW_RENDER_TARGET_HPP
