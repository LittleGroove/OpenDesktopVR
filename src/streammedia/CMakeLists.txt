# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Robert McGough
#
# Streams (ADR-053, doc 16): the media on each side. Sending: a window's
# picture (Windows.Graphics.Capture) to hardware H.264, its program's sound
# (process loopback), and the receiving side's input played into it.
# Receiving: H.264 decoding, and the sound as the master clock. Ported from
# the laptop streaming prototype (workspace, rounds 1 to 3).

odvr_module(
  streammedia
  SOURCES
  StreamClock.cpp
  StreamMedia.cpp
  StreamEncoder.cpp
  StreamDecoder.cpp
  StreamWindowCapture.cpp
  StreamAudioCapture.cpp
  StreamAudioPlayer.cpp
  StreamInputInjector.cpp
  DEPS
  odvr::capture
  odvr::core
  odvr::cppwinrt
  d3d11
  dxgi
  mfplat
  mfuuid
  mf
  mmdevapi
  avrt
  ole32
  oleaut32
  propsys
)
