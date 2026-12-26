// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): sockets, and the home-network guards (SM-5).
// A peer must have a private address and be on-link (no router between),
// and every packet goes out with a TTL of 1, so nothing survives a router.
// IPv4, as the prototype proved it on a home network (rounds 1-3).
#pragma once

#include <WinSock2.h>
#include <WS2tcpip.h>

#include <OpenDesktopVR/StreamCrypto.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace OpenDesktopVR::Streams {

// The receiving PC listens on the first of these ten that's free, for TCP
// and UDP alike, and says which in its discovery answer (ADR-054). Outside
// Windows' dynamic range (49152-65535), which other programs' connections
// draw from at random: 50160, the first choice, was taken that way after a
// restart, and the receiving PC stopped answering (round 32, 2026-12-25).
inline constexpr uint16_t DefaultPort = 45160;
inline constexpr uint16_t PortCount = 10;
// "45160-45169": the firewall rule's ports, from the first
std::wstring PortRangeText(uint16_t first);
// One message on a link at most: a keyframe of a large window is about 1 MB
inline constexpr std::size_t MaxRecord = 16u * 1024 * 1024;

// Winsock for as long as one is alive (reference counted by Windows)
class Winsock {
 public:
  Winsock() noexcept;
  ~Winsock();
  Winsock(const Winsock&) = delete;
  Winsock& operator=(const Winsock&) = delete;
  bool Ok() const noexcept {
    return mOk;
  }

 private:
  bool mOk {false};
};

class Socket {
 public:
  Socket() = default;
  explicit Socket(SOCKET s) noexcept : mSocket(s) {
  }
  Socket(Socket&& other) noexcept : mSocket(std::exchange(other.mSocket, INVALID_SOCKET)) {
  }
  Socket& operator=(Socket&& other) noexcept;
  ~Socket();
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  SOCKET Get() const noexcept {
    return mSocket;
  }
  bool Valid() const noexcept {
    return mSocket != INVALID_SOCKET;
  }
  // Unblocks a send or receive on another thread; the socket stays open
  void Shutdown() noexcept;
  void Close() noexcept;

 private:
  SOCKET mSocket {INVALID_SOCKET};
};

struct Endpoint {
  in_addr mAddress {};
  uint16_t mPort {DefaultPort};
  bool operator==(const Endpoint& other) const noexcept {
    return mAddress.s_addr == other.mAddress.s_addr && mPort == other.mPort;
  }
};

std::wstring AddressText(const in_addr& address);
std::wstring EndpointText(const Endpoint& endpoint);
// "192.168.1.20" or "192.168.1.20:45160"; false for anything else
bool ParseEndpoint(std::wstring_view text, Endpoint& endpoint, uint16_t defaultPort = DefaultPort);
in_addr Loopback() noexcept;

bool IsPrivate(const in_addr& address, bool allowLoopback) noexcept;
struct Route {
  bool mFound {false};
  bool mDirect {false};// on-link: no router between
  std::wstring mLink;  // "Wi-Fi", "wired", "this computer", "other"
};
Route RouteTo(const in_addr& address) noexcept;
// Private and on-link (SM-5). Tests allow this computer's own loopback.
bool IsHomePeer(const in_addr& address, bool allowLoopback) noexcept;

struct LocalAddress {
  in_addr mAddress {};
  in_addr mBroadcast {};// for discovery
  std::wstring mLink;   // "Wi-Fi" or "wired"
};
// This computer's private addresses on Wi-Fi and wired adapters that have a
// gateway (virtual adapters have none, round 1)
std::vector<LocalAddress> LocalAddresses();

// A listening TCP socket; invalid on failure (`error` says why)
Socket Listen(const in_addr& address, uint16_t port, int& error);
// A connected TCP socket, within `timeoutMs`; invalid on failure
Socket ConnectTo(const Endpoint& endpoint, int timeoutMs, int& error);
// No Nagle delay, TTL 1
void SetStreamOptions(SOCKET s) noexcept;
// Receive and send timeouts (0: none)
void SetTimeouts(SOCKET s, int receiveMs, int sendMs) noexcept;
// The other end's address
std::optional<Endpoint> PeerOf(SOCKET s) noexcept;

bool SendAll(SOCKET s, const void* data, std::size_t length) noexcept;
bool ReceiveAll(SOCKET s, void* data, std::size_t length) noexcept;
// A length-prefixed record (u32, little-endian), at most `maxSize`
bool SendRecord(SOCKET s, Bytes record) noexcept;
bool ReceiveRecord(SOCKET s, std::vector<uint8_t>& record, std::size_t maxSize);

std::string SocketErrorText(int error);

// Who holds a local port, worded to follow "by": "steam.exe (process 1234)",
// or "Windows (an excluded port range)" for WSAEACCES. "" if it's free or
// nobody can be named: a socket only bound, not listening or connected, holds
// a port (WSAEADDRINUSE) without appearing in Windows' tables, so callers say
// "another program" then. For the log and the receiving panel's page.
std::wstring PortUser(uint16_t port, bool tcp, int bindError);
// The process Windows' tables list on a local port (TCP listening or
// connected, or UDP; IPv4 or IPv6), if any. A TCP socket only bound isn't
// listed. For PortUser and the network report.
std::optional<unsigned long> PortOwnerProcess(uint16_t port, bool tcp);
// "steam.exe (process 1234)", or "process 1234" when it can't be opened
std::wstring ProcessDescription(unsigned long process);

// How many times this computer's addresses have changed since the program
// started (Wi-Fi back after sleep, a new address): a sending side looks
// again at once instead of waiting out its retry. Never waits.
uint64_t NetworkChanges() noexcept;

}// namespace OpenDesktopVR::Streams
