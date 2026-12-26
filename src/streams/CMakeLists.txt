# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Robert McGough
#
# Streams (ADR-053, doc 16) in the host: every stream panel's link (the
# service), the sending side of a panel, the receiving side, and what a
# receiving panel shows.

odvr_module(
  streams
  SOURCES
  StreamService.cpp
  StreamSender.cpp
  StreamReceiver.cpp
  StreamSource.cpp
  StreamHands.cpp
  StreamWindow.cpp
  NetworkReport.cpp
  DEPS
  odvr::streamlink
  odvr::streammedia
  odvr::hostcore
  odvr::render
  odvr::capture
  odvr::inject
  odvr::core
  odvr::json
  d3d11
  dxgi
  dwrite
  d2d1
)
