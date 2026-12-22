// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Written from the Noise protocol framework's specification (revision 34):
// the symmetric state (section 5.2), the handshake state (5.3) and the IK
// pattern (7.5).

#include <OpenDesktopVR/StreamNoise.hpp>

#include <cstring>

namespace OpenDesktopVR::Streams {

namespace {

constexpr std::string_view ProtocolName = "Noise_IK_25519_ChaChaPoly_BLAKE2b";

}// namespace

NoiseIk::~NoiseIk() {
  Crypto::Wipe(mChainingKey.data(), mChainingKey.size());
  Crypto::Wipe(mKey.data(), mKey.size());
}

void NoiseIk::InitializeSymmetric(Bytes prologue) {
  static_assert(ProtocolName.size() <= 64);
  mHash = {};
  std::memcpy(mHash.data(), ProtocolName.data(), ProtocolName.size());
  mChainingKey = mHash;
  mHasKey = false;
  mNonce = 0;
  MixHash(prologue);
}

NoiseIk NoiseIk::Initiator(const Crypto::KeyPair& self, const Key32& responder, Bytes prologue) {
  NoiseIk state;
  state.mInitiator = true;
  state.mStatic = self;
  state.mRemoteStatic = responder;
  state.InitializeSymmetric(prologue);
  state.MixHash(responder);// <- s
  return state;
}

NoiseIk NoiseIk::Responder(const Crypto::KeyPair& self, Bytes prologue) {
  NoiseIk state;
  state.mInitiator = false;
  state.mStatic = self;
  state.InitializeSymmetric(prologue);
  state.MixHash(self.mPublic);// <- s
  return state;
}

void NoiseIk::SetEphemeralForTests(const Key32& secret) {
  mEphemeral = Crypto::KeyPairFromSecret(secret);
  mFixedEphemeral = true;
}

void NoiseIk::MixHash(Bytes data) noexcept {
  mHash = Crypto::Hash({mHash, data});
}

bool NoiseIk::MixKey(const Key32& material) noexcept {
  Hash64 chaining {};
  Hash64 key {};
  Crypto::Hkdf(mChainingKey, material, chaining, key);
  mChainingKey = chaining;
  std::memcpy(mKey.data(), key.data(), mKey.size());
  mHasKey = true;
  mNonce = 0;
  Crypto::Wipe(key.data(), key.size());
  return true;
}

void NoiseIk::EncryptAndHash(Bytes plain, std::vector<uint8_t>& out) {
  const auto at = out.size();
  if (!mHasKey) {
    out.insert(out.end(), plain.begin(), plain.end());
  } else {
    out.resize(at + plain.size() + TagSize);
    Crypto::Seal(std::span<uint8_t>(out.data() + at, plain.size() + TagSize), mKey, mNonce++, mHash, plain);
  }
  MixHash(Bytes(out.data() + at, out.size() - at));
}

bool NoiseIk::DecryptAndHash(Bytes cipher, std::span<uint8_t> out) {
  if (!mHasKey) {
    if (out.size() != cipher.size()) {
      return false;
    }
    std::memcpy(out.data(), cipher.data(), cipher.size());
  } else if (cipher.size() < TagSize || out.size() != cipher.size() - TagSize
             || !Crypto::Open(out, mKey, mNonce++, mHash, cipher)) {
    return false;
  }
  MixHash(cipher);
  return true;
}

std::vector<uint8_t> NoiseIk::WriteFirst(Bytes payload) {
  std::vector<uint8_t> out;
  if (!mInitiator) {
    mFailed = true;
    return out;
  }
  if (!mFixedEphemeral) {
    mEphemeral = Crypto::NewKeyPair();
  }
  // e
  out.insert(out.end(), mEphemeral.mPublic.begin(), mEphemeral.mPublic.end());
  MixHash(mEphemeral.mPublic);
  // es
  Key32 shared {};
  if (!Crypto::Dh(shared, mEphemeral.mSecret, mRemoteStatic)) {
    mFailed = true;
  }
  MixKey(shared);
  // s
  EncryptAndHash(mStatic.mPublic, out);
  // ss
  if (!Crypto::Dh(shared, mStatic.mSecret, mRemoteStatic)) {
    mFailed = true;
  }
  MixKey(shared);
  Crypto::Wipe(shared.data(), shared.size());
  EncryptAndHash(payload, out);
  return out;
}

bool NoiseIk::ReadFirst(Bytes message, std::vector<uint8_t>& payload) {
  if (mInitiator || message.size() < FirstOverhead) {
    return false;
  }
  // e
  std::memcpy(mRemoteEphemeral.data(), message.data(), 32);
  MixHash(mRemoteEphemeral);
  Key32 shared {};
  // es
  if (!Crypto::Dh(shared, mStatic.mSecret, mRemoteEphemeral)) {
    return false;
  }
  MixKey(shared);
  // s
  if (!DecryptAndHash(message.subspan(32, 32 + TagSize), mRemoteStatic)) {
    return false;
  }
  // ss
  if (!Crypto::Dh(shared, mStatic.mSecret, mRemoteStatic)) {
    return false;
  }
  MixKey(shared);
  Crypto::Wipe(shared.data(), shared.size());
  const auto rest = message.subspan(32 + 32 + TagSize);
  payload.resize(rest.size() - TagSize);
  return DecryptAndHash(rest, payload);
}

std::vector<uint8_t> NoiseIk::WriteSecond(Bytes payload) {
  std::vector<uint8_t> out;
  if (mInitiator) {
    mFailed = true;
    return out;
  }
  if (!mFixedEphemeral) {
    mEphemeral = Crypto::NewKeyPair();
  }
  // e
  out.insert(out.end(), mEphemeral.mPublic.begin(), mEphemeral.mPublic.end());
  MixHash(mEphemeral.mPublic);
  Key32 shared {};
  // ee
  if (!Crypto::Dh(shared, mEphemeral.mSecret, mRemoteEphemeral)) {
    mFailed = true;
  }
  MixKey(shared);
  // se
  if (!Crypto::Dh(shared, mEphemeral.mSecret, mRemoteStatic)) {
    mFailed = true;
  }
  MixKey(shared);
  Crypto::Wipe(shared.data(), shared.size());
  EncryptAndHash(payload, out);
  return out;
}

bool NoiseIk::ReadSecond(Bytes message, std::vector<uint8_t>& payload) {
  if (!mInitiator || mFailed || message.size() < SecondOverhead) {
    return false;
  }
  // e
  std::memcpy(mRemoteEphemeral.data(), message.data(), 32);
  MixHash(mRemoteEphemeral);
  Key32 shared {};
  // ee
  if (!Crypto::Dh(shared, mEphemeral.mSecret, mRemoteEphemeral)) {
    return false;
  }
  MixKey(shared);
  // se
  if (!Crypto::Dh(shared, mStatic.mSecret, mRemoteEphemeral)) {
    return false;
  }
  MixKey(shared);
  Crypto::Wipe(shared.data(), shared.size());
  const auto rest = message.subspan(32);
  payload.resize(rest.size() - TagSize);
  return DecryptAndHash(rest, payload);
}

TransportKeys NoiseIk::Split() const {
  Hash64 first {};
  Hash64 second {};
  Crypto::Hkdf(mChainingKey, {}, first, second);
  TransportKeys keys;
  // The initiator sends with the first key, the responder with the second
  std::memcpy((mInitiator ? keys.mSend : keys.mReceive).data(), first.data(), 32);
  std::memcpy((mInitiator ? keys.mReceive : keys.mSend).data(), second.data(), 32);
  keys.mHandshakeHash = mHash;
  Crypto::Wipe(first.data(), first.size());
  Crypto::Wipe(second.data(), second.size());
  return keys;
}

void CipherState::Seal(Bytes plain, std::vector<uint8_t>& out) {
  out.resize(plain.size() + TagSize);
  Crypto::Seal(out, mKey, mNonce++, {}, plain);
}

bool CipherState::Open(Bytes cipher, std::vector<uint8_t>& out) {
  if (cipher.size() < TagSize) {
    return false;
  }
  out.resize(cipher.size() - TagSize);
  return Crypto::Open(out, mKey, mNonce++, {}, cipher);
}

}// namespace OpenDesktopVR::Streams
