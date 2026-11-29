// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/DocumentHands.hpp>

#include <chrono>

namespace OpenDesktopVR::Host {

DocumentHands::DocumentHands(std::shared_ptr<Documents::ZoomBoard> board) : mBoard(std::move(board)) {
}

void DocumentHands::SetNotify(std::function<void()> notify) {
  std::scoped_lock lock(mMutex);
  mNotify = std::move(notify);
}

double DocumentHands::Now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void DocumentHands::Pointer(const TouchPanel* panel, const HandInteraction::CursorUpdate& update) {
  if (!mBoard) {
    return;
  }
  // Leaving a panel that has gone still ends what was on it
  const DocumentGestureOptions options {
    .mEdgeTaps = panel && panel->mTouch && panel->mEdgeTaps,
    .mFlicks = panel && panel->mTouch && panel->mFlicks,
    .mPan = panel && panel->mScroll,
  };
  const HandInteraction::Vector2 size = panel ? panel->mGeometry.mSize : HandInteraction::Vector2 {};
  auto& gestures = mGestures[update.mPanelID];
  Apply(update.mPanelID, gestures.Pointer(update, size, Now(), options, mBoard->Get(update.mPanelID).mView));
}

void DocumentHands::Pinch(const TouchPanel* panel, const HandInteraction::PinchUpdate& update) {
  if (!mBoard) {
    return;
  }
  (void)panel;
  auto& gestures = mGestures[update.mPanelID];
  Apply(update.mPanelID, gestures.Pinch(update, mBoard->Get(update.mPanelID).mView));
}

void DocumentHands::Apply(uint64_t panelID, const DocumentGestureResult& result) {
  if (result.mView) {
    mBoard->SetView(panelID, *result.mView);
  }
  if (result.mHover) {
    mBoard->SetHover(panelID, *result.mHover);
  }
  if (result.mPageStep != 0) {
    Push({panelID, result.mPageStep});
  }
}

void DocumentHands::Push(const PageTurn& turn) {
  std::function<void()> notify;
  {
    std::scoped_lock lock(mMutex);
    if (mCount == mQueue.size()) {
      mDropped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    mQueue[(mHead + mCount) % mQueue.size()] = turn;
    ++mCount;
    notify = mNotify;
  }
  if (notify) {
    notify();
  }
}

std::optional<PageTurn> DocumentHands::TakeTurn() {
  std::scoped_lock lock(mMutex);
  if (mCount == 0) {
    return std::nullopt;
  }
  const auto turn = mQueue[mHead];
  mHead = (mHead + 1) % mQueue.size();
  --mCount;
  return turn;
}

}// namespace OpenDesktopVR::Host
