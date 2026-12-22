// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, decided 2026-12-22): a receiving panel's stream in a
// window of its own on the desktop, opened by double-clicking the panel's
// preview in the settings window. For watching and using a stream without the
// headset, and for checking one.
// - It shows what the panel shows (its trims applied), fitted with black
//   bars, and the stream's own sound plays as usual. While it's open, the
//   sound counts as shown even if the panel is hidden in VR.
// - The mouse, the wheel and the keyboard go to the other computer, as the
//   hands' touches do: moves merge, presses and keys never do; a press keeps
//   going past the window's edge; everything held is let go when the window
//   loses the keyboard or the mouse, or closes. Alt+F4 closes the window.
// - Each window has a thread of its own and its own graphics device on the
//   receiver's card, so the settings window never waits for it.
#pragma once

#include <OpenDesktopVR/HostPanel.hpp>

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace OpenDesktopVR::Streams {

class StreamService;

// The picture drawn fitted in a window's inside, keeping its shape, centred
struct FittedPicture {
  float mLeft {0};
  float mTop {0};
  float mWidth {0};
  float mHeight {0};
};
FittedPicture FitPicture(uint32_t clientWidth, uint32_t clientHeight, uint32_t pictureWidth, uint32_t pictureHeight) noexcept;
// A pixel of the window as fractions of the picture (0 to 1, from its top
// left); nullopt on the bars beside it
std::optional<std::pair<float, float>> PicturePoint(const FittedPicture& picture, int x, int y) noexcept;
// The same, kept within the picture: a drag that left the window
std::pair<float, float> PicturePointClamped(const FittedPicture& picture, int x, int y) noexcept;

class StreamWindows {
 public:
  struct Options {
    HINSTANCE mInstance {nullptr};
    bool mAllowWarp {false};// tests and machines without a graphics card
  };
  StreamWindows(StreamService& service, Options options);
  ~StreamWindows();
  StreamWindows(const StreamWindows&) = delete;
  StreamWindows& operator=(const StreamWindows&) = delete;

  // UI thread: opens a receiving panel's window, or brings it forward
  void Open(const Host::PanelDefinition& panel);
  // UI thread, after the panels changed: the windows of panels gone, turned
  // off or no longer receiving close; the others take the name and trims.
  // Each receiving panel's sound is shown if the panel shows in VR or its
  // window is open (`hidden`: hidden in VR now).
  void Follow(const std::vector<Host::PanelDefinition>& panels, const std::function<bool(uint64_t)>& hidden);
  bool IsOpen(uint64_t panel) const;
  // Tests: the window, once made
  HWND WindowOf(uint64_t panel) const;

 private:
  class Window;
  void Closed(uint64_t panel);
  void ApplyShown(uint64_t panel);

  StreamService& mService;
  Options mOptions;
  mutable std::mutex mMutex;
  std::map<uint64_t, std::unique_ptr<Window>> mWindows;
  std::map<uint64_t, bool> mHidden;// receiving panels, hidden in VR
};

}// namespace OpenDesktopVR::Streams
