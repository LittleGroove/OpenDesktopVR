// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Written from RFC 8439 (ChaCha20-Poly1305), RFC 2104 (HMAC), the Noise
// protocol framework's specification (revision 34: HMAC-HASH and HKDF) and
// Monocypher's manual.

#include <OpenDesktopVR/StreamCrypto.hpp>

#include <Windows.h>

#include <bcrypt.h>

#include <monocypher.h>

#include <algorithm>
#include <cstring>

namespace OpenDesktopVR::Streams::Crypto {

namespace {

constexpr std::size_t BlockSize = 128;// BLAKE2b's

void PutLe64(uint8_t* out, uint64_t value) noexcept {
  for (int i = 0; i < 8; ++i) {
    out[i] = static_cast<uint8_t>(value >> (8 * i));
  }
}

void Poly1305Padded(crypto_poly1305_ctx& ctx, Bytes data) noexcept {
  crypto_poly1305_update(&ctx, data.data(), data.size());
  static constexpr uint8_t zeros[16] {};
  if (const auto rest = data.size() % 16; rest != 0) {
    crypto_poly1305_update(&ctx, zeros, 16 - rest);
  }
}

// RFC 8439 2.8: the one-time key from block 0, the tag over the padded
// associated data and cipher text and both lengths
void Tag(uint8_t tag[16], const Key32& key, const std::array<uint8_t, 12>& nonce, Bytes ad, Bytes cipher) noexcept {
  uint8_t block[64] {};
  crypto_chacha20_ietf(block, block, sizeof(block), key.data(), nonce.data(), 0);
  crypto_poly1305_ctx ctx;
  crypto_poly1305_init(&ctx, block);
  Poly1305Padded(ctx, ad);
  Poly1305Padded(ctx, cipher);
  uint8_t lengths[16];
  PutLe64(lengths, ad.size());
  PutLe64(lengths + 8, cipher.size());
  crypto_poly1305_update(&ctx, lengths, sizeof(lengths));
  crypto_poly1305_final(&ctx, tag);
  crypto_wipe(block, sizeof(block));
}

std::array<uint8_t, 12> NoiseNonce(uint64_t counter) noexcept {
  std::array<uint8_t, 12> nonce {};
  PutLe64(nonce.data() + 4, counter);
  return nonce;
}

}// namespace

bool Random(std::span<uint8_t> out) noexcept {
  if (out.empty()) {
    return true;
  }
  return BCRYPT_SUCCESS(
    BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

void Wipe(void* data, std::size_t size) noexcept {
  crypto_wipe(data, size);
}

bool Equal(Bytes a, Bytes b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  uint8_t difference = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    difference |= static_cast<uint8_t>(a[i] ^ b[i]);
  }
  return difference == 0;
}

KeyPair NewKeyPair() noexcept {
  Key32 secret {};
  Random(secret);
  auto pair = KeyPairFromSecret(secret);
  Wipe(secret.data(), secret.size());
  return pair;
}

KeyPair KeyPairFromSecret(const Key32& secret) noexcept {
  KeyPair pair;
  pair.mSecret = secret;
  crypto_x25519_public_key(pair.mPublic.data(), pair.mSecret.data());
  return pair;
}

bool Dh(Key32& shared, const Key32& secret, const Key32& peerPublic) noexcept {
  crypto_x25519(shared.data(), secret.data(), peerPublic.data());
  uint8_t any = 0;
  for (const auto b: shared) {
    any |= b;
  }
  return any != 0;
}

void Hash(std::span<uint8_t> out, std::initializer_list<Bytes> parts) noexcept {
  crypto_blake2b_ctx ctx;
  crypto_blake2b_init(&ctx, std::clamp<std::size_t>(out.size(), 1, 64));
  for (const auto part: parts) {
    crypto_blake2b_update(&ctx, part.data(), part.size());
  }
  crypto_blake2b_final(&ctx, out.data());
}

Hash64 Hash(std::initializer_list<Bytes> parts) noexcept {
  Hash64 out {};
  Hash(out, parts);
  return out;
}

void KeyedHash(std::span<uint8_t> out, Bytes key, std::initializer_list<Bytes> parts) noexcept {
  crypto_blake2b_ctx ctx;
  crypto_blake2b_keyed_init(&ctx, std::clamp<std::size_t>(out.size(), 1, 64), key.data(), std::min<std::size_t>(key.size(), 64));
  for (const auto part: parts) {
    crypto_blake2b_update(&ctx, part.data(), part.size());
  }
  crypto_blake2b_final(&ctx, out.data());
}

Hash64 Hmac(Bytes key, std::initializer_list<Bytes> parts) noexcept {
  uint8_t block[BlockSize] {};
  if (key.size() > BlockSize) {
    Hash(std::span<uint8_t>(block, 64), {key});
  } else {
    std::memcpy(block, key.data(), key.size());
  }
  uint8_t inner[BlockSize];
  uint8_t outer[BlockSize];
  for (std::size_t i = 0; i < BlockSize; ++i) {
    inner[i] = static_cast<uint8_t>(block[i] ^ 0x36);
    outer[i] = static_cast<uint8_t>(block[i] ^ 0x5C);
  }
  crypto_blake2b_ctx ctx;
  crypto_blake2b_init(&ctx, 64);
  crypto_blake2b_update(&ctx, inner, BlockSize);
  for (const auto part: parts) {
    crypto_blake2b_update(&ctx, part.data(), part.size());
  }
  Hash64 innerHash {};
  crypto_blake2b_final(&ctx, innerHash.data());
  const auto result = Hash({Bytes(outer, BlockSize), innerHash});
  crypto_wipe(block, sizeof(block));
  crypto_wipe(inner, sizeof(inner));
  crypto_wipe(outer, sizeof(outer));
  return result;
}

void Hkdf(const Hash64& chainingKey, Bytes input, Hash64& out1, Hash64& out2, Hash64* out3) noexcept {
  auto temp = Hmac(chainingKey, {input});
  static constexpr uint8_t one = 1;
  static constexpr uint8_t two = 2;
  static constexpr uint8_t three = 3;
  out1 = Hmac(temp, {Bytes(&one, 1)});
  out2 = Hmac(temp, {out1, Bytes(&two, 1)});
  if (out3) {
    *out3 = Hmac(temp, {out2, Bytes(&three, 1)});
  }
  crypto_wipe(temp.data(), temp.size());
}

void SealIetf(std::span<uint8_t> out, const Key32& key, const std::array<uint8_t, 12>& nonce, Bytes ad, Bytes plain) noexcept {
  if (out.size() < plain.size() + TagSize) {
    return;
  }
  crypto_chacha20_ietf(out.data(), plain.data(), plain.size(), key.data(), nonce.data(), 1);
  Tag(out.data() + plain.size(), key, nonce, ad, Bytes(out.data(), plain.size()));
}

bool OpenIetf(std::span<uint8_t> out, const Key32& key, const std::array<uint8_t, 12>& nonce, Bytes ad, Bytes cipher) noexcept {
  if (cipher.size() < TagSize || out.size() < cipher.size() - TagSize) {
    return false;
  }
  const auto textSize = cipher.size() - TagSize;
  uint8_t tag[TagSize];
  Tag(tag, key, nonce, ad, cipher.first(textSize));
  if (crypto_verify16(tag, cipher.data() + textSize) != 0) {
    return false;
  }
  crypto_chacha20_ietf(out.data(), cipher.data(), textSize, key.data(), nonce.data(), 1);
  return true;
}

void Seal(std::span<uint8_t> out, const Key32& key, uint64_t nonce, Bytes ad, Bytes plain) noexcept {
  SealIetf(out, key, NoiseNonce(nonce), ad, plain);
}

bool Open(std::span<uint8_t> out, const Key32& key, uint64_t nonce, Bytes ad, Bytes cipher) noexcept {
  return OpenIetf(out, key, NoiseNonce(nonce), ad, cipher);
}

std::string ToHex(Bytes bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text;
  text.reserve(bytes.size() * 2);
  for (const auto b: bytes) {
    text.push_back(digits[b >> 4]);
    text.push_back(digits[b & 15]);
  }
  return text;
}

bool FromHex(std::string_view hex, std::span<uint8_t> out) noexcept {
  if (hex.size() != out.size() * 2) {
    return false;
  }
  const auto digit = [](char c) -> int {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
      return c - 'A' + 10;
    }
    return -1;
  };
  for (std::size_t i = 0; i < out.size(); ++i) {
    const int high = digit(hex[i * 2]);
    const int low = digit(hex[i * 2 + 1]);
    if (high < 0 || low < 0) {
      return false;
    }
    out[i] = static_cast<uint8_t>(high * 16 + low);
  }
  return true;
}

std::string Fingerprint(const Key32& publicKey) {
  uint8_t digest[8];
  Hash(digest, {AsBytes("ODVR streams key"), publicKey});
  return ToHex(digest);
}

}// namespace OpenDesktopVR::Streams::Crypto
