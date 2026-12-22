// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Paths in the debug bundle's text lose the user's name (doc 09 "Debug
// bundle": "settings with paths redacted"):
// - this user's profile folder becomes %USERPROFILE%, however it's written
//   (backslashes, JSON's doubled ones, forward slashes; any case);
// - any other "<drive>:\Users\<name>" becomes "<drive>:\Users\<user>"
//   (Public and Default stay).
//
// Only paths: a bare word equal to the user's name is left alone, so
// ordinary words in logs survive. The privacy notice says what remains
// (window titles, crash dumps).
//
// Streams (ADR-053, SM-10): the computers' names and the home network's
// addresses never reach a bundle:
// - streams' "peerName", "peerAddress" and "address" settings lose their
//   values;
// - each name in mComputerNames (this computer's, the linked ones') becomes
//   <computer> wherever it stands as a whole word, in any case;
// - private IPv4 addresses (10/8, 172.16/12, 192.168/16, 169.254/16 and
//   100.64/10) become <address>; loopback and public ones stay.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace OpenDesktopVR::Diagnostics {

struct Redaction {
  // Replaced first, whole and case-insensitively: (from, to)
  std::vector<std::pair<std::string, std::string>> mFolders;
  // Whole words, replaced by <computer> (three letters or more)
  std::vector<std::string> mComputerNames;

  // This user's profile folder
  static Redaction ForThisUser();
  // For tests: a given profile folder ("C:\Users\Someone")
  static Redaction ForProfile(std::string_view profileFolder);
};

std::string Redact(std::string_view text, const Redaction& redaction);

// The other computers' names in a settings file (streams' "peerName"), for
// mComputerNames: the logs name them too
std::vector<std::string> StreamPeerNames(std::string_view json);

}// namespace OpenDesktopVR::Diagnostics
