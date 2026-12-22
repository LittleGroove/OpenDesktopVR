// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Written from the CPace description in the IETF CFRG draft
// (draft-irtf-cfrg-cpace: a generator from the password and the session's
// identifier, Diffie-Hellman with it, a key from the transcript) and
// Monocypher's manual (crypto_elligator_map).

#include <OpenDesktopVR/StreamPairing.hpp>

#include <monocypher.h>

#include <cstring>
#include <format>

namespace OpenDesktopVR::Streams {

bool IsPairingCode(std::string_view code) noexcept {
  if (code.size() != 6) {
    return false;
  }
  for (const char c: code) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  return true;
}

std::string NewPairingCode() {
  // Rejection sampling: no digit more likely than another
  for (;;) {
    uint8_t bytes[4] {};
    Crypto::Random(bytes);
    const uint32_t value = (bytes[0] | bytes[1] << 8 | bytes[2] << 16 | static_cast<uint32_t>(bytes[3]) << 24) & 0x00FFFFFFu;
    if (value < 16'000'000u) {
      return std::format("{:06}", value % 1'000'000u);
    }
  }
}

Pairing::Pairing(std::string_view code, const Nonce16& senderNonce, const Nonce16& receiverNonce, bool isSender)
  : mIsSender(isSender), mSenderNonce(senderNonce), mReceiverNonce(receiverNonce) {
  // The generator: the code and both nonces, mapped onto the curve
  Key32 representative {};
  const uint8_t length = static_cast<uint8_t>(code.size());
  Crypto::Hash(representative, {AsBytes("ODVR streams pairing 1"), Bytes(&length, 1), AsBytes(code), mSenderNonce, mReceiverNonce});
  crypto_elligator_map(mGenerator.data(), representative.data());
  Crypto::Random(mSecret);
  crypto_x25519(mShare.data(), mSecret.data(), mGenerator.data());
}

Pairing::~Pairing() {
  Crypto::Wipe(mSecret.data(), mSecret.size());
  Crypto::Wipe(mSendKey.data(), mSendKey.size());
  Crypto::Wipe(mReceiveKey.data(), mReceiveKey.size());
}

void Pairing::SetSecretForTests(const Key32& secret) {
  mSecret = secret;
  crypto_x25519(mShare.data(), mSecret.data(), mGenerator.data());
}

bool Pairing::Finish(const Key32& peerShare) {
  Key32 shared {};
  if (!Crypto::Dh(shared, mSecret, peerShare)) {
    return false;
  }
  const Key32& senderShare = mIsSender ? mShare : peerShare;
  const Key32& receiverShare = mIsSender ? peerShare : mShare;
  const auto sessionKey = Crypto::Hash(
    {AsBytes("ODVR streams pairing key 1"), mSenderNonce, mReceiverNonce, senderShare, receiverShare, shared});
  Key32 fromSender {};
  Key32 fromReceiver {};
  Crypto::KeyedHash(fromSender, sessionKey, {AsBytes("sender to receiver")});
  Crypto::KeyedHash(fromReceiver, sessionKey, {AsBytes("receiver to sender")});
  mSendKey = mIsSender ? fromSender : fromReceiver;
  mReceiveKey = mIsSender ? fromReceiver : fromSender;
  Crypto::Wipe(shared.data(), shared.size());
  Crypto::Wipe(fromSender.data(), fromSender.size());
  Crypto::Wipe(fromReceiver.data(), fromReceiver.size());
  mFinished = true;
  return true;
}

std::vector<uint8_t> Pairing::SealDetails(Bytes details) const {
  std::vector<uint8_t> sealed;
  if (!mFinished) {
    return sealed;
  }
  sealed.resize(details.size() + TagSize);
  Crypto::Seal(sealed, mSendKey, 0, AsBytes("ODVR pairing details"), details);
  return sealed;
}

bool Pairing::OpenDetails(Bytes sealed, std::vector<uint8_t>& details) const {
  if (!mFinished || sealed.size() < TagSize) {
    return false;
  }
  details.resize(sealed.size() - TagSize);
  return Crypto::Open(details, mReceiveKey, 0, AsBytes("ODVR pairing details"), sealed);
}

}// namespace OpenDesktopVR::Streams
