// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): the handshake every connection between two
// linked computers starts with. Noise_IK_25519_ChaChaPoly_BLAKE2b: the
// sending computer (the initiator) already knows the receiving PC's public
// key from pairing; the receiving PC learns which linked computer connects
// from the first message, encrypted, and checks it's one it paired with.
// Nothing identifying crosses the network in the clear.
//
//   <- s
//   ...
//   -> e, es, s, ss
//   <- e, ee, se
#pragma once

#include <OpenDesktopVR/StreamCrypto.hpp>

#include <optional>
#include <vector>

namespace OpenDesktopVR::Streams {

// The keys for the connection once the handshake is done, for this side
struct TransportKeys {
  Key32 mSend {};
  Key32 mReceive {};
  Hash64 mHandshakeHash {};
  ~TransportKeys() {
    Crypto::Wipe(mSend.data(), mSend.size());
    Crypto::Wipe(mReceive.data(), mReceive.size());
  }
};

class NoiseIk {
 public:
  // The initiator: its own key pair, and the responder's public key
  static NoiseIk Initiator(const Crypto::KeyPair& self, const Key32& responder, Bytes prologue);
  // The responder: its own key pair
  static NoiseIk Responder(const Crypto::KeyPair& self, Bytes prologue);

  // Tests: a fixed ephemeral key instead of a fresh one
  void SetEphemeralForTests(const Key32& secret);

  // Initiator: the first message, with `payload` encrypted in it
  std::vector<uint8_t> WriteFirst(Bytes payload);
  // Responder: false if the message is malformed or doesn't decrypt
  bool ReadFirst(Bytes message, std::vector<uint8_t>& payload);
  // Responder, after ReadFirst: who's calling
  const Key32& RemoteStatic() const noexcept {
    return mRemoteStatic;
  }
  // Responder: the second message
  std::vector<uint8_t> WriteSecond(Bytes payload);
  // Initiator: false if it's malformed or doesn't decrypt
  bool ReadSecond(Bytes message, std::vector<uint8_t>& payload);

  // After both messages: this side's sending and receiving keys
  TransportKeys Split() const;

  static constexpr std::size_t FirstOverhead = 32 + 32 + TagSize + TagSize;// e, s (sealed), payload tag
  static constexpr std::size_t SecondOverhead = 32 + TagSize;

  NoiseIk(const NoiseIk&) = default;
  NoiseIk& operator=(const NoiseIk&) = default;
  ~NoiseIk();

 private:
  NoiseIk() = default;
  void MixHash(Bytes data) noexcept;
  bool MixKey(const Key32& material) noexcept;// false on a low-order DH
  void EncryptAndHash(Bytes plain, std::vector<uint8_t>& out);
  bool DecryptAndHash(Bytes cipher, std::span<uint8_t> out);
  void InitializeSymmetric(Bytes prologue);

  bool mInitiator {false};
  Crypto::KeyPair mStatic;
  Crypto::KeyPair mEphemeral;
  bool mFixedEphemeral {false};
  Key32 mRemoteStatic {};
  Key32 mRemoteEphemeral {};
  Hash64 mChainingKey {};
  Hash64 mHash {};
  Key32 mKey {};
  bool mHasKey {false};
  uint64_t mNonce {0};
  bool mFailed {false};
};

// A sealed stream of messages, one direction: ChaCha20-Poly1305 with a
// counter nonce, as Noise's transport messages are
class CipherState {
 public:
  CipherState() = default;
  explicit CipherState(const Key32& key) : mKey(key) {
  }
  ~CipherState() {
    Crypto::Wipe(mKey.data(), mKey.size());
  }
  // out: plain + TagSize
  void Seal(Bytes plain, std::vector<uint8_t>& out);
  // False if it doesn't decrypt (the connection must then end)
  bool Open(Bytes cipher, std::vector<uint8_t>& out);
  uint64_t Count() const noexcept {
    return mNonce;
  }

 private:
  Key32 mKey {};
  uint64_t mNonce {0};
};

}// namespace OpenDesktopVR::Streams
