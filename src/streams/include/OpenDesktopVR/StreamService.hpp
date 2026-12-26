// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): every stream panel's link, in one place. It
// keeps this computer's key, answers pairing and sessions while a receiving
// panel exists (the listener and discovery), runs a sender for each linked
// sending panel and a receiver for each receiving panel, and hands changes
// to the links (made, unlinked, an address that answered) to the UI thread,
// which owns the panels.
#pragma once

#include <OpenDesktopVR/HostPanel.hpp>
#include <OpenDesktopVR/NetworkReport.hpp>
#include <OpenDesktopVR/StreamLink.hpp>
#include <OpenDesktopVR/StreamNet.hpp>
#include <OpenDesktopVR/StreamProtocol.hpp>
#include <OpenDesktopVR/StreamReceiver.hpp>
#include <OpenDesktopVR/StreamSender.hpp>
#include <OpenDesktopVR/WindowKeyInjection.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace OpenDesktopVR::Streams {

using Host::IsReceivingStream;
using Host::IsSendingStream;
using Host::PanelDefinition;
using Host::PanelKind;

class DiscoveryResponder;

class StreamService {
 public:
  struct Options {
    std::filesystem::path mKeyFile;// this computer's key (the data folder's streams-key.bin)
    uint16_t mPort {DefaultPort};// the first of the PortCount it may listen on (ADR-054)
    // Tests: this computer's loopback, no broadcasts, no firewall
    bool mTestInstance {false};
    bool mLogInput {false};  // tests: input reported, not sent
    bool mSilent {false};    // tests: sound written as silence
    bool mTestSource {false};// tests: senders send flashes and beeps, not a window
    std::filesystem::path mProgram;// for the firewall rule
    // Posts to the UI thread: TakeUpdates and repaint (never waits)
    std::function<void()> mNotifyUi;
    // The renderer's graphics card
    std::function<std::optional<LUID>()> mRenderAdapter;
    // When a picture made ready now will be seen in the headset (QPC, 100 ns)
    std::function<std::optional<int64_t>()> mSeenAt;
    // The app helper's lease that keeps a covered browser drawing (CT-3)
    std::function<std::shared_ptr<void>(uint64_t panel, HWND window)> mKeepPainting;
    // A receiving panel's other side has a text box focused (the keyboard)
    std::function<void(uint64_t panel, const RemoteText& text)> mText;
  };
  explicit StreamService(Options options);
  ~StreamService();
  StreamService(const StreamService&) = delete;
  StreamService& operator=(const StreamService&) = delete;

  bool Ready() const noexcept {
    return mKey.has_value();
  }
  const std::wstring& ComputerName() const noexcept {
    return mComputerName;
  }

  // UI thread: the active profile's panels (all of them; streams are picked
  // out), and the stream panels of the profiles that aren't showing. A link
  // whose receiving panel isn't on (another profile, or turned off) is kept:
  // its sending side hears "not on now" and waits, never "unlinked"
  // (ADR-054), and this PC keeps listening for it.
  void SetPanels(const std::vector<PanelDefinition>& panels, const std::vector<PanelDefinition>& elsewhere = {});
  // UI thread: whether a receiving panel shows now (PN-6); its sound may mute
  void SetShown(uint64_t panel, bool shown);

  // Changes to stream panels, for the UI thread to apply and save
  struct PanelUpdate {
    uint64_t mPanel {0};
    std::function<void(PanelDefinition&)> mApply;
  };
  std::vector<PanelUpdate> TakeUpdates();

  // ---- Pairing (SM-6)
  // Receiving: the code for this panel, opened if needed (the panel's page,
  // and the panel's card, show it). Nullopt while locked or not ready.
  std::optional<std::string> PairingCode(uint64_t panel);
  std::chrono::seconds PairingSecondsLeft() const;
  bool PairingLocked() const;
  // Sending: pair with the receiving PC showing `code` (in the background)
  void Pair(uint64_t panel, std::string code);
  // What the last pairing try said ("" while none)
  std::wstring PairState(uint64_t panel) const;
  bool PairingRunning(uint64_t panel) const;

  // Removing a panel: tells the other side, if it's connected
  void Unlink(uint64_t panel);
  // The panel has a link, and the other side hasn't ended it
  static bool IsLinked(const PanelDefinition& panel);

  // Receiving panels: what they show, and input for the sending side
  std::shared_ptr<StreamReceiver> ReceiverFor(uint64_t panel) const;
  void Input(uint64_t panel, const InputEvent& event);
  // A key from the virtual keyboard: its scan code with the modifiers, or
  // its text where no key of the layout types it
  void Key(uint64_t panel, const VirtualKeyStroke& stroke);
  // A point on the panel (u, v over what it shows, trims applied) as a
  // fraction of the other computer's window; nullopt before a picture
  struct WindowPoint {
    float mX {0};
    float mY {0};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
  };
  std::optional<WindowPoint> PanelPoint(uint64_t panel, float u, float v) const;

  // For the panel's card and page
  std::wstring Describe(uint64_t panel) const;
  // For the network report (ADR-055): this side's state, at once and with
  // no pairing code in it. The report itself runs on a worker.
  NetworkReportInput ReportInput() const;
  bool Connected(uint64_t panel) const;
  // A sending panel is streaming now (updates wait, SM-11)
  bool Streaming() const;

  // Why sending computers can't reach this one now ("" when they can, or
  // when it has nothing to receive): no free port, or no discovery
  std::wstring ListenProblem() const;
  // The TCP port it listens on (0: not listening)
  uint16_t ListeningPort() const noexcept {
    return mListenPort.load();
  }

  // ---- The firewall rule (the only administrator step, SM-8)
  enum class Firewall { Unknown, Present, Missing, Asking, Refused };
  Firewall FirewallState() const;
  // Checks again (in the background)
  void CheckFirewall();
  // Asks Windows (an administrator prompt) to add the rule, in the background
  void AllowStreams();

 private:
  struct PairJob;
  void StartListening();
  void StartFirewallWork(bool ask);
  void Retire(std::vector<std::unique_ptr<StreamSender>> senders);
  void StopListening();
  void Listen();
  AcceptHandlers Handlers();
  void SetListenProblem(std::wstring problem);
  void Queue(uint64_t panel, std::function<void(PanelDefinition&)> apply);
  SenderConfig SenderConfigFor(const PanelDefinition& panel) const;
  ReceiverSettings ReceiverSettingsFor(const PanelDefinition& panel) const;
  std::optional<PanelDefinition> PanelLocked(uint64_t panel) const;

  Options mOptions;
  Winsock mWinsock;
  std::optional<Crypto::KeyPair> mKey;
  std::wstring mComputerName;
  mutable PairingDesk mDesk;

  mutable std::mutex mMutex;
  std::map<uint64_t, PanelDefinition> mPanels;// the active stream panels
  // Receiving links kept but not on now: link and key -> the panel's name
  std::map<std::pair<std::string, std::string>, std::wstring> mKnownLinks;
  std::map<uint64_t, std::unique_ptr<StreamSender>> mSenders;
  std::map<uint64_t, std::string> mSenderLinks;// the link each sender was made for
  std::map<uint64_t, std::shared_ptr<StreamReceiver>> mReceivers;
  std::map<uint64_t, std::shared_ptr<PairJob>> mPairJobs;
  std::vector<PanelUpdate> mUpdates;

  // Listening (while a receiving link exists): the listening thread owns the
  // sockets, and keeps trying for a free port (ADR-054)
  std::mutex mListenMutex;
  std::thread mListenThread;
  std::atomic<bool> mListenStop {false};
  std::atomic<int> mHandshakes {0};
  std::atomic<uint16_t> mListenPort {0};
  mutable std::mutex mProblemMutex;
  std::wstring mListenProblem;

  // Senders being let go of, off the UI thread
  struct Retiring {
    std::thread mThread;
    std::shared_ptr<std::atomic<bool>> mDone;
  };
  std::mutex mRetireMutex;
  std::vector<Retiring> mRetiring;

  mutable std::mutex mFirewallMutex;
  Firewall mFirewall {Firewall::Unknown};
  bool mFirewallBusy {false};
  std::thread mFirewallThread;
};

}// namespace OpenDesktopVR::Streams
