// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16; sending side): one window's picture through
// Windows.Graphics.Capture, onto the sender's own device. Each frame comes
// with where the window's inside sits in it, and the time the compositor
// showed it (SystemRelativeTime: the display time, round 1).
//
// On Windows 11 24H2 and later the capture includes the window's secondary
// windows (menus, drop-downs): round 3 found a browser's right-click menu
// missing without it.
#pragma once

#include <OpenDesktopVR/StreamMedia.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>

namespace OpenDesktopVR::Streams {

class WindowFrames {
 public:
  // texture: the captured frame (BGRA); inside: the window's inside in it;
  // shownAt: QPC in 100 ns. Called on a capture thread.
  using Frame = std::function<void(ID3D11Texture2D* texture, const RECT& inside, int64_t shownAt)>;

  WindowFrames();
  ~WindowFrames();
  WindowFrames(const WindowFrames&) = delete;
  WindowFrames& operator=(const WindowFrames&) = delete;

  // False (with the reason) if the window can't be captured
  bool Start(const VideoDevice& device, HWND window, Frame onFrame, std::wstring& detail);
  void Stop();
  // The window closed or the capture stopped by itself
  bool Ended() const noexcept;
  bool MenusIncluded() const noexcept {
    return mMenusIncluded;
  }
  uint64_t TakeFrames() noexcept;

 private:
  struct State;
  // Shared with the capture's callbacks, which may outlast a Stop
  std::shared_ptr<State> mState;
  bool mMenusIncluded {false};
};

}// namespace OpenDesktopVR::Streams
