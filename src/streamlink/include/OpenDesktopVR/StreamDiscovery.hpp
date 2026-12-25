// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): finding a receiving PC on the home network. A
// sending computer broadcasts a question on UDP (TTL 1) to each of its
// networks: "who has pairing open?" or "who has this key?". Receiving PCs
// answer with their key's fingerprint and their TCP port. The answer is only
// a hint: the connection that follows proves who's there (pairing or the
// Noise handshake). A receiving PC answers on the first of the ten streams
// ports it could have (DefaultPort, PortCount; ADR-054); the asking side
// asks on all ten, and the answer names its TCP port (SM-8).
#pragma once

#include <OpenDesktopVR/StreamNet.hpp>

#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace OpenDesktopVR::Streams {

struct DiscoveryReply {
  Endpoint mEndpoint;// the receiving PC's address and TCP port
  std::string mFingerprint;
  bool mPairingOpen {false};
};

// What a receiving PC says about itself right now
struct DiscoveryInfo {
  std::string mFingerprint;
  bool mPairingOpen {false};
  uint16_t mTcpPort {DefaultPort};
};

// The receiving PC's side: answers questions until destroyed
class DiscoveryResponder {
 public:
  DiscoveryResponder(const in_addr& bindAddress, uint16_t udpPort, std::function<DiscoveryInfo()> info, bool allowLoopback);
  ~DiscoveryResponder();
  DiscoveryResponder(const DiscoveryResponder&) = delete;
  DiscoveryResponder& operator=(const DiscoveryResponder&) = delete;
  bool Running() const noexcept {
    return mSocket.Valid();
  }
  int Error() const noexcept {
    return mError;
  }
  uint64_t Answered() const noexcept {
    return mAnswered.load();
  }

 private:
  void Run();
  Socket mSocket;
  std::function<DiscoveryInfo()> mInfo;
  bool mAllowLoopback {false};
  int mError {0};
  std::atomic<bool> mStop {false};
  std::atomic<uint64_t> mAnswered {0};
  std::thread mThread;
};

// The sending side: asks on `firstPort` and the PortCount - 1 after it, and
// collects answers for `waitMs`. `fingerprint` empty asks for receiving PCs
// with pairing open. `extraTargets` are also asked directly (an address
// typed by hand, the last one that worked; tests: this computer).
std::vector<DiscoveryReply> Discover(uint16_t firstPort, const std::string& fingerprint, int waitMs,
  const std::vector<in_addr>& extraTargets, bool allowLoopback, bool broadcast = true);

}// namespace OpenDesktopVR::Streams
