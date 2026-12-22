// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053) (sender): the window's picture to H.264 on the sending
// computer's GPU. The D3D11 video processor converts BGRA to NV12 (BT.709, studio range,
// set explicitly) and scales it; the hardware encoder MFT (asynchronous) does
// the rest.

#pragma once

#include <OpenDesktopVR/StreamMedia.hpp>

#include <strmif.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace OpenDesktopVR::Streams {

struct EncodedFrame {
  std::vector<uint8_t> data;
  int64_t pts = 0;
  bool key = false;
  RECT content {};// where the window's inside sits in the picture
};

// The tuning a receiving panel asks for (doc 16, Fine tuning). Defaults are
// the prototype's, which ran in rounds 2 and 3.
struct EncoderSettings {
  int mMeanMbps {20};
  int mPeakMbps {40};          // at most 80
  double mKeyframeSeconds {2.0};// a keyframe at least this often
  int mMaxWidth {0};           // the largest picture width to send; 0: the window's own
  bool operator==(const EncoderSettings&) const = default;
};

struct EncoderStats {
  uint64_t submitted = 0;
  uint64_t skippedBusy = 0;// no free picture slot
  uint64_t replaced = 0;// a newer picture arrived before the encoder asked
  uint64_t fed = 0;
  uint64_t output = 0;
  uint64_t keyframes = 0;
  uint64_t bytes = 0;
  double latencySumMs = 0;
  double latencyMaxMs = 0;
};

class VideoEncoder {
public:
  using Output = std::function<void(EncodedFrame&&)>;

  VideoEncoder() = default;
  ~VideoEncoder();
  VideoEncoder(const VideoEncoder&) = delete;
  VideoEncoder& operator=(const VideoEncoder&) = delete;

  // Picks the encoded size: the content size if the encoder takes it, else the
  // largest of a few scaled sizes it takes. False if none works.
  bool Open(const VideoDevice& device, int contentWidth, int contentHeight, const EncoderSettings& settings, Output output);
  // Any thread: converts the `content` area of the texture (BGRA: the
  // window's inside in the captured frame) and offers it to the encoder; an
  // older picture the encoder hasn't taken yet is replaced.
  void Submit(ID3D11Texture2D* source, const RECT& content, int64_t pts);
  void RequestKeyframe();
  void Close();

  int Width() const { return mWidth; }
  int Height() const { return mHeight; }
  const std::wstring& Name() const { return mName; }
  const std::wstring& Settings() const { return mSettings; }
  EncoderStats TakeStats();

private:
  struct Slot {
    enum class State { Free, Pending, Fed };
    winrt::com_ptr<ID3D11Texture2D> texture;
    winrt::com_ptr<ID3D11VideoProcessorOutputView> view;
    winrt::com_ptr<IMFSample> sample;
    State state = State::Free;
    int64_t pts = 0;
    int64_t submitQpc = 0;
    RECT content {};
  };
  bool TrySize(int width, int height, int meanMbps);
  void Configure(const EncoderSettings& settings);
  bool EnsureProcessor(int contentWidth, int contentHeight);
  void FeedLocked();
  void EventLoop();
  void TakeOutput();

  VideoDevice mDevice;
  winrt::com_ptr<IMFActivate> mActivate;
  winrt::com_ptr<IMFTransform> mMft;
  winrt::com_ptr<ICodecAPI> mCodec;
  winrt::com_ptr<IMFMediaEventGenerator> mEvents;
  winrt::com_ptr<ID3D11VideoDevice> mVideoDevice;
  winrt::com_ptr<ID3D11VideoContext1> mVideoContext;
  winrt::com_ptr<ID3D11VideoProcessorEnumerator> mEnumerator;
  winrt::com_ptr<ID3D11VideoProcessor> mProcessor;
  winrt::com_ptr<ID3D11Texture2D> mInput;
  winrt::com_ptr<ID3D11VideoProcessorInputView> mInputView;
  int mInputWidth = 0;
  int mInputHeight = 0;
  RECT mTarget {};// the content's place in the picture, for the current input size
  std::vector<Slot> mSlots;

  std::mutex mMutex;
  int mNeedInput = 0;
  int mPending = -1;
  std::atomic<bool> mKeyRequested {false};
  std::atomic<bool> mClosing {false};
  std::thread mEventThread;
  HANDLE mEventThreadDone = nullptr;
  Output mOutput;
  std::vector<uint8_t> mSequenceHeader;
  int mWidth = 0;
  int mHeight = 0;
  std::wstring mName;
  std::wstring mSettings;
  EncoderStats mStats;
};

}// namespace OpenDesktopVR::Streams
