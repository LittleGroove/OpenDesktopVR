// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Written from Microsoft's Winsock and IP Helper documentation; the guards
// come from the laptop streaming prototype (workspace, 2026-12-20), whose
// network tests passed between Wi-Fi and wired (round 1).

#include <OpenDesktopVR/StreamNet.hpp>

#include <OpenDesktopVR/StringUtil.hpp>

#include <iphlpapi.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <format>
#include <system_error>

namespace OpenDesktopVR::Streams {

Winsock::Winsock() noexcept {
  WSADATA data {};
  mOk = WSAStartup(MAKEWORD(2, 2), &data) == 0;
}

Winsock::~Winsock() {
  if (mOk) {
    WSACleanup();
  }
}

Socket& Socket::operator=(Socket&& other) noexcept {
  if (this != &other) {
    Close();
    mSocket = std::exchange(other.mSocket, INVALID_SOCKET);
  }
  return *this;
}

Socket::~Socket() {
  Close();
}

void Socket::Shutdown() noexcept {
  if (mSocket != INVALID_SOCKET) {
    shutdown(mSocket, SD_BOTH);
    // On Windows a read already waiting doesn't end with the shutdown: it
    // waited out its timeout (15 s on a session) unless the other side
    // closed too (found 2026-12-25). CancelIoEx ends any thread's waiting
    // read or write on the socket; they fail, and their threads finish.
    CancelIoEx(reinterpret_cast<HANDLE>(mSocket), nullptr);
  }
}

void Socket::Close() noexcept {
  if (mSocket != INVALID_SOCKET) {
    closesocket(mSocket);
    mSocket = INVALID_SOCKET;
  }
}

std::wstring AddressText(const in_addr& address) {
  wchar_t text[32] {};
  InetNtopW(AF_INET, &address, text, 32);
  return text;
}

std::wstring EndpointText(const Endpoint& endpoint) {
  return std::format(L"{}:{}", AddressText(endpoint.mAddress), endpoint.mPort);
}

bool ParseEndpoint(std::wstring_view text, Endpoint& endpoint, uint16_t defaultPort) {
  std::wstring host {text};
  while (!host.empty() && iswspace(host.back())) {
    host.pop_back();
  }
  while (!host.empty() && iswspace(host.front())) {
    host.erase(host.begin());
  }
  uint16_t port = defaultPort;
  if (const auto colon = host.find(L':'); colon != std::wstring::npos) {
    const auto portText = host.substr(colon + 1);
    host.resize(colon);
    if (portText.empty() || portText.size() > 5 || !std::all_of(portText.begin(), portText.end(), iswdigit)) {
      return false;
    }
    const auto value = std::stoul(portText);
    if (value == 0 || value > 65535) {
      return false;
    }
    port = static_cast<uint16_t>(value);
  }
  in_addr address {};
  if (host.empty() || InetPtonW(AF_INET, host.c_str(), &address) != 1) {
    return false;
  }
  endpoint = {address, port};
  return true;
}

in_addr Loopback() noexcept {
  in_addr address {};
  address.s_addr = htonl(INADDR_LOOPBACK);
  return address;
}

bool IsPrivate(const in_addr& address, bool allowLoopback) noexcept {
  const auto b = address.S_un.S_un_b;
  if (allowLoopback && b.s_b1 == 127) {
    return true;
  }
  return b.s_b1 == 10 || (b.s_b1 == 172 && b.s_b2 >= 16 && b.s_b2 <= 31) || (b.s_b1 == 192 && b.s_b2 == 168)
    || (b.s_b1 == 169 && b.s_b2 == 254);
}

Route RouteTo(const in_addr& address) noexcept {
  SOCKADDR_INET destination {};
  destination.Ipv4.sin_family = AF_INET;
  destination.Ipv4.sin_addr = address;
  MIB_IPFORWARD_ROW2 row {};
  SOCKADDR_INET source {};
  Route route;
  if (GetBestRoute2(nullptr, 0, nullptr, &destination, 0, &row, &source) != NO_ERROR) {
    return route;
  }
  route.mFound = true;
  route.mDirect = row.NextHop.si_family != AF_INET || row.NextHop.Ipv4.sin_addr.s_addr == 0;
  MIB_IF_ROW2 entry {};
  entry.InterfaceIndex = row.InterfaceIndex;
  if (GetIfEntry2(&entry) == NO_ERROR) {
    route.mLink = entry.Type == IF_TYPE_IEEE80211      ? L"Wi-Fi"
      : entry.Type == IF_TYPE_ETHERNET_CSMACD          ? L"wired"
      : entry.Type == IF_TYPE_SOFTWARE_LOOPBACK        ? L"this computer"
                                                       : L"other";
  }
  return route;
}

bool IsHomePeer(const in_addr& address, bool allowLoopback) noexcept {
  if (!IsPrivate(address, allowLoopback)) {
    return false;
  }
  if (allowLoopback && address.S_un.S_un_b.s_b1 == 127) {
    return true;
  }
  const auto route = RouteTo(address);
  return route.mFound && route.mDirect;
}

std::vector<LocalAddress> LocalAddresses() {
  std::vector<LocalAddress> result;
  ULONG size = 32 * 1024;
  std::vector<uint8_t> buffer(size);
  const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
  ULONG status = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
  if (status == ERROR_BUFFER_OVERFLOW) {
    buffer.resize(size);
    status = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
  }
  if (status != NO_ERROR) {
    return result;
  }
  for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
    if (adapter->OperStatus != IfOperStatusUp || !adapter->FirstGatewayAddress
        || (adapter->IfType != IF_TYPE_IEEE80211 && adapter->IfType != IF_TYPE_ETHERNET_CSMACD)) {
      continue;
    }
    for (auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
      if (!unicast->Address.lpSockaddr || unicast->Address.lpSockaddr->sa_family != AF_INET) {
        continue;
      }
      const auto address = reinterpret_cast<sockaddr_in*>(unicast->Address.lpSockaddr)->sin_addr;
      if (!IsPrivate(address, false)) {
        continue;
      }
      LocalAddress local;
      local.mAddress = address;
      const auto prefix = std::min<ULONG>(unicast->OnLinkPrefixLength, 32);
      const uint32_t mask = prefix == 0 ? 0 : htonl(0xFFFFFFFFu << (32 - prefix));
      local.mBroadcast.s_addr = (address.s_addr & mask) | ~mask;
      local.mLink = adapter->IfType == IF_TYPE_IEEE80211 ? L"Wi-Fi" : L"wired";
      result.push_back(local);
    }
  }
  return result;
}

Socket Listen(const in_addr& address, uint16_t port, int& error) {
  Socket listener {socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
  if (!listener.Valid()) {
    error = WSAGetLastError();
    return {};
  }
  BOOL exclusive = TRUE;
  setsockopt(listener.Get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
  DWORD ttl = 1;
  setsockopt(listener.Get(), IPPROTO_IP, IP_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
  sockaddr_in local {};
  local.sin_family = AF_INET;
  local.sin_port = htons(port);
  local.sin_addr = address;
  if (bind(listener.Get(), reinterpret_cast<sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR
      || listen(listener.Get(), 4) == SOCKET_ERROR) {
    error = WSAGetLastError();
    return {};
  }
  return listener;
}

Socket ConnectTo(const Endpoint& endpoint, int timeoutMs, int& error) {
  Socket s {socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
  if (!s.Valid()) {
    error = WSAGetLastError();
    return {};
  }
  DWORD ttl = 1;
  setsockopt(s.Get(), IPPROTO_IP, IP_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
  u_long nonBlocking = 1;
  ioctlsocket(s.Get(), FIONBIO, &nonBlocking);
  sockaddr_in remote {};
  remote.sin_family = AF_INET;
  remote.sin_port = htons(endpoint.mPort);
  remote.sin_addr = endpoint.mAddress;
  if (connect(s.Get(), reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
    error = WSAGetLastError();
    return {};
  }
  fd_set writable;
  fd_set failed;
  FD_ZERO(&writable);
  FD_SET(s.Get(), &writable);
  FD_ZERO(&failed);
  FD_SET(s.Get(), &failed);
  timeval wait {timeoutMs / 1000, (timeoutMs % 1000) * 1000};
  const int ready = select(0, nullptr, &writable, &failed, &wait);
  if (ready <= 0 || FD_ISSET(s.Get(), &failed)) {
    int code = 0;
    int length = sizeof(code);
    getsockopt(s.Get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&code), &length);
    error = ready == 0 ? WSAETIMEDOUT : code;
    return {};
  }
  nonBlocking = 0;
  ioctlsocket(s.Get(), FIONBIO, &nonBlocking);
  SetStreamOptions(s.Get());
  return s;
}

void SetStreamOptions(SOCKET s) noexcept {
  BOOL noDelay = TRUE;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
  DWORD ttl = 1;
  setsockopt(s, IPPROTO_IP, IP_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
}

void SetTimeouts(SOCKET s, int receiveMs, int sendMs) noexcept {
  DWORD receive = static_cast<DWORD>(std::max(receiveMs, 0));
  DWORD send = static_cast<DWORD>(std::max(sendMs, 0));
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&receive), sizeof(receive));
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&send), sizeof(send));
}

std::optional<Endpoint> PeerOf(SOCKET s) noexcept {
  sockaddr_in peer {};
  int length = sizeof(peer);
  if (getpeername(s, reinterpret_cast<sockaddr*>(&peer), &length) != 0 || peer.sin_family != AF_INET) {
    return std::nullopt;
  }
  return Endpoint {peer.sin_addr, ntohs(peer.sin_port)};
}

bool SendAll(SOCKET s, const void* data, std::size_t length) noexcept {
  const auto* p = static_cast<const char*>(data);
  while (length > 0) {
    const int n = send(s, p, static_cast<int>(std::min<std::size_t>(length, 1 << 20)), 0);
    if (n <= 0) {
      return false;
    }
    p += n;
    length -= static_cast<std::size_t>(n);
  }
  return true;
}

bool ReceiveAll(SOCKET s, void* data, std::size_t length) noexcept {
  auto* p = static_cast<char*>(data);
  while (length > 0) {
    const int n = recv(s, p, static_cast<int>(std::min<std::size_t>(length, 1 << 20)), 0);
    if (n <= 0) {
      return false;
    }
    p += n;
    length -= static_cast<std::size_t>(n);
  }
  return true;
}

bool SendRecord(SOCKET s, Bytes record) noexcept {
  if (record.size() > 0xFFFFFFFFu) {
    return false;
  }
  const uint32_t size = static_cast<uint32_t>(record.size());
  const uint8_t prefix[4] {static_cast<uint8_t>(size), static_cast<uint8_t>(size >> 8), static_cast<uint8_t>(size >> 16),
    static_cast<uint8_t>(size >> 24)};
  return SendAll(s, prefix, sizeof(prefix)) && SendAll(s, record.data(), record.size());
}

bool ReceiveRecord(SOCKET s, std::vector<uint8_t>& record, std::size_t maxSize) {
  uint8_t prefix[4] {};
  if (!ReceiveAll(s, prefix, sizeof(prefix))) {
    return false;
  }
  const uint32_t size = prefix[0] | prefix[1] << 8 | prefix[2] << 16 | static_cast<uint32_t>(prefix[3]) << 24;
  if (size > maxSize) {
    return false;// outside input (TH-9): never trusted to size a buffer
  }
  record.resize(size);
  return size == 0 || ReceiveAll(s, record.data(), size);
}

std::string SocketErrorText(int error) {
  auto text = std::system_category().message(error);
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '.')) {
    text.pop_back();
  }
  return std::format("{} ({})", text, error);
}

std::wstring PortRangeText(uint16_t first) {
  return std::format(L"{}-{}", first, static_cast<unsigned>(first) + PortCount - 1);
}

namespace {

// A process's file name, or its number when it can't be opened (a service
// of another user's, or System)
std::wstring ProcessText(DWORD process) {
  std::wstring name;
  if (const HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process)) {
    wchar_t path[MAX_PATH] {};
    DWORD size = MAX_PATH;
    if (QueryFullProcessImageNameW(handle, 0, path, &size)) {
      name = std::filesystem::path(std::wstring(path, size)).filename().wstring();
    }
    CloseHandle(handle);
  }
  return name.empty() ? std::format(L"process {}", process) : std::format(L"{} (process {})", name, process);
}

// The owner of the first table row on `port`: TCP (listening or connected)
// or UDP, IPv4 or IPv6. Written from Microsoft's IP Helper documentation
// (GetExtendedTcpTable, GetExtendedUdpTable).
std::optional<DWORD> PortOwner(uint16_t port, bool tcp, ULONG family) {
  ULONG size = 0;
  std::vector<uint8_t> buffer;
  for (int tries = 0; tries < 4; ++tries) {
    buffer.resize(size);
    const DWORD status = tcp ? GetExtendedTcpTable(buffer.data(), &size, FALSE, family, TCP_TABLE_OWNER_PID_ALL, 0)
                             : GetExtendedUdpTable(buffer.data(), &size, FALSE, family, UDP_TABLE_OWNER_PID, 0);
    if (status == NO_ERROR) {
      break;
    }
    if (status != ERROR_INSUFFICIENT_BUFFER) {
      return std::nullopt;
    }
  }
  if (buffer.empty()) {
    return std::nullopt;
  }
  // Closed connections winding down (TIME_WAIT) are listed under process 0;
  // they don't hold the port against a new listener
  const auto matches = [port](DWORD localPort, DWORD owner) { return owner != 0 && ntohs(static_cast<u_short>(localPort)) == port; };
  if (tcp && family == AF_INET) {
    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buffer.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
      if (matches(table->table[i].dwLocalPort, table->table[i].dwOwningPid)) {
        return table->table[i].dwOwningPid;
      }
    }
  } else if (tcp) {
    const auto* table = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(buffer.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
      if (matches(table->table[i].dwLocalPort, table->table[i].dwOwningPid)) {
        return table->table[i].dwOwningPid;
      }
    }
  } else if (family == AF_INET) {
    const auto* table = reinterpret_cast<const MIB_UDPTABLE_OWNER_PID*>(buffer.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
      if (matches(table->table[i].dwLocalPort, table->table[i].dwOwningPid)) {
        return table->table[i].dwOwningPid;
      }
    }
  } else {
    const auto* table = reinterpret_cast<const MIB_UDP6TABLE_OWNER_PID*>(buffer.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
      if (matches(table->table[i].dwLocalPort, table->table[i].dwOwningPid)) {
        return table->table[i].dwOwningPid;
      }
    }
  }
  return std::nullopt;
}

std::atomic<uint64_t> gNetworkChanges {0};

void CALLBACK OnAddressChange(PVOID, PMIB_UNICASTIPADDRESS_ROW, MIB_NOTIFICATION_TYPE type) {
  if (type != MibInitialNotification) {
    ++gNetworkChanges;
  }
}

}// namespace

std::wstring PortUser(uint16_t port, bool tcp, int bindError) {
  if (bindError == WSAEACCES) {
    return L"Windows (an excluded port range)";
  }
  if (const auto owner = PortOwnerProcess(port, tcp)) {
    return ProcessText(*owner);
  }
  return {};
}

std::optional<unsigned long> PortOwnerProcess(uint16_t port, bool tcp) {
  for (const ULONG family: {AF_INET, AF_INET6}) {
    if (const auto owner = PortOwner(port, tcp, family)) {
      return *owner;
    }
  }
  return std::nullopt;
}

std::wstring ProcessDescription(unsigned long process) {
  return ProcessText(process);
}

uint64_t NetworkChanges() noexcept {
  // Registered once, for the program's life: the callback only counts
  static const bool registered = [] {
    HANDLE handle = nullptr;
    return NotifyUnicastIpAddressChange(AF_INET, &OnAddressChange, nullptr, FALSE, &handle) == NO_ERROR;
  }();
  (void)registered;
  return gNetworkChanges.load();
}

}// namespace OpenDesktopVR::Streams
