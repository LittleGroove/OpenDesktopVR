// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): the sending side of one stream panel. It finds
// the receiving PC (an address chosen by hand, then discovery by its key,
// then the last address that answered), opens a session and, while the
// panel's window exists, streams its picture and its program's sound, and
// plays the receiving side's input into it. A dropped link comes back by
// itself, with backoff (SM-14).
#pragma once

#include <OpenDesktopVR/StreamLink.hpp>
#include <OpenDesktopVR/StreamNet.hpp>
#include <OpenDesktopVR/WindowMatch.hpp>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace OpenDesktopVR::Streams {

struct SenderConfig {
  uint64_t mPanel {0};
  LinkId mLink {};
  Key32 mReceiverKey {};
  std::wstring mReceiverName;
  std::optional<Endpoint> mLastAddress;
  std::optional<Endpoint> mAddress;// Fine tuning: chosen by hand
  WindowMatch::Rule mWindow;
  uint16_t mPort {DefaultPort};
  bool mAllowLoopback {false};// tests: this computer
  bool mBroadcast {true};     // tests: no broadcasts
  bool mLogInput {false};     // tests: report input instead of sending it
  bool mTestSource {false};   // tests: flashes and beeps instead of a window
  bool operator==(const SenderConfig&) const = default;
};

class StreamSender {
 public:
  struct Hooks {
    // Keeps a covered browser drawing (CT-3): the app helper's lease
    std::function<std::shared_ptr<void>(uint64_t panel, HWND window)> mKeepPainting;
    // The address that answered, to try first next time
    std::function<void(uint64_t panel, const Endpoint& address)> mAddressWorked;
    // The receiving side's names for its panel and itself
    std::function<void(uint64_t panel, const std::wstring& panelName, const std::wstring& computerName)> mNames;
    // The receiving side removed its panel, or forgot the link
    std::function<void(uint64_t panel)> mUnlinked;
    // Something to show changed
    std::function<void()> mChanged;
  };
  StreamSender(const Crypto::KeyPair& key, std::wstring myName, SenderConfig config, Hooks hooks);
  ~StreamSender();
  StreamSender(const StreamSender&) = delete;
  StreamSender& operator=(const StreamSender&) = delete;

  // The window or the address changed (a new link makes a new sender)
  void SetConfig(const SenderConfig& config);
  // Removing the panel: tells the receiving PC, if it can within a few seconds
  void SendUnlink();
  // Connected and sending a window
  bool Streaming() const noexcept {
    return mStreaming.load();
  }
  bool Connected() const noexcept {
    return mConnected.load();
  }
  std::wstring Describe() const;

 private:
  struct Media;
  void Run();
  void RunSession(std::unique_ptr<SecureChannel> channel, const Endpoint& endpoint);
  void SetState(std::wstring state);
  bool Wait(std::chrono::milliseconds time);

  Crypto::KeyPair mKey;
  std::wstring mMyName;
  Hooks mHooks;
  mutable std::mutex mMutex;
  std::condition_variable mWake;
  SenderConfig mConfig;
  bool mConfigChanged {false};
  std::wstring mState;
  std::atomic<bool> mStop {false};
  std::atomic<bool> mConnected {false};
  std::atomic<bool> mStreaming {false};
  bool mUnlinked {false};
  SecureChannel* mChannel {nullptr};// the session's, while one runs (under mMutex)
  std::thread mThread;
};

}// namespace OpenDesktopVR::Streams
