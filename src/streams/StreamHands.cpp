// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/StreamHands.hpp>

#include <OpenDesktopVR/ThreadUtil.hpp>

#include <algorithm>

namespace OpenDesktopVR::Streams {

using HandInteraction::TouchState;

void StreamHands::Send(uint64_t panel, uint8_t kind, const State& state, int16_t wheel) {
  InputEvent event {};
  event.mKind = kind;
  event.mButton = 1;
  event.mWheel = wheel;
  event.mX = state.mX;
  event.mY = state.mY;
  mService.Input(panel, event);
}

void StreamHands::Pointer(const Host::TouchPanel* panel, const HandInteraction::CursorUpdate& update) {
  const uint64_t id = update.mPanelID;
  auto& state = mStates[id];
  if (!panel) {
    // Gone: let go of anything held there
    if (state.mPressed) {
      Send(id, InputButtonUp, state);
    }
    InputEvent release {};
    release.mKind = InputReleaseAll;
    mService.Input(id, release);
    mStates.erase(id);
    return;
  }
  const auto point = mService.PanelPoint(id, update.mU, update.mV);
  if (!point) {
    return;// no picture yet: nowhere to point
  }
  state.mX = point->mX;
  state.mY = point->mY;
  auto touch = update.mState;
  if (!panel->mTouch && touch == TouchState::Touching) {
    touch = TouchState::Hovering;
  }
  if (panel->mScroll && update.mWheel != 0) {
    Send(id, InputWheel, state, static_cast<int16_t>(std::clamp(update.mWheel, -32768, 32767)));
  }
  if (update.mTwoFingers) {
    // Scrolling: a move, never a press
    if (state.mPressed) {
      Send(id, InputButtonUp, state);
      state.mPressed = false;
    }
    Send(id, InputMove, state);
    return;
  }
  switch (touch) {
    case TouchState::NotNear:
      if (state.mPressed) {
        Send(id, InputButtonUp, state);
        state.mPressed = false;
      }
      mStates.erase(id);
      return;
    case TouchState::Hovering:
      Send(id, InputMove, state);
      if (state.mPressed) {
        Send(id, InputButtonUp, state);
        state.mPressed = false;
      }
      return;
    case TouchState::Touching:
      Send(id, InputMove, state);
      if (!state.mPressed) {
        Send(id, InputButtonDown, state);
        state.mPressed = true;
        if (mPressed) {
          ThreadUtil::CatchAll("stream press listener", [&] { mPressed(*panel, state.mX, state.mY, point->mWidth, point->mHeight); });
        }
      }
      return;
  }
}

}// namespace OpenDesktopVR::Streams
