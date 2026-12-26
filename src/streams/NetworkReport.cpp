// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// The network report (ADR-055, SM-19); what's in it is in NetworkReport.hpp.
// Written from Microsoft's documentation of GetAdaptersAddresses, the
// Network List Manager (INetworkListManager, INetworkConnection, INetwork),
// GetAddrInfoW, CreateProcess with redirected output, and netsh's
// "interface ipv4 show dynamicport" and "show excludedportrange".

#include <OpenDesktopVR/NetworkReport.hpp>

#include <OpenDesktopVR/StreamDiscovery.hpp>
#include <OpenDesktopVR/StreamKeys.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <Windows.h>

#include <combaseapi.h>
#include <iphlpapi.h>
#include <netfw.h>
#include <netlistmgr.h>

#include <winrt/base.h>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <format>
#include <set>

namespace OpenDesktopVR::Streams {

namespace {

constexpr const char* Eol = "\r\n";

class Writer {
 public:
  template <class... Args>
  void Line(std::format_string<Args...> format, Args&&... args) {
    mText += std::format(format, std::forward<Args>(args)...);
    mText += Eol;
  }
  void Heading(std::string_view title) {
    mText += Eol;
    mText += title;
    mText += Eol;
    mText.append(title.size(), '-');
    mText += Eol;
  }
  std::string Take() {
    return std::move(mText);
  }

 private:
  std::string mText;
};

std::string U8(std::wstring_view text) {
  return StringUtil::Narrow(text);
}

std::string Text(const in_addr& address) {
  return U8(AddressText(address));
}

const char* YesNo(bool value) {
  return value ? "yes" : "no";
}

// COM on this worker thread, for the Network List Manager and the firewall
class ComScope {
 public:
  ComScope() : mOk(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
  }
  ~ComScope() {
    if (mOk) {
      CoUninitialize();
    }
  }
  ComScope(const ComScope&) = delete;
  ComScope& operator=(const ComScope&) = delete;

 private:
  bool mOk;
};

std::vector<uint32_t> Numbers(std::string_view line) {
  std::vector<uint32_t> numbers;
  uint32_t value = 0;
  bool inNumber = false;
  for (const char c: line) {
    if (c >= '0' && c <= '9') {
      value = std::min<uint32_t>(value * 10 + static_cast<uint32_t>(c - '0'), 1'000'000);
      inNumber = true;
    } else if (inNumber) {
      numbers.push_back(value);
      value = 0;
      inNumber = false;
    }
  }
  if (inNumber) {
    numbers.push_back(value);
  }
  return numbers;
}

std::vector<std::string_view> Lines(std::string_view text) {
  std::vector<std::string_view> lines;
  while (!text.empty()) {
    const auto end = text.find('\n');
    lines.push_back(text.substr(0, end));
    if (end == std::string_view::npos) {
      break;
    }
    text.remove_prefix(end + 1);
  }
  return lines;
}

// netsh's output, or nullopt if it didn't run or didn't finish in 5 s
std::optional<std::string> Netsh(const std::wstring& arguments) {
  wchar_t system[MAX_PATH] {};
  const UINT length = GetSystemDirectoryW(system, MAX_PATH);
  if (length == 0 || length >= MAX_PATH) {
    return std::nullopt;
  }
  const auto program = std::filesystem::path(std::wstring(system, length)) / L"netsh.exe";
  SECURITY_ATTRIBUTES inherit {sizeof(inherit), nullptr, TRUE};
  HANDLE readEnd = nullptr;
  HANDLE writeEnd = nullptr;
  if (!CreatePipe(&readEnd, &writeEnd, &inherit, 0)) {
    return std::nullopt;
  }
  SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW startup {};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = writeEnd;
  startup.hStdError = writeEnd;
  PROCESS_INFORMATION process {};
  auto commandLine = std::format(L"\"{}\" {}", program.wstring(), arguments);
  const BOOL started = CreateProcessW(program.c_str(), commandLine.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
    nullptr, &startup, &process);
  CloseHandle(writeEnd);
  if (!started) {
    CloseHandle(readEnd);
    return std::nullopt;
  }
  std::string output;
  const auto drain = [&] {
    DWORD available = 0;
    while (PeekNamedPipe(readEnd, nullptr, 0, nullptr, &available, nullptr) && available > 0 && output.size() < 256 * 1024) {
      char buffer[4096];
      DWORD got = 0;
      if (!ReadFile(readEnd, buffer, std::min<DWORD>(available, sizeof(buffer)), &got, nullptr) || got == 0) {
        return;
      }
      output.append(buffer, got);
    }
  };
  bool finished = false;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!finished) {
    drain();
    finished = WaitForSingleObject(process.hProcess, 20) == WAIT_OBJECT_0;
    if (!finished && std::chrono::steady_clock::now() > until) {
      TerminateProcess(process.hProcess, 1);// our own child, stuck
      break;
    }
  }
  drain();
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  CloseHandle(readEnd);
  if (!finished) {
    return std::nullopt;
  }
  return output;
}

std::string RangesText(const std::vector<PortRange>& ranges) {
  if (ranges.empty()) {
    return "none";
  }
  std::string text;
  for (const auto& range: ranges) {
    text += text.empty() ? "" : ", ";
    text += range.mFirst == range.mLast ? std::format("{}", range.mFirst) : std::format("{}-{}", range.mFirst, range.mLast);
  }
  return text;
}

bool Inside(uint16_t port, const std::vector<PortRange>& ranges) {
  return std::ranges::any_of(ranges, [port](const PortRange& range) { return port >= range.mFirst && port <= range.mLast; });
}

bool Overlaps(const PortRange& range, uint16_t first, uint16_t last) {
  return range.mFirst <= last && range.mLast >= first;
}

// A path with the user's own folders as variables, as the report may be shared
std::string Shorten(const std::wstring& path) {
  for (const auto* variable: {L"LOCALAPPDATA", L"APPDATA", L"USERPROFILE"}) {
    wchar_t value[MAX_PATH] {};
    const DWORD length = GetEnvironmentVariableW(variable, value, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
      continue;
    }
    const std::wstring_view folder {value, length};
    if (path.size() >= folder.size() && StringUtil::EqualsIgnoreCase(std::wstring_view {path}.substr(0, folder.size()), folder)) {
      return U8(std::format(L"%{}%{}", variable, std::wstring_view {path}.substr(folder.size())));
    }
  }
  return U8(path);
}

std::string ProfilesText(long profiles) {
  if ((profiles & 7) == 7) {
    return "all";
  }
  std::string text;
  for (const auto& [bit, name]: {std::pair {NET_FW_PROFILE2_PRIVATE, "private"}, std::pair {NET_FW_PROFILE2_PUBLIC, "public"},
         std::pair {NET_FW_PROFILE2_DOMAIN, "domain"}}) {
    if (profiles & bit) {
      text += text.empty() ? "" : " and ";
      text += name;
    }
  }
  return text.empty() ? "no" : text;
}

std::string ProtocolText(long protocol) {
  switch (protocol) {
    case 6:
      return "TCP";
    case 17:
      return "UDP";
    case 256:
      return "any protocol";
    default:
      return std::format("protocol {}", protocol);
  }
}

// ---- This computer --------------------------------------------------------

void ComputerSection(Writer& out) {
  out.Heading("This computer");
  const auto name = ComputerName();
  out.Line("Name: {}.", U8(name));
  std::wstring host = name;
  std::ranges::transform(host, host.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  host += L".local";
  ADDRINFOW hints {};
  hints.ai_family = AF_INET;
  ADDRINFOW* result = nullptr;
  const auto start = std::chrono::steady_clock::now();
  const int error = GetAddrInfoW(host.c_str(), nullptr, &hints, &result);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
  if (error != 0) {
    out.Line("Its .local name, {}, isn't found here ({}; {} ms).", U8(host), SocketErrorText(error), ms);
  } else {
    std::set<std::string> found;
    for (auto* entry = result; entry; entry = entry->ai_next) {
      if (entry->ai_family == AF_INET && entry->ai_addr) {
        found.insert(Text(reinterpret_cast<const sockaddr_in*>(entry->ai_addr)->sin_addr));
      }
    }
    FreeAddrInfoW(result);
    std::string list;
    for (const auto& address: found) {
      list += list.empty() ? address : ", " + address;
    }
    out.Line("Its .local name, {}, finds {} ({} ms).", U8(host), list.empty() ? "no IPv4 address" : list, ms);
  }
  out.Line("Streams don't use names: the other computer is found by its key, wherever its address moves.");
}

// ---- Networks -------------------------------------------------------------

struct Adapter {
  std::wstring mName;
  std::string mKind;
  bool mUp {false};
  std::optional<GUID> mId;
  struct Ip {
    in_addr mAddress {};
    ULONG mPrefix {0};
  };
  std::vector<Ip> mAddresses;
  std::vector<in_addr> mGateways;
  std::wstring mNetwork;
  std::optional<NLM_NETWORK_CATEGORY> mCategory;
};

std::vector<Adapter> ReadAdapters(std::string& error) {
  std::vector<Adapter> adapters;
  ULONG size = 32 * 1024;
  std::vector<uint8_t> buffer;
  const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
  ULONG status = ERROR_BUFFER_OVERFLOW;
  for (int tries = 0; tries < 4 && status == ERROR_BUFFER_OVERFLOW; ++tries) {
    buffer.resize(size);
    status = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
  }
  if (status != NO_ERROR) {
    error = std::format("the adapters couldn't be read ({})", status);
    return adapters;
  }
  for (auto* item = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); item; item = item->Next) {
    if (item->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
      continue;
    }
    Adapter adapter;
    adapter.mName = item->FriendlyName ? item->FriendlyName : L"";
    adapter.mKind = item->IfType == IF_TYPE_IEEE80211      ? "Wi-Fi"
                    : item->IfType == IF_TYPE_ETHERNET_CSMACD ? "wired"
                    : item->IfType == IF_TYPE_TUNNEL          ? "tunnel"
                    : item->IfType == IF_TYPE_PPP             ? "dial-up or VPN"
                                                              : "other";
    adapter.mUp = item->OperStatus == IfOperStatusUp;
    if (item->AdapterName) {
      GUID id {};
      if (SUCCEEDED(CLSIDFromString(StringUtil::Widen(item->AdapterName).c_str(), &id))) {
        adapter.mId = id;
      }
    }
    for (auto* unicast = item->FirstUnicastAddress; unicast; unicast = unicast->Next) {
      if (unicast->Address.lpSockaddr && unicast->Address.lpSockaddr->sa_family == AF_INET) {
        adapter.mAddresses.push_back({reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr)->sin_addr, unicast->OnLinkPrefixLength});
      }
    }
    for (auto* gateway = item->FirstGatewayAddress; gateway; gateway = gateway->Next) {
      if (gateway->Address.lpSockaddr && gateway->Address.lpSockaddr->sa_family == AF_INET) {
        adapter.mGateways.push_back(reinterpret_cast<const sockaddr_in*>(gateway->Address.lpSockaddr)->sin_addr);
      }
    }
    adapters.push_back(std::move(adapter));
  }
  return adapters;
}

// The name and type (Private, Public) Windows gives each connected network
void AddNetworks(std::vector<Adapter>& adapters, std::string& error) {
  try {
    auto manager = winrt::create_instance<INetworkListManager>(__uuidof(NetworkListManager));
    winrt::com_ptr<IEnumNetworkConnections> connections;
    winrt::check_hresult(manager->GetNetworkConnections(connections.put()));
    for (int i = 0; i < 256; ++i) {
      winrt::com_ptr<INetworkConnection> connection;
      ULONG fetched = 0;
      if (connections->Next(1, connection.put(), &fetched) != S_OK || fetched == 0 || !connection) {
        break;
      }
      GUID id {};
      winrt::com_ptr<INetwork> network;
      if (FAILED(connection->GetAdapterId(&id)) || FAILED(connection->GetNetwork(network.put())) || !network) {
        continue;
      }
      BSTR name = nullptr;
      std::wstring networkName;
      if (SUCCEEDED(network->GetName(&name)) && name) {
        networkName.assign(name, SysStringLen(name));
      }
      SysFreeString(name);
      NLM_NETWORK_CATEGORY category {};
      const bool known = SUCCEEDED(network->GetCategory(&category));
      for (auto& adapter: adapters) {
        if (adapter.mId && IsEqualGUID(*adapter.mId, id)) {
          adapter.mNetwork = networkName;
          if (known) {
            adapter.mCategory = category;
          }
        }
      }
    }
  } catch (const winrt::hresult_error& failure) {
    error = std::format("the networks' types couldn't be read ({:08x})", static_cast<uint32_t>(failure.code().value));
  } catch (...) {
    error = "the networks' types couldn't be read";
  }
}

const char* CategoryText(NLM_NETWORK_CATEGORY category) {
  switch (category) {
    case NLM_NETWORK_CATEGORY_PRIVATE:
      return "Private";
    case NLM_NETWORK_CATEGORY_PUBLIC:
      return "Public";
    case NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED:
      return "Domain";
    default:
      return "unknown";
  }
}

void NetworksSection(Writer& out) {
  out.Heading("Networks");
  std::string error;
  auto adapters = ReadAdapters(error);
  if (!error.empty()) {
    out.Line("{}.", error);
    return;
  }
  std::string networksError;
  AddNetworks(adapters, networksError);
  // The addresses streams search from: the same choice the search makes
  std::set<uint32_t> used;
  for (const auto& local: LocalAddresses()) {
    used.insert(local.mAddress.s_addr);
  }
  std::string down;
  for (const auto& adapter: adapters) {
    if (!adapter.mUp) {
      down += down.empty() ? U8(adapter.mName) : ", " + U8(adapter.mName);
      continue;
    }
    std::string addresses;
    bool usedHere = false;
    for (const auto& ip: adapter.mAddresses) {
      addresses += addresses.empty() ? "" : ", ";
      addresses += std::format("{}/{}", Text(ip.mAddress), ip.mPrefix);
      usedHere |= used.contains(ip.mAddress.s_addr);
    }
    std::string routers;
    for (const auto& gateway: adapter.mGateways) {
      routers += routers.empty() ? Text(gateway) : ", " + Text(gateway);
    }
    out.Line("- {} ({}): {}{}.", U8(adapter.mName), adapter.mKind, addresses.empty() ? "no IPv4 address" : addresses,
      routers.empty() ? ", no router" : ", router " + routers);
    if (!adapter.mNetwork.empty() || adapter.mCategory) {
      out.Line("  Network \"{}\": {}.", U8(adapter.mNetwork), adapter.mCategory ? CategoryText(*adapter.mCategory) : "type unknown");
    }
    if (usedHere) {
      out.Line("  Streams use it.");
      if (adapter.mCategory == NLM_NETWORK_CATEGORY_PUBLIC) {
        out.Line("  Windows treats this network as Public, where the streams rule lets nothing in. On the computer with the "
                 "headset, make it Private: Settings, Network & internet, this network's properties, Private network.");
      }
    } else {
      const bool wifiOrWired = adapter.mKind == "Wi-Fi" || adapter.mKind == "wired";
      const bool home = std::ranges::any_of(adapter.mAddresses, [](const Adapter::Ip& ip) { return IsPrivate(ip.mAddress, false); });
      out.Line("  Streams don't use it: {}.", adapter.mAddresses.empty() ? "no address"
                                             : !wifiOrWired             ? "it isn't Wi-Fi or wired"
                                             : adapter.mGateways.empty() ? "no router (a virtual adapter)"
                                             : !home                     ? "its address isn't a home network's"
                                                                         : "not chosen");
    }
  }
  if (!down.empty()) {
    out.Line("Not connected: {}.", down);
  }
  if (used.empty()) {
    out.Line("No network here is one streams can use: Wi-Fi or wired, with a home (private) address and a router.");
  }
  if (!networksError.empty()) {
    out.Line("({}.)", networksError);
  }
}

// ---- The firewall ---------------------------------------------------------

void FirewallSection(Writer& out, const NetworkReportInput& input) {
  out.Heading("Windows' firewall");
  const auto facts = Firewall::ReadFacts(input.mProgram);
  if (!facts.mError.empty()) {
    out.Line("It couldn't be read: {}.", U8(facts.mError));
    return;
  }
  out.Line("On for private networks: {}. Public: {}. Domain: {}.", YesNo(facts.mOnPrivate), YesNo(facts.mOnPublic),
    YesNo(facts.mOnDomain));
  out.Line("The networks connected now are {}.", facts.mCurrentProfiles == 0 ? "none" : ProfilesText(facts.mCurrentProfiles));
  if (facts.mRules.empty()) {
    out.Line("No rule mentions this program.");
  }
  for (const auto& rule: facts.mRules) {
    const bool anyPort = rule.mLocalPorts.empty() || rule.mLocalPorts == L"*";
    const bool anyRemote = rule.mRemoteAddresses.empty() || rule.mRemoteAddresses == L"*";
    out.Line("- \"{}\": {}, {}, {} {}, {}, from {}, on {} networks{}.", U8(rule.mName), rule.mEnabled ? "on" : "off",
      rule.mInbound ? "incoming" : "outgoing", rule.mAllow ? "allows" : "blocks", ProtocolText(rule.mProtocol),
      anyPort ? std::string {"any port"} : "ports " + U8(rule.mLocalPorts), anyRemote ? std::string {"anywhere"} : U8(rule.mRemoteAddresses),
      ProfilesText(rule.mProfiles),
      rule.mThisProgram ? std::string {", for this program"}
                        : rule.mApplication.empty() ? std::string {", for any program"} : ", for another copy at " + Shorten(rule.mApplication));
  }
  const auto range = PortRangeText(input.mFirstPort);
  const auto lets = [&](long protocol) {
    return std::ranges::any_of(facts.mRules, [&](const Firewall::RuleFacts& rule) {
      return rule.mThisProgram && rule.mEnabled && rule.mInbound && rule.mAllow && (rule.mProtocol == protocol || rule.mProtocol == 256)
        && (rule.mProfiles & NET_FW_PROFILE2_PRIVATE)
        && (rule.mLocalPorts.empty() || rule.mLocalPorts == L"*" || rule.mLocalPorts == range);
    });
  };
  if (!facts.mOnPrivate) {
    out.Line("On private networks the firewall is off, so nothing is kept out.");
  } else if (lets(6) && lets(17)) {
    out.Line("Other computers at home can reach this program on ports {}, TCP and UDP.", U8(range));
  } else {
    out.Line("No rule lets other computers reach this program on ports {}. Only the computer with the headset needs one: "
             "its stream panel's page has \"Allow other computers at home...\".",
      U8(range));
  }
  for (const auto& rule: facts.mRules) {
    if (rule.mThisProgram && rule.mEnabled && rule.mInbound && !rule.mAllow && (rule.mProfiles & NET_FW_PROFILE2_PRIVATE)) {
      out.Line("\"{}\" blocks this program on private networks, and a block wins over every allow. On the computer with "
               "the headset, remove it: Windows Defender Firewall, Advanced settings, Inbound Rules.",
        U8(rule.mName));
    }
  }
}

// ---- The streams ports ----------------------------------------------------

std::string TcpState(uint16_t port, const NetworkReportInput& input) {
  if (const auto owner = PortOwnerProcess(port, true)) {
    if (*owner == GetCurrentProcessId()) {
      return port == input.mListening ? "this program, listening" : "this program";
    }
    return "in use by " + U8(ProcessDescription(*owner));
  }
  // Not in Windows' tables: taken for a moment as a listener would take it,
  // without listening (so Windows asks nothing about its firewall)
  Socket probe {socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
  if (!probe.Valid()) {
    return "couldn't be tried: " + SocketErrorText(WSAGetLastError());
  }
  BOOL exclusive = TRUE;
  setsockopt(probe.Get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
  sockaddr_in local {};
  local.sin_family = AF_INET;
  local.sin_port = htons(port);
  if (input.mTestInstance) {
    local.sin_addr = Loopback();
  }
  if (bind(probe.Get(), reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == 0) {
    return "free";
  }
  const int error = WSAGetLastError();
  if (error == WSAEACCES) {
    return "kept back by Windows (an excluded port range)";
  }
  if (error == WSAEADDRINUSE) {
    return "in use by another program (one holding it without listening, which Windows doesn't name)";
  }
  return "can't be had: " + SocketErrorText(error);
}

std::string UdpState(uint16_t port, const std::vector<PortRange>& excluded) {
  if (const auto owner = PortOwnerProcess(port, false)) {
    return *owner == GetCurrentProcessId() ? "this program" : "in use by " + U8(ProcessDescription(*owner));
  }
  return Inside(port, excluded) ? "kept back by Windows (an excluded port range)" : "free";
}

void PortsSection(Writer& out, const NetworkReportInput& input) {
  const uint16_t first = input.mFirstPort;
  const auto last = static_cast<uint16_t>(first + PortCount - 1);
  out.Heading(std::format("The streams ports ({}-{})", first, last));
  for (const bool tcp: {true, false}) {
    const auto* name = tcp ? "TCP" : "UDP";
    const auto output = Netsh(std::format(L"interface ipv4 show dynamicport {}", tcp ? L"tcp" : L"udp"));
    const auto dynamic = output ? ParseDynamicRange(*output) : std::nullopt;
    if (!dynamic) {
      out.Line("Windows' dynamic range for {} couldn't be read (netsh).", name);
    } else {
      out.Line("Windows' dynamic range for {}: {}-{}, which it hands out at random to other programs' connections. The "
               "streams ports are {}.",
        name, dynamic->mFirst, dynamic->mLast, Overlaps(*dynamic, first, last) ? "INSIDE it: Windows may give them away" : "outside it");
    }
  }
  std::vector<PortRange> excluded[2];// TCP, UDP
  for (const bool tcp: {true, false}) {
    const auto* name = tcp ? "TCP" : "UDP";
    const auto output = Netsh(std::format(L"interface ipv4 show excludedportrange protocol={}", tcp ? L"tcp" : L"udp"));
    if (!output) {
      out.Line("The {} ports Windows keeps back couldn't be read (netsh).", name);
      continue;
    }
    auto& ranges = excluded[tcp ? 0 : 1];
    ranges = ParseExcludedRanges(*output);
    const bool touches = std::ranges::any_of(ranges, [&](const PortRange& range) { return Overlaps(range, first, last); });
    out.Line("{} ports Windows keeps back: {}{}.", name, RangesText(ranges), touches ? ". SOME ARE STREAMS PORTS" : "");
  }
  for (uint16_t i = 0; i < PortCount; ++i) {
    const auto port = static_cast<uint16_t>(first + i);
    out.Line("{}  TCP: {}. UDP: {}.", port, TcpState(port, input), UdpState(port, excluded[1]));
  }
}

// ---- The program's streams ------------------------------------------------

std::string OneLine(const std::wstring& text) {
  auto line = U8(text);
  std::ranges::replace(line, '\n', ' ');
  return line;
}

void ProgramSection(Writer& out, const NetworkReportInput& input) {
  out.Heading("Open Desktop VR's streams here");
  if (input.mFingerprint.empty()) {
    out.Line("Streams are off: this computer's key couldn't be made (the log says why).");
    return;
  }
  out.Line("This computer's key: {}.", input.mFingerprint);
  if (input.mListening != 0) {
    out.Line("Waiting for sending computers on port {} (TCP), and answering their search.", input.mListening);
  } else if (!input.mListenProblem.empty()) {
    out.Line("{}", OneLine(input.mListenProblem));
  } else if (input.mWantsToListen) {
    out.Line("Not waiting for sending computers yet: it's starting.");
  } else {
    out.Line("Not waiting for sending computers: no stream panel here shows a window from another computer. Only the "
             "computer with the headset waits.");
  }
  if (input.mPanels.empty()) {
    out.Line("No stream panels.");
  }
  for (const auto& panel: input.mPanels) {
    out.Line("- \"{}\" {}{}.", U8(panel.mName), panel.mSending ? "sends a window" : "shows a window from another computer",
      panel.mOn ? "" : " (not on now: in a profile that isn't showing, or turned off; still linked)");
    if (panel.mLinked) {
      out.Line("  Linked with {} (key {}).", panel.mPeerName.empty() ? std::string {"the other computer"} : U8(panel.mPeerName),
        panel.mPeerFingerprint.empty() ? std::string {"unknown"} : panel.mPeerFingerprint);
    } else {
      out.Line("  Not linked.");
    }
    if (panel.mSending) {
      out.Line("  {}", panel.mLastAddress.empty() ? std::string {"Not found yet."} : "Last found at " + U8(panel.mLastAddress) + ".");
      if (!panel.mTypedAddress.empty()) {
        out.Line("  Address typed in Fine tuning: {} (tried as well as the search).", U8(panel.mTypedAddress));
      }
    }
    if (!panel.mState.empty()) {
      out.Line("  Now: {}", OneLine(panel.mState));
    }
  }
}

// ---- The search -----------------------------------------------------------

std::string Answers(const std::vector<DiscoveryReply>& replies, const std::string& fingerprint) {
  std::set<std::string> found;
  for (const auto& reply: replies) {
    if (fingerprint.empty() || reply.mFingerprint == fingerprint) {
      found.insert(std::format("{} (port {}{})", Text(reply.mEndpoint.mAddress), reply.mEndpoint.mPort,
        fingerprint.empty() ? ", key " + reply.mFingerprint : std::string {}));
    }
  }
  std::string text;
  for (const auto& answer: found) {
    text += text.empty() ? answer : ", " + answer;
  }
  return text;
}

void SearchSection(Writer& out, const NetworkReportInput& input) {
  out.Heading("The search");
  if (input.mFingerprint.empty()) {
    out.Line("Streams are off here: no search.");
    return;
  }
  constexpr int WaitMs = 900;
  const bool test = input.mTestInstance;
  std::vector<in_addr> base;
  if (test) {
    base.push_back(Loopback());
    out.Line("Asked on this computer only (a test).");
  } else {
    const auto locals = LocalAddresses();
    if (locals.empty()) {
      out.Line("This computer has no network streams can use, so the search only goes to addresses it knows.");
    }
    std::string where;
    for (const auto& local: locals) {
      where += std::format("{}{} {}", where.empty() ? "" : ", ", U8(local.mLink), Text(local.mBroadcast));
    }
    out.Line("Asked as a sending computer asks: on ports {}, to {}everyone nearby (255.255.255.255), waiting {} ms for answers.",
      U8(PortRangeText(input.mFirstPort)), where.empty() ? std::string {} : where + " and ", WaitMs);
  }
  bool anyLink = false;
  for (const auto& panel: input.mPanels) {
    if (!panel.mSending || !panel.mLinked || panel.mPeerFingerprint.empty()) {
      continue;
    }
    anyLink = true;
    auto targets = base;
    for (const auto& known: {panel.mTypedAddress, panel.mLastAddress}) {
      Endpoint endpoint;
      if (!known.empty() && ParseEndpoint(known, endpoint, input.mFirstPort)) {
        targets.push_back(endpoint.mAddress);
      }
    }
    const auto peer = panel.mPeerName.empty() ? std::string {"the other computer"} : U8(panel.mPeerName);
    const auto answers = Answers(Discover(input.mFirstPort, panel.mPeerFingerprint, WaitMs, targets, test, !test), panel.mPeerFingerprint);
    if (!answers.empty()) {
      out.Line("- For \"{}\": {} answered from {}.", U8(panel.mName), peer, answers);
    } else {
      out.Line("- For \"{}\": {} didn't answer. There: is Open Desktop VR running, with its stream panel on in the profile "
               "showing? A report made there shows its ports, its firewall and its network's type.",
        U8(panel.mName), peer);
    }
  }
  if (!anyLink) {
    out.Line("- No sending panel here is linked, so only computers showing a code would answer.");
  }
  const auto pairing = Answers(Discover(input.mFirstPort, "", WaitMs, base, test, !test), "");
  out.Line("- Showing a code to link: {}.", pairing.empty() ? std::string {"no computer, right now"} : pairing);
}

std::string Now() {
  SYSTEMTIME time {};
  GetLocalTime(&time);
  return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
}

template <class Part>
void Safely(Writer& out, const char* name, Part&& part) {
  try {
    part();
  } catch (const std::exception& error) {
    out.Line("({} couldn't be written: {}.)", name, error.what());
  } catch (...) {
    out.Line("({} couldn't be written.)", name);
  }
}

}// namespace

std::vector<PortRange> ParseExcludedRanges(std::string_view netsh) {
  std::vector<PortRange> ranges;
  for (const auto line: Lines(netsh)) {
    const auto numbers = Numbers(line);
    if (numbers.size() >= 2 && numbers[0] >= 1 && numbers[0] <= numbers[1] && numbers[1] <= 65535) {
      ranges.push_back({static_cast<uint16_t>(numbers[0]), static_cast<uint16_t>(numbers[1])});
    }
  }
  return ranges;
}

std::optional<PortRange> ParseDynamicRange(std::string_view netsh) {
  std::vector<uint32_t> numbers;
  for (const auto line: Lines(netsh)) {
    const auto found = Numbers(line);
    numbers.insert(numbers.end(), found.begin(), found.end());
  }
  if (numbers.size() < 2 || numbers[0] < 1 || numbers[1] < 1 || numbers[0] + numbers[1] - 1 > 65535) {
    return std::nullopt;
  }
  return PortRange {static_cast<uint16_t>(numbers[0]), static_cast<uint16_t>(numbers[0] + numbers[1] - 1)};
}

std::string MakeNetworkReport(const NetworkReportInput& input) {
  Writer out;
  try {
    const auto start = std::chrono::steady_clock::now();
    Winsock winsock;
    ComScope com;
    out.Line("Open Desktop VR: network report");
    out.Line("Made {}, by Open Desktop VR {}.", Now(), input.mVersion.empty() ? std::string {"(version unknown)"} : input.mVersion);
    out.Line("It only looks: no setting, link, port or firewall rule is changed. It holds this computer's name, its");
    out.Line("addresses and its networks' names: share it only with someone you choose. Make one on each computer, the");
    out.Line("one with the window and the one with the headset.");
    Safely(out, "This computer", [&] { ComputerSection(out); });
    Safely(out, "Networks", [&] { NetworksSection(out); });
    Safely(out, "The firewall", [&] { FirewallSection(out, input); });
    Safely(out, "The ports", [&] { PortsSection(out, input); });
    Safely(out, "The program's streams", [&] { ProgramSection(out, input); });
    Safely(out, "The search", [&] { SearchSection(out, input); });
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    out.Line("");
    out.Line("(Made in {} ms.)", ms);
  } catch (...) {
    out.Line("(The report stopped early: unexpected error.)");
  }
  return out.Take();
}

}// namespace OpenDesktopVR::Streams
