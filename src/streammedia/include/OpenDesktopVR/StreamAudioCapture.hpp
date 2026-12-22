// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053) (sender): one program's sound (process loopback, the
// window owner's process tree) as 48 kHz 16-bit stereo, with silence sent
// over any stretch where the program plays nothing.

#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace OpenDesktopVR::Streams {

class LoopbackCapture {
public:
  // samples: interleaved stereo, frames of them; qpc100ns: the first sample's
  // capture time (QPC in 100 ns units). Called on the capture thread.
  using Packet = std::function<void(const int16_t* samples, uint32_t frames, int64_t qpc100ns)>;

  LoopbackCapture() = default;
  ~LoopbackCapture();
  LoopbackCapture(const LoopbackCapture&) = delete;
  LoopbackCapture& operator=(const LoopbackCapture&) = delete;

  // Where the sound comes from: the window's program and its children
  // (process loopback, Windows 10 build 20348 and later), or, where that
  // isn't available, everything the computer plays
  enum class Source { Program, WholeComputer };

  // False (with the reason) if capture couldn't start within 10 s.
  // `silenceAfterMs`: nothing from the program for this long is a hole,
  // filled with silence (SM-3; Fine tuning, default 100).
  bool Start(DWORD processId, Packet onPacket, std::wstring& error, int silenceAfterMs = 100);
  Source CapturedFrom() const noexcept {
    return mSource.load();
  }
  void Stop();
  // Silence sent over holes since the last call, in ms
  double TakeSilenceMs() { return mSilenceFrames.exchange(0) * 1000.0 / 48000.0; }
  // Self-test only: throw away 250 ms of captured sound every 5 s, like the
  // hole round 2 met, to exercise the silence
  void SimulateHoles() { mSimulateHoles = true; }

private:
  void Run(DWORD processId);
  Packet mOnPacket;
  std::thread mThread;
  std::atomic<bool> mStop {false};
  std::atomic<bool> mSimulateHoles {false};
  std::atomic<uint64_t> mSilenceFrames {0};
  std::atomic<Source> mSource {Source::Program};
  int64_t mHoleAfter {1'000'000};// 100 ns
  HANDLE mStarted = nullptr;
  std::wstring mError;
};

}// namespace OpenDesktopVR::Streams
