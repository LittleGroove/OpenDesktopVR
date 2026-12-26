// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// The network report (ADR-055, SM-19): what this computer's network looks
// like to streams, for when two computers don't find each other. Made on
// each computer, from the stream panel's page; saved in the logs folder.
//
// In it: this computer's name and whether its .local name resolves; its
// network adapters, their addresses and the type Windows gives each network
// (Private or Public); Windows' firewall and every rule for this program;
// the ten streams ports, each with what holds it; the program's own streams
// (listening, each stream panel's link and state); and a search, asked as a
// sending computer asks, with who answered.
//
// It only looks (SM-19): no setting, link, port or firewall rule changes.
// A port is tried by binding it for a moment (TCP, without listening, so
// Windows asks nothing about its firewall); a TCP port only bound by another
// program isn't in Windows' tables, and that try is how it shows.
#pragma once

#include <OpenDesktopVR/StreamNet.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace OpenDesktopVR::Streams {

// The program's side, taken on the UI thread (StreamService::ReportInput)
struct NetworkReportInput {
  std::string mVersion;          // the program's version and build
  std::filesystem::path mProgram;// this program's file, for the firewall rules
  uint16_t mFirstPort {DefaultPort};
  bool mTestInstance {false};    // tests: this computer only (loopback)
  std::string mFingerprint;      // this computer's key; empty: streams are off
  uint16_t mListening {0};       // the TCP port it listens on now; 0: none
  bool mWantsToListen {false};   // a receiving panel or link exists
  std::wstring mListenProblem;
  struct Panel {
    std::wstring mName;
    bool mSending {false};
    bool mOn {true};             // in the profile showing, and turned on
    bool mLinked {false};
    std::wstring mPeerName;
    std::string mPeerFingerprint;
    std::wstring mLastAddress;   // sending: the last address that answered
    std::wstring mTypedAddress;  // sending: Fine tuning's address
    std::wstring mState;         // as its page says it (never a pairing code)
  };
  std::vector<Panel> mPanels;
};

// Takes a few seconds (the search waits for answers; a name lookup may
// wait): run it on a worker. Winsock and COM are its own. Never throws: a
// part that can't be read says so in the report. Lines end in CR LF.
std::string MakeNetworkReport(const NetworkReportInput& input);

// netsh's "show excludedportrange" and "show dynamicport", read by their
// numbers only, so Windows in any language works
struct PortRange {
  uint16_t mFirst {0};
  uint16_t mLast {0};
};
std::vector<PortRange> ParseExcludedRanges(std::string_view netsh);
std::optional<PortRange> ParseDynamicRange(std::string_view netsh);

}// namespace OpenDesktopVR::Streams
