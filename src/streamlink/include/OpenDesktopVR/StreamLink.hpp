// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): the two things that happen on a connection
// between two computers, and the sealed channel afterwards.
//
// Every connection starts with a preface record: "ODVRSTRM", the kind
// (pairing or session) and the protocol version. A mismatched version gets
// a plain answer, so the newer side can say "update the other computer".
//
// Pairing (once per link): the receiving PC shows a code; the sending side
// types it. The code is proved without being sent (StreamPairing), then both
// sides swap their public keys and names, sealed. The receiving PC allows 5
// wrong tries, then refuses for a minute (SM-6).
//
// Sessions (every connection after): a Noise IK handshake (StreamNoise)
// carrying the link's ID, then sealed messages both ways.
#pragma once

#include <OpenDesktopVR/StreamCrypto.hpp>
#include <OpenDesktopVR/StreamNet.hpp>
#include <OpenDesktopVR/StreamNoise.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace OpenDesktopVR::Streams {

inline constexpr uint16_t ProtocolVersion = 1;
using LinkId = std::array<uint8_t, 16>;
LinkId NewLinkId();
std::string LinkIdText(const LinkId& id);
bool ParseLinkId(std::string_view text, LinkId& id) noexcept;

// What each side tells the other when pairing
struct PairDetails {
  Key32 mKey {};        // its public key
  std::wstring mName;   // its computer's name
  std::wstring mPanel;  // receiving side: the panel's name
  LinkId mLink {};      // receiving side: the new link's ID
  std::string mApp;     // its program version
};

enum class PairResult {
  Paired,
  WrongCode,
  NoCodeOpen,// nobody there has a code showing
  Locked,    // too many wrong tries: wait a minute
  Version,   // the other computer runs another version
  Failed,    // the connection failed or the reply made no sense
};
std::string_view PairResultName(PairResult result) noexcept;

// The receiving PC's side of pairing: the one open code, its expiry and the
// try limit (SM-6). Thread-safe.
class PairingDesk {
 public:
  static constexpr int MaxTries = 5;
  static constexpr std::chrono::seconds LockTime {60};
  static constexpr std::chrono::minutes CodeLife {10};

  // Opens (or keeps) the code for `panel`; returns it. A different panel
  // takes the code over with a new one.
  std::string Open(uint64_t panel);
  // The code for `panel` if it's open, renewing an expired one
  std::optional<std::string> CodeFor(uint64_t panel);
  void Close(uint64_t panel);
  bool IsOpen() const;
  bool IsLocked() const;
  // When the code will change (for "changes in 9:41")
  std::chrono::steady_clock::time_point Expiry() const;

  // For the connection: the code to check against and its panel, or why not
  struct Attempt {
    PairResult mRefusal {PairResult::Failed};// NoCodeOpen or Locked
    std::string mCode;
    uint64_t mPanel {0};
  };
  Attempt Begin();
  // A wrong code counts a try; a right one closes the code (used once)
  void Finish(uint64_t panel, bool rightCode);

  // Tests
  void SetClockForTests(std::function<std::chrono::steady_clock::time_point()> clock);

 private:
  std::chrono::steady_clock::time_point Now() const;
  mutable std::mutex mMutex;
  uint64_t mPanel {0};
  std::string mCode;
  std::chrono::steady_clock::time_point mExpiry {};
  int mWrongTries {0};
  std::chrono::steady_clock::time_point mLockedUntil {};
  std::function<std::chrono::steady_clock::time_point()> mClock;
};

// Sending side: pair with whoever has `code` open at `endpoint`
PairResult PairAsSender(const Endpoint& endpoint, std::string_view code, const PairDetails& mine, PairDetails& theirs,
  int timeoutMs, std::string& why);

// A sealed connection, after the handshake. Send is thread-safe; Receive is
// for one thread. A message is a type byte and its bytes.
class SecureChannel {
 public:
  SecureChannel(Socket socket, const TransportKeys& keys);
  bool Send(uint8_t type, Bytes head, Bytes body = {});
  // False when the connection ended or a message didn't decrypt
  bool Receive(uint8_t& type, std::vector<uint8_t>& message);
  // Unblocks Receive on another thread
  void Shutdown() noexcept;
  std::optional<Endpoint> Peer() const;
  uint64_t BytesSent() const noexcept {
    return mBytesSent.load();
  }
  uint64_t BytesReceived() const noexcept {
    return mBytesReceived.load();
  }

 private:
  Socket mSocket;
  std::mutex mSendMutex;
  CipherState mSend;
  CipherState mReceive;
  std::vector<uint8_t> mPlain;
  std::vector<uint8_t> mSealed;
  std::vector<uint8_t> mRecord;
  std::atomic<uint64_t> mBytesSent {0};
  std::atomic<uint64_t> mBytesReceived {0};
};

// What the sending side says first in a session (sealed in the handshake)
struct SessionHello {
  LinkId mLink {};
  std::wstring mName;// the sending computer's name
  std::string mApp;
};
enum class SessionStatus {
  Ok,
  Unlinked,// the receiving PC has no such link with this computer (any more)
  Version, // another protocol version
  Refused, // anything else (busy, a failed handshake)
  // The receiving PC keeps the link, but its panel isn't on now: in a
  // profile that isn't showing, or turned off (ADR-054). Older sending
  // sides take it as Refused, and try again.
  Inactive,
};
std::string_view SessionStatusName(SessionStatus status) noexcept;
struct SessionReply {
  SessionStatus mStatus {SessionStatus::Refused};
  std::wstring mName; // the receiving PC's name
  std::wstring mPanel;// the receiving panel's name
};

// Sending side: a session with the receiving PC whose key is `theirs`.
// Null on failure; `reply` says how it answered (if it did).
std::unique_ptr<SecureChannel> OpenSession(const Endpoint& endpoint, const Crypto::KeyPair& mine, const Key32& theirs,
  const SessionHello& hello, SessionReply& reply, int timeoutMs, std::string& why);

// The receiving PC's side of a new connection: reads the preface and does
// whichever it asks for. `decide` answers a session (who's calling, what
// they said) and gets the channel if it said Ok; `paired` stores a new link
// and returns this side's details. Runs on the connection's thread.
struct AcceptHandlers {
  std::function<SessionReply(const Key32& caller, const SessionHello& hello)> mDecide;
  std::function<void(std::unique_ptr<SecureChannel> channel, const Key32& caller, const SessionHello& hello)> mSession;
  std::function<std::optional<PairDetails>(uint64_t panel, const PairDetails& sender)> mPaired;
};
void AcceptConnection(Socket socket, const Crypto::KeyPair& mine, PairingDesk& desk, const AcceptHandlers& handlers,
  int timeoutMs);

}// namespace OpenDesktopVR::Streams
