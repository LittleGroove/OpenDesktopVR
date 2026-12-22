// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): the hands on a receiving stream panel. A touch
// becomes the other computer's input, as a captured window's would (doc 06):
// hovering moves the pointer, a pointing finger's touch presses and drags,
// lifting it releases, two fingers scroll (never pressing). A panel that
// goes away mid-press lets go.
#pragma once

#include <OpenDesktopVR/HandService.hpp>
#include <OpenDesktopVR/StreamService.hpp>

#include <functional>
#include <map>

namespace OpenDesktopVR::Streams {

class StreamHands final : public Host::PointerSink {
 public:
  // `pressed`: a finger press at (x, y) of the other computer's window
  // (fractions; its size in pixels), for the virtual keyboard's target
  using Pressed = std::function<void(const Host::TouchPanel& panel, float x, float y, uint32_t width, uint32_t height)>;
  StreamHands(StreamService& service, Pressed pressed) : mService(service), mPressed(std::move(pressed)) {
  }

  // The hand thread
  void Pointer(const Host::TouchPanel* panel, const HandInteraction::CursorUpdate& update) override;

 private:
  struct State {
    bool mPressed {false};
    float mX {0};
    float mY {0};
  };
  void Send(uint64_t panel, uint8_t kind, const State& state, int16_t wheel = 0);

  StreamService& mService;
  Pressed mPressed;
  std::map<uint64_t, State> mStates;
};

}// namespace OpenDesktopVR::Streams
