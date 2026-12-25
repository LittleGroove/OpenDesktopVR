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

}// namespace Firewall
}// namespace OpenDesktopVR::Streams
