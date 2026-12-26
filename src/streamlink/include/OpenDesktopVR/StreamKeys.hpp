// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): this computer's identity for streams, and the
// firewall rule the receiving PC needs.
//
// The key pair is made on first use and kept in the data folder, its secret
// encrypted for this Windows user (DPAPI). It's never written to settings,
// logs or a debug bundle (SM-10).
//
// The firewall rule is the only thing streams need an administrator for
// (SM-8): inbound TCP and UDP on the ten streams ports (ADR-054), for this
// program only,
// on the Private profile only, from the local subnet only. It's added and
// removed by a separate run of this program, elevated for that one step.
#pragma once

#include <OpenDesktopVR/StreamCrypto.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace OpenDesktopVR::Streams {

// Loads the key pair from `file`, or makes and saves a new one. `created`
// says which. Nullopt if neither worked (logged).
std::optional<Crypto::KeyPair> LoadOrCreateMachineKey(const std::filesystem::path& file, bool& created);

// This computer's name, for the other side's pages ("Streaming to Desk-PC")
std::wstring ComputerName();

namespace Firewall {

inline constexpr wchar_t TcpRuleName[] = L"Open Desktop VR streams (TCP)";
inline constexpr wchar_t UdpRuleName[] = L"Open Desktop VR streams (UDP)";

// Both rules exist, enabled, for this program and the ten ports from
// `firstPort` (an older rule for one port doesn't count). Needs no rights.
bool RulesPresent(const std::filesystem::path& program, uint16_t firstPort) noexcept;
// Needs an administrator: adds the rules (replacing older ones)
long AddRules(const std::filesystem::path& program, uint16_t firstPort) noexcept;
// Needs an administrator: removes them; S_OK if there were none
long RemoveRules() noexcept;
// Either rule exists, for any program or port (uninstalling). Needs no rights.
bool AnyRule() noexcept;

// From the unelevated program: runs `program` elevated with `arguments`
// (Windows asks the user) and waits for it. Its exit code, or nullopt if
// the user said no or it couldn't start.
std::optional<unsigned long> RunElevated(const std::filesystem::path& program, const std::wstring& arguments);

// For the network report (ADR-055): the rules that concern this program,
// read, never changed. Streams' own rules by name, and any rule for a
// program of the same file name (Windows' own question adds those, allowing
// or blocking; another copy of the program may have some).
struct RuleFacts {
  std::wstring mName;
  std::wstring mApplication;// environment variables expanded
  bool mThisProgram {false};// for this very file
  bool mEnabled {false};
  bool mInbound {false};
  bool mAllow {false};
  long mProtocol {0};       // 6 TCP, 17 UDP, 256 any
  std::wstring mLocalPorts; // "*" or empty: any
  std::wstring mRemoteAddresses;
  long mProfiles {0};       // NET_FW_PROFILE2_DOMAIN 1, PRIVATE 2, PUBLIC 4
};
struct Facts {
  std::wstring mError;      // when the firewall couldn't be read
  bool mOnDomain {false};
  bool mOnPrivate {false};
  bool mOnPublic {false};
  long mCurrentProfiles {0};// the profiles of the networks connected now
  std::vector<RuleFacts> mRules;
};
// Needs COM on the calling thread. Never throws.
Facts ReadFacts(const std::filesystem::path& program) noexcept;

}// namespace Firewall
}// namespace OpenDesktopVR::Streams
