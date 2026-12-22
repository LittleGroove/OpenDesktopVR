// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): proving a 6-digit code without sending it, in
// the style of CPace (a balanced PAKE). Both sides make a curve point from
// the code and both sides' nonces (Elligator 2), each sends that point
// times a fresh secret, and both reach the same key only if their codes
// matched. Someone listening learns nothing they could test codes against
// later; a guess can only be tried live, against the receiving PC's limit
// on tries (SM-6).
//
// Afterwards each side sends its details sealed with its own key from the
// result: the receiving side opens the sending side's first, so a wrong code
// fails there and learns nothing more.
#pragma once

#include <OpenDesktopVR/StreamCrypto.hpp>

#include <array>
#include <optional>
#include <string_view>
#include <vector>

namespace OpenDesktopVR::Streams {

using Nonce16 = std::array<uint8_t, 16>;

// True for exactly six ASCII digits
bool IsPairingCode(std::string_view code) noexcept;
// Six random digits
std::string NewPairingCode();

class Pairing {
 public:
  // isSender: the side that typed the code
  Pairing(std::string_view code, const Nonce16& senderNonce, const Nonce16& receiverNonce, bool isSender);
  ~Pairing();
  Pairing(const Pairing&) = delete;
  Pairing& operator=(const Pairing&) = delete;

  // Tests: a fixed secret instead of a fresh one
  void SetSecretForTests(const Key32& secret);

  // This side's share, to send
  const Key32& Share() const noexcept {
    return mShare;
  }
  // With the other side's share: false if it's a low-order point
  bool Finish(const Key32& peerShare);

  // After Finish: this side's details sealed for the other side, and the
  // other side's opened (false if the codes differed or it was altered)
  std::vector<uint8_t> SealDetails(Bytes details) const;
  bool OpenDetails(Bytes sealed, std::vector<uint8_t>& details) const;

 private:
  bool mIsSender {false};
  Nonce16 mSenderNonce {};
  Nonce16 mReceiverNonce {};
  Key32 mGenerator {};
  Key32 mSecret {};
  Key32 mShare {};
  Key32 mSendKey {};
  Key32 mReceiveKey {};
  bool mFinished {false};
};

}// namespace OpenDesktopVR::Streams
