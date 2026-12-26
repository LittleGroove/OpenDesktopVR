// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-056, doc 16; receiving side): a stream's volume, up to twice
// the sound as it arrives, for streams that are quiet at their source.
//
// Above 100%, a limiter keeps the samples under full scale. The loudest
// moments are turned down at once, held there a moment, and brought back up
// over about a fifth of a second. Doubling a sound that already reaches full
// scale would otherwise cut its peaks off: a harsh crackle. At 100% or less
// it only scales, as before (SM-20).
//
// No look-ahead: that would delay the sound, and the pictures follow the
// sound's clock.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace OpenDesktopVR::Streams {

class SoundBoost {
 public:
  static constexpr float MaxVolume = 2.0f;// 200%
  static constexpr float Ceiling = 0.98f; // of full scale (1)
  static constexpr float HoldSeconds = 0.02f;// longer than half a cycle of the lowest notes
  static constexpr float ReleaseSeconds = 0.2f;

  explicit SoundBoost(uint32_t sampleRate) noexcept
    : mHoldFrames(static_cast<uint32_t>(HoldSeconds * sampleRate)),
      mRelease(1.0f / (ReleaseSeconds * static_cast<float>(sampleRate))) {
  }

  // One frame (each channel's sample at one moment; full scale is 1), in
  // place, at `volume` (0 to MaxVolume)
  void Frame(float* samples, uint32_t channels, float volume) noexcept {
    if (!std::isfinite(volume)) {
      volume = 1.0f;
    }
    volume = std::clamp(volume, 0.0f, MaxVolume);
    float peak = 0;
    for (uint32_t c = 0; c < channels; ++c) {
      samples[c] *= volume;
      peak = std::max(peak, std::abs(samples[c]));
    }
    const float needed = (volume > 1.0f && peak > Ceiling) ? Ceiling / peak : 1.0f;
    if (needed < 1.0f && needed <= mLimit) {
      mLimit = needed;// at once: never over the ceiling
      mHold = mHoldFrames;
    } else if (mHold > 0) {
      --mHold;
    } else if (mLimit < 1.0f) {
      mLimit += (1.0f - mLimit) * mRelease;
      // The last step: closer to 1, a step is under a float's precision
      // there and it would never arrive (0.9999 stalled at 0.9997)
      if (mLimit > 0.999f) {
        mLimit = 1.0f;
      }
    }
    if (mLimit < 1.0f) {
      for (uint32_t c = 0; c < channels; ++c) {
        samples[c] *= mLimit;
      }
    }
  }

  // How far the limiter has turned the sound down (1: not at all)
  float Limit() const noexcept {
    return mLimit;
  }

 private:
  uint32_t mHoldFrames;
  float mRelease;
  float mLimit {1.0f};
  uint32_t mHold {0};
};

}// namespace OpenDesktopVR::Streams
