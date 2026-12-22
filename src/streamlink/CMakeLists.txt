# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Robert McGough
#
# Streams (ADR-053, doc 16): the link between two computers. Pairing with a
# code, the Noise handshake, the sealed channel, discovery on the home
# network, this computer's key and the firewall rule.

odvr_module(
  streamlink
  SOURCES
  StreamCrypto.cpp
  StreamNoise.cpp
  StreamPairing.cpp
  StreamNet.cpp
  StreamDiscovery.cpp
  StreamKeys.cpp
  StreamLink.cpp
  DEPS
  odvr::core
  odvr::json
  odvr::cppwinrt
  ws2_32
  iphlpapi
  bcrypt
  crypt32
  PRIVATE_DEPS
  odvr::monocypher
)
