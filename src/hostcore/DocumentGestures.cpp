// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/DocumentGestures.hpp>

#include <cmath>

namespace OpenDesktopVR::Host {

using Documents::HoverEdge;
using HandInteraction::TouchState;

HoverEdge DocumentGestures::EdgeAt(float u) const noexcept {
  if (u < mSettings.mEdgeZone) {
    return HoverEdge::Left;
  }
  if (u > 1.0f - mSettings.mEdgeZone) {
    return HoverEdge::Right;
  }
  return HoverEdge::None;
}

DocumentGestureResult DocumentGestures::Pointer(const HandInteraction::CursorUpdate& update, HandInteraction::Vector2 size, double now,
  const DocumentGestureOptions& options, const Documents::PageZoom& view) {
  DocumentGestureResult result;
  const auto meters = [&](const Sample& a, const Sample& b) {
    return HandInteraction::Vector2 {(b.mU - a.mU) * size.x, (b.mV - a.mV) * size.y};
  };
  // Two fingers moving: a zoomed page follows them
  if ((update.mScrollU != 0 || update.mScrollV != 0) && options.mPan && view.Zoomed()) {
    result.mView = Documents::Panned(view, update.mScrollU, update.mScrollV);
  }
  const Sample sample {now, update.mU, update.mV};
  if (update.mState == TouchState::Touching) {
    if (!mTouching) {
      mTouching = true;
      mTwoFingers = update.mTwoFingers;
      mSpoiled = mPinching && mPinchCommitted;
      mStart = now;
      mFirst = sample;
      mTravel = 0;
      mHistoryCount = 0;
      mHistoryNext = 0;
    }
    mTwoFingers = mTwoFingers || update.mTwoFingers;
    mLast = sample;
    mTravel = std::max(mTravel, meters(mFirst, sample).Length());
    mHistory[mHistoryNext] = sample;
    mHistoryNext = (mHistoryNext + 1) % mHistory.size();
    mHistoryCount = std::min(mHistoryCount + 1, mHistory.size());
  } else if (mTouching) {
    // Let go: a flick, or an edge tap, or neither
    mTouching = false;
    if (!mTwoFingers && !mSpoiled) {
      bool flicked = false;
      if (options.mFlicks && !view.Zoomed()) {
        // The movement over the last 250 ms of the touch
        Sample earliest = mLast;
        for (std::size_t i = 0; i < mHistoryCount; ++i) {
          const auto& s = mHistory[(mHistoryNext + mHistory.size() - 1 - i) % mHistory.size()];
          if (mLast.mTime - s.mTime > mSettings.mFlickWindow) {
            break;
          }
          earliest = s;
        }
        const auto moved = meters(earliest, mLast);
        if (std::abs(moved.x) >= mSettings.mFlickDistance && std::abs(moved.x) > 2 * std::abs(moved.y)) {
          result.mPageStep = moved.x < 0 ? 1 : -1;// moving left goes on, as on a tablet
          flicked = true;
        }
      }
      if (!flicked && options.mEdgeTaps && now - mStart <= mSettings.mTapMaxSeconds && mTravel <= mSettings.mTapMaxTravel) {
        const auto first = EdgeAt(mFirst.mU);
        if (first != HoverEdge::None && first == EdgeAt(mLast.mU)) {
          result.mPageStep = first == HoverEdge::Left ? -1 : 1;
        }
      }
    }
    mTwoFingers = false;
  }
  // The arrow: a fingertip hovering in an edge zone, not touching, not two
  // fingers
  const auto hover = (update.mState == TouchState::Hovering && !update.mTwoFingers && options.mEdgeTaps) ? EdgeAt(update.mU)
                                                                                                    : HoverEdge::None;
  if (hover != mHover) {
    mHover = hover;
    result.mHover = hover;
  }
  return result;
}

DocumentGestureResult DocumentGestures::Pinch(const HandInteraction::PinchUpdate& update, const Documents::PageZoom& view) {
  DocumentGestureResult result;
  switch (update.mPhase) {
    case HandInteraction::PinchPhase::Begin:
      mPinching = true;
      mPinchCommitted = false;
      mPinchStartView = view;
      break;
    case HandInteraction::PinchPhase::Move:
      if (update.mCommitted) {
        mPinchCommitted = true;
        mSpoiled = mSpoiled || mTouching;// the touch it happened in is no tap
        result.mView = Documents::Pinched(mPinchStartView, update.mScale, {update.mStartCenter.x, update.mStartCenter.y},
          {update.mCenter.x, update.mCenter.y});
      }
      break;
    case HandInteraction::PinchPhase::End:
      mPinching = false;
      mPinchCommitted = false;
      break;
  }
  if (result.mView && mHover != HoverEdge::None) {
    mHover = HoverEdge::None;
    result.mHover = HoverEdge::None;
  }
  return result;
}

}// namespace OpenDesktopVR::Host
