// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_RENDER_SW_SW_MIPMAP_CHAIN_HPP
#define SRC_RENDER_SW_SW_MIPMAP_CHAIN_HPP

#include <cstddef>
#include <memory>
#include <vector>

#include <skity/geometry/matrix.hpp>
#include <skity/graphic/sampling_options.hpp>
#include <skity/io/pixmap.hpp>

namespace skity {

// CPU mipmap chain of one pixmap, built and cached by the software renderer
// for MakeMipmappedImage images. levels[0] is the base pixmap itself and
// levels[i] (i >= 1) is the i-th 2x2 box downscale - the same filter family
// GL (glGenerateMipmap) and Metal (generateMipmapsForTexture) drivers use,
// keeping the CPU and GPU chains inside the established +/-1~2 cross
// tolerance (Vulkan blits each level with a linear filter instead).
struct SWMipmapChain {
  // Pins the source pixels; levels[0] shares the same pixmap.
  std::shared_ptr<Pixmap> base;
  std::vector<std::shared_ptr<Pixmap>> levels;
};

// Per-draw LOD resolution: level to sample (and for MipmapMode::kLinear the
// next level plus the blend fraction) derived from the device -> unit-uv
// matrix. points_to_unit is affine, so the footprint scale is constant
// across the draw and this runs once per draw, never per pixel.
struct SWMipmapLod {
  uint32_t level = 0;
  uint32_t second_level = 0;
  // Blend weight of second_level: 0 means level alone (nearest pick or an
  // integral LOD); 1 lands fully on second_level.
  float fraction = 0.f;
  bool trilinear = false;
};

// Number of levels of a full chain (1 + floor(log2(max(w, h)))), mirroring
// TextureManager's max_mipmap_level for the GPU chain.
uint32_t SWMipmapMaxLevel(uint32_t width, uint32_t height);

// Whether a chain can be built for this pixmap: 4-byte kRGBA/kBGRA with a
// premul-family alpha type (premul or opaque - averaging straight alpha
// would dim covered texels, and unpremul textures keep the base level).
bool SWMipmapChainSupported(const Pixmap& pixmap);

// Selects the level(s) for a draw. mode kNone, a magnifying transform
// (LOD <= 0) or a degenerate scale always answers the base level.
SWMipmapLod SWMipmapSelectLevels(const Matrix& points_to_unit,
                                 uint32_t base_width, uint32_t base_height,
                                 MipmapMode mode, uint32_t max_level);

// The sampling levels one image draw resolves to: an opt-in mipmapped
// image drawn with a minifying transform swaps the base for a smaller
// level (nearest pick) or a level pair plus blend fraction (trilinear).
// Null members mean "sample the base pixmap unchanged".
struct SWMipmapSelection {
  std::shared_ptr<Pixmap> level;
  std::shared_ptr<Pixmap> second_level;
  float fraction = 0.f;
};

// Resolves the draw's sampling levels: gates on the image's opt-in flag
// and the draw's SamplingOptions.mipmap, acquires (and on first use builds)
// the chain, and picks by the points_to_unit footprint. Never fails - an
// ineligible draw answers all-null (base level).
SWMipmapSelection ResolveSWImageMipmap(
    const std::shared_ptr<Pixmap>& pixmap, bool image_mipmapped,
    const SamplingOptions& sampling, const Matrix& points_to_unit);

// Process-wide chain cache keyed on Pixmap::GetID() (the generation id:
// mutated pixels answer a new id, so a stale entry is never reused). The
// entry pins the base pixmap, so an cached chain never dangles. Byte
// budget bounded, LRU evicted; chains above the budget are built and
// returned uncached (rebuilt on the next draw).
class SWMipmapCache {
 public:
  static SWMipmapCache* Get();

  // Returns the chain for a supported pixmap (levels[0] == pixmap), or
  // nullptr when SWMipmapChainSupported declines - the caller keeps the
  // base level then.
  std::shared_ptr<const SWMipmapChain> Acquire(
      std::shared_ptr<Pixmap> pixmap);

  // Tests only: drop every entry.
  void Clear();

  size_t EntryCountForTest() const;

 private:
  SWMipmapCache();

  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace skity

#endif  // SRC_RENDER_SW_SW_MIPMAP_CHAIN_HPP
