// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Written from Microsoft's Winsock documentation (UDP, SO_BROADCAST,
// IP_TTL). Every packet is outside input (TH-9): fixed sizes, checked
// before use.

#include <OpenDesktopVR/StreamDiscovery.hpp>

#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/ThreadUtil.hpp>

#include <chrono>
#include <cstring>

namespace OpenDesktopVR::Streams {

namespace {

constexpr char Magic[8] = {'O', 'D', 'V', 'R', 'D', 'S', 'C', '1'};
constexpr uint8_t AskKind = 1;
constexpr uint8_t AnswerKind = 2;
constexpr uint8_t WantPairing = 1;
constexpr uint8_t WantKey = 2;
constexpr std::size_t FingerprintSize = 16;
// magic, kind, want or pairing, fingerprint, port
constexpr std::size_t PacketSize = sizeof(Magic) + 1 + 1 + FingerprintSize + 2;

struct Packet {
  uint8_t mBytes[PacketSize] {};
};

Packet Make(uint8_t kind, uint8_t flag, const std::string& fingerprint, uint16_t port) {
  Packet packet;
  std::memcpy(packet.mBytes, Magic, sizeof(Magic));
  packet.mBytes[8] = kind;
  packet.mBytes[9] = flag;
  std::memcpy(packet.mBytes + 10, fingerprint.data(), std::min(fingerprint.size(), FingerprintSize));
  packet.mBytes[26] = static_cast<uint8_t>(port);
  packet.mBytes[27] = static_cast<uint8_t>(port >> 8);
  return packet;
}

bool Parse(const uint8_t* data, int size, uint8_t& kind, uint8_t& flag, std::string& fingerprint, uint16_t& port) {
  if (size != static_cast<int>(PacketSize) || std::memcmp(data, Magic, sizeof(Magic)) != 0) {
    return false;
  }
  kind = data[8];
  flag = data[9];
  fingerprint.assign(reinterpret_cast<const char*>(data + 10), FingerprintSize);
  for (const char c: fingerprint) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == '\0')) {
      return false;
    }
  }
  if (const auto end = fingerprint.find('\0'); end != std::string::npos) {
    fingerprint.resize(end);
  }
  port = static_cast<uint16_t>(data[26] | data[27] << 8);
  return true;
}

void SetTtlOne(SOCKET s) {
  DWORD ttl = 1;
  setsockopt(s, IPPROTO_IP, IP_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
}

}// namespace

DiscoveryResponder::DiscoveryResponder(const in_addr& bindAddress, uint16_t udpPort, std::function<DiscoveryInfo()> info,
  bool allowLoopback)
  : mInfo(std::move(info)), mAllowLoopback(allowLoopback) {
  Socket s {socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)};
  if (!s.Valid()) {
    mError = WSAGetLastError();
    return;
  }
  BOOL exclusive = TRUE;
  setsockopt(s.Get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
  SetTtlOne(s.Get());
  sockaddr_in local {};
  local.sin_family = AF_INET;
  local.sin_port = htons(udpPort);
  local.sin_addr = bindAddress;
  if (bind(s.Get(), reinterpret_cast<sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
    mError = WSAGetLastError();
    return;
  }
  mSocket = std::move(s);
  mThread = std::thread([this] { ThreadUtil::CatchAll("stream discovery", [this] { Run(); }); });
}

DiscoveryResponder::~DiscoveryResponder() {
  mStop = true;
  if (mThread.joinable()) {
    mThread.join();
  }
}

void DiscoveryResponder::Run() {
  ThreadUtil::SetCurrentThreadName(L"Stream discovery");
  uint8_t buffer[256];
  while (!mStop) {
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(mSocket.Get(), &readable);
    timeval tick {0, 200'000};
    const int ready = select(0, &readable, nullptr, nullptr, &tick);
    if (ready == SOCKET_ERROR) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));// never a spin
      continue;
    }
    if (ready == 0) {
      continue;
    }
    sockaddr_in from {};
    int fromSize = sizeof(from);
    const int n = recvfrom(mSocket.Get(), reinterpret_cast<char*>(buffer), sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&from), &fromSize);
    if (n <= 0 || from.sin_family != AF_INET || !IsHomePeer(from.sin_addr, mAllowLoopback)) {
      continue;
    }
    uint8_t kind = 0;
    uint8_t want = 0;
    std::string fingerprint;
    uint16_t port = 0;
    if (!Parse(buffer, n, kind, want, fingerprint, port) || kind != AskKind) {
      continue;
    }
    const auto info = mInfo ? mInfo() : DiscoveryInfo {};
    const bool answer = (want == WantPairing && info.mPairingOpen) || (want == WantKey && !info.mFingerprint.empty() && fingerprint == info.mFingerprint);
    if (!answer) {
      continue;
    }
    const auto reply = Make(AnswerKind, info.mPairingOpen ? 1 : 0, info.mFingerprint, info.mTcpPort);
    sendto(mSocket.Get(), reinterpret_cast<const char*>(reply.mBytes), sizeof(reply.mBytes), 0, reinterpret_cast<sockaddr*>(&from), fromSize);
    ++mAnswered;
  }
}

std::vector<DiscoveryReply> Discover(uint16_t firstPort, const std::string& fingerprint, int waitMs,
  const std::vector<in_addr>& extraTargets, bool allowLoopback, bool broadcast) {
  std::vector<DiscoveryReply> replies;
  Socket s {socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)};
  if (!s.Valid()) {
    return replies;
  }
  BOOL on = TRUE;
  setsockopt(s.Get(), SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof(on));
  SetTtlOne(s.Get());
  sockaddr_in local {};
  local.sin_family = AF_INET;
  if (bind(s.Get(), reinterpret_cast<sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
    return replies;
  }
  const auto ask = Make(AskKind, fingerprint.empty() ? WantPairing : WantKey, fingerprint, 0);
  // Each of the ports a receiving PC may have (ADR-054)
  const auto sendTo = [&](const in_addr& address) {
    for (uint16_t i = 0; i < PortCount; ++i) {
      sockaddr_in to {};
      to.sin_family = AF_INET;
      to.sin_port = htons(static_cast<uint16_t>(firstPort + i));
      to.sin_addr = address;
      sendto(s.Get(), reinterpret_cast<const char*>(ask.mBytes), sizeof(ask.mBytes), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
    }
  };
  if (broadcast) {
    for (const auto& address: LocalAddresses()) {
      sendTo(address.mBroadcast);
    }
    in_addr everyone {};
    everyone.s_addr = INADDR_BROADCAST;
    sendTo(everyone);
  }
  for (const auto& target: extraTargets) {
    if (IsHomePeer(target, allowLoopback)) {
      sendTo(target);
    }
  }
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
  uint8_t buffer[256];
  for (;;) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
    if (left <= 0) {
      break;
    }
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(s.Get(), &readable);
    timeval wait {static_cast<long>(left / 1000), static_cast<long>((left % 1000) * 1000)};
    if (select(0, &readable, nullptr, nullptr, &wait) <= 0) {
      break;
    }
    sockaddr_in from {};
    int fromSize = sizeof(from);
    const int n = recvfrom(s.Get(), reinterpret_cast<char*>(buffer), sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&from), &fromSize);
    if (n <= 0 || from.sin_family != AF_INET || !IsHomePeer(from.sin_addr, allowLoopback)) {
      continue;
    }
    uint8_t kind = 0;
    uint8_t pairing = 0;
    std::string replyFingerprint;
    uint16_t port = 0;
    if (!Parse(buffer, n, kind, pairing, replyFingerprint, port) || kind != AnswerKind || port == 0) {
      continue;
    }
    if (!fingerprint.empty() && replyFingerprint != fingerprint) {
      continue;
    }
    bool seen = false;
    for (const auto& reply: replies) {
      seen |= reply.mFingerprint == replyFingerprint;
    }
    if (!seen) {
      replies.push_back({{from.sin_addr, port}, replyFingerprint, pairing != 0});
    }
  }
  return replies;
}

}// namespace OpenDesktopVR::Streams
