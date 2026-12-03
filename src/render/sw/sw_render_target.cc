// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "src/render/sw/sw_render_target.hpp"

#include "src/graphic/blend_mode_priv.hpp"
#include "src/graphic/color_priv.hpp"

namespace skity {

static bool IsOpaquePixel(const Pixmap& pixmap, const uint8_t* pixels,
                          uint32_t x, uint32_t y) {
  const uint8_t* row = pixels + y * pixmap.RowBytes();
  switch (pixmap.GetColorType()) {
    case ColorType::kRGBA:
    case ColorType::kBGRA:
      return row[static_cast<size_t>(x) * 4 + 3] == 255;
    case ColorType::kA8:
      return row[x] == 255;
    case ColorType::kRGB565:
      return true;
    default:
      return false;
  }
}

void SWRenderTarget::BlendPixel(uint32_t x, uint32_t y, Color src,
                                BlendMode blend, uint8_t coverage) {
  if (!pixel_addr_ || coverage == 0) {
    return;
  }

  if (x >= bitmap_->Width() || y >= bitmap_->Height()) {
    return;
  }

  if (blend == BlendMode::kDstOver &&
      IsOpaquePixel(*bitmap_->GetPixmap(), pixel_addr_, x, y)) {
    return;
  }
  if (coverage == 255 && FastBlend(x, y, src, blend)) {
    return;
  }
  const bool unpremul = bitmap_->GetAlphaType() == kUnpremul_AlphaType;
  Color dst = bitmap_->GetPixel(x, y);
  PMColor dst_pm = unpremul ? ColorToPMColor(dst) : dst;
  PMColor result =
      ApplyCoverage(PorterDuffBlend(src, dst_pm, blend), dst_pm, coverage);
  // A round trip through premultiplied color can lose straight RGB precision.
  if (result == dst_pm) {
    return;
  }
  if (unpremul && result != Color_TRANSPARENT) {
    // Erasing scales the destination alpha and preserves its straight RGB.
    if (blend == BlendMode::kClear || blend == BlendMode::kDstIn ||
        blend == BlendMode::kDstOut) {
      result = ColorSetA(dst, ColorGetA(result));
    } else {
      result = PMColorToColor(result);
    }
  }
  bitmap_->SetPixel(x, y, result);
}

void SWRenderTarget::BlendPixel(uint32_t x, uint32_t y, Color4f color,
                                BlendMode blend) {
  this->BlendPixel(x, y, Color4fToColor(color), blend);
}

// Horizontal blending is deliberately scalar on every architecture in this
// tree: the accelerated lane lives in sw_accel (anchored to the scalar
// semantics of PorterDuffBlend + ApplyCoverage), this one only has to agree
// with it. Coverage interpolates the blended result with the destination -
// see BlendPixel.
void SWRenderTarget::BlendPixelH(uint32_t x, uint32_t y,
                                 const PMColor* pm_colors, uint32_t len,
                                 BlendMode blend, uint8_t coverage) {
  for (uint32_t i = 0; i < len; i++) {
    BlendPixel(x + i, y, pm_colors[i], blend, coverage);
  }
}

void SWRenderTarget::BlendPixelH(uint32_t x, uint32_t y, PMColor pm_color,
                                 uint32_t len, BlendMode blend,
                                 uint8_t coverage) {
  for (uint32_t i = 0; i < len; i++) {
    BlendPixel(x + i, y, pm_color, blend, coverage);
  }
}

bool SWRenderTarget::FastBlend(uint32_t x, uint32_t y, Color color,
                               BlendMode blend) {
  const auto alpha = ColorGetA(color);
  if (blend == BlendMode::kClear ||
      (blend == BlendMode::kDstIn && alpha == 0) ||
      (blend == BlendMode::kDstOut && alpha == 255)) {
    bitmap_->SetPixel(x, y, Color_TRANSPARENT);
    return true;
  }
  if (blend == BlendMode::kSrc ||
      (blend == BlendMode::kSrcOver && alpha == 255)) {
    bitmap_->SetPixel(
        x, y,
        alpha != 255 && bitmap_->GetAlphaType() == kUnpremul_AlphaType
            ? PMColorToColor(color)
            : color);
    return true;
  }
  return blend == BlendMode::kDst ||
         (blend == BlendMode::kSrcOver && alpha == 0) ||
         (blend == BlendMode::kDstIn && alpha == 255) ||
         (blend == BlendMode::kDstOut && alpha == 0);
}

void BlendGlyphMaskRect(const uint8_t* mask, size_t mask_stride, int32_t x,
                        int32_t y, int32_t width, int32_t height,
                        uint8_t* dst_base, size_t row_bytes, int32_t dst_width,
                        int32_t dst_height, PMColor src_pm,
                        uint8_t global_alpha, BlendMode blend, bool dst_bgra) {
  if (mask == nullptr || dst_base == nullptr || width <= 0 || height <= 0) {
    return;
  }
  // Clip to the destination surface, shifting the mask pointer along - the
  // same bounds handling the accelerated BlendMaskRect applies.
  const int32_t x0 = std::max(x, 0);
  const int32_t y0 = std::max(y, 0);
  const int32_t x1 = std::min(x + width, dst_width);
  const int32_t y1 = std::min(y + height, dst_height);
  if (x0 >= x1 || y0 >= y1) {
    return;
  }
  mask +=
      static_cast<size_t>(y0 - y) * mask_stride + static_cast<size_t>(x0 - x);
  const size_t count = static_cast<size_t>(x1 - x0);
  // The blend runs in the 0xAARRGGBB PM domain; kRGBA memory words
  // (0xAABBGGRR) swap at the boundary, kBGRA words (0xAARRGGBB) already are
  // the PM layout. The global alpha is the color-level opacity and the raw
  // mask byte the write-side coverage: every mode blends the opacity-applied
  // source at full coverage and interpolates the result with the
  // destination, so kClear/kPlus/kSrc keep the destination under partial
  // mask exactly like the GPU (and like the SIMD mask kernel's SrcOver
  // lanes).
  const PMColor opacity_src =
      global_alpha == 255
          ? src_pm
          : PMColorMul(src_pm, ColorSetARGB(global_alpha, global_alpha,
                                            global_alpha, global_alpha));
  for (int32_t row = y0; row < y1; row++) {
    uint32_t* dst32 = reinterpret_cast<uint32_t*>(
        dst_base + static_cast<size_t>(row) * row_bytes +
        static_cast<size_t>(x0) * 4);
    const uint8_t* mask_row =
        mask + static_cast<size_t>(row - y0) * mask_stride;
    for (size_t i = 0; i < count; i++) {
      const uint32_t d_pm = dst_bgra ? dst32[i] : PMColorSwapRB(dst32[i]);
      const uint32_t out = ApplyCoverage(
          PorterDuffBlend(opacity_src, d_pm, blend), d_pm, mask_row[i]);
      dst32[i] = dst_bgra ? out : PMColorSwapRB(out);
    }
  }
}

}  // namespace skity
