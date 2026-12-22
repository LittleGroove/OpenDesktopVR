// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): the cryptography every link uses, on
// Monocypher (BSD-2-Clause). X25519 for keys, BLAKE2b for hashing (with HMAC
// and HKDF as the Noise protocol framework defines them), and
// ChaCha20-Poly1305 as RFC 8439 defines it.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>

namespace OpenDesktopVR::Streams {

using Key32 = std::array<uint8_t, 32>;
using Hash64 = std::array<uint8_t, 64>;
inline constexpr std::size_t TagSize = 16;// a Poly1305 tag after every sealed message

using Bytes = std::span<const uint8_t>;
inline Bytes AsBytes(std::string_view text) noexcept {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

namespace Crypto {

// From the operating system's generator. False only if Windows failed it.
bool Random(std::span<uint8_t> out) noexcept;
void Wipe(void* data, std::size_t size) noexcept;
bool Equal(Bytes a, Bytes b) noexcept;// constant time for equal sizes

struct KeyPair {
  Key32 mPublic {};
  Key32 mSecret {};
  KeyPair() = default;
  KeyPair(const KeyPair&) = default;
  KeyPair& operator=(const KeyPair&) = default;
  ~KeyPair() {
    Wipe(mSecret.data(), mSecret.size());
  }
};
KeyPair NewKeyPair() noexcept;
KeyPair KeyPairFromSecret(const Key32& secret) noexcept;

// X25519. False if the result is all zeros (the peer sent a low-order point).
bool Dh(Key32& shared, const Key32& secret, const Key32& peerPublic) noexcept;

// BLAKE2b of the parts in order, `out.size()` bytes (1 to 64)
void Hash(std::span<uint8_t> out, std::initializer_list<Bytes> parts) noexcept;
Hash64 Hash(std::initializer_list<Bytes> parts) noexcept;
// Keyed BLAKE2b (key at most 64 bytes)
void KeyedHash(std::span<uint8_t> out, Bytes key, std::initializer_list<Bytes> parts) noexcept;
// HMAC with BLAKE2b (128-byte blocks), as Noise defines it
Hash64 Hmac(Bytes key, std::initializer_list<Bytes> parts) noexcept;
// Noise's HKDF: two or three 64-byte outputs from a chaining key and input
void Hkdf(const Hash64& chainingKey, Bytes input, Hash64& out1, Hash64& out2, Hash64* out3 = nullptr) noexcept;

// ChaCha20-Poly1305 (RFC 8439). `out` is the plain text's size plus TagSize.
void SealIetf(std::span<uint8_t> out, const Key32& key, const std::array<uint8_t, 12>& nonce, Bytes ad, Bytes plain) noexcept;
// False if the tag doesn't match; `out` is the cipher text's size minus TagSize
bool OpenIetf(std::span<uint8_t> out, const Key32& key, const std::array<uint8_t, 12>& nonce, Bytes ad, Bytes cipher) noexcept;
// The same with Noise's nonce: four zero bytes, then the counter (little-endian)
void Seal(std::span<uint8_t> out, const Key32& key, uint64_t nonce, Bytes ad, Bytes plain) noexcept;
bool Open(std::span<uint8_t> out, const Key32& key, uint64_t nonce, Bytes ad, Bytes cipher) noexcept;

// A public key's short name, for discovery and logs: 16 hex digits
std::string Fingerprint(const Key32& publicKey);
std::string ToHex(Bytes bytes);
// False unless `hex` is exactly out.size() bytes of hex digits
bool FromHex(std::string_view hex, std::span<uint8_t> out) noexcept;

}// namespace Crypto
}// namespace OpenDesktopVR::Streams
