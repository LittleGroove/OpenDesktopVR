// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): the receiving side of one stream panel. It
// lives as long as the panel does; a session with the sending computer
// attaches when it connects, and detaches when the link drops.
//
// - The pictures are decoded on their own device (on the renderer's
//   graphics card) into 16 slots, each shown when the sound reaches its
//   timestamp at the moment it will be seen (SM-12): the presenter converts
//   it into a texture shared with the renderer and marks the panel dirty.
// - The sound plays through the audio player, the master clock (SM-2).
// - Input from the hands and the keyboard goes back through a bounded queue
//   on its own thread: moves merge, presses and keys never (SM-4).
// - Each new session, and each time the sending side starts its window's
//   stream again, is a new run whose times and samples start from zero:
//   the sound's clock, the queued pictures and the decoder start afresh
//   (SM-17). Older sending sides don't say so; a jump back in their times
//   is taken as one.
#pragma once

#include <OpenDesktopVR/StreamAudioPlayer.hpp>
#include <OpenDesktopVR/StreamLink.hpp>
#include <OpenDesktopVR/StreamMedia.hpp>
#include <OpenDesktopVR/StreamProtocol.hpp>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace OpenDesktopVR::Streams {

class VideoDecoder;

// What the receiving panel asks of the sending side, sent when a session
// starts and whenever it changes
struct SenderTuning {
  int mMeanMbps {20};
  int mPeakMbps {40};
  double mKeyframeSeconds {2.0};
  int mMaxWidth {0};
  double mMaxFps {0};// 0: as fast as the window changes
  int mSilenceAfterMs {100};
  double mReleaseAfterSeconds {10};
  bool operator==(const SenderTuning&) const = default;
};

struct ReceiverSettings {
  PlayerSettings mPlayer;
  double mSoundDelayMs {0};// positive: the sound later than the picture
  bool mHeadsetTiming {true};
  float mVolume {1.0f};
  bool mMuted {false};
  bool mMuteWhileHidden {false};
  SenderTuning mTuning;
  std::wstring mPanelName;
  bool operator==(const ReceiverSettings&) const = default;
};

// A text box with focus on the sending side, and its caret as fractions of
// the window's inside (nullopt if unknown)
struct RemoteText {
  bool mTyping {false};
  std::optional<std::array<float, 4>> mCaret;// left, top, right, bottom
};

class StreamReceiver {
 public:
  struct Hooks {
    // The renderer's graphics card, so the shared texture can be opened there
    std::function<std::optional<LUID>()> mAdapter;
    // When a picture made ready now will be seen (QPC, 100 ns): the
    // headset's next display time while a game runs; nullopt otherwise
    std::function<std::optional<int64_t>()> mSeenAt;
    // The sending side's text box (the keyboard shows itself, doc 07)
    std::function<void(uint64_t panel, const RemoteText& text)> mText;
    // The sending side said it removed its panel
    std::function<void(uint64_t panel)> mUnlinked;
    // Tests: write silence instead of playing
    bool mSilent {false};
  };
  StreamReceiver(uint64_t panel, const ReceiverSettings& settings, Hooks hooks);
  ~StreamReceiver();
  StreamReceiver(const StreamReceiver&) = delete;
  StreamReceiver& operator=(const StreamReceiver&) = delete;

  uint64_t Panel() const noexcept {
    return mPanel;
  }
  void SetSettings(const ReceiverSettings& settings);
  // The panel showing or hidden (PN-6): the sound may mute while hidden
  void SetShown(bool shown);

  // A session from the sending computer (replaces one there was)
  void Attach(std::unique_ptr<SecureChannel> channel, std::wstring peerName);
  // Tells the sending side this panel is gone (remove), then lets go
  void SendUnlink();
  void Detach();
  // The service let go of it (its panel went, or the service is going): the
  // session ends and no other comes, so nothing calls the service again.
  // The renderer's source may hold it a moment longer.
  void Shutdown();
  bool Connected() const noexcept {
    return mConnected.load();
  }
  // The sound plays now (its clock times the pictures)
  bool SoundPlaying() const noexcept {
    return mPlayerOpen.load() && mPlayer.Playing();
  }

  // Input for the sending side (any thread; never waits)
  void Input(const InputEvent& event);

  // The newest picture, for the content source on the render thread
  struct Shown {
    HANDLE mHandle {nullptr};// the shared texture (an NT handle; valid while the generation is)
    uint64_t mGeneration {0};// changes when the texture is made anew
    uint64_t mPicture {0};   // changes with each new picture
    uint32_t mWidth {0};     // the window's inside, in pixels
    uint32_t mHeight {0};
  };
  Shown Latest() const;
  // Told of each new picture, on the presenter thread (it mustn't wait):
  // the renderer's source, and a stream window. The token removes it; a call
  // already under way may still finish after RemovePictureListener returns.
  uint64_t AddPictureListener(std::function<void()> listener);
  void RemovePictureListener(uint64_t token);
  // The renderer's graphics card (its source says, and says again when the
  // renderer moves to the game's card): decoding moves there with the next
  // picture, so the shared texture opens on the renderer's device
  void SetAdapter(LUID adapter);
  // The card set by SetAdapter (nullopt before the renderer's source said),
  // for a stream window's device: the shared texture opens only there
  std::optional<LUID> Adapter() const;

  // What the panel's page and its waiting card say
  std::wstring Describe() const;
  // The window's inside on the sending side (0 x 0 until the first picture)
  std::pair<uint32_t, uint32_t> ContentSize() const;
  // The 60 s stats line
  std::string StatsText();

 private:
  struct Session;
  struct Slot {
    winrt::com_ptr<ID3D11Texture2D> mTexture;// NV12, the encoded picture's size
    winrt::com_ptr<ID3D11VideoProcessorInputView> mView;
    int64_t mPts {0};
    uint32_t mRun {0};
    RECT mContent {};
    enum class State { Free, Ready, Shown } mState {State::Free};
  };
  void DecodeThread();
  void PresentThread();
  void OnMessage(Session& session, uint8_t type, std::vector<uint8_t>& message);
  void OnVideo(std::vector<uint8_t>& message);
  void OnControl(Session& session, const std::vector<uint8_t>& message);
  // A new run: `why` is logged (nullptr: a new session, which logs itself)
  void NewRun(const char* why);
  bool EnsureDecoder(uint32_t width, uint32_t height);
  bool EnsureShared(uint32_t width, uint32_t height);
  bool Present(Slot& slot);
  void SendTuning();
  void ApplyVolume();

  const uint64_t mPanel;
  Hooks mHooks;
  mutable std::mutex mSettingsMutex;
  ReceiverSettings mSettings;
  std::atomic<bool> mShown {true};

  MediaFoundation mMediaFoundation;
  AudioPlayer mPlayer;
  std::atomic<bool> mPlayerOpen {false};

  // Decoding (the decode thread)
  std::mutex mEncodedMutex;
  std::condition_variable mEncodedReady;
  struct Encoded {
    std::vector<uint8_t> mData;
    int64_t mPts {0};
    bool mKey {false};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    RECT mContent {};
    uint32_t mRun {0};
  };
  std::deque<Encoded> mEncoded;
  std::size_t mEncodedBytes {0};
  bool mWantKeyframe {true};
  std::optional<VideoDevice> mDevice;
  mutable std::mutex mAdapterMutex;
  std::optional<LUID> mAdapter;// from SetAdapter
  std::unique_ptr<VideoDecoder> mDecoder;
  uint32_t mDecoderWidth {0};
  uint32_t mDecoderHeight {0};
  winrt::com_ptr<ID3D11VideoDevice> mVideoDevice;
  winrt::com_ptr<ID3D11VideoContext1> mVideoContext;

  // The slots (decode and present threads)
  std::mutex mSlotsMutex;
  std::condition_variable mSlotFreed;
  std::vector<Slot> mSlots;
  Slot* mCurrent {nullptr};
  // The conversion into the shared texture (present thread)
  winrt::com_ptr<ID3D11VideoProcessorEnumerator> mEnumerator;
  winrt::com_ptr<ID3D11VideoProcessor> mProcessor;
  winrt::com_ptr<ID3D11Texture2D> mSharedTexture;
  winrt::com_ptr<ID3D11VideoProcessorOutputView> mSharedView;
  winrt::com_ptr<IDXGIKeyedMutex> mSharedMutex;
  uint32_t mProcessorWidth {0};
  uint32_t mProcessorHeight {0};
  RECT mProcessorSource {};

  mutable std::mutex mShownMutex;
  Shown mLatest;
  // Every shared handle made, closed only when the receiver goes: the
  // renderer may be opening an older one as a newer one is made
  std::vector<HANDLE> mHandles;
  std::vector<std::pair<uint64_t, std::function<void()>>> mPictureListeners;
  uint64_t mNextListener {1};

  // The session
  mutable std::mutex mSessionMutex;
  std::shared_ptr<Session> mSession;
  std::atomic<bool> mConnected {false};
  std::wstring mPeerName;
  std::wstring mPeerState;// what the sending side says (waiting for its window)
  int64_t mStreamStart {0};
  // The run (SM-17), and what this run has brought so far (the reading
  // thread's; Attach's while no session reads)
  std::atomic<uint32_t> mRun {0};
  bool mAudioSeen {false};
  uint64_t mAudioEnd {0};
  bool mVideoSeen {false};
  int64_t mVideoPts {0};

  std::atomic<bool> mStop {false};
  std::atomic<bool> mShutDown {false};
  std::thread mDecodeThread;
  std::thread mPresentThread;

  // Stats
  std::atomic<uint64_t> mReceived {0};
  std::atomic<uint64_t> mReceivedBytes {0};
  std::atomic<uint64_t> mDecoded {0};
  std::atomic<uint64_t> mPresented {0};
  std::atomic<uint64_t> mSkippedLate {0};
  std::atomic<uint64_t> mDroppedBacklog {0};
  std::atomic<uint64_t> mKeyRequests {0};
  std::atomic<uint64_t> mSoundTooOld {0};
  std::vector<double> mLateMs;// how long after its moment each picture went up
  std::string mPeerStats;
};

}// namespace OpenDesktopVR::Streams
