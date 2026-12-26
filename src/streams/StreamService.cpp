// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): the links of every stream panel.

#include <OpenDesktopVR/StreamService.hpp>

#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/Product.hpp>
#include <OpenDesktopVR/StreamDiscovery.hpp>
#include <OpenDesktopVR/StreamKeys.hpp>
#include <OpenDesktopVR/StringUtil.hpp>
#include <OpenDesktopVR/ThreadUtil.hpp>

#include <algorithm>
#include <format>

namespace OpenDesktopVR::Streams {

namespace {

constexpr int HandshakeTimeoutMs = 5000;
constexpr int MaxHandshakes = 4;// more at once are closed at once (SM-4)

std::optional<Key32> KeyFromHex(const std::string& hex) {
  Key32 key {};
  return Crypto::FromHex(hex, key) ? std::optional<Key32> {key} : std::nullopt;
}

std::optional<LinkId> LinkFromHex(const std::string& hex) {
  LinkId id {};
  return ParseLinkId(hex, id) ? std::optional<LinkId> {id} : std::nullopt;
}

bool Linked(const PanelDefinition& panel) {
  return !panel.mStream.mUnlinked && LinkFromHex(panel.mStream.mLink) && KeyFromHex(panel.mStream.mPeerKey);
}

std::wstring CodeText(const std::string& code) {
  return code.size() == 6 ? StringUtil::Widen(code.substr(0, 3) + " " + code.substr(3)) : StringUtil::Widen(code);
}

}// namespace

struct StreamService::PairJob {
  std::thread mThread;
  std::wstring mState;
  std::atomic<bool> mRunning {true};
};

bool StreamService::IsLinked(const PanelDefinition& panel) {
  return Linked(panel);
}

StreamService::StreamService(Options options) : mOptions(std::move(options)), mComputerName(Streams::ComputerName()) {
  if (!mWinsock.Ok()) {
    Log::Warning("Streams: Windows' networking didn't start; streams are off");
    return;
  }
  bool created = false;
  mKey = LoadOrCreateMachineKey(mOptions.mKeyFile, created);
  if (mKey) {
    Log::Info("Streams: this computer's key {} ({}); port {}", Crypto::Fingerprint(mKey->mPublic), created ? "made now" : "kept",
      mOptions.mPort);
  }
  if (mOptions.mTestInstance) {
    mFirewall = Firewall::Present;// tests never touch the real firewall (SM-8)
  }
}

// A sender may be waiting on a connection (up to 5 s) or a search: it's let
// go of on a thread of its own, never on the UI thread that removed its panel.
// Its calls back (an unlinked panel, names) find no panel and do nothing.
void StreamService::Retire(std::vector<std::unique_ptr<StreamSender>> senders) {
  if (senders.empty()) {
    return;
  }
  std::scoped_lock lock(mRetireMutex);
  std::erase_if(mRetiring, [](Retiring& retiring) {
    if (!retiring.mDone->load()) {
      return false;
    }
    retiring.mThread.join();
    return true;
  });
  auto done = std::make_shared<std::atomic<bool>>(false);
  std::thread thread([senders = std::move(senders), done]() mutable {
    ThreadUtil::CatchAll("letting go of stream senders", [&] { senders.clear(); });
    done->store(true);
  });
  mRetiring.push_back({std::move(thread), std::move(done)});
}

StreamService::~StreamService() {
  {
    std::scoped_lock lock(mRetireMutex);
    for (auto& retiring: mRetiring) {
      retiring.mThread.join();
    }
    mRetiring.clear();
  }
  StopListening();
  std::map<uint64_t, std::unique_ptr<StreamSender>> senders;
  std::map<uint64_t, std::shared_ptr<StreamReceiver>> receivers;
  std::map<uint64_t, std::shared_ptr<PairJob>> jobs;
  {
    std::scoped_lock lock(mMutex);
    senders.swap(mSenders);
    receivers.swap(mReceivers);
    jobs.swap(mPairJobs);
  }
  senders.clear();
  for (auto& [id, receiver]: receivers) {
    receiver->Shutdown();
  }
  receivers.clear();
  for (auto& [id, job]: jobs) {
    if (job->mThread.joinable()) {
      job->mThread.join();
    }
  }
  if (mFirewallThread.joinable()) {
    mFirewallThread.join();
  }
}

// ---- Panels ------------------------------------------------------------------

SenderConfig StreamService::SenderConfigFor(const PanelDefinition& panel) const {
  SenderConfig config;
  config.mPanel = panel.mID;
  config.mLink = LinkFromHex(panel.mStream.mLink).value_or(LinkId {});
  config.mReceiverKey = KeyFromHex(panel.mStream.mPeerKey).value_or(Key32 {});
  config.mReceiverName = panel.mStream.mPeerName;
  Endpoint endpoint;
  if (ParseEndpoint(StringUtil::Widen(panel.mStream.mPeerAddress), endpoint, mOptions.mPort)) {
    config.mLastAddress = endpoint;
  }
  if (!panel.mStream.mAddress.empty() && ParseEndpoint(panel.mStream.mAddress, endpoint, mOptions.mPort)) {
    config.mAddress = endpoint;
  }
  config.mWindow = panel.mWindow;
  config.mPort = mOptions.mPort;
  config.mAllowLoopback = mOptions.mTestInstance;
  config.mBroadcast = !mOptions.mTestInstance;
  config.mLogInput = mOptions.mLogInput;
  config.mTestSource = mOptions.mTestSource;
  return config;
}

ReceiverSettings StreamService::ReceiverSettingsFor(const PanelDefinition& panel) const {
  const auto& stream = panel.mStream;
  ReceiverSettings settings;
  settings.mPlayer.mStartBufferMs = stream.mBufferMs;
  settings.mPlayer.mMaxBufferMs = stream.mMaxBufferMs;
  settings.mPlayer.mUnderrunStepMs = stream.mUnderrunStepMs;
  settings.mPlayer.mMaxRatePpm = stream.mMaxRatePpm;
  settings.mSoundDelayMs = stream.mSoundDelayMs;
  settings.mHeadsetTiming = stream.mHeadsetTiming;
  settings.mVolume = stream.mVolume;
  settings.mMuted = stream.mMuted;
  settings.mMuteWhileHidden = stream.mMuteWhileHidden;
  settings.mTuning.mMeanMbps = stream.mMeanMbps;
  settings.mTuning.mPeakMbps = stream.mPeakMbps;
  settings.mTuning.mKeyframeSeconds = stream.mKeyframeSeconds;
  settings.mTuning.mMaxWidth = stream.mMaxWidth;
  settings.mTuning.mMaxFps = panel.mMaxUpdatesPerSecond;
  settings.mTuning.mSilenceAfterMs = stream.mSilenceAfterMs;
  settings.mTuning.mReleaseAfterSeconds = stream.mReleaseAfterSeconds;
  settings.mPanelName = panel.mName;
  return settings;
}

void StreamService::SetPanels(const std::vector<PanelDefinition>& panels, const std::vector<PanelDefinition>& elsewhere) {
  if (!mKey) {
    return;
  }
  // Workers going away are destroyed after the lock: their threads may be
  // calling back into this service
  std::vector<std::unique_ptr<StreamSender>> oldSenders;
  std::vector<std::shared_ptr<StreamReceiver>> oldReceivers;
  bool anyReceiving = false;
  {
    std::scoped_lock lock(mMutex);
    std::map<uint64_t, PanelDefinition> active;
    for (const auto& panel: panels) {
      if (panel.mKind == PanelKind::Stream && panel.mEnabled) {
        active[panel.mID] = panel;
      }
    }
    mPanels = active;
    // Receiving links that aren't on now: turned off here, or in a profile
    // that isn't showing (ADR-054)
    mKnownLinks.clear();
    const auto remember = [&](const PanelDefinition& panel) {
      if (panel.mKind == PanelKind::Stream && IsReceivingStream(panel) && Linked(panel) && !active.contains(panel.mID)) {
        mKnownLinks[{panel.mStream.mLink, panel.mStream.mPeerKey}] = panel.mName;
      }
    };
    std::ranges::for_each(panels, remember);
    std::ranges::for_each(elsewhere, remember);
    anyReceiving = !mKnownLinks.empty();
    for (auto it = mSenders.begin(); it != mSenders.end();) {
      const auto panel = active.find(it->first);
      // A new link (linked again) needs a new sender
      const bool keep = panel != active.end() && IsSendingStream(panel->second) && Linked(panel->second)
        && panel->second.mStream.mLink == mSenderLinks[it->first];
      if (!keep) {
        oldSenders.push_back(std::move(it->second));
        mSenderLinks.erase(it->first);
        it = mSenders.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = mReceivers.begin(); it != mReceivers.end();) {
      const auto panel = active.find(it->first);
      if (panel == active.end() || !IsReceivingStream(panel->second)) {
        oldReceivers.push_back(std::move(it->second));
        it = mReceivers.erase(it);
      } else {
        ++it;
      }
    }
    for (const auto& [id, panel]: active) {
      if (IsSendingStream(panel) && Linked(panel)) {
        const auto config = SenderConfigFor(panel);
        if (const auto sender = mSenders.find(id); sender != mSenders.end()) {
          sender->second->SetConfig(config);
        } else {
          StreamSender::Hooks hooks;
          hooks.mKeepPainting = mOptions.mKeepPainting;
          hooks.mAddressWorked = [this](uint64_t panelID, const Endpoint& address) {
            const auto text = StringUtil::Narrow(EndpointText(address));
            Queue(panelID, [text](PanelDefinition& definition) { definition.mStream.mPeerAddress = text; });
          };
          hooks.mNames = [this](uint64_t panelID, const std::wstring& panelName, const std::wstring& computerName) {
            Queue(panelID, [panelName, computerName](PanelDefinition& definition) {
              if (!panelName.empty()) {
                definition.mStream.mReceiverPanelName = panelName;
              }
              if (!computerName.empty()) {
                definition.mStream.mPeerName = computerName;
              }
            });
          };
          hooks.mUnlinked = [this](uint64_t panelID) {
            Queue(panelID, [](PanelDefinition& definition) { definition.mStream.mUnlinked = true; });
          };
          hooks.mChanged = mOptions.mNotifyUi;
          mSenders[id] = std::make_unique<StreamSender>(*mKey, mComputerName, config, std::move(hooks));
          mSenderLinks[id] = panel.mStream.mLink;
        }
      } else if (IsReceivingStream(panel)) {
        anyReceiving = true;
        const auto settings = ReceiverSettingsFor(panel);
        if (const auto receiver = mReceivers.find(id); receiver != mReceivers.end()) {
          receiver->second->SetSettings(settings);
        } else {
          StreamReceiver::Hooks hooks;
          hooks.mAdapter = mOptions.mRenderAdapter;
          hooks.mSeenAt = mOptions.mSeenAt;
          hooks.mText = mOptions.mText;
          hooks.mUnlinked = [this](uint64_t panelID) {
            Queue(panelID, [](PanelDefinition& definition) { definition.mStream.mUnlinked = true; });
          };
          hooks.mSilent = mOptions.mSilent;
          mReceivers[id] = std::make_shared<StreamReceiver>(id, settings, std::move(hooks));
        }
      }
    }
  }
  Retire(std::move(oldSenders));
  for (auto& receiver: oldReceivers) {
    receiver->Shutdown();
  }
  oldReceivers.clear();
  if (anyReceiving) {
    StartListening();
  } else {
    StopListening();
  }
}

void StreamService::SetShown(uint64_t panel, bool shown) {
  std::shared_ptr<StreamReceiver> receiver;
  {
    std::scoped_lock lock(mMutex);
    if (const auto it = mReceivers.find(panel); it != mReceivers.end()) {
      receiver = it->second;
    }
  }
  if (receiver) {
    receiver->SetShown(shown);
  }
}

void StreamService::Queue(uint64_t panel, std::function<void(PanelDefinition&)> apply) {
  {
    std::scoped_lock lock(mMutex);
    // The snapshot first, so a session right after (a new link) finds it
    if (const auto it = mPanels.find(panel); it != mPanels.end()) {
      apply(it->second);
    }
    mUpdates.push_back({panel, std::move(apply)});
  }
  if (mOptions.mNotifyUi) {
    mOptions.mNotifyUi();
  }
}

std::vector<StreamService::PanelUpdate> StreamService::TakeUpdates() {
  std::scoped_lock lock(mMutex);
  std::vector<PanelUpdate> updates;
  updates.swap(mUpdates);
  return updates;
}

std::optional<PanelDefinition> StreamService::PanelLocked(uint64_t panel) const {
  const auto it = mPanels.find(panel);
  return it == mPanels.end() ? std::nullopt : std::optional<PanelDefinition> {it->second};
}

// ---- Listening (the receiving side) -------------------------------------------

void StreamService::StartListening() {
  std::scoped_lock lock(mListenMutex);
  if (mListenThread.joinable() || !mKey) {
    return;
  }
  mListenStop = false;
  mListenThread = std::thread([this] {
    ThreadUtil::SetCurrentThreadName(L"Stream listen");
    ThreadUtil::CatchAll("stream listen", [this] { Listen(); });
    mListenPort = 0;
  });
}

void StreamService::StopListening() {
  std::scoped_lock lock(mListenMutex);
  if (!mListenThread.joinable()) {
    return;
  }
  mListenStop = true;
  mListenThread.join();
  SetListenProblem({});
  Log::Info("Streams: stopped waiting for sending computers");
}

std::wstring StreamService::ListenProblem() const {
  std::scoped_lock lock(mProblemMutex);
  return mListenProblem;
}

void StreamService::SetListenProblem(std::wstring problem) {
  {
    std::scoped_lock lock(mProblemMutex);
    if (problem == mListenProblem) {
      return;
    }
    mListenProblem = std::move(problem);
  }
  if (mOptions.mNotifyUi) {
    mOptions.mNotifyUi();
  }
}

AcceptHandlers StreamService::Handlers() {
  AcceptHandlers handlers;
  handlers.mDecide = [this](const Key32& caller, const SessionHello& hello) {
    SessionReply reply;
    reply.mName = mComputerName;
    reply.mStatus = SessionStatus::Unlinked;
    const auto link = LinkIdText(hello.mLink);
    const auto key = Crypto::ToHex(caller);
    std::scoped_lock lock(mMutex);
    for (const auto& [id, panel]: mPanels) {
      if (IsReceivingStream(panel) && !panel.mStream.mUnlinked && panel.mStream.mLink == link && panel.mStream.mPeerKey == key) {
        reply.mStatus = SessionStatus::Ok;
        reply.mPanel = panel.mName;
        return reply;
      }
    }
    // Kept, but not on now: never "unlinked", which would end the link on
    // the other side for good (ADR-054)
    if (const auto known = mKnownLinks.find({link, key}); known != mKnownLinks.end()) {
      reply.mStatus = SessionStatus::Inactive;
      reply.mPanel = known->second;
    }
    return reply;
  };
  handlers.mSession = [this](std::unique_ptr<SecureChannel> channel, const Key32& caller, const SessionHello& hello) {
    const auto link = LinkIdText(hello.mLink);
    const auto key = Crypto::ToHex(caller);
    std::shared_ptr<StreamReceiver> receiver;
    uint64_t panelID = 0;
    bool renamed = false;
    {
      std::scoped_lock lock(mMutex);
      for (const auto& [id, panel]: mPanels) {
        if (IsReceivingStream(panel) && panel.mStream.mLink == link && panel.mStream.mPeerKey == key) {
          panelID = id;
          renamed = !hello.mName.empty() && hello.mName != panel.mStream.mPeerName;
          if (const auto it = mReceivers.find(id); it != mReceivers.end()) {
            receiver = it->second;
          }
          break;
        }
      }
    }
    if (renamed) {
      const auto name = hello.mName;
      Queue(panelID, [name](PanelDefinition& definition) { definition.mStream.mPeerName = name; });
    }
    if (receiver) {
      receiver->Attach(std::move(channel), hello.mName);
      if (mOptions.mNotifyUi) {
        mOptions.mNotifyUi();
      }
    }
  };
  handlers.mPaired = [this](uint64_t panel, const PairDetails& sender) -> std::optional<PairDetails> {
    PairDetails mine;
    {
      std::scoped_lock lock(mMutex);
      const auto definition = PanelLocked(panel);
      if (!definition || !IsReceivingStream(*definition)) {
        return std::nullopt;
      }
      mine.mPanel = definition->mName;
    }
    mine.mName = mComputerName;
    mine.mLink = NewLinkId();
    mine.mApp = std::string(Product::Version);
    const auto link = LinkIdText(mine.mLink);
    const auto key = Crypto::ToHex(sender.mKey);
    const auto name = sender.mName;
    Log::Info("Streams: linked panel {:016x} with '{}'", panel, StringUtil::Narrow(name));
    Queue(panel, [link, key, name](PanelDefinition& definition) {
      definition.mStream.mLink = link;
      definition.mStream.mPeerKey = key;
      definition.mStream.mPeerName = name;
      definition.mStream.mUnlinked = false;
    });
    return mine;
  };
  return handlers;
}

// The listening thread: the first free of the ten ports for TCP, then for
// UDP discovery (the same number if it can), tried again every few seconds
// while they can't be had; then connections, each on a thread of its own
void StreamService::Listen() {
  const auto handlers = Handlers();
  in_addr any {};
  if (mOptions.mTestInstance) {
    any = Loopback();
  }
  const auto range = StringUtil::Narrow(PortRangeText(mOptions.mPort));
  constexpr auto RetryEvery = std::chrono::seconds(5);
  Socket listener;
  std::unique_ptr<DiscoveryResponder> discovery;
  auto nextListen = std::chrono::steady_clock::now();
  auto nextDiscovery = nextListen;
  auto lastProblemLog = std::chrono::steady_clock::time_point {};
  auto lastCrowdLog = std::chrono::steady_clock::time_point {};
  int failedLooks = 0;
  int selectErrors = 0;
  std::vector<std::thread> connections;
  const auto problem = [&](std::wstring text, const std::string& log) {
    const auto now = std::chrono::steady_clock::now();
    if (now - lastProblemLog >= std::chrono::minutes(1)) {
      lastProblemLog = now;
      Log::Warning("Streams: {}; trying again every {} s", log, RetryEvery.count());
    }
    SetListenProblem(std::move(text));
  };
  while (!mListenStop) {
    const auto now = std::chrono::steady_clock::now();
    if (!listener.Valid() && now >= nextListen) {
      nextListen = now + RetryEvery;
      std::wstring firstUser;
      int firstError = 0;
      for (uint16_t i = 0; i < PortCount && !listener.Valid(); ++i) {
        const auto port = static_cast<uint16_t>(mOptions.mPort + i);
        int error = 0;
        listener = Streams::Listen(any, port, error);
        if (listener.Valid()) {
          mListenPort = port;
          Log::Info("Streams: waiting for sending computers on port {}{}", port,
            i == 0 ? std::string {}
                   : std::format(" ({} was taken, {}: {})", mOptions.mPort,
                       firstUser.empty() ? std::string {"by another program"} : "by " + StringUtil::Narrow(firstUser),
                       SocketErrorText(firstError)));
          if (failedLooks > 0) {
            Log::Info("Streams: a port was free after {} tries", failedLooks + 1);
          }
        } else if (i == 0) {
          firstError = error;
          firstUser = PortUser(port, true, error);
        }
      }
      if (!listener.Valid()) {
        ++failedLooks;
        const auto who = firstUser.empty() ? std::wstring(L"by another program") : L"by " + firstUser;
        problem(std::format(L"Sending computers can't reach this PC: its streams ports ({}) are all in use, {} {}. It keeps trying.",
                  PortRangeText(mOptions.mPort), mOptions.mPort, who),
          std::format("can't wait for sending computers: ports {} are all in use ({}: {}, {})", range, mOptions.mPort,
            SocketErrorText(firstError), StringUtil::Narrow(who)));
        continue;
      }
      failedLooks = 0;
      nextDiscovery = now;
      SetListenProblem({});
    }
    if (!listener.Valid()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      continue;
    }
    if ((!discovery || !discovery->Running()) && now >= nextDiscovery) {
      nextDiscovery = now + RetryEvery;
      discovery.reset();
      const uint16_t tcpPort = mListenPort.load();
      std::vector<uint16_t> order {tcpPort};
      for (uint16_t i = 0; i < PortCount; ++i) {
        if (const auto port = static_cast<uint16_t>(mOptions.mPort + i); port != tcpPort) {
          order.push_back(port);
        }
      }
      for (const auto port: order) {
        auto responder = std::make_unique<DiscoveryResponder>(any, port, [this, tcpPort] {
          DiscoveryInfo info;
          info.mFingerprint = Crypto::Fingerprint(mKey->mPublic);
          info.mPairingOpen = mDesk.IsOpen();
          info.mTcpPort = tcpPort;
          return info;
        }, mOptions.mTestInstance);
        if (responder->Running()) {
          if (port != tcpPort) {
            Log::Info("Streams: answering searches on UDP port {} ({} is in use)", port, tcpPort);
          }
          discovery = std::move(responder);
          SetListenProblem({});
          break;
        }
      }
      if (!discovery) {
        const auto who = PortUser(tcpPort, false, 0);
        problem(std::format(L"Sending computers can't find this PC by searching: its streams ports ({}) are all in use for UDP{}. "
                            L"Ones linked before still try its last address. It keeps trying.",
                  PortRangeText(mOptions.mPort), who.empty() ? L"" : L", " + std::to_wstring(tcpPort) + L" by " + who),
          std::format("discovery couldn't start: UDP ports {} are all in use{}", range,
            who.empty() ? std::string {} : std::format(" ({} by {})", tcpPort, StringUtil::Narrow(who))));
      }
    }
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(listener.Get(), &readable);
    timeval tick {0, 200'000};
    const int ready = select(0, &readable, nullptr, nullptr, &tick);
    if (ready == SOCKET_ERROR) {
      // Never a spin; a listener that keeps failing is made again
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      if (++selectErrors >= 10) {
        Log::Warning("Streams: waiting for connections failed ({}); listening again", SocketErrorText(WSAGetLastError()));
        selectErrors = 0;
        listener.Close();
        discovery.reset();
        mListenPort = 0;
        nextListen = std::chrono::steady_clock::now();
      }
      continue;
    }
    selectErrors = 0;
    if (ready == 0) {
      continue;
    }
    sockaddr_in from {};
    int fromSize = sizeof(from);
    Socket connection {accept(listener.Get(), reinterpret_cast<sockaddr*>(&from), &fromSize)};
    if (!connection.Valid()) {
      continue;
    }
    if (from.sin_family != AF_INET || !IsHomePeer(from.sin_addr, mOptions.mTestInstance)) {
      Log::Info("Streams: refused a connection from {} (not on this home network)", StringUtil::Narrow(AddressText(from.sin_addr)));
      continue;
    }
    if (mHandshakes >= MaxHandshakes) {
      if (const auto at = std::chrono::steady_clock::now(); at - lastCrowdLog >= std::chrono::minutes(1)) {
        lastCrowdLog = at;
        Log::Info("Streams: {} connections were being set up at once; one more was closed", MaxHandshakes);
      }
      continue;// closed at once: too many at a time
    }
    ++mHandshakes;
    connections.emplace_back([this, handlers, socket = std::move(connection)]() mutable {
      ThreadUtil::SetCurrentThreadName(L"Stream handshake");
      ThreadUtil::CatchAll("stream handshake", [&] { AcceptConnection(std::move(socket), *mKey, mDesk, handlers, HandshakeTimeoutMs); });
      --mHandshakes;
    });
    // Keep the list short: join the ones that are done
    if (connections.size() > 16) {
      for (auto& thread: connections) {
        if (thread.joinable()) {
          thread.join();
        }
      }
      connections.clear();
    }
  }
  for (auto& thread: connections) {
    if (thread.joinable()) {
      thread.join();
    }
  }
}

// ---- Pairing -----------------------------------------------------------------------

std::optional<std::string> StreamService::PairingCode(uint64_t panel) {
  if (!mKey || mDesk.IsLocked()) {
    return std::nullopt;
  }
  return mDesk.Open(panel);
}

std::chrono::seconds StreamService::PairingSecondsLeft() const {
  const auto left = mDesk.Expiry() - std::chrono::steady_clock::now();
  return std::max(std::chrono::seconds(0), std::chrono::duration_cast<std::chrono::seconds>(left));
}

bool StreamService::PairingLocked() const {
  return mDesk.IsLocked();
}

void StreamService::Pair(uint64_t panel, std::string code) {
  if (!mKey) {
    return;
  }
  std::shared_ptr<PairJob> job;
  std::wstring address;
  {
    std::scoped_lock lock(mMutex);
    auto& slot = mPairJobs[panel];
    if (slot && slot->mRunning) {
      return;
    }
    if (slot && slot->mThread.joinable()) {
      slot->mThread.join();
    }
    slot = std::make_shared<PairJob>();
    job = slot;
    if (const auto definition = PanelLocked(panel)) {
      address = definition->mStream.mAddress;
    }
  }
  job->mThread = std::thread([this, job, panel, code, address] {
    ThreadUtil::SetCurrentThreadName(L"Stream pairing");
    ThreadUtil::CatchAll("stream pairing", [&] {
      const auto say = [&](std::wstring text) {
        {
          std::scoped_lock lock(mMutex);
          job->mState = std::move(text);
        }
        if (mOptions.mNotifyUi) {
          mOptions.mNotifyUi();
        }
      };
      say(L"Looking for the receiving PC...");
      std::vector<Endpoint> candidates;
      Endpoint chosen;
      if (!address.empty() && ParseEndpoint(address, chosen, mOptions.mPort)) {
        candidates.push_back(chosen);
      }
      std::vector<in_addr> extra;
      if (mOptions.mTestInstance) {
        extra.push_back(Loopback());
      }
      for (const auto& reply: Discover(mOptions.mPort, "", 900, extra, mOptions.mTestInstance, !mOptions.mTestInstance)) {
        if (reply.mPairingOpen && std::ranges::find(candidates, reply.mEndpoint) == candidates.end()) {
          candidates.push_back(reply.mEndpoint);
        }
      }
      if (candidates.empty()) {
        say(L"No receiving PC with a code showing was found. Open the receiving panel's page there, or set its address under Fine tuning.");
        return;
      }
      PairDetails mine;
      mine.mKey = mKey->mPublic;
      mine.mName = mComputerName;
      mine.mApp = std::string(Product::Version);
      bool sawWrongCode = false;
      for (const auto& endpoint: candidates) {
        PairDetails theirs;
        std::string why;
        const auto result = PairAsSender(endpoint, code, mine, theirs, HandshakeTimeoutMs, why);
        Log::Info("Streams: pairing with {}: {}{}", StringUtil::Narrow(EndpointText(endpoint)), PairResultName(result),
          why.empty() ? "" : " (" + why + ")");
        if (result == PairResult::Paired) {
          const auto link = LinkIdText(theirs.mLink);
          const auto key = Crypto::ToHex(theirs.mKey);
          const auto name = theirs.mName;
          const auto panelName = theirs.mPanel;
          const auto where = StringUtil::Narrow(EndpointText(endpoint));
          Queue(panel, [link, key, name, panelName, where](PanelDefinition& definition) {
            definition.mStream.mLink = link;
            definition.mStream.mPeerKey = key;
            definition.mStream.mPeerName = name;
            definition.mStream.mReceiverPanelName = panelName;
            definition.mStream.mPeerAddress = where;
            definition.mStream.mUnlinked = false;
          });
          say(L"Linked to " + name);
          return;
        }
        if (result == PairResult::WrongCode) {
          sawWrongCode = true;
        } else if (result == PairResult::Locked) {
          say(L"Too many wrong codes: the receiving PC waits a minute before taking another.");
          return;
        } else if (result == PairResult::Version) {
          say(L"The receiving PC runs another version of Open Desktop VR: update both.");
          return;
        }
      }
      say(sawWrongCode ? L"That code didn't match. Check the code on the receiving PC's panel and type it again."
                       : L"The receiving PC didn't answer. Try again.");
    });
    job->mRunning = false;
    if (mOptions.mNotifyUi) {
      mOptions.mNotifyUi();
    }
  });
}

std::wstring StreamService::PairState(uint64_t panel) const {
  std::scoped_lock lock(mMutex);
  const auto it = mPairJobs.find(panel);
  return it == mPairJobs.end() ? std::wstring {} : it->second->mState;
}

bool StreamService::PairingRunning(uint64_t panel) const {
  std::scoped_lock lock(mMutex);
  const auto it = mPairJobs.find(panel);
  return it != mPairJobs.end() && it->second->mRunning;
}

void StreamService::Unlink(uint64_t panel) {
  StreamSender* sender = nullptr;
  std::shared_ptr<StreamReceiver> receiver;
  {
    std::scoped_lock lock(mMutex);
    if (const auto it = mSenders.find(panel); it != mSenders.end()) {
      sender = it->second.get();
    }
    if (const auto it = mReceivers.find(panel); it != mReceivers.end()) {
      receiver = it->second;
    }
    if (sender) {
      sender->SendUnlink();// quick: it only queues on an open link
    }
  }
  if (receiver) {
    receiver->SendUnlink();
  }
  mDesk.Close(panel);
}

// ---- What shows ----------------------------------------------------------------

std::shared_ptr<StreamReceiver> StreamService::ReceiverFor(uint64_t panel) const {
  std::scoped_lock lock(mMutex);
  const auto it = mReceivers.find(panel);
  return it == mReceivers.end() ? nullptr : it->second;
}

void StreamService::Input(uint64_t panel, const InputEvent& event) {
  if (const auto receiver = ReceiverFor(panel)) {
    receiver->Input(event);
  }
}

void StreamService::Key(uint64_t panel, const VirtualKeyStroke& stroke) {
  const auto receiver = ReceiverFor(panel);
  if (!receiver) {
    return;
  }
  const uint8_t mods = static_cast<uint8_t>((stroke.mShift ? ModShift : 0) | (stroke.mControl ? ModControl : 0) | (stroke.mAlt ? ModAlt : 0));
  if (stroke.mScanCode != 0) {
    InputEvent event {};
    event.mKind = InputKeyDown;
    event.mMods = mods;
    event.mVk = stroke.mVirtualKey;
    event.mScan = stroke.mScanCode;
    receiver->Input(event);
    event.mKind = InputKeyUp;
    receiver->Input(event);
    return;
  }
  for (const wchar_t unit: stroke.mText) {
    InputEvent event {};
    event.mKind = InputText;
    event.mScan = static_cast<uint16_t>(unit);
    receiver->Input(event);
  }
}

std::optional<StreamService::WindowPoint> StreamService::PanelPoint(uint64_t panel, float u, float v) const {
  std::shared_ptr<StreamReceiver> receiver;
  Render::Crop crop;
  {
    std::scoped_lock lock(mMutex);
    const auto definition = PanelLocked(panel);
    if (!definition) {
      return std::nullopt;
    }
    crop = definition->mCrop;
    if (const auto it = mReceivers.find(panel); it != mReceivers.end()) {
      receiver = it->second;
    }
  }
  if (!receiver) {
    return std::nullopt;
  }
  const auto [width, height] = receiver->ContentSize();
  if (width == 0 || height == 0) {
    return std::nullopt;
  }
  const auto kept = crop.Apply({width, height});
  WindowPoint point;
  point.mX = (static_cast<float>(kept.mLeft) + std::clamp(u, 0.0f, 1.0f) * static_cast<float>(kept.mWidth)) / static_cast<float>(width);
  point.mY = (static_cast<float>(kept.mTop) + std::clamp(v, 0.0f, 1.0f) * static_cast<float>(kept.mHeight)) / static_cast<float>(height);
  point.mWidth = width;
  point.mHeight = height;
  return point;
}

NetworkReportInput StreamService::ReportInput() const {
  NetworkReportInput input;
  input.mProgram = mOptions.mProgram;
  input.mFirstPort = mOptions.mPort;
  input.mTestInstance = mOptions.mTestInstance;
  if (!mKey) {
    return input;
  }
  input.mFingerprint = Crypto::Fingerprint(mKey->mPublic);
  input.mListening = mListenPort.load();
  input.mListenProblem = ListenProblem();
  std::map<uint64_t, PanelDefinition> active;
  std::map<std::pair<std::string, std::string>, std::wstring> known;
  {
    std::scoped_lock lock(mMutex);
    active = mPanels;
    known = mKnownLinks;
  }
  const auto fingerprintOf = [](const std::string& hex) {
    const auto key = KeyFromHex(hex);
    return key ? Crypto::Fingerprint(*key) : std::string {};
  };
  for (const auto& [id, panel]: active) {
    const bool sending = IsSendingStream(panel);
    if (!sending && !IsReceivingStream(panel)) {
      continue;// not set up yet: nothing on the network
    }
    NetworkReportInput::Panel entry;
    entry.mName = panel.mName;
    entry.mSending = sending;
    entry.mLinked = Linked(panel);
    entry.mPeerName = panel.mStream.mPeerName;
    entry.mPeerFingerprint = fingerprintOf(panel.mStream.mPeerKey);
    entry.mLastAddress = StringUtil::Widen(panel.mStream.mPeerAddress);
    entry.mTypedAddress = panel.mStream.mAddress;
    // An unlinked receiving panel's card holds its code: never in a report
    entry.mState = entry.mLinked || sending ? Describe(id)
                   : panel.mStream.mUnlinked ? L"Unlinked: its page shows a code to link again"
                                             : L"Not linked yet: its page shows a code to link";
    input.mWantsToListen |= !sending;
    input.mPanels.push_back(std::move(entry));
  }
  for (const auto& [link, name]: known) {
    NetworkReportInput::Panel entry;
    entry.mName = name;
    entry.mOn = false;
    entry.mLinked = true;
    entry.mPeerFingerprint = fingerprintOf(link.second);
    input.mWantsToListen = true;
    input.mPanels.push_back(std::move(entry));
  }
  return input;
}

bool StreamService::Connected(uint64_t panel) const {
  std::scoped_lock lock(mMutex);
  if (const auto it = mReceivers.find(panel); it != mReceivers.end()) {
    return it->second->Connected();
  }
  if (const auto it = mSenders.find(panel); it != mSenders.end()) {
    return it->second->Connected();
  }
  return false;
}

std::wstring StreamService::Describe(uint64_t panel) const {
  if (!mKey) {
    return L"Streams are off: this computer's key couldn't be made (see the log)";
  }
  std::shared_ptr<StreamReceiver> receiver;
  std::optional<PanelDefinition> definition;
  std::wstring sending;
  {
    std::scoped_lock lock(mMutex);
    definition = PanelLocked(panel);
    if (const auto it = mReceivers.find(panel); it != mReceivers.end()) {
      receiver = it->second;
    }
    if (const auto it = mSenders.find(panel); it != mSenders.end()) {
      sending = it->second->Describe();
    }
  }
  if (!definition) {
    return {};
  }
  const auto& stream = definition->mStream;
  const auto peer = stream.mPeerName.empty() ? std::wstring(L"the other computer") : stream.mPeerName;
  if (IsReceivingStream(*definition)) {
    const auto problem = ListenProblem();
    if (!Linked(*definition)) {
      std::wstring text = stream.mUnlinked ? L"Unlinked by " + peer + L".\n" : L"";
      if (!problem.empty()) {
        return text + problem;
      }
      if (mDesk.IsLocked()) {
        return text + L"Too many wrong codes: wait a minute.";
      }
      if (const auto code = mDesk.CodeFor(panel)) {
        return text + L"To link, on the sending computer choose Add a stream..., Sending, and type " + CodeText(*code);
      }
      return text + L"Open this panel's page in Open Desktop VR's settings for a code to link it";
    }
    if (!problem.empty() && !(receiver && receiver->Connected())) {
      return problem;
    }
    return receiver ? receiver->Describe() : L"Waiting for " + peer;
  }
  if (IsSendingStream(*definition)) {
    if (!Linked(*definition)) {
      const auto state = PairState(panel);
      if (stream.mUnlinked) {
        return L"Unlinked by " + peer + L". Type a new code from a receiving panel to link again." + (state.empty() ? L"" : L"\n" + state);
      }
      return state.empty() ? L"Type the code the receiving PC's panel shows" : state;
    }
    return sending.empty() ? L"Linked to " + peer : sending;
  }
  return L"Choose sending or receiving";
}

bool StreamService::Streaming() const {
  std::scoped_lock lock(mMutex);
  return std::ranges::any_of(mSenders, [](const auto& sender) { return sender.second->Streaming(); });
}

// ---- The firewall rule ----------------------------------------------------------

StreamService::Firewall StreamService::FirewallState() const {
  std::scoped_lock lock(mFirewallMutex);
  return mFirewall;
}

void StreamService::CheckFirewall() {
  if (mOptions.mTestInstance) {
    return;
  }
  StartFirewallWork(false);
}

void StreamService::AllowStreams() {
  if (mOptions.mTestInstance) {
    return;
  }
  StartFirewallWork(true);
}

// One worker at a time. The last one is joined outside the lock (it takes
// the lock as it ends), and only once it has finished (mFirewallBusy).
void StreamService::StartFirewallWork(bool ask) {
  std::thread finished;
  {
    std::scoped_lock lock(mFirewallMutex);
    if (mFirewallBusy) {
      return;// a check or a request is running; it reports when done
    }
    mFirewallBusy = true;
    if (ask) {
      mFirewall = Firewall::Asking;
    }
    finished = std::move(mFirewallThread);
  }
  if (finished.joinable()) {
    finished.join();
  }
  std::scoped_lock lock(mFirewallMutex);
  mFirewallThread = std::thread([this, ask] {
    std::optional<Firewall> result;
    ThreadUtil::CatchAll("stream firewall", [&] {
      std::optional<DWORD> code;
      if (ask) {
        Log::Info("Streams: asking Windows to let other computers of this network stream here (an administrator prompt)");
        code = Streams::Firewall::RunElevated(mOptions.mProgram, std::format(L"--allow-streams {}", mOptions.mPort));
      }
      winrt::init_apartment(winrt::apartment_type::multi_threaded);
      const bool present = Streams::Firewall::RulesPresent(mOptions.mProgram, mOptions.mPort);
      winrt::uninit_apartment();
      if (ask) {
        Log::Info("Streams: the firewall step {}; the rule is {}",
          code ? std::format("ended with {}", *code) : std::string("was declined"), present ? "there" : "not there");
        result = present ? Firewall::Present : Firewall::Refused;
      } else {
        result = present ? Firewall::Present : Firewall::Missing;
      }
    });
    {
      std::scoped_lock lock(mFirewallMutex);
      mFirewall = result.value_or(ask ? Firewall::Refused : Firewall::Unknown);
      mFirewallBusy = false;
    }
    if (mOptions.mNotifyUi) {
      mOptions.mNotifyUi();
    }
  });
}

}// namespace OpenDesktopVR::Streams
