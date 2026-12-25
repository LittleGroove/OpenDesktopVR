// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): the sending side of one stream panel. Ported
// from the laptop streaming prototype's sender (rounds 2 and 3), its
// console and command line replaced by the panel.

#include <OpenDesktopVR/StreamSender.hpp>

#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/Product.hpp>
#include <OpenDesktopVR/StreamAudioCapture.hpp>
#include <OpenDesktopVR/StreamClock.hpp>
#include <OpenDesktopVR/StreamDiscovery.hpp>
#include <OpenDesktopVR/StreamEncoder.hpp>
#include <OpenDesktopVR/StreamInputInjector.hpp>
#include <OpenDesktopVR/StreamMedia.hpp>
#include <OpenDesktopVR/StreamProtocol.hpp>
#include <OpenDesktopVR/StreamWindowCapture.hpp>
#include <OpenDesktopVR/StringUtil.hpp>
#include <OpenDesktopVR/TextInputMonitor.hpp>
#include <OpenDesktopVR/ThreadUtil.hpp>
#include <OpenDesktopVR/WindowUtil.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <format>
#include <numbers>

namespace OpenDesktopVR::Streams {

namespace {

using Json = nlohmann::json;
constexpr std::size_t SkipCapturesAbove = 6u * 1024 * 1024;// SM-4: captures are skipped, never queued, past this
constexpr std::size_t EndSessionAbove = 32u * 1024 * 1024;// nothing is read at the other end: the link is gone

struct Outgoing {
  uint8_t mType {0};
  std::vector<uint8_t> mPayload;
};

// What goes to the receiving side, sent by one thread (SM-4: bounded)
class SendQueue {
 public:
  bool Push(uint8_t type, std::vector<uint8_t> payload) {
    {
      std::scoped_lock lock(mMutex);
      if (mClosed || mBytes + payload.size() > EndSessionAbove) {
        mOverflowed |= !mClosed;
        return false;
      }
      mBytes += payload.size();
      mQueue.push_back({type, std::move(payload)});
    }
    mReady.notify_one();
    return true;
  }
  // False on a timeout with nothing to send, or once closed and empty
  bool Pop(Outgoing& out, std::chrono::milliseconds wait) {
    std::unique_lock lock(mMutex);
    mReady.wait_for(lock, wait, [&] { return mClosed || !mQueue.empty(); });
    if (mQueue.empty()) {
      return false;
    }
    out = std::move(mQueue.front());
    mQueue.pop_front();
    mBytes -= out.mPayload.size();
    return true;
  }
  std::size_t Bytes() {
    std::scoped_lock lock(mMutex);
    return mBytes;
  }
  bool Overflowed() {
    std::scoped_lock lock(mMutex);
    return mOverflowed;
  }
  void Close() {
    {
      std::scoped_lock lock(mMutex);
      mClosed = true;
    }
    mReady.notify_all();
  }
  bool Closed() {
    std::scoped_lock lock(mMutex);
    return mClosed;
  }

 private:
  std::mutex mMutex;
  std::condition_variable mReady;
  std::deque<Outgoing> mQueue;
  std::size_t mBytes {0};
  bool mClosed {false};
  bool mOverflowed {false};
};

std::vector<uint8_t> Pack(const void* head, std::size_t headSize, const void* body = nullptr, std::size_t bodySize = 0) {
  std::vector<uint8_t> bytes(headSize + bodySize);
  if (headSize) {
    std::memcpy(bytes.data(), head, headSize);
  }
  if (bodySize) {
    std::memcpy(bytes.data() + headSize, body, bodySize);
  }
  return bytes;
}

std::vector<uint8_t> ControlBytes(const Json& json) {
  const auto text = json.dump(-1, ' ', false, Json::error_handler_t::replace);
  return {text.begin(), text.end()};
}

// The receiving side's tuning (SenderTuning there)
struct Tuning {
  EncoderSettings mEncoder;
  double mMaxFps {0};
  int mSilenceAfterMs {100};
  double mReleaseAfterSeconds {10};
  bool operator==(const Tuning&) const = default;
};

Tuning TuningFrom(const Json& json, const Tuning& old) {
  Tuning tuning = old;
  const auto number = [&](const char* key, double fallback, double low, double high) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_number()) {
      return fallback;
    }
    const double value = it->get<double>();
    return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
  };
  tuning.mEncoder.mMeanMbps = static_cast<int>(number("meanMbps", old.mEncoder.mMeanMbps, 2, 60));
  tuning.mEncoder.mPeakMbps = static_cast<int>(number("peakMbps", old.mEncoder.mPeakMbps, 2, 80));
  tuning.mEncoder.mKeyframeSeconds = number("keyframeSeconds", old.mEncoder.mKeyframeSeconds, 0.5, 10);
  tuning.mEncoder.mMaxWidth = static_cast<int>(number("maxWidth", old.mEncoder.mMaxWidth, 0, 8192));
  tuning.mMaxFps = number("maxFps", old.mMaxFps, 0, 240);
  tuning.mSilenceAfterMs = static_cast<int>(number("silenceAfterMs", old.mSilenceAfterMs, 30, 2000));
  tuning.mReleaseAfterSeconds = number("releaseAfterSeconds", old.mReleaseAfterSeconds, 1, 120);
  return tuning;
}

}// namespace

StreamSender::StreamSender(const Crypto::KeyPair& key, std::wstring myName, SenderConfig config, Hooks hooks)
  : mKey(key), mMyName(std::move(myName)), mHooks(std::move(hooks)), mConfig(std::move(config)) {
  mThread = std::thread([this] {
    ThreadUtil::SetCurrentThreadName(L"Stream send");
    ThreadUtil::CatchAll("stream send", [this] {
      winrt::init_apartment(winrt::apartment_type::multi_threaded);
      Run();
      winrt::uninit_apartment();
    });
    SetThreadExecutionState(ES_CONTINUOUS);
  });
}

StreamSender::~StreamSender() {
  {
    std::scoped_lock lock(mMutex);
    mStop = true;
    if (mChannel) {
      mChannel->Shutdown();
    }
  }
  mWake.notify_all();
  if (mThread.joinable()) {
    mThread.join();
  }
}

void StreamSender::SetConfig(const SenderConfig& config) {
  {
    std::scoped_lock lock(mMutex);
    if (config == mConfig) {
      return;
    }
    mConfig = config;
    mConfigChanged = true;
  }
  mWake.notify_all();
}

void StreamSender::SendUnlink() {
  std::scoped_lock lock(mMutex);
  if (mChannel) {
    const auto bytes = ControlBytes(Json {{"type", "unlink"}});
    mChannel->Send(MessageControl, bytes);
    mChannel->Send(MessageBye, {});
  }
}

std::wstring StreamSender::Describe() const {
  std::scoped_lock lock(mMutex);
  return mState;
}

void StreamSender::SetState(std::wstring state) {
  {
    std::scoped_lock lock(mMutex);
    if (state == mState) {
      return;
    }
    mState = std::move(state);
  }
  if (mHooks.mChanged) {
    mHooks.mChanged();
  }
}

bool StreamSender::Wait(std::chrono::milliseconds time) {
  std::unique_lock lock(mMutex);
  mWake.wait_for(lock, time, [&] { return mStop.load() || mConfigChanged; });
  return !mStop;
}

bool StreamSender::WaitToLookAgain(std::chrono::milliseconds time, bool& networkChanged) {
  networkChanged = false;
  const auto changes = NetworkChanges();
  const auto until = std::chrono::steady_clock::now() + time;
  std::unique_lock lock(mMutex);
  while (!mStop && !mConfigChanged) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= until) {
      break;
    }
    mWake.wait_for(lock, std::min<std::chrono::steady_clock::duration>(until - now, std::chrono::milliseconds(500)));
    if (NetworkChanges() != changes) {
      networkChanged = true;
      break;
    }
  }
  return !mStop;
}

std::chrono::milliseconds RetryDelay(int failures, std::chrono::steady_clock::duration failingFor) {
  using namespace std::chrono_literals;
  if (failingFor >= 10min) {
    return 15s;
  }
  return failures <= 1 ? 2s : failures == 2 ? 3s : 5s;
}

void StreamSender::Run() {
  MediaFoundation mediaFoundation;
  constexpr int ConnectMs = 3000;// a home network answers in well under this
  int failures = 0;              // looks in a row that didn't link (since the last network change)
  int tries = 0;                 // the same, for the log, through network changes
  auto firstFailure = std::chrono::steady_clock::now();
  auto lastLogged = std::chrono::steady_clock::time_point {};
  while (!mStop) {
    SenderConfig config;
    {
      std::scoped_lock lock(mMutex);
      config = mConfig;
      mConfigChanged = false;
    }
    const auto name = config.mReceiverName.empty() ? std::wstring(L"the other computer") : config.mReceiverName;
    if (mUnlinked) {
      SetState(L"Unlinked by " + name + L". Type a new code from the receiving panel to link again.");
      Wait(std::chrono::hours(1));
      continue;
    }
    if (tries == 0) {
      SetState(L"Looking for " + name);
    }
    // Where to try, best first: whoever answers the search for its key now
    // (on whichever of the ten ports it has), then an address typed by
    // hand, then the last address that worked (ADR-054)
    struct Candidate {
      Endpoint mEndpoint;
      const char* mHow;
    };
    std::vector<Candidate> candidates;
    const auto add = [&](const Endpoint& endpoint, const char* how) {
      if (std::ranges::none_of(candidates, [&](const Candidate& c) { return c.mEndpoint == endpoint; })) {
        candidates.push_back({endpoint, how});
      }
    };
    std::vector<in_addr> asked;
    if (config.mAddress) {
      asked.push_back(config.mAddress->mAddress);
    }
    if (config.mLastAddress) {
      asked.push_back(config.mLastAddress->mAddress);
    }
    if (config.mAllowLoopback) {
      asked.push_back(Loopback());// tests: this PC, as pairing asks it too
    }
    for (const auto& reply: Discover(config.mPort, Crypto::Fingerprint(config.mReceiverKey), 800, asked, config.mAllowLoopback, config.mBroadcast)) {
      add(reply.mEndpoint, "it answered the search");
    }
    const bool found = !candidates.empty();
    if (config.mAddress) {
      add(*config.mAddress, "the address typed in Fine tuning");
    }
    if (config.mLastAddress) {
      add(*config.mLastAddress, "the last address it had");
    }
    bool connected = false;
    bool version = false;
    bool inactive = false;
    std::string why = found ? "" : "nothing answered the search for it";
    for (const auto& candidate: candidates) {
      if (mStop || !IsHomePeer(candidate.mEndpoint.mAddress, config.mAllowLoopback)) {
        continue;
      }
      SessionHello hello;
      hello.mLink = config.mLink;
      hello.mName = mMyName;
      hello.mApp = std::string(Product::Version);
      SessionReply reply;
      std::string attempt;
      auto channel = OpenSession(candidate.mEndpoint, mKey, config.mReceiverKey, hello, reply, ConnectMs, attempt);
      if (channel) {
        if (mHooks.mNames) {
          mHooks.mNames(config.mPanel, reply.mPanel, reply.mName);
        }
        if (tries > 0) {
          Log::Info("Streams: '{}' found after {} {}", StringUtil::Narrow(name), tries, tries == 1 ? "look" : "looks");
        }
        failures = 0;
        tries = 0;
        connected = true;
        RunSession(std::move(channel), candidate.mEndpoint, candidate.mHow);
        break;
      }
      if (reply.mStatus == SessionStatus::Unlinked) {
        Log::Info("Streams: '{}' no longer has this link; the panel is unlinked", StringUtil::Narrow(name));
        mUnlinked = true;
        if (mHooks.mUnlinked) {
          mHooks.mUnlinked(config.mPanel);
        }
        break;
      }
      version |= reply.mStatus == SessionStatus::Version;
      inactive |= reply.mStatus == SessionStatus::Inactive;
      why += std::format("{}{} ({}): {}", why.empty() ? "" : "; ", StringUtil::Narrow(EndpointText(candidate.mEndpoint)), candidate.mHow, attempt);
    }
    if (connected || mUnlinked || mStop) {
      continue;
    }
    const auto now = std::chrono::steady_clock::now();
    if (failures == 0 && tries == 0) {
      firstFailure = now;
    }
    ++failures;
    ++tries;
    if (version) {
      SetState(L"Update Open Desktop VR on " + name + L" (it runs another version)");
    } else if (inactive) {
      SetState(L"Waiting for " + name + L": the panel for this stream isn't on there (another profile is showing, or the panel is "
                                        L"turned off)");
    } else if (!found) {
      SetState(L"Waiting for " + name + L": not found on this network yet. Is Open Desktop VR running there?");
    } else {
      SetState(L"Waiting for " + name);
    }
    // The first miss, then once a minute: the log stays readable through a long wait
    if (tries == 1 || now - lastLogged >= std::chrono::minutes(1)) {
      lastLogged = now;
      Log::Info("Streams: '{}' wasn't reached{}: {}; looking again every few seconds", StringUtil::Narrow(name),
        tries == 1 ? std::string {} : std::format(" ({} looks so far)", tries), why);
    }
    bool networkChanged = false;
    if (!WaitToLookAgain(RetryDelay(failures, now - firstFailure), networkChanged)) {
      break;
    }
    if (networkChanged) {
      Log::Info("Streams: this computer's network changed; looking for '{}' now", StringUtil::Narrow(name));
      failures = 0;// soon again, as at first
      firstFailure = std::chrono::steady_clock::now();
    }
  }
}

void StreamSender::RunSession(std::unique_ptr<SecureChannel> channel, const Endpoint& endpoint, const char* how) {
  SenderConfig config;
  {
    std::scoped_lock lock(mMutex);
    config = mConfig;
    mChannel = channel.get();
  }
  const auto name = config.mReceiverName.empty() ? std::wstring(L"the other computer") : config.mReceiverName;
  mConnected = true;
  if (mHooks.mAddressWorked) {
    mHooks.mAddressWorked(config.mPanel, endpoint);
  }
  Log::Info("Streams: linked to '{}' at {} ({})", StringUtil::Narrow(name), StringUtil::Narrow(EndpointText(endpoint)), how);
  SendQueue queue;
  std::atomic<bool> ended {false};

  // What the receiving side asks for
  std::mutex tuningMutex;
  Tuning tuning;
  std::atomic<bool> tuningChanged {false};

  // The media, rebuilt when the window comes and goes or the tuning changes
  std::mutex mediaMutex;
  std::optional<VideoDevice> device;
  std::unique_ptr<VideoEncoder> encoder;
  std::unique_ptr<WindowFrames> capture;
  std::unique_ptr<LoopbackCapture> sound;
  std::unique_ptr<InputInjector> injector;
  std::unique_ptr<TextInputMonitor> textMonitor;
  std::shared_ptr<void> keepPainting;
  std::thread testPicture;
  std::thread testSound;
  std::atomic<bool> testStop {false};
  HWND window = nullptr;
  int64_t start = 0;
  std::atomic<uint64_t> sequence {0};
  std::atomic<uint64_t> skippedNetwork {0};
  std::atomic<uint64_t> soundPackets {0};
  std::atomic<int64_t> lastCapture {0};
  std::atomic<int> encodedWidth {0};
  std::atomic<int> encodedHeight {0};
  int statsLines = 0;

  const auto sendControl = [&](const Json& json) { queue.Push(MessageControl, ControlBytes(json)); };

  // ---- Reading what the receiving side sends
  std::thread reader([&] {
    ThreadUtil::SetCurrentThreadName(L"Stream send (reading)");
    ThreadUtil::CatchAll("stream send reading", [&] {
      uint8_t type = 0;
      std::vector<uint8_t> message;
      while (!ended && channel->Receive(type, message)) {
        if (type == MessageBye) {
          break;
        }
        if (type == MessageInput && message.size() == sizeof(InputEvent)) {
          InputEvent event {};
          std::memcpy(&event, message.data(), sizeof(event));
          std::scoped_lock lock(mediaMutex);
          if (injector) {
            injector->Handle(event);
          }
          if (textMonitor && (event.mKind == InputButtonDown || (event.mKind == InputKeyUp && event.mVk == VK_RETURN))) {
            // A tap may focus a text box: look again soon, as window panels do (VK-2)
            textMonitor->Poke(std::chrono::milliseconds(80), true);
            textMonitor->Poke(std::chrono::milliseconds(400), true);
          }
        } else if (type == MessageKeyRequest) {
          std::scoped_lock lock(mediaMutex);
          if (encoder) {
            encoder->RequestKeyframe();
          }
        } else if (type == MessageControl) {
          auto json = Json::parse(message.begin(), message.end(), nullptr, false);
          if (!json.is_object()) {
            continue;
          }
          const auto kind = json.value("type", std::string {});
          if (kind == "tuning") {
            std::scoped_lock lock(tuningMutex);
            const auto next = TuningFrom(json, tuning);
            if (!(next == tuning)) {
              tuning = next;
              tuningChanged = true;
            }
            if (const auto panel = json.find("panel"); panel != json.end() && panel->is_string() && mHooks.mNames) {
              mHooks.mNames(config.mPanel, StringUtil::Widen(StringUtil::TruncateUtf8(panel->get<std::string>(), 200)), name);
            }
          } else if (kind == "unlink") {
            Log::Info("Streams: '{}' removed its panel; this panel is unlinked", StringUtil::Narrow(name));
            mUnlinked = true;
            if (mHooks.mUnlinked) {
              mHooks.mUnlinked(config.mPanel);
            }
            break;
          }
        }
      }
    });
    ended = true;
    queue.Close();
    mWake.notify_all();
  });

  // ---- Sending, with a ping when there's nothing else (2 s)
  std::thread writer([&] {
    ThreadUtil::SetCurrentThreadName(L"Stream send (writing)");
    ThreadUtil::CatchAll("stream send writing", [&] {
      auto lastSent = std::chrono::steady_clock::now();
      while (!ended) {
        Outgoing out;
        if (queue.Pop(out, std::chrono::milliseconds(500))) {
          if (!channel->Send(out.mType, out.mPayload)) {
            break;
          }
          lastSent = std::chrono::steady_clock::now();
        } else if (queue.Closed()) {
          break;
        } else if (std::chrono::steady_clock::now() - lastSent > std::chrono::seconds(2)) {
          if (!channel->Send(MessagePing, {})) {
            break;
          }
          lastSent = std::chrono::steady_clock::now();
        }
      }
    });
    ended = true;
    mWake.notify_all();
  });

  const auto stopMedia = [&] {
    testStop = true;
    if (testPicture.joinable()) {
      testPicture.join();
    }
    if (testSound.joinable()) {
      testSound.join();
    }
    std::unique_ptr<WindowFrames> oldCapture;
    std::unique_ptr<LoopbackCapture> oldSound;
    std::unique_ptr<VideoEncoder> oldEncoder;
    {
      std::scoped_lock lock(mediaMutex);
      oldCapture = std::move(capture);
      oldSound = std::move(sound);
      if (injector) {
        injector->ReleaseAll(L"the window's stream stopped");
      }
      injector.reset();
      textMonitor.reset();
      keepPainting.reset();
      oldEncoder = std::move(encoder);
    }
    oldCapture.reset();// no more frames into the encoder
    oldSound.reset();
    if (oldEncoder) {
      oldEncoder->Close();
    }
    window = nullptr;
    mStreaming = false;
    SetThreadExecutionState(ES_CONTINUOUS);
  };

  const auto encoderOutput = [&](EncodedFrame&& frame) {
    VideoHeader header {};
    header.mPts = frame.pts;
    header.mSequence = static_cast<uint32_t>(sequence++);
    header.mKeyframe = frame.key ? 1 : 0;
    header.mWidth = static_cast<uint16_t>(encodedWidth.load());
    header.mHeight = static_cast<uint16_t>(encodedHeight.load());
    header.mContentLeft = static_cast<uint16_t>(frame.content.left);
    header.mContentTop = static_cast<uint16_t>(frame.content.top);
    header.mContentWidth = static_cast<uint16_t>(frame.content.right - frame.content.left);
    header.mContentHeight = static_cast<uint16_t>(frame.content.bottom - frame.content.top);
    if (!queue.Push(MessageVideo, Pack(&header, sizeof(header), frame.data.data(), frame.data.size()))) {
      ended = true;
    }
  };

  const auto soundOutput = [&](const int16_t* samples, uint32_t frames, int64_t stamp, uint64_t& sampleIndex, int64_t& expected) {
    // A jump in the capture's clock is a gap the receiving side fills
    if (expected != 0 && stamp - expected > 150'000) {
      sampleIndex += static_cast<uint64_t>((stamp - expected) * SampleRate / 10'000'000);
    }
    AudioHeader header {stamp - start, sampleIndex, frames};
    if (!queue.Push(MessageAudio, Pack(&header, sizeof(header), samples, static_cast<std::size_t>(frames) * Channels * 2))) {
      ended = true;
    }
    sampleIndex += frames;
    expected = stamp + static_cast<int64_t>(frames) * 10'000'000 / SampleRate;
    ++soundPackets;
  };

  const auto startMedia = [&](HWND found) -> bool {
    Tuning wanted;
    {
      std::scoped_lock lock(tuningMutex);
      wanted = tuning;
      tuningChanged = false;
    }
    try {
      if (!device) {
        device = CreateVideoDevice();
      }
      int width = 1280;
      int height = 720;
      std::wstring what = L"a test picture";
      if (!config.mTestSource) {
        RECT client {};
        if (!GetClientRect(found, &client) || client.right < 16 || client.bottom < 16) {
          return false;// minimized, or not drawn yet
        }
        width = client.right;
        height = client.bottom;
        const auto info = WindowUtil::Describe(found);
        what = info ? WindowUtil::ExecutableName(*info) : L"the window";
      }
      auto newEncoder = std::make_unique<VideoEncoder>();
      if (!newEncoder->Open(*device, width, height, wanted.mEncoder, encoderOutput)) {
        SetState(L"No hardware video encoder on this computer");
        return false;
      }
      Log::Info("Streams: sending {} at {}x{}: {}", StringUtil::Narrow(what), newEncoder->Width(), newEncoder->Height(),
        StringUtil::Narrow(newEncoder->Settings()));
      start = Clock::Now100ns();
      // Times and samples start from zero again: the receiving side starts
      // its clock afresh (SM-17). Queued before any of the new run's media.
      sendControl(Json {{"type", "run"}});
      encodedWidth = newEncoder->Width();
      encodedHeight = newEncoder->Height();
      {
        std::scoped_lock lock(mediaMutex);
        encoder = std::move(newEncoder);
      }
      const int64_t minimumGap = wanted.mMaxFps > 0 ? static_cast<int64_t>(10'000'000 / wanted.mMaxFps) : 0;
      if (config.mTestSource) {
        testStop = false;
        // Synthetic: a 2-frame white flash and a 60 ms beep together every 2 s
        testPicture = std::thread([&] {
          ThreadUtil::CatchAll("stream test picture", [&] {
            D3D11_TEXTURE2D_DESC desc {};
            desc.Width = 1280;
            desc.Height = 720;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            winrt::com_ptr<ID3D11Texture2D> texture;
            winrt::com_ptr<ID3D11RenderTargetView> target;
            winrt::check_hresult(device->device->CreateTexture2D(&desc, nullptr, texture.put()));
            winrt::check_hresult(device->device->CreateRenderTargetView(texture.get(), nullptr, target.put()));
            for (int64_t n = 0; !testStop && !ended; ++n) {
              const int64_t pts = 5'000'000 + n * 10'000'000 / 30;
              while (!testStop && Clock::Now100ns() - start < pts) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
              }
              const float level = (n % 60) < 2 ? 1.0f : 0.1f;
              const float colour[4] = {level, level, level, 1.0f};
              device->context->ClearRenderTargetView(target.get(), colour);
              if (queue.Bytes() <= SkipCapturesAbove) {
                std::scoped_lock lock(mediaMutex);
                if (encoder) {
                  encoder->Submit(texture.get(), RECT {0, 0, 1280, 720}, pts);
                }
              }
            }
          });
        });
        testSound = std::thread([&] {
          ThreadUtil::CatchAll("stream test sound", [&] {
            std::vector<int16_t> block(480 * Channels);
            uint64_t sampleIndex = 0;
            int64_t expected = 0;
            for (uint64_t s = 0; !testStop && !ended; s += 480) {
              const int64_t pts = 5'000'000 + static_cast<int64_t>(s) * 10'000'000 / SampleRate;
              while (!testStop && Clock::Now100ns() - start < pts) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
              }
              for (uint32_t i = 0; i < 480; ++i) {
                const uint64_t sample = s + i;
                const bool beep = sample % (SampleRate * 2) < SampleRate * 6 / 100;
                const auto value = static_cast<int16_t>(beep ? 0.3 * 32767.0 * std::sin(2.0 * std::numbers::pi * 1000.0 * static_cast<double>(sample) / SampleRate) : 0.0);
                block[i * 2] = value;
                block[i * 2 + 1] = value;
              }
              soundOutput(block.data(), 480, start + pts, sampleIndex, expected);
            }
          });
        });
        mStreaming = true;
        return true;
      }
      // The window's picture
      auto newCapture = std::make_unique<WindowFrames>();
      std::wstring detail;
      const bool captured = newCapture->Start(*device, found, [&, minimumGap](ID3D11Texture2D* texture, const RECT& inside, int64_t shownAt) {
        if (queue.Bytes() > SkipCapturesAbove) {
          ++skippedNetwork;
          return;
        }
        if (minimumGap > 0) {
          if (shownAt - lastCapture.load() < minimumGap) {
            return;// the panel's "Most updates a second"
          }
          lastCapture = shownAt;
        }
        std::scoped_lock lock(mediaMutex);
        if (encoder) {
          encoder->Submit(texture, inside, shownAt - start);
        }
      }, detail);
      if (!captured) {
        Log::Warning("Streams: {}", StringUtil::Narrow(detail));
        return false;
      }
      // Its program's sound
      DWORD processId = 0;
      GetWindowThreadProcessId(found, &processId);
      auto newSound = std::make_unique<LoopbackCapture>();
      std::wstring soundError;
      auto sampleIndex = std::make_shared<uint64_t>(0);
      auto expected = std::make_shared<int64_t>(0);
      const bool sounding = newSound->Start(processId, [&, sampleIndex, expected](const int16_t* samples, uint32_t frames, int64_t stamp) {
        soundOutput(samples, frames, stamp, *sampleIndex, *expected);
      }, soundError, wanted.mSilenceAfterMs);
      if (!sounding) {
        Log::Warning("Streams: {}; sending the picture only", StringUtil::Narrow(soundError));
      }
      // Input into it, and its text boxes for the keyboard
      auto newInjector = std::make_unique<InputInjector>(found, config.mLogInput);
      newInjector->SetReleaseAfter(wanted.mReleaseAfterSeconds);
      auto monitor = std::make_unique<TextInputMonitor>([&, found](HWND, const TextInputMonitor::State& state) {
        Json text {{"type", "text"}, {"typing", state.mTyping}};
        RECT client {};
        if (state.mCaret && GetClientRect(found, &client) && client.right > 0 && client.bottom > 0) {
          POINT topLeft {state.mCaret->left, state.mCaret->top};
          POINT bottomRight {state.mCaret->right, state.mCaret->bottom};
          ScreenToClient(found, &topLeft);
          ScreenToClient(found, &bottomRight);
          text["caret"] = Json::array({static_cast<double>(topLeft.x) / client.right, static_cast<double>(topLeft.y) / client.bottom,
            static_cast<double>(bottomRight.x) / client.right, static_cast<double>(bottomRight.y) / client.bottom});
        }
        sendControl(text);
      });
      monitor->SetWindow(found);
      {
        std::scoped_lock lock(mediaMutex);
        capture = std::move(newCapture);
        sound = std::move(newSound);
        injector = std::move(newInjector);
        textMonitor = std::move(monitor);
        if (mHooks.mKeepPainting) {
          keepPainting = mHooks.mKeepPainting(config.mPanel, found);
        }
      }
      window = found;
      mStreaming = true;
      // Awake while it streams: no sleep, no screen off
      SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
      const bool whole = sound && sound->CapturedFrom() == LoopbackCapture::Source::WholeComputer;
      SetState(L"Streaming " + what + L" to " + name + (whole ? L" (with everything this computer plays: Windows 10 can't take one program's sound)" : L""));
      sendControl(Json {{"type", "status"}, {"text", ""}});
      return true;
    } catch (const winrt::hresult_error& error) {
      Log::Warning("Streams: the window's stream couldn't start: {}", StringUtil::Narrow(HrText(error.code())));
      return false;
    }
  };

  auto nextFind = std::chrono::steady_clock::now();
  auto nextStats = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  bool announcedWaiting = false;
  while (!mStop && !ended) {
    {
      std::unique_lock lock(mMutex);
      mWake.wait_for(lock, std::chrono::milliseconds(250), [&] { return mStop.load() || ended.load() || mConfigChanged; });
      if (mConfigChanged) {
        mConfigChanged = false;
        const auto previous = config;
        config = mConfig;
        if (!(config.mWindow == previous.mWindow)) {
          lock.unlock();
          stopMedia();
          lock.lock();
        }
      }
    }
    if (mStop || ended) {
      break;
    }
    if (tuningChanged && mStreaming) {
      Log::Info("Streams: the receiving side changed its tuning; starting the window's stream again");
      stopMedia();
    }
    if (mStreaming && !config.mTestSource) {
      bool gone = !IsWindow(window);
      {
        std::scoped_lock lock(mediaMutex);
        gone |= capture && capture->Ended();
      }
      if (gone) {
        Log::Info("Streams: the window closed");
        stopMedia();
      }
    }
    if (!mStreaming && std::chrono::steady_clock::now() >= nextFind) {
      nextFind = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      HWND found = nullptr;
      if (!config.mTestSource) {
        if (const auto match = WindowMatch::FindWindow(config.mWindow); match && !IsIconic(match->mWindow)) {
          found = match->mWindow;
        }
      }
      if ((config.mTestSource || found) && startMedia(found)) {
        announcedWaiting = false;
      } else if (!announcedWaiting) {
        announcedWaiting = true;
        const bool none = config.mWindow == WindowMatch::Rule {};
        SetState(none ? L"Choose which window to send" : L"Linked to " + name + L"; waiting for the window (it may be closed or minimized)");
        sendControl(Json {{"type", "status"}, {"text", none ? "no window chosen on the sending computer" : "waiting for its window"}});
      }
    }
    {
      std::scoped_lock lock(mediaMutex);
      if (injector) {
        injector->CheckIdle();
      }
    }
    if (std::chrono::steady_clock::now() >= nextStats) {
      nextStats += std::chrono::seconds(10);
      EncoderStats stats;
      uint64_t frames = 0;
      double silenceMs = 0;
      InputInjector::Stats input;
      {
        std::scoped_lock lock(mediaMutex);
        if (encoder) {
          stats = encoder->TakeStats();
        }
        if (capture) {
          frames = capture->TakeFrames();
        }
        if (sound) {
          silenceMs = sound->TakeSilenceMs();
        }
        if (injector) {
          input = injector->TakeStats();
        }
      }
      const auto line = std::format("captured {:.1f}/s; encoded {} ({} keyframes), {:.1f} Mbps, {:.1f} ms average, {:.1f} worst; skipped {} "
                                    "busy, {} replaced, {} for the network; queue {} KB; sound packets {} (silence over holes {:.0f} ms); "
                                    "input {} moves, {} presses, {} wheel turns, {} keys, {} blocked, {} held back, {} refused",
        frames / 10.0, stats.output, stats.keyframes, stats.bytes * 8.0 / 10.0 / 1e6, stats.output ? stats.latencySumMs / stats.output : 0.0,
        stats.latencyMaxMs, stats.skippedBusy, stats.replaced, skippedNetwork.exchange(0), queue.Bytes() / 1024, soundPackets.exchange(0),
        silenceMs, input.moves, input.buttons, input.wheels, input.keys, input.blocked, input.notInFront + input.covered, input.failed);
      if (mStreaming) {
        sendControl(Json {{"type", "stats"}, {"line", line}});
      }
      if (++statsLines % 6 == 0) {
        Log::Info("Streams: sending (10 s): {}", line);// once a minute in the log
      }
    }
  }
  stopMedia();
  queue.Close();
  channel->Shutdown();
  if (reader.joinable()) {
    reader.join();
  }
  if (writer.joinable()) {
    writer.join();
  }
  {
    std::scoped_lock lock(mMutex);
    mChannel = nullptr;
  }
  mConnected = false;
  if (queue.Overflowed()) {
    Log::Info("Streams: nothing was read at the other end; the link was ended");
  }
  Log::Info("Streams: the link to '{}' ended", StringUtil::Narrow(name));
}

}// namespace OpenDesktopVR::Streams
