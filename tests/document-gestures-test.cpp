// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Hands on document panels (M8d, ADR-050), as pure logic: edge taps (each
// side, the zone, length, travel, an option off), flicks (each way,
// distance, time, sideways only, not zoomed), the hover arrow, two-finger
// pan (zoomed only), pinch zoom (and a touch it happens in is no tap), and
// the sink: the board updated, page turns queued for the UI thread, never
// more than 32.
//
//   document-gestures-test

#include "check.hpp"

#include <OpenDesktopVR/DocumentHands.hpp>

#include <format>

using namespace OpenDesktopVR;
using namespace OpenDesktopVR::Host;
using namespace OpenDesktopVR::Testing;
using Documents::HoverEdge;
using Documents::PageZoom;
using HandInteraction::CursorUpdate;
using HandInteraction::PinchPhase;
using HandInteraction::PinchUpdate;
using HandInteraction::TouchState;
using HandInteraction::Vector2;

namespace {

// A 30 x 40 cm document panel
const Vector2 Size {0.30f, 0.40f};
constexpr uint64_t ID = 9;

CursorUpdate At(float u, float v, TouchState state, bool twoFingers = false) {
  return {.mPanelID = ID, .mU = u, .mV = v, .mState = state, .mTwoFingers = twoFingers};
}

// A one-finger touch from (u0, v) to (u1, v) over `seconds`, in 10 ms steps,
// then let go; the page step it made
int Touch(DocumentGestures& g, float u0, float u1, double seconds, const DocumentGestureOptions& options = {},
  const PageZoom& view = {}, float v = 0.5f, double* clock = nullptr) {
  static double now = 100;
  int step = 0;
  g.Pointer(At(u0, v, TouchState::Hovering), Size, now, options, view);
  const int frames = std::max(1, static_cast<int>(seconds / 0.01));
  for (int i = 0; i <= frames; ++i) {
    const float u = u0 + (u1 - u0) * static_cast<float>(i) / frames;
    step += g.Pointer(At(u, v, TouchState::Touching), Size, now, options, view).mPageStep;
    now += 0.01;
  }
  step += g.Pointer(At(u1, v, TouchState::Hovering), Size, now, options, view).mPageStep;
  now += 1;
  if (clock) {
    *clock = now;
  }
  return step;
}

}// namespace

int main() {
  Scenario("Edge taps: the left or right 15% turns the page; the middle, long, moving or switched-off taps don't", [] {
    DocumentGestures g;
    Check(Touch(g, 0.05f, 0.05f, 0.1) == -1, "a tap at the left edge: back a page");
    Check(Touch(g, 0.95f, 0.95f, 0.1) == 1, "at the right edge: on a page");
    Check(Touch(g, 0.5f, 0.5f, 0.1) == 0, "in the middle: nothing");
    Check(Touch(g, 0.16f, 0.16f, 0.1) == 0, "just inside the zone's limit: nothing");
    Check(Touch(g, 0.05f, 0.05f, 0.8) == 0, "held 0.8 s: a hold, not a tap");
    Check(Touch(g, 0.02f, 0.08f, 0.2) == 0, "moved 1.8 cm: not a still tap");
    Check(Touch(g, 0.05f, 0.05f, 0.1, {.mEdgeTaps = false}) == 0, "edge taps off: nothing");
  });

  Scenario("Flicks: 4 cm sideways within 250 ms turns the page, as on a tablet; slow, short, upward or zoomed ones don't", [] {
    DocumentGestures g;
    Check(Touch(g, 0.6f, 0.3f, 0.15) == 1, "9 cm left in 150 ms: on a page");
    Check(Touch(g, 0.3f, 0.6f, 0.15) == -1, "9 cm right: back a page");
    Check(Touch(g, 0.6f, 0.5f, 0.1) == 0, "3 cm: too short");
    Check(Touch(g, 0.8f, 0.2f, 1.5) == 0, "18 cm over 1.5 s: too slow (4 cm per 250 ms is 16 cm a second)");
    Check(Touch(g, 0.6f, 0.3f, 0.15, {.mFlicks = false}) == 0, "flicks off: nothing");
    Check(Touch(g, 0.6f, 0.3f, 0.15, {}, PageZoom {2, {0.5f, 0.5f}}) == 0, "zoomed: no flicks (two fingers pan instead)");
    // Straight down 9 cm on the 40 cm panel, quickly
    DocumentGestures down;
    double now = 0;
    int step = 0;
    down.Pointer(At(0.5f, 0.3f, TouchState::Hovering), Size, now, {}, {});
    for (int i = 0; i <= 15; ++i) {
      step += down.Pointer(At(0.5f, 0.3f + 0.225f * i / 15, TouchState::Touching), Size, now += 0.01, {}, {}).mPageStep;
    }
    step += down.Pointer(At(0.5f, 0.525f, TouchState::Hovering), Size, now += 0.01, {}, {}).mPageStep;
    Check(step == 0, "a quick drag downward: no page turn");
  });

  Scenario("The hover arrow: at an edge zone while hovering, gone in the middle, never with two fingers or edge taps off", [] {
    DocumentGestures g;
    auto r = g.Pointer(At(0.05f, 0.5f, TouchState::Hovering), Size, 0, {}, {});
    Check(r.mHover == HoverEdge::Left, "hovering at the left edge: its arrow");
    r = g.Pointer(At(0.06f, 0.5f, TouchState::Hovering), Size, 0.01, {}, {});
    Check(!r.mHover, "still there: nothing new to say");
    r = g.Pointer(At(0.5f, 0.5f, TouchState::Hovering), Size, 0.02, {}, {});
    Check(r.mHover == HoverEdge::None, "the middle: no arrow");
    r = g.Pointer(At(0.95f, 0.5f, TouchState::Hovering, true), Size, 0.03, {}, {});
    Check(!r.mHover, "two fingers at the right edge: no arrow");
    DocumentGestures off;
    r = off.Pointer(At(0.95f, 0.5f, TouchState::Hovering), Size, 0, {.mEdgeTaps = false}, {});
    Check(!r.mHover, "edge taps off: no arrow");
  });

  Scenario("Two fingers pan a zoomed page with them; an unzoomed page doesn't move", [] {
    DocumentGestures g;
    auto move = At(0.5f, 0.5f, TouchState::Hovering, true);
    move.mScrollU = -0.2f;
    const auto zoomed = g.Pointer(move, Size, 0, {}, PageZoom {2, {0.5f, 0.5f}});
    Check(zoomed.mView && std::abs(zoomed.mView->mCenter.mU - 0.6f) < 1e-5f, "zoomed 2x, fingers left 0.2: the page follows, its centre 0.1 right");
    Check(!g.Pointer(move, Size, 0.01, {}, {}).mView, "unzoomed: no pan");
    Check(!g.Pointer(move, Size, 0.02, {.mPan = false}, PageZoom {2, {0.5f, 0.5f}}).mView, "scroll off for the panel: no pan");
    DocumentGestures two;
    Check(Touch(two, 0.05f, 0.05f, 0.1) == -1, "(a one-finger edge tap first, for comparison)");
    two.Pointer(At(0.05f, 0.5f, TouchState::Hovering), Size, 500, {}, {});
    two.Pointer(At(0.05f, 0.5f, TouchState::Touching, true), Size, 500.05, {}, {});
    Check(two.Pointer(At(0.05f, 0.5f, TouchState::Hovering, true), Size, 500.1, {}, {}).mPageStep == 0,
      "a two-finger tap at the edge: no page turn");
  });

  Scenario("Pinch zoom: a committed pinch zooms about the fingers; a touch it happens in is no tap; an uncommitted one spoils nothing", [] {
    DocumentGestures g;
    PinchUpdate pinch {.mPanelID = ID, .mPhase = PinchPhase::Begin, .mCenter = {0.95f, 0.5f}, .mStartCenter = {0.95f, 0.5f}};
    g.Pinch(pinch, {});
    g.Pointer(At(0.95f, 0.5f, TouchState::Hovering), Size, 900, {}, {});
    g.Pointer(At(0.95f, 0.5f, TouchState::Touching), Size, 900.01, {}, {});
    pinch.mPhase = PinchPhase::Move;
    pinch.mCommitted = true;
    pinch.mScale = 2;
    const auto zoomed = g.Pinch(pinch, {});
    Check(zoomed.mView && zoomed.mView->mZoom == 2, "spread to twice: zoomed 2x");
    const auto under = Documents::PageAt(*zoomed.mView, 0.95f, 0.5f);
    Check(zoomed.mView && std::abs(under.mU - 0.95f) < 0.01f, "about the point between the fingers (it stays under them)");
    Check(g.Pointer(At(0.95f, 0.5f, TouchState::Hovering), Size, 900.1, {}, *zoomed.mView).mPageStep == 0,
      "the index's touch at the edge during the zoom: no page turn");
    pinch.mPhase = PinchPhase::End;
    g.Pinch(pinch, *zoomed.mView);
    // A thumb resting near a tap: the pinch never commits
    DocumentGestures resting;
    PinchUpdate rest {.mPanelID = ID, .mPhase = PinchPhase::Begin, .mCenter = {0.95f, 0.5f}, .mStartCenter = {0.95f, 0.5f}};
    resting.Pinch(rest, {});
    resting.Pointer(At(0.95f, 0.5f, TouchState::Hovering), Size, 950, {}, {});
    resting.Pointer(At(0.95f, 0.5f, TouchState::Touching), Size, 950.01, {}, {});
    rest.mPhase = PinchPhase::Move;
    Check(!resting.Pinch(rest, {}).mView, "uncommitted: no zoom");
    Check(resting.Pointer(At(0.95f, 0.5f, TouchState::Hovering), Size, 950.1, {}, {}).mPageStep == 1,
      "and the edge tap still counts");
  });

  Scenario("The sink: views and hover to the board, page turns queued for the UI thread (32 at most, never merged)", [] {
    auto board = std::make_shared<Documents::ZoomBoard>();
    DocumentHands hands {board};
    int told = 0;
    hands.SetNotify([&] { ++told; });
    TouchPanel panel {.mID = ID, .mName = L"Checklist", .mDocument = true};
    panel.mGeometry.mSize = Size;
    hands.Pointer(&panel, At(0.95f, 0.5f, TouchState::Hovering));
    Check(board->Get(ID).mHover == HoverEdge::Right, "the hovered edge is on the board");
    hands.Pointer(&panel, At(0.95f, 0.5f, TouchState::Touching));
    hands.Pointer(&panel, At(0.95f, 0.5f, TouchState::Hovering));
    const auto turn = hands.TakeTurn();
    Check(turn && turn->mPanelID == ID && turn->mStep == 1 && told == 1, "an edge tap: one page turn queued, the UI thread told");
    Check(!hands.TakeTurn(), "and only one");
    hands.Pinch(&panel, {.mPanelID = ID, .mPhase = PinchPhase::Begin, .mCenter = {0.5f, 0.5f}, .mStartCenter = {0.5f, 0.5f}});
    hands.Pinch(&panel, {.mPanelID = ID, .mPhase = PinchPhase::Move, .mCommitted = true, .mScale = 3, .mCenter = {0.5f, 0.5f},
      .mStartCenter = {0.5f, 0.5f}});
    Check(board->Get(ID).mView.mZoom == 3, "a pinch's zoom is on the board");
    hands.Pinch(&panel, {.mPanelID = ID, .mPhase = PinchPhase::End, .mCommitted = true, .mScale = 3});
    TouchPanel noTouch = panel;
    noTouch.mTouch = false;
    hands.Pointer(&noTouch, At(0.05f, 0.5f, TouchState::Touching));
    hands.Pointer(&noTouch, At(0.05f, 0.5f, TouchState::Hovering));
    Check(!hands.TakeTurn(), "the panel's tapping off: no page turn");
    for (int i = 0; i < 40; ++i) {
      hands.Pointer(&panel, At(0.95f, 0.5f, TouchState::Touching));
      hands.Pointer(&panel, At(0.95f, 0.5f, TouchState::Hovering));
    }
    int queued = 0;
    while (hands.TakeTurn()) {
      ++queued;
    }
    Check(queued == 32 && hands.Dropped() == 8, std::format("40 taps with the UI thread stuck: 32 kept, 8 dropped ({}, {})", queued, hands.Dropped()));
  });

  return Finish();
}
