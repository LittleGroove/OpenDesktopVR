// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): the receiving side of one stream panel. Written
// from Microsoft's documentation of the D3D11 video processor
// (ID3D11VideoContext1 colour spaces), keyed-mutex shared resources
// (IDXGIResource1::CreateSharedHandle) and the APIs named in the streammedia
// module. The timing is the laptop streaming prototype's viewer's (rounds 2
// and 3), moved from a window into the panel.

#include <OpenDesktopVR/StreamReceiver.hpp>

#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/StreamClock.hpp>
#include <OpenDesktopVR/StreamDecoder.hpp>
#include <OpenDesktopVR/StringUtil.hpp>
#include <OpenDesktopVR/ThreadUtil.hpp>

#include <dxgi1_2.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <map>

namespace OpenDesktopVR::Streams {

namespace {

using Json = nlohmann::json;
constexpr std::size_t SlotCount = 16;
constexpr std::size_t EncodedLimit = 64u * 1024 * 1024;// SM-4: a stalled decoder never grows memory past this
constexpr std::size_t InputLimit = 1024;
constexpr int64_t RefreshFallback = 166'667;// 100 ns: one 60 Hz refresh

Json ParseControl(const std::vector<uint8_t>& bytes) {
  auto json = Json::parse(bytes.begin(), bytes.end(), nullptr, false);
  return json.is_object() ? json : Json::object();
}

std::string TextOf(const Json& json, const char* key, std::size_t limit = 400) {
  const auto it = json.find(key);
  if (it == json.end() || !it->is_string()) {
    return {};
  }
  const auto text = it->get<std::string>();
  return std::string(StringUtil::TruncateUtf8(text, limit));
}

double Median(std::vector<double> values) {
  if (values.empty()) {
    return 0;
  }
  std::ranges::sort(values);
  return values[values.size() / 2];
}

}// namespace

struct StreamReceiver::Session {
  std::unique_ptr<SecureChannel> mChannel;
  std::thread mReader;
  std::thread mWriter;
  std::mutex mMutex;
  std::condition_variable mWake;
  std::deque<InputEvent> mInput;
  bool mStop {false};
  uint64_t mInputDropped {0};
};

StreamReceiver::StreamReceiver(uint64_t panel, const ReceiverSettings& settings, Hooks hooks)
  : mPanel(panel), mHooks(std::move(hooks)), mSettings(settings) {
  mSlots.resize(SlotCount);
  mDecodeThread = std::thread([this] {
    ThreadUtil::SetCurrentThreadName(L"Stream decode");
    ThreadUtil::CatchAll("stream decode", [this] {
      winrt::init_apartment(winrt::apartment_type::multi_threaded);
      DecodeThread();
      mDecoder.reset();
      winrt::uninit_apartment();
    });
  });
  mPresentThread = std::thread([this] {
    ThreadUtil::SetCurrentThreadName(L"Stream present");
    ThreadUtil::CatchAll("stream present", [this] { PresentThread(); });
  });
}

StreamReceiver::~StreamReceiver() {
  Detach();
  mStop = true;
  mEncodedReady.notify_all();
  mSlotFreed.notify_all();
  if (mDecodeThread.joinable()) {
    mDecodeThread.join();
  }
  if (mPresentThread.joinable()) {
    mPresentThread.join();
  }
  mPlayer.Close();
  std::scoped_lock lock(mShownMutex);
  mPictureListeners.clear();
  for (const auto handle: mHandles) {
    CloseHandle(handle);
  }
  mHandles.clear();
}

void StreamReceiver::SetSettings(const ReceiverSettings& settings) {
  bool tuningChanged = false;
  {
    std::scoped_lock lock(mSettingsMutex);
    tuningChanged = settings.mTuning != mSettings.mTuning || settings.mPanelName != mSettings.mPanelName;
    mSettings = settings;
  }
  if (mPlayerOpen) {
    mPlayer.SetSettings(settings.mPlayer);
  }
  ApplyVolume();
  if (tuningChanged) {
    SendTuning();
  }
}

void StreamReceiver::SetShown(bool shown) {
  if (mShown.exchange(shown) != shown) {
    ApplyVolume();
  }
}

void StreamReceiver::ApplyVolume() {
  std::scoped_lock lock(mSettingsMutex);
  const bool muted = mSettings.mMuted || (mSettings.mMuteWhileHidden && !mShown);
  mPlayer.SetVolume(mSettings.mVolume, muted);
}

// ---- The session -------------------------------------------------------------

void StreamReceiver::Shutdown() {
  mShutDown = true;
  Detach();
}

void StreamReceiver::Attach(std::unique_ptr<SecureChannel> channel, std::wstring peerName) {
  if (mShutDown) {
    channel->Shutdown();
    return;
  }
  Detach();
  auto session = std::make_shared<Session>();
  session->mChannel = std::move(channel);
  {
    std::scoped_lock lock(mSessionMutex);
    mSession = session;
    mPeerName = std::move(peerName);
    mPeerState.clear();
  }
  NewRun(nullptr);// the session's times start from zero
  mConnected = true;
  Log::Info("Streams: '{}' is streaming to panel {:016x}", StringUtil::Narrow(mPeerName), mPanel);
  Session* raw = session.get();
  session->mReader = std::thread([this, raw] {
    ThreadUtil::SetCurrentThreadName(L"Stream receive");
    ThreadUtil::CatchAll("stream receive", [&] {
      uint8_t type = 0;
      std::vector<uint8_t> message;
      while (raw->mChannel->Receive(type, message)) {
        if (type == MessageBye) {
          break;
        }
        OnMessage(*raw, type, message);
      }
    });
    {
      std::scoped_lock lock(raw->mMutex);
      raw->mStop = true;
    }
    raw->mWake.notify_all();
    // The other side hears the end at once, not when its wait times out
    raw->mChannel->Shutdown();
    std::scoped_lock lock(mSessionMutex);
    if (mSession.get() == raw) {
      mConnected = false;
      Log::Info("Streams: the link to '{}' for panel {:016x} ended", StringUtil::Narrow(mPeerName), mPanel);
    }
  });
  session->mWriter = std::thread([raw] {
    ThreadUtil::SetCurrentThreadName(L"Stream input");
    ThreadUtil::CatchAll("stream input", [&] {
      auto nextPing = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      for (;;) {
        std::vector<InputEvent> batch;
        {
          std::unique_lock lock(raw->mMutex);
          raw->mWake.wait_until(lock, nextPing, [&] { return raw->mStop || !raw->mInput.empty(); });
          if (raw->mStop) {
            return;
          }
          batch.assign(raw->mInput.begin(), raw->mInput.end());
          raw->mInput.clear();
        }
        for (const auto& event: batch) {
          if (!raw->mChannel->Send(MessageInput, Bytes(reinterpret_cast<const uint8_t*>(&event), sizeof(event)))) {
            return;
          }
        }
        if (std::chrono::steady_clock::now() >= nextPing) {
          if (!raw->mChannel->Send(MessagePing, {})) {
            return;
          }
          nextPing = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        }
      }
    });
  });
  SendTuning();
}

void StreamReceiver::NewRun(const char* why) {
  ++mRun;
  {
    std::scoped_lock lock(mEncodedMutex);
    mDroppedBacklog += mEncoded.size();
    mEncoded.clear();
    mEncodedBytes = 0;
    mWantKeyframe = true;
  }
  {
    // Pictures decoded for the old run would wait for a time that never comes
    std::scoped_lock lock(mSlotsMutex);
    for (auto& slot: mSlots) {
      if (slot.mState == Slot::State::Ready) {
        slot.mState = Slot::State::Free;
      }
    }
  }
  mSlotFreed.notify_all();
  if (mPlayerOpen) {
    mPlayer.NewRun();
  }
  mAudioSeen = false;
  mAudioEnd = 0;
  mVideoSeen = false;
  mVideoPts = 0;
  if (why) {
    Log::Info("Streams: panel {:016x}: {}; its sound and pictures start again", mPanel, why);
  }
}

void StreamReceiver::Detach() {
  std::shared_ptr<Session> session;
  {
    std::scoped_lock lock(mSessionMutex);
    session = std::move(mSession);
  }
  if (!session) {
    return;
  }
  session->mChannel->Shutdown();
  {
    std::scoped_lock lock(session->mMutex);
    session->mStop = true;
  }
  session->mWake.notify_all();
  if (session->mReader.joinable()) {
    session->mReader.join();
  }
  if (session->mWriter.joinable()) {
    session->mWriter.join();
  }
  mConnected = false;
}

void StreamReceiver::SendUnlink() {
  std::shared_ptr<Session> session;
  {
    std::scoped_lock lock(mSessionMutex);
    session = mSession;
  }
  if (session) {
    const auto text = Json {{"type", "unlink"}}.dump();
    session->mChannel->Send(MessageControl, AsBytes(text));
    session->mChannel->Send(MessageBye, {});
  }
  Detach();
}

void StreamReceiver::SendTuning() {
  std::shared_ptr<Session> session;
  {
    std::scoped_lock lock(mSessionMutex);
    session = mSession;
  }
  if (!session) {
    return;
  }
  ReceiverSettings settings;
  {
    std::scoped_lock lock(mSettingsMutex);
    settings = mSettings;
  }
  const auto& t = settings.mTuning;
  const auto tuning = Json {{"type", "tuning"}, {"meanMbps", t.mMeanMbps}, {"peakMbps", t.mPeakMbps},
    {"keyframeSeconds", t.mKeyframeSeconds}, {"maxWidth", t.mMaxWidth}, {"maxFps", t.mMaxFps},
    {"silenceAfterMs", t.mSilenceAfterMs}, {"releaseAfterSeconds", t.mReleaseAfterSeconds},
    {"panel", StringUtil::Narrow(settings.mPanelName)}}
                        .dump(-1, ' ', false, Json::error_handler_t::replace);
  session->mChannel->Send(MessageControl, AsBytes(tuning));
}

void StreamReceiver::Input(const InputEvent& event) {
  std::shared_ptr<Session> session;
  {
    std::scoped_lock lock(mSessionMutex);
    session = mSession;
  }
  if (!session) {
    return;
  }
  {
    std::scoped_lock lock(session->mMutex);
    if (session->mStop) {
      return;
    }
    if (event.mKind == InputMove && !session->mInput.empty() && session->mInput.back().mKind == InputMove) {
      session->mInput.back() = event;// moves merge (SM-4)
      return;
    }
    if (session->mInput.size() >= InputLimit) {
      ++session->mInputDropped;// only if the link has stopped: it ends soon
      return;
    }
    session->mInput.push_back(event);
  }
  session->mWake.notify_one();
}

void StreamReceiver::OnMessage(Session& session, uint8_t type, std::vector<uint8_t>& message) {
  switch (type) {
    case MessageVideo:
      OnVideo(message);
      return;
    case MessageAudio: {
      if (message.size() < sizeof(AudioHeader)) {
        return;
      }
      AudioHeader header {};
      std::memcpy(&header, message.data(), sizeof(header));
      if (header.mFrames == 0 || header.mFrames > SampleRate || message.size() != sizeof(header) + header.mFrames * Channels * 2u) {
        return;// outside input (TH-9)
      }
      // A second or more back: the sending side started again without
      // saying (an older version)
      const uint64_t end = header.mFirstSample + header.mFrames;
      if (mAudioSeen && end + SampleRate < mAudioEnd) {
        NewRun("the sending side's sound started again");
      }
      mAudioSeen = true;
      mAudioEnd = std::max(mAudioEnd, end);
      if (!mPlayerOpen) {
        PlayerSettings settings;
        {
          std::scoped_lock lock(mSettingsMutex);
          settings = mSettings.mPlayer;
        }
        std::wstring detail;
        if (!mPlayer.Open(mHooks.mSilent, settings, detail)) {
          Log::Warning("Streams: the sound can't play: {}", StringUtil::Narrow(detail));
          return;
        }
        mPlayerOpen = true;
        ApplyVolume();
        Log::Info("Streams: sound on {}", StringUtil::Narrow(detail));
      }
      if (!mPlayer.Push(header.mPts, header.mFirstSample, reinterpret_cast<const int16_t*>(message.data() + sizeof(header)), header.mFrames)) {
        ++mSoundTooOld;
      }
      return;
    }
    case MessageControl:
      OnControl(session, message);
      return;
    default:
      return;// pings and anything newer
  }
}

void StreamReceiver::OnControl(Session&, const std::vector<uint8_t>& message) {
  const auto json = ParseControl(message);
  const auto type = TextOf(json, "type", 32);
  if (type == "status") {
    std::scoped_lock lock(mSessionMutex);
    mPeerState = StringUtil::Widen(TextOf(json, "text"));
  } else if (type == "stats") {
    std::scoped_lock lock(mSessionMutex);
    mPeerStats = TextOf(json, "line", 1000);
  } else if (type == "text") {
    RemoteText text;
    text.mTyping = json.value("typing", false);
    if (const auto caret = json.find("caret"); caret != json.end() && caret->is_array() && caret->size() == 4) {
      std::array<float, 4> values {};
      bool ok = true;
      for (std::size_t i = 0; i < 4; ++i) {
        ok &= (*caret)[i].is_number();
        values[i] = ok ? std::clamp((*caret)[i].get<float>(), -1.0f, 2.0f) : 0.0f;
      }
      if (ok) {
        text.mCaret = values;
      }
    }
    if (mHooks.mText && !mShutDown) {
      mHooks.mText(mPanel, text);
    }
  } else if (type == "run") {
    // Its window's stream starts again (the window came back, or the tuning
    // changed); right after a new session it's that session's own run
    if (mAudioSeen || mVideoSeen) {
      NewRun("the sending side started its window's stream again");
    }
  } else if (type == "unlink") {
    Log::Info("Streams: the sending side removed its panel; panel {:016x} is unlinked", mPanel);
    if (mHooks.mUnlinked && !mShutDown) {
      mHooks.mUnlinked(mPanel);
    }
  }
}

void StreamReceiver::OnVideo(std::vector<uint8_t>& message) {
  if (message.size() <= sizeof(VideoHeader)) {
    return;
  }
  VideoHeader header {};
  std::memcpy(&header, message.data(), sizeof(header));
  const RECT content {header.mContentLeft, header.mContentTop, header.mContentLeft + header.mContentWidth,
    header.mContentTop + header.mContentHeight};
  if (header.mWidth < 16 || header.mHeight < 16 || header.mWidth > 8192 || header.mHeight > 8192 || header.mContentWidth < 2
      || header.mContentHeight < 2 || content.right > header.mWidth || content.bottom > header.mHeight) {
    return;// outside input (TH-9)
  }
  if (mVideoSeen && header.mPts + 20'000'000 < mVideoPts) {
    NewRun("the sending side's pictures started again");
  }
  mVideoSeen = true;
  mVideoPts = std::max(mVideoPts, header.mPts);
  ++mReceived;
  mReceivedBytes += message.size();
  Encoded encoded;
  encoded.mRun = mRun.load();
  encoded.mPts = header.mPts;
  encoded.mKey = header.mKeyframe != 0;
  encoded.mWidth = header.mWidth;
  encoded.mHeight = header.mHeight;
  encoded.mContent = content;
  encoded.mData.assign(message.begin() + sizeof(header), message.end());
  bool requestKey = false;
  {
    std::scoped_lock lock(mEncodedMutex);
    if (mEncodedBytes + encoded.mData.size() > EncodedLimit) {
      // The decoder fell far behind: start again from the next keyframe
      mDroppedBacklog += mEncoded.size();
      mEncoded.clear();
      mEncodedBytes = 0;
      mWantKeyframe = true;
      requestKey = true;
    }
    mEncodedBytes += encoded.mData.size();
    mEncoded.push_back(std::move(encoded));
  }
  mEncodedReady.notify_one();
  if (requestKey) {
    std::shared_ptr<Session> session;
    {
      std::scoped_lock lock(mSessionMutex);
      session = mSession;
    }
    if (session) {
      ++mKeyRequests;
      session->mChannel->Send(MessageKeyRequest, {});
    }
  }
}

// ---- Decoding ------------------------------------------------------------------

bool StreamReceiver::EnsureDecoder(uint32_t width, uint32_t height) {
  // The presenter uses the device, the slots and the processor under this
  std::scoped_lock lock(mSlotsMutex);
  std::optional<LUID> adapter;
  {
    std::scoped_lock adapterLock(mAdapterMutex);
    adapter = mAdapter;
  }
  if (!adapter && mHooks.mAdapter) {
    adapter = mHooks.mAdapter();
  }
  if (mDevice && adapter && (adapter->LowPart != mDevice->adapterLuid.LowPart || adapter->HighPart != mDevice->adapterLuid.HighPart)) {
    // The renderer moved to another card: everything is made anew there (the
    // next keyframe starts the new decoder; a new shared texture)
    Log::Info("Streams: the renderer moved to another graphics card; decoding moves with it");
    mCurrent = nullptr;
    mProcessor = nullptr;
    mEnumerator = nullptr;
    mSharedView = nullptr;
    mSharedMutex = nullptr;
    mSharedTexture = nullptr;
    for (auto& slot: mSlots) {
      slot = {};
    }
    mDecoder.reset();
    mVideoContext = nullptr;
    mVideoDevice = nullptr;
    mDevice.reset();
  }
  if (mDecoder && width == mDecoderWidth && height == mDecoderHeight) {
    return true;
  }
  try {
    if (!mDevice) {
      mDevice = CreateVideoDevice(adapter);
      mVideoDevice = mDevice->device.as<ID3D11VideoDevice>();
      mVideoContext = mDevice->context.as<ID3D11VideoContext1>();
      Log::Info("Streams: decoding on {}", StringUtil::Narrow(mDevice->adapterName));
    }
    mDecoder.reset();
    auto decoder = std::make_unique<VideoDecoder>();
    std::wstring detail;
    if (!decoder->Open(*mDevice, static_cast<int>(width), static_cast<int>(height), detail)) {
      Log::Warning("Streams: the decoder couldn't start: {}", StringUtil::Narrow(detail));
      return false;
    }
    mCurrent = nullptr;
    mProcessor = nullptr;
    mEnumerator = nullptr;
    for (auto& slot: mSlots) {
      slot = {};
      D3D11_TEXTURE2D_DESC desc {};
      desc.Width = width;
      desc.Height = height;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_NV12;
      desc.SampleDesc.Count = 1;
      // Video processor input: an NV12 texture that's only a shader resource
      // is refused there by some drivers (E_INVALIDARG, 2026-12-21); a render target
      // is taken, as the encoder's are; a decoder surface where it isn't
      desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      if (FAILED(mDevice->device->CreateTexture2D(&desc, nullptr, slot.mTexture.put()))) {
        desc.BindFlags = D3D11_BIND_DECODER;
        winrt::check_hresult(mDevice->device->CreateTexture2D(&desc, nullptr, slot.mTexture.put()));
      }
    }
    mDecoder = std::move(decoder);
    mDecoderWidth = width;
    mDecoderHeight = height;
    Log::Info("Streams: decoding {}x{} pictures ({})", width, height, StringUtil::Narrow(detail));
    return true;
  } catch (const winrt::hresult_error& error) {
    Log::Warning("Streams: the decoder's device failed: {}", StringUtil::Narrow(HrText(error.code())));
    mDevice.reset();
    mDecoder.reset();
    return false;
  }
}

void StreamReceiver::DecodeThread() {
  std::map<int64_t, RECT> contentByPts;
  uint32_t decoderRun = 0;
  while (!mStop) {
    Encoded encoded;
    {
      std::unique_lock lock(mEncodedMutex);
      mEncodedReady.wait(lock, [&] { return mStop.load() || !mEncoded.empty(); });
      if (mStop) {
        return;
      }
      encoded = std::move(mEncoded.front());
      mEncoded.pop_front();
      mEncodedBytes -= encoded.mData.size();
      if (mWantKeyframe && !encoded.mKey) {
        continue;// the decoder needs a keyframe to start from
      }
    }
    if (encoded.mRun != decoderRun) {
      // A new run: a fresh decoder holds nothing of the old one
      decoderRun = encoded.mRun;
      contentByPts.clear();
      std::scoped_lock lock(mSlotsMutex);
      mDecoder.reset();
    }
    if (!EnsureDecoder(encoded.mWidth, encoded.mHeight)) {
      continue;
    }
    contentByPts[encoded.mPts] = encoded.mContent;
    while (contentByPts.size() > 64) {
      contentByPts.erase(contentByPts.begin());
    }
    const bool decoded = mDecoder->Decode(encoded.mData.data(), encoded.mData.size(), encoded.mPts,
      [&](ID3D11Texture2D* picture, UINT subresource, int64_t pts) {
        std::unique_lock lock(mSlotsMutex);
        const auto findFree = [&]() -> Slot* {
          for (auto& slot: mSlots) {
            if (slot.mState == Slot::State::Free) {
              return &slot;
            }
          }
          return nullptr;
        };
        Slot* slot = findFree();
        if (!slot) {
          mSlotFreed.wait_for(lock, std::chrono::milliseconds(100), [&] { return mStop.load() || findFree() != nullptr; });
          slot = findFree();
        }
        if (!slot) {
          ++mDroppedBacklog;
          return;
        }
        mDevice->context->CopySubresourceRegion(slot->mTexture.get(), 0, 0, 0, 0, picture, subresource, nullptr);
        slot->mPts = pts;
        slot->mRun = encoded.mRun;
        const auto content = contentByPts.find(pts);
        slot->mContent = content != contentByPts.end() ? content->second : RECT {0, 0, static_cast<LONG>(mDecoderWidth), static_cast<LONG>(mDecoderHeight)};
        slot->mState = Slot::State::Ready;
        ++mDecoded;
      });
    std::shared_ptr<Session> session;
    {
      std::scoped_lock lock(mEncodedMutex);
      if (!decoded) {
        mWantKeyframe = true;
      } else if (encoded.mKey) {
        mWantKeyframe = false;
      }
    }
    if (!decoded) {
      std::scoped_lock lock(mSessionMutex);
      session = mSession;
    }
    if (session) {
      ++mKeyRequests;
      session->mChannel->Send(MessageKeyRequest, {});
    }
  }
}

// ---- Presenting ----------------------------------------------------------------

bool StreamReceiver::EnsureShared(uint32_t width, uint32_t height) {
  if (mSharedTexture && width == mLatest.mWidth && height == mLatest.mHeight) {
    return true;
  }
  D3D11_TEXTURE2D_DESC desc {};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
  winrt::com_ptr<ID3D11Texture2D> texture;
  if (FAILED(mDevice->device->CreateTexture2D(&desc, nullptr, texture.put()))) {
    return false;
  }
  HANDLE handle = nullptr;
  if (FAILED(texture.as<IDXGIResource1>()->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
        &handle))) {
    return false;
  }
  mSharedTexture = texture;
  mSharedMutex = texture.as<IDXGIKeyedMutex>();
  mSharedView = nullptr;
  mProcessor = nullptr;
  std::scoped_lock lock(mShownMutex);
  mHandles.push_back(handle);
  mLatest.mHandle = handle;
  ++mLatest.mGeneration;
  mLatest.mWidth = width;
  mLatest.mHeight = height;
  return true;
}

bool StreamReceiver::Present(Slot& slot) {
  const uint32_t width = static_cast<uint32_t>(slot.mContent.right - slot.mContent.left) & ~1u;
  const uint32_t height = static_cast<uint32_t>(slot.mContent.bottom - slot.mContent.top) & ~1u;
  if (width < 2 || height < 2 || !mDevice || !EnsureShared(width, height)) {
    return false;
  }
  const char* step = "the video processor";
  try {
    if (!mProcessor || mProcessorWidth != mDecoderWidth || mProcessorHeight != mDecoderHeight
        || !EqualRect(&mProcessorSource, &slot.mContent)) {
      D3D11_VIDEO_PROCESSOR_CONTENT_DESC content {};
      content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
      content.InputFrameRate = {30, 1};
      content.InputWidth = mDecoderWidth;
      content.InputHeight = mDecoderHeight;
      content.OutputFrameRate = {30, 1};
      content.OutputWidth = width;
      content.OutputHeight = height;
      content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
      mEnumerator = nullptr;
      mProcessor = nullptr;
      winrt::check_hresult(mVideoDevice->CreateVideoProcessorEnumerator(&content, mEnumerator.put()));
      winrt::check_hresult(mVideoDevice->CreateVideoProcessor(mEnumerator.get(), 0, mProcessor.put()));
      for (auto& each: mSlots) {
        each.mView = nullptr;
      }
      mSharedView = nullptr;
      const RECT target {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
      mVideoContext->VideoProcessorSetStreamFrameFormat(mProcessor.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
      mVideoContext->VideoProcessorSetStreamSourceRect(mProcessor.get(), 0, TRUE, &slot.mContent);
      mVideoContext->VideoProcessorSetStreamDestRect(mProcessor.get(), 0, TRUE, &target);
      mVideoContext->VideoProcessorSetOutputTargetRect(mProcessor.get(), TRUE, &target);
      mVideoContext->VideoProcessorSetStreamAutoProcessingMode(mProcessor.get(), 0, FALSE);
      // BT.709 studio range in, full-range RGB out, as the sending side encodes it
      mVideoContext->VideoProcessorSetStreamColorSpace1(mProcessor.get(), 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
      mVideoContext->VideoProcessorSetOutputColorSpace1(mProcessor.get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
      mProcessorWidth = mDecoderWidth;
      mProcessorHeight = mDecoderHeight;
      mProcessorSource = slot.mContent;
    }
    if (!mSharedView) {
      step = "the output view";
      D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputView {};
      outputView.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
      winrt::check_hresult(mVideoDevice->CreateVideoProcessorOutputView(mSharedTexture.get(), mEnumerator.get(), &outputView, mSharedView.put()));
    }
    if (!slot.mView) {
      step = "the input view";
      D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputView {};
      inputView.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
      winrt::check_hresult(mVideoDevice->CreateVideoProcessorInputView(slot.mTexture.get(), mEnumerator.get(), &inputView, slot.mView.put()));
    }
    if (mSharedMutex->AcquireSync(0, 50) != S_OK) {
      return false;// the renderer holds it: the next picture tries again
    }
    D3D11_VIDEO_PROCESSOR_STREAM stream {};
    stream.Enable = TRUE;
    stream.pInputSurface = slot.mView.get();
    const HRESULT blt = mVideoContext->VideoProcessorBlt(mProcessor.get(), mSharedView.get(), 0, 1, &stream);
    mSharedMutex->ReleaseSync(0);
    return SUCCEEDED(blt);
  } catch (const winrt::hresult_error& error) {
    Log::Warning("Streams: a picture couldn't be converted ({}): {}", step, StringUtil::Narrow(HrText(error.code())));
    mProcessor = nullptr;
    return false;
  }
}

void StreamReceiver::PresentThread() {
  // 2 ms steps: Windows' ordinary sleeps are ~15.6 ms, which put pictures up
  // 7.5 ms late on average (2026-12-21); a high-resolution timer doesn't
  // change the whole PC's timer resolution as timeBeginPeriod would
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  std::vector<std::function<void()>> listeners;// reused: told of each picture outside the lock
  const auto step = [timer] {
    if (timer) {
      LARGE_INTEGER due {};
      due.QuadPart = -20'000;// 2 ms, relative
      if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, 50);
        return;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  };
  int64_t videoOnlySince = 0;
  while (!mStop) {
    step();
    ReceiverSettings settings;
    {
      std::scoped_lock lock(mSettingsMutex);
      settings = mSettings;
    }
    const int64_t now = Clock::Now100ns();
    std::optional<int64_t> seenAt;
    if (settings.mHeadsetTiming && mHooks.mSeenAt) {
      seenAt = mHooks.mSeenAt();
    }
    const int64_t seen = seenAt.value_or(now + RefreshFallback);
    int64_t target = 0;
    bool timed = mPlayerOpen && mPlayer.MediaTimeAt(seen, target);
    if (timed) {
      videoOnlySince = 0;
      // Positive: the sound later than the picture, so each picture goes up sooner
      target += static_cast<int64_t>(settings.mSoundDelayMs * 10'000.0);
    } else {
      // No sound clock: a stream with no sound (or sound that hasn't started)
      // shows pictures as they come, after a second's grace
      if (videoOnlySince == 0) {
        videoOnlySince = now;
      }
      if (now - videoOnlySince < 10'000'000) {
        continue;
      }
      target = INT64_MAX;
    }
    Slot* best = nullptr;
    bool presented = false;
    {
      // Chosen, converted and settled under the slots' lock: the decode
      // thread may make the slots anew for another picture size
      std::scoped_lock lock(mSlotsMutex);
      const auto run = mRun.load();
      for (auto& slot: mSlots) {
        if (slot.mState == Slot::State::Ready && slot.mRun != run) {
          slot.mState = Slot::State::Free;// decoded as a new run began
          ++mDroppedBacklog;
        }
      }
      for (auto& slot: mSlots) {
        if (slot.mState == Slot::State::Ready && slot.mPts <= target && (!best || slot.mPts > best->mPts)) {
          best = &slot;
        }
      }
      if (!best) {
        continue;
      }
      for (auto& slot: mSlots) {
        if (slot.mState == Slot::State::Ready && slot.mPts < best->mPts) {
          slot.mState = Slot::State::Free;
          ++mSkippedLate;
        }
      }
      presented = Present(*best);
      if (mCurrent && mCurrent != best && mCurrent->mState == Slot::State::Shown) {
        mCurrent->mState = Slot::State::Free;
      }
      best->mState = presented ? Slot::State::Shown : Slot::State::Free;
      mCurrent = presented ? best : mCurrent;
      if (presented && timed) {
        mLateMs.push_back(HnsToMs(target - best->mPts));
        if (mLateMs.size() > 4096) {
          mLateMs.erase(mLateMs.begin(), mLateMs.begin() + 2048);
        }
      }
    }
    mSlotFreed.notify_all();
    if (presented) {
      ++mPresented;
      listeners.clear();
      {
        std::scoped_lock lock(mShownMutex);
        ++mLatest.mPicture;
        for (const auto& [token, listener]: mPictureListeners) {
          listeners.push_back(listener);
        }
      }
      for (const auto& listener: listeners) {
        ThreadUtil::CatchAll("a stream picture listener", [&] { listener(); });
      }
    }
  }
  if (timer) {
    CloseHandle(timer);
  }
}

StreamReceiver::Shown StreamReceiver::Latest() const {
  std::scoped_lock lock(mShownMutex);
  return mLatest;
}

uint64_t StreamReceiver::AddPictureListener(std::function<void()> listener) {
  std::scoped_lock lock(mShownMutex);
  const auto token = mNextListener++;
  mPictureListeners.emplace_back(token, std::move(listener));
  return token;
}

void StreamReceiver::RemovePictureListener(uint64_t token) {
  std::scoped_lock lock(mShownMutex);
  std::erase_if(mPictureListeners, [token](const auto& entry) { return entry.first == token; });
}

std::optional<LUID> StreamReceiver::Adapter() const {
  std::scoped_lock lock(mAdapterMutex);
  return mAdapter;
}

void StreamReceiver::SetAdapter(LUID adapter) {
  std::scoped_lock lock(mAdapterMutex);
  mAdapter = adapter;
}

std::pair<uint32_t, uint32_t> StreamReceiver::ContentSize() const {
  std::scoped_lock lock(mShownMutex);
  return {mLatest.mWidth, mLatest.mHeight};
}

std::wstring StreamReceiver::Describe() const {
  std::scoped_lock lock(mSessionMutex);
  if (!mConnected) {
    return mPeerName.empty() ? L"Waiting for the other computer" : L"Waiting for " + mPeerName;
  }
  if (!mPeerState.empty()) {
    return mPeerName + L": " + mPeerState;
  }
  return L"Streaming from " + mPeerName;
}

std::string StreamReceiver::StatsText() {
  std::vector<double> late;
  {
    std::scoped_lock lock(mSlotsMutex);
    late.swap(mLateMs);
  }
  auto text = std::format("pictures {} received ({:.1f} Mbps), {} decoded, {} shown, {} skipped late, {} dropped; drawn {:.1f} ms after "
                          "their moment (median); keyframes asked {}",
    mReceived.exchange(0), mReceivedBytes.exchange(0) * 8.0 / 60.0 / 1e6, mDecoded.exchange(0), mPresented.exchange(0),
    mSkippedLate.exchange(0), mDroppedBacklog.exchange(0), Median(std::move(late)), mKeyRequests.exchange(0));
  if (const auto old = mSoundTooOld.exchange(0); old > 0) {
    text += std::format("; {} sound packets came after their time and were dropped", old);
  }
  if (mPlayerOpen) {
    const auto a = mPlayer.TakeStats();
    text += std::format("; sound buffer {:.0f} ms (target {:.0f}{}), rate {:+.0f} ppm, underruns {}, gaps filled {:.0f} ms, clock check "
                        "{:.1f} ms (corrected {:+.1f} ms), device changes {}",
      a.mFillMs, a.mTargetMs, a.mTrimmedMs > 0 ? std::format(", trimmed {:.0f} ms", a.mTrimmedMs) : "", a.mPpm, a.mUnderruns,
      a.mGapsFilledMs, a.mClockCheckMs, a.mClockCorrectedMs, a.mDeviceChanges);
  }
  std::scoped_lock lock(mSessionMutex);
  if (!mPeerStats.empty()) {
    text += "; the sending side: " + mPeerStats;
  }
  return text;
}

}// namespace OpenDesktopVR::Streams
