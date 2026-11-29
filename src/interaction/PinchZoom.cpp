// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/PinchZoom.hpp>

#include <algorithm>
#include <cmath>

namespace OpenDesktopVR::HandInteraction {

namespace {

bool Finite(const Vector3& v) noexcept {
  return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

}// namespace

PinchUpdates PinchTracker::Update(const std::array<HandJoints, HandCount>& hands, std::span<const Panel> pages, const Vector3& viewer) {
  const auto& s = mSettings;
  PinchUpdates result;
  for (std::size_t i = 0; i < HandCount; ++i) {
    auto& state = mHands[i];
    const auto& joints = hands[i];
    const auto hand = static_cast<Hand>(i);
    const auto thumb = joints[Joint::ThumbTip].mPosition;
    const auto index = joints[Joint::IndexTip].mPosition;
    const auto middle = joints[Joint::MiddleTip].mPosition;
    const bool tracked = joints.mIsTracked && Finite(thumb) && Finite(index) && Finite(middle);
    const auto end = [&] {
      if (state.mPanel) {
        auto update = state.mLast;
        update.mPhase = PinchPhase::End;
        result.Push(update);
      }
      state = {};
    };
    if (!tracked) {
      end();
      continue;
    }
    // Where the tips are on a page; the spread in the page's plane
    struct OnPage {
      const Panel* mPanel {nullptr};
      PanelProjection mThumb;
      PanelProjection mIndex;
      PanelProjection mMiddle;
      float Spread() const {
        const Vector2 d {(mThumb.mU - mIndex.mU) * mPanel->mSize.x, (mThumb.mV - mIndex.mV) * mPanel->mSize.y};
        return d.Length();
      }
      Vector2 Center() const {
        return {(mThumb.mU + mIndex.mU) / 2, (mThumb.mV + mIndex.mV) / 2};
      }
    };
    const auto project = [&](const Panel& page) {
      return OnPage {&page, ProjectOntoPanel(thumb, page, viewer), ProjectOntoPanel(index, page, viewer),
        ProjectOntoPanel(middle, page, viewer)};
    };
    if (state.mPanel) {
      const auto page = std::ranges::find(pages, *state.mPanel, &Panel::mID);
      if (page == pages.end()) {
        end();
        continue;
      }
      const auto on = project(*page);
      if (on.mThumb.mDistance > s.mEndFront || on.mIndex.mDistance > s.mEndFront) {
        end();
        continue;
      }
      const float spread = std::max(s.mMinSpread, on.Spread());
      if (!state.mCommitted
          && std::abs(spread - state.mStartSpread) >= std::max(s.mCommitDistance, s.mCommitFraction * state.mStartSpread)) {
        state.mCommitted = true;
      }
      PinchUpdate update {*state.mPanel, hand, PinchPhase::Move, state.mCommitted, spread / state.mStartSpread, on.Center(),
        state.mStartCenter};
      state.mLast = update;
      result.Push(update);
      continue;
    }
    // Not pinching: both tips on a page, inside it, the middle finger off it
    std::optional<OnPage> found;
    for (const auto& page: pages) {
      const auto on = project(page);
      const auto touching = [&](const PanelProjection& p) {
        return p.mDistance <= s.mStartFront && p.mDistance >= -s.mStartBehind && p.mEdgeDistance == 0;
      };
      if (touching(on.mThumb) && touching(on.mIndex) && on.mMiddle.mDistance > s.mMiddleClear) {
        found = on;
        break;
      }
    }
    if (!found) {
      state.mCandidate.reset();
      state.mCandidateFrames = 0;
      continue;
    }
    if (state.mCandidate == found->mPanel->mID) {
      ++state.mCandidateFrames;
    } else {
      state.mCandidate = found->mPanel->mID;
      state.mCandidateFrames = 1;
    }
    if (state.mCandidateFrames < s.mStartFrames) {
      continue;
    }
    state.mPanel = found->mPanel->mID;
    state.mStartSpread = std::max(s.mMinSpread, found->Spread());
    state.mStartCenter = found->Center();
    state.mCommitted = false;
    PinchUpdate update {*state.mPanel, hand, PinchPhase::Begin, false, 1.0f, state.mStartCenter, state.mStartCenter};
    state.mLast = update;
    result.Push(update);
  }
  return result;
}

PinchUpdates PinchTracker::Reset() {
  PinchUpdates result;
  for (auto& state: mHands) {
    if (state.mPanel) {
      auto update = state.mLast;
      update.mPhase = PinchPhase::End;
      result.Push(update);
    }
    state = {};
  }
  return result;
}

std::optional<uint64_t> PinchTracker::Pinching(Hand hand) const noexcept {
  return mHands[static_cast<std::size_t>(hand)].mPanel;
}

}// namespace OpenDesktopVR::HandInteraction
