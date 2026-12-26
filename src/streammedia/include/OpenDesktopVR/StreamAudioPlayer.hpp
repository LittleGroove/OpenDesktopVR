// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16; receiving side): plays the sending computer's
// sound, and is the master clock the pictures follow.
//
// - A playout buffer (300 ms to start) absorbs network stalls; a slow
//   controller nudges the playback rate (Windows' own rate adjustment) so
//   the buffer stays at its target however the two computers' clocks drift.
// - The media clock is checked all the time against what Windows has really
//   taken from us (SM-2): what Windows' clock counts once the rate is
//   adjusted differs by device (round 2: device time on one, our samples on
//   another).
// - Network lateness that empties the buffer (an underrun) grows it; a hole
//   in the source doesn't, as the sending side fills those with silence
//   (SM-3).
// - It follows Windows' default output: a new default device (headphones
//   plugged in, a headset's audio appearing) or a lost one reopens it, and
//   the media clock carries on from where it was.
// - A new run of the sending side's media (a new session, or its window's
//   stream started again) counts its samples and times from zero again:
//   NewRun drops the old timeline and buffers up afresh (SM-17). Without
//   it, every new sample was "already played" and the sound never came
//   back after a reconnect (found 2026-12-25).
// - The volume goes up to 200% (ADR-056): above 100%, a limiter keeps the
//   louder sound under full scale (SoundBoost).
#pragma once

#include <OpenDesktopVR/StreamProtocol.hpp>
#include <OpenDesktopVR/StreamSoundBoost.hpp>

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct IAudioClient;
struct IAudioRenderClient;
struct IAudioClock;
struct IAudioClockAdjustment;
struct IMMDeviceEnumerator;
struct IMMNotificationClient;

namespace OpenDesktopVR::Streams {

// The tuning a receiving panel holds (doc 16, Fine tuning). Defaults are the
// prototype's (rounds 2 and 3).
struct PlayerSettings {
  double mStartBufferMs {300};// the playout buffer; round 1's worst network stall in VR was 144 ms
  double mMaxBufferMs {1000};  // underruns grow it up to this
  double mUnderrunStepMs {100};// how much one underrun adds
  double mMaxRatePpm {1000};   // the fastest the playback rate is corrected (0.1% is inaudible)
  bool operator==(const PlayerSettings&) const = default;
};

class AudioPlayer {
 public:
  AudioPlayer();
  ~AudioPlayer();
  AudioPlayer(const AudioPlayer&) = delete;
  AudioPlayer& operator=(const AudioPlayer&) = delete;

  // silent: write zeros (tests on a PC someone may hear). False (with the
  // reason) if no output could be opened.
  bool Open(bool silent, const PlayerSettings& settings, std::wstring& detail);
  void SetSettings(const PlayerSettings& settings);
  // 0 to 2 (SoundBoost::MaxVolume; above 1 boosts it); muted plays silence
  // but keeps the clock running
  void SetVolume(float volume, bool muted) noexcept;

  // From the network thread. False if it was dropped: already played past.
  bool Push(int64_t pts, uint64_t firstSample, const int16_t* pcm, uint32_t frames);
  // The sending side's media starts again from zero (any thread; never
  // waits on the device): what's queued and what Windows holds are the old
  // run's and go; the buffer fills again before the sound plays
  void NewRun();
  bool Playing() const noexcept {
    return mStarted;
  }
  // The sending computer's time being heard at a moment (QPC in 100 ns)
  bool MediaTimeAt(int64_t qpc100ns, int64_t& pts);

  struct Stats {
    double mFillMs {0};
    double mTargetMs {0};
    double mPpm {0};
    uint64_t mUnderruns {0};
    double mGapsFilledMs {0};
    double mClockCheckMs {0};    // taken by Windows but not yet heard, by its clock: steady once corrected
    double mClockCorrectedMs {0};// how far the media clock was corrected in this interval
    double mTrimmedMs {0};       // dropped to bring the buffer back to its target
    uint64_t mDeviceChanges {0};
    std::wstring mMode;          // the device and how it's driven
  };
  Stats TakeStats();
  void Close();
  // Tests: as if Windows' default output had changed
  void ReopenForTests() noexcept {
    mReopen = true;
    SetEvent(mWake);
  }

 private:
  struct Packet {
    uint64_t mFirst {0};
    int64_t mPts {0};
    std::vector<int16_t> mPcm;
    uint32_t mOffset {0};// frames already played
  };
  struct Chunk {
    uint64_t mWritten {0};// position in what we wrote to Windows
    uint32_t mFrames {0};
    bool mReal {false};
    int64_t mPts {0};
  };
  void Run();
  bool OpenDevice(std::wstring& detail);
  void CloseDevice() noexcept;
  bool Reopen();
  void Fill(uint32_t frames);
  void RestartRun();
  void Control();
  void Trim(double excessMs);
  bool ClockFrames(double& frames);
  double HeardSamples(double clockFrames) const;// call with mMutex held
  void CorrectClock(double sinceStartMs);

  IAudioClient* mClient {nullptr};
  IAudioRenderClient* mRender {nullptr};
  IAudioClock* mClock {nullptr};
  IAudioClockAdjustment* mAdjust {nullptr};
  IMMDeviceEnumerator* mEnumerator {nullptr};
  IMMNotificationClient* mNotifications {nullptr};
  HANDLE mReady {nullptr};// the device wants data
  HANDLE mWake {nullptr}; // a device change, or closing
  uint32_t mBufferFrames {0};
  uint64_t mClockFrequency {0};
  bool mFloat {false};
  uint32_t mDeviceChannels {2};
  bool mSilent {false};
  std::atomic<bool> mReopen {false};
  std::atomic<float> mGain {1.0f};
  std::atomic<bool> mMuted {false};
  SoundBoost mBoost {SampleRate};// the sound thread's (Fill)

  std::mutex mMutex;
  std::deque<Packet> mPackets;
  uint64_t mQueuedFrames {0};
  uint64_t mNextSample {0};
  bool mHaveNext {false};
  bool mRestartPending {false};// NewRun was asked: the sound thread restarts the device
  std::deque<Chunk> mHistory;
  uint64_t mWritten {0};
  std::atomic<bool> mStarted {false};
  std::atomic<bool> mStop {false};
  std::thread mThread;

  PlayerSettings mSettings;
  double mTargetMs {300};
  double mFillEma {-1};
  double mIntegral {0};
  double mPpm {0};
  double mDropDebt {0};// without Windows' rate adjustment: frames to drop (+) or repeat (-)
  // Our samples heard = Windows' clock position + this offset, corrected
  // all the time (SM-2)
  double mHeardOffset {0};
  double mCheckSum {0};
  int mCheckCount {0};
  double mBaselineSum {0};
  int mBaselineCount {0};
  double mBaseline {0};
  bool mHaveBaseline {false};
  bool mTrimmed {false};
  int64_t mLastTrim {0};
  int64_t mStartedAt {0};
  int64_t mLastControl {0};
  Stats mStats;
};

}// namespace OpenDesktopVR::Streams
