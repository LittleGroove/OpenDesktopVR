// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053) (sender, stage 3): plays the viewer's pointer moves,
// clicks, wheel turns and keys into the streamed window, as real input
// (SendInput). The sending computer is unattended, so real input is fine there, and it
// works with every app. Keys go only while the streamed window is in front;
// anything held is let go when the viewer lets go, when the stream ends, or
// after 10 s with nothing from the viewer.

#pragma once

#include <windows.h>

#include <OpenDesktopVR/StreamProtocol.hpp>

#include <cstdint>
#include <mutex>
#include <set>
#include <string>

namespace OpenDesktopVR::Streams {

class InputInjector {
public:
  // window: the streamed window (its points arrive as fractions of its
  // inside). logOnly: report what would be done and inject nothing
  // (self-tests on a PC someone is using).
  InputInjector(HWND window, bool logOnly);
  // Another window (the panel's window was found again)
  void SetWindow(HWND window);
  // Fine tuning: let go of anything held after this long with nothing from
  // the receiving side (default 10 s)
  void SetReleaseAfter(double seconds) noexcept;
  InputInjector(const InputInjector&) = delete;
  InputInjector& operator=(const InputInjector&) = delete;

  void Handle(const InputEvent& message);// from the network thread
  void ReleaseAll(const std::wstring& why);
  void CheckIdle();// the dead-man: call every 100 ms or so

  struct Stats {
    uint64_t moves = 0;
    uint64_t buttons = 0;// presses
    uint64_t wheels = 0;
    uint64_t keys = 0;// presses, repeats included
    uint64_t blocked = 0;// combinations never sent (Alt+F4 and the like)
    uint64_t notInFront = 0;// keys held back: the window wasn't in front
    uint64_t covered = 0;// clicks and wheel turns held back: another window was on top there
    uint64_t failed = 0;// inputs Windows refused
  };
  Stats TakeStats();
  // Tests: where the last pointer event landed in the window
  POINT LastPointForTests() const noexcept {
    return mLastPoint;
  }
  std::size_t HeldForTests() {
    std::scoped_lock lock(mMutex);
    return mButtons.size() + mKeys.size();
  }

private:
  struct Target {
    POINT client {};// in the window
    POINT screen {};
    bool inside = false;// on the window, not beside it
    bool valid = false;// the window has a size (not minimized)
  };
  Target Locate(float x, float y);
  void Mouse(const Target& target, DWORD flags, DWORD data, bool move);
  void Key(uint16_t scan, uint8_t vk, bool up);
  void SyncModifiers(uint8_t wanted);
  bool InFront();
  bool Reachable(const Target& target);
  void Send(INPUT* inputs, UINT count);
  void Log(const std::wstring& line);
  void ReleaseAllLocked(const std::wstring& why);
  bool Holding() const { return !mButtons.empty() || !mKeys.empty(); }

  HWND mWindow;
  bool mLogOnly;
  double mReleaseAfterSeconds {10.0};
  std::mutex mMutex;
  std::set<uint8_t> mButtons;// held on the sending computer
  std::set<uint32_t> mKeys;// held: the scan code, or 0x10000 + the virtual key
  uint8_t mMods = 0;// modifiers held on the sending computer
  int64_t mLastInput = 0;// QPC
  int64_t mLastWarning = 0;
  bool mAnnounced = false;
  int mLogLines = 0;
  POINT mLastPoint {-1, -1};
  Stats mStats;
};

}// namespace OpenDesktopVR::Streams
