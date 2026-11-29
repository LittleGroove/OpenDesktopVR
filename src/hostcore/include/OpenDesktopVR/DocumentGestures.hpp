// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Hands on one document panel (M8d, ADR-050; doc 05 "Document gestures"),
// as pure logic on the hand thread, from the interaction engine's pointer
// updates and the pinch tracker's:
// - an edge tap: a short, still tap that starts and ends in the left or
//   right 15% turns the page back or on; a fingertip hovering there shows
//   an arrow;
// - a flick: a one-finger touch that moves more than 40 mm sideways within
//   250 ms, then lets go, turns the page (left: on; right: back), only when
//   not zoomed;
// - two fingers moving pan a zoomed page with them;
// - a committed pinch zooms about the point between the fingers; a touch it
//   happened in is no tap and no flick.
// The view itself lives on the zoom board; each call gets it, and says
// what changed.
#pragma once

#include <OpenDesktopVR/HandInteraction.hpp>
#include <OpenDesktopVR/PageZoom.hpp>
#include <OpenDesktopVR/PinchZoom.hpp>

#include <array>
#include <cstdint>
#include <optional>

namespace OpenDesktopVR::Host {

struct DocumentGestureOptions {
  bool mEdgeTaps {true};
  bool mFlicks {true};
  bool mPan {true};// the panel's two-finger scroll is on
};

struct DocumentGestureSettings {
  float mEdgeZone {0.15f};// of the panel's width, each side
  double mTapMaxSeconds {0.6};
  float mTapMaxTravel {0.01f};// meters
  float mFlickDistance {0.04f};// meters, sideways
  double mFlickWindow {0.25};// seconds
};

struct DocumentGestureResult {
  int mPageStep {0};// -1 back, +1 on
  std::optional<Documents::PageZoom> mView;// a new view
  std::optional<Documents::HoverEdge> mHover;// a new hovered edge
};

class DocumentGestures {
 public:
  explicit DocumentGestures(const DocumentGestureSettings& settings = {}) : mSettings(settings) {
  }

  // `size`: the panel in meters; `view`: the view now
  DocumentGestureResult Pointer(const HandInteraction::CursorUpdate& update, HandInteraction::Vector2 size, double now,
    const DocumentGestureOptions& options, const Documents::PageZoom& view);
  DocumentGestureResult Pinch(const HandInteraction::PinchUpdate& update, const Documents::PageZoom& view);

 private:
  struct Sample {
    double mTime {0};
    float mU {0};
    float mV {0};
  };
  Documents::HoverEdge EdgeAt(float u) const noexcept;

  DocumentGestureSettings mSettings;
  // A touch in progress
  bool mTouching {false};
  bool mTwoFingers {false};
  bool mSpoiled {false};// a pinch committed during it
  double mStart {0};
  Sample mFirst {};
  Sample mLast {};
  float mTravel {0};// meters, the furthest from where it started
  std::array<Sample, 32> mHistory {};// the last samples, for flicks
  std::size_t mHistoryCount {0};
  std::size_t mHistoryNext {0};
  Documents::HoverEdge mHover {Documents::HoverEdge::None};
  // A pinch in progress
  bool mPinching {false};
  bool mPinchCommitted {false};
  Documents::PageZoom mPinchStartView {};
};

}// namespace OpenDesktopVR::Host
