// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Pinch zoom on a page, as on a tablet (M8d, ADR-050). Pure logic, tested
// with synthetic hands:
// - a pinch starts when a hand's thumb tip and index tip are both on a page
//   (within a couple of centimetres in front of it, or a little behind) and
//   inside it, and its middle fingertip isn't (that's the two-finger scroll
//   pose), for two frames in a row;
// - it counts as a zoom once the spread between the tips has changed
//   enough ("committed"): before that, a resting thumb doesn't spoil a tap;
// - the scale is the spread now over the spread at the start (spreading
//   zooms in, closing zooms out), and the centre is the point between the
//   tips, so moving the hand while pinching pans too;
// - it ends when either tip leaves the page, or the hand isn't tracked.
#pragma once

#include <OpenDesktopVR/HandInteraction.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace OpenDesktopVR::HandInteraction {

struct PinchSettings {
  // Meters. Both tips this close in front of the page, or up to this far
  // behind it, start a pinch...
  float mStartFront {0.02f};
  float mStartBehind {0.05f};
  // ... and it ends when either is further in front than this
  float mEndFront {0.04f};
  // The middle fingertip must be further in front than this: closer, it's
  // the two-finger scroll pose
  float mMiddleClear {0.03f};
  // Frames in a row before a pinch starts
  int mStartFrames {2};
  // The spread counts as at least this (tips touching)
  float mMinSpread {0.01f};
  // A pinch commits (counts as a zoom) once its spread changed by this many
  // meters, or this fraction of where it started if that's more
  float mCommitDistance {0.008f};
  float mCommitFraction {0.10f};
};

enum class PinchPhase : uint8_t { Begin, Move, End };

struct PinchUpdate {
  uint64_t mPanelID {0};
  Hand mHand {Hand::Right};
  PinchPhase mPhase {PinchPhase::Begin};
  // It's a zoom, no longer possibly a tap with the thumb nearby
  bool mCommitted {false};
  // The spread now over the spread at the start
  float mScale {1.0f};
  // Between the tips, on the page (0 to 1 across), now and at the start
  Vector2 mCenter {};
  Vector2 mStartCenter {};
};

// At most one per hand per frame
struct PinchUpdates {
  std::array<PinchUpdate, HandCount> mItems {};
  uint8_t mCount {0};
  void Push(const PinchUpdate& update) noexcept {
    if (mCount < mItems.size()) {
      mItems[mCount++] = update;
    }
  }
  auto begin() const noexcept {
    return mItems.begin();
  }
  auto end() const noexcept {
    return mItems.begin() + mCount;
  }
  std::size_t size() const noexcept {
    return mCount;
  }
};

class PinchTracker final {
 public:
  explicit PinchTracker(const PinchSettings& settings = {}) : mSettings(settings) {
  }

  // `pages`: the panels that take pinches (documents)
  [[nodiscard]]
  PinchUpdates Update(const std::array<HandJoints, HandCount>& hands, std::span<const Panel> pages, const Vector3& viewer);
  // Ends any pinch (the hands were lost)
  [[nodiscard]]
  PinchUpdates Reset();
  // The page a hand pinches now, if any
  std::optional<uint64_t> Pinching(Hand hand) const noexcept;

 private:
  struct HandState {
    std::optional<uint64_t> mCandidate;// on a page, not started yet
    int mCandidateFrames {0};
    std::optional<uint64_t> mPanel;// pinching
    float mStartSpread {0};
    Vector2 mStartCenter {};
    bool mCommitted {false};
    PinchUpdate mLast {};
  };

  PinchSettings mSettings;
  std::array<HandState, HandCount> mHands {};
};

}// namespace OpenDesktopVR::HandInteraction
