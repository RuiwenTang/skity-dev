// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "src/render/sw/sw_mipmap_chain.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <list>
#include <mutex>
#include <unordered_map>

#ifdef SKITY_SW_ACCEL
#include <skity/render/sw_context.hpp>

#include "src/render/sw/accel/sw_accel.hpp"
#endif

namespace skity {

namespace {

// Total chain bytes a process may pin; larger chains are still built, just
// not cached (see SWMipmapCache::Acquire). A chain costs 1/3 of the base
// image's bytes on top of the base itself.
constexpr size_t kCacheBudgetBytes = 128ull * 1024 * 1024;

uint32_t MaxLevelOf(size_t size) {
  if (size <= 1) {
    return 1;
  }
  uint32_t levels = 1;
  while (size > 1) {
    size >>= 1;
    levels++;
  }
  return levels;
}

// One 2x2 box-filtered level, per byte channel: the four taps average with
// (sum + 2) >> 2 rounding, odd edges clamp to the last texel (the smaller
// level just drops the overflow row/column, like the driver generators).
// Premul-family pixels (the only supported kind) average per channel in
// their stored word - the layout (kRGBA / kBGRA) never matters because
// every channel runs identical arithmetic.
void BuildNextLevel(const Pixmap& src, Pixmap* dst) {
  const uint32_t src_w = src.Width();
  const uint32_t src_h = src.Height();
  const uint32_t dst_w = dst->Width();
  const uint32_t dst_h = dst->Height();
  const size_t src_row = src.RowBytes();
  const size_t dst_row = dst->RowBytes();
  const uint8_t* src_bytes = static_cast<const uint8_t*>(src.Addr());
  uint8_t* dst_bytes = static_cast<uint8_t*>(dst->WritableAddr());
#ifdef SKITY_SW_ACCEL
  // The kernel is bit-exact with the loop below, so the swap is invisible
  // to the cache, the A/B tests and the goldens.
  if (SWContext::Get()->AccelEnabled() &&
      sw_accel::MipmapBoxLevel(src_bytes, src_row, src_w, src_h, dst_bytes,
                               dst_row, dst_w, dst_h)) {
    return;
  }
#endif
  for (uint32_t y = 0; y < dst_h; y++) {
    const uint32_t y0 = y * 2;
    const uint32_t y1 = std::min(y0 + 1, src_h - 1);
    const uint8_t* row_a = src_bytes + static_cast<size_t>(y0) * src_row;
    const uint8_t* row_b = src_bytes + static_cast<size_t>(y1) * src_row;
    uint8_t* out = dst_bytes + static_cast<size_t>(y) * dst_row;
    for (uint32_t x = 0; x < dst_w; x++) {
      const uint32_t x0 = x * 2;
      const uint32_t x1 = std::min(x0 + 1, src_w - 1);
      for (uint32_t c = 0; c < 4; c++) {
        const uint32_t sum = row_a[static_cast<size_t>(x0) * 4 + c] +
                             row_a[static_cast<size_t>(x1) * 4 + c] +
                             row_b[static_cast<size_t>(x0) * 4 + c] +
                             row_b[static_cast<size_t>(x1) * 4 + c];
        out[x * 4 + c] = static_cast<uint8_t>((sum + 2) >> 2);
      }
    }
  }
}

std::shared_ptr<Pixmap> AllocateLevel(uint32_t width, uint32_t height,
                                      const Pixmap& base) {
  auto level = std::make_shared<Pixmap>(width, height, base.GetAlphaType(),
                                        base.GetColorType());
  // Levels inherit the base's declared space: no conversion happens between
  // levels, and the draw's color-transform gate stays decided by the base.
  level->SetColorInfo(base.GetAlphaType(), base.GetColorType(),
                      base.GetColorSpace());
  return level;
}

size_t ChainExtraBytes(const SWMipmapChain& chain) {
  size_t bytes = 0;
  for (size_t i = 1; i < chain.levels.size(); i++) {
    bytes += chain.levels[i]->RowBytes() * chain.levels[i]->Height();
  }
  return bytes;
}

std::shared_ptr<const SWMipmapChain> BuildChain(std::shared_ptr<Pixmap> base) {
  auto chain = std::make_shared<SWMipmapChain>();
  chain->base = std::move(base);
  chain->levels.push_back(chain->base);
  const uint32_t max_level =
      SWMipmapMaxLevel(chain->base->Width(), chain->base->Height());
  for (uint32_t i = 1; i < max_level; i++) {
    const Pixmap& src = *chain->levels[i - 1];
    const uint32_t w = std::max<uint32_t>(1u, src.Width() / 2);
    const uint32_t h = std::max<uint32_t>(1u, src.Height() / 2);
    auto level = AllocateLevel(w, h, *chain->base);
    BuildNextLevel(src, level.get());
    chain->levels.push_back(std::move(level));
  }
  return chain;
}

}  // namespace

uint32_t SWMipmapMaxLevel(uint32_t width, uint32_t height) {
  return MaxLevelOf(std::max(width, height));
}

bool SWMipmapChainSupported(const Pixmap& pixmap) {
  const ColorType ct = pixmap.GetColorType();
  const AlphaType at = pixmap.GetAlphaType();
  return (ct == ColorType::kRGBA || ct == ColorType::kBGRA) &&
         (at == AlphaType::kPremul_AlphaType ||
          at == AlphaType::kOpaque_AlphaType) &&
         pixmap.Width() >= 1 && pixmap.Height() >= 1 &&
         SWMipmapMaxLevel(pixmap.Width(), pixmap.Height()) >= 2;
}

SWMipmapLod SWMipmapSelectLevels(const Matrix& points_to_unit,
                                 uint32_t base_width, uint32_t base_height,
                                 MipmapMode mode, uint32_t max_level) {
  SWMipmapLod lod_out;
  if (mode == MipmapMode::kNone || max_level <= 1) {
    return lod_out;
  }
  // points_to_unit maps device pixel centers to unit uv: u = x*m00 + y*m01
  // + m02, v = x*m10 + y*m11 + m12. Each device axis' (u, v) gradient,
  // scaled by the base size, is that axis's footprint in source pixels;
  // the affine matrix keeps both constant across the draw - one LOD per
  // draw.
  const float w = static_cast<float>(base_width);
  const float h = static_cast<float>(base_height);
  const float fx =
      std::hypot(points_to_unit.GetScaleX() * w, points_to_unit.GetSkewY() * h);
  const float fy =
      std::hypot(points_to_unit.GetSkewX() * w, points_to_unit.GetScaleY() * h);
  const float scale = std::max(fx, fy);
  float lod = 0.f;
  if (std::isfinite(scale) && scale > 0.f) {
    lod = std::log2(scale);
  }
  if (!(lod > 0.f)) {
    // Magnifying, 1:1, or degenerate: the base level.
    return lod_out;
  }
  if (mode == MipmapMode::kNearest) {
    const auto level = static_cast<uint32_t>(std::lround(lod));
    lod_out.level = std::min(level, max_level - 1);
    return lod_out;
  }
  // kLinear: floor to the lower level, blend by the fraction; clamp the
  // chain top so level + 1 always exists.
  const float clamped = std::min(lod, static_cast<float>(max_level - 1));
  auto level = static_cast<uint32_t>(clamped);
  float fraction = clamped - static_cast<float>(level);
  if (level == max_level - 1) {
    level = max_level - 2;
    fraction = 1.f;
  }
  lod_out.level = level;
  lod_out.second_level = level + 1;
  lod_out.fraction = fraction;
  lod_out.trilinear = fraction > 0.f;
  return lod_out;
}

SWMipmapSelection ResolveSWImageMipmap(const std::shared_ptr<Pixmap>& pixmap,
                                       bool image_mipmapped,
                                       const SamplingOptions& sampling,
                                       const Matrix& points_to_unit) {
  SWMipmapSelection selection;
  if (!image_mipmapped || sampling.mipmap == MipmapMode::kNone) {
    return selection;
  }
  auto chain = SWMipmapCache::Get()->Acquire(pixmap);
  if (!chain) {
    return selection;
  }
  const auto lod = SWMipmapSelectLevels(
      points_to_unit, pixmap->Width(), pixmap->Height(), sampling.mipmap,
      static_cast<uint32_t>(chain->levels.size()));
  if (lod.level == 0 && !lod.trilinear) {
    return selection;
  }
  selection.level = chain->levels[lod.level];
  selection.fraction = lod.fraction;
  if (lod.trilinear) {
    selection.second_level = chain->levels[lod.second_level];
  }
  return selection;
}

class SWMipmapCache::Impl {
 public:
  std::shared_ptr<const SWMipmapChain> Acquire(std::shared_ptr<Pixmap> pixmap) {
    if (!SWMipmapChainSupported(*pixmap)) {
      return nullptr;
    }
    const uint32_t key = pixmap->GetID();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (auto* cached = FindLocked(key)) {
        return *cached;
      }
    }
    // Build outside the lock (a large chain costs milliseconds); a racing
    // thread's entry is preferred on the second check.
    auto chain = BuildChain(pixmap);
    const size_t bytes = ChainExtraBytes(*chain);
    if (bytes > kCacheBudgetBytes) {
      // One chain above the whole budget would evict everything else the
      // moment it lands; serve it uncached instead.
      return chain;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto* cached = FindLocked(key)) {
      return *cached;
    }
    entries_.emplace_front(key, chain);
    map_[key] = entries_.begin();
    bytes_ += bytes;
    while (bytes_ > kCacheBudgetBytes && entries_.size() > 1) {
      EvictLastLocked();
    }
    return chain;
  }

  void Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    map_.clear();
    entries_.clear();
    bytes_ = 0;
  }

  size_t EntryCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
  }

 private:
  using EntryList =
      std::list<std::pair<uint32_t, std::shared_ptr<const SWMipmapChain>>>;

  const std::shared_ptr<const SWMipmapChain>* FindLocked(uint32_t key) {
    auto it = map_.find(key);
    if (it == map_.end()) {
      return nullptr;
    }
    entries_.splice(entries_.begin(), entries_, it->second);
    return &entries_.front().second;
  }

  void EvictLastLocked() {
    const auto& [key, chain] = entries_.back();
    bytes_ -= ChainExtraBytes(*chain);
    map_.erase(key);
    entries_.pop_back();
  }

  mutable std::mutex mutex_;
  EntryList entries_;  // front = most recently used
  std::unordered_map<uint32_t, EntryList::iterator> map_;
  size_t bytes_ = 0;
};

SWMipmapCache::SWMipmapCache() : impl_(std::make_unique<Impl>()) {}

SWMipmapCache* SWMipmapCache::Get() {
  static SWMipmapCache cache;
  return &cache;
}

std::shared_ptr<const SWMipmapChain> SWMipmapCache::Acquire(
    std::shared_ptr<Pixmap> pixmap) {
  return impl_->Acquire(std::move(pixmap));
}

void SWMipmapCache::Clear() { impl_->Clear(); }

size_t SWMipmapCache::EntryCountForTest() const { return impl_->EntryCount(); }

}  // namespace skity
