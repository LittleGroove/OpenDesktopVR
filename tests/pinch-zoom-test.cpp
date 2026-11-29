// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Pinch zoom on a page (M8d, ADR-050), with synthetic fingertips: a pinch
// starts with the thumb and index tips on the page and the middle finger off
// it; it commits once the spread changes; spreading zooms in and closing
// zooms out; the centre follows the hand; it ends when a tip leaves; the
// two-finger scroll pose, a page edge, one tip alone and an untracked hand
// never pinch.
//
//   pinch-zoom-test

#include "check.hpp"

#include <OpenDesktopVR/PinchZoom.hpp>

#include <cmath>
#include <format>

using namespace OpenDesktopVR;
using namespace OpenDesktopVR::HandInteraction;
using namespace OpenDesktopVR::Testing;

namespace {

// A 30 x 40 cm page at z = -0.5, facing the viewer at the origin
const Panel Page {.mID = 7, .mPosition = {0, 1.0f, -0.5f}, .mOrientation = Quaternion::Identity, .mSize = {0.30f, 0.40f}};
const Vector3 Viewer {0, 1.0f, 0};

// x right and y up from the page's centre, `front` metres in front of it
Vector3 At(float x, float y, float front) {
  return {x, 1.0f + y, -0.5f + front};
}

std::array<HandJoints, HandCount> RightHand(Vector3 thumb, Vector3 index, Vector3 middle) {
  std::array<HandJoints, HandCount> hands {};
  auto& right = hands[static_cast<std::size_t>(Hand::Right)];
  right.mIsTracked = true;
  right[Joint::ThumbTip].mPosition = thumb;
  right[Joint::IndexTip].mPosition = index;
  right[Joint::MiddleTip].mPosition = middle;
  return hands;
}

// The thumb and index `spread` apart (left and right of `x`), on the page;
// the middle finger curled back 6 cm
std::array<HandJoints, HandCount> Pinch(float x, float y, float spread, float front = 0.005f) {
  return RightHand(At(x - spread / 2, y, front), At(x + spread / 2, y, front), At(x, y - 0.02f, 0.06f));
}

struct Run {
  PinchTracker tracker;
  PinchUpdates last;
  int begins {0};
  int ends {0};
  void Frame(const std::array<HandJoints, HandCount>& hands) {
    last = tracker.Update(hands, std::span {&Page, 1}, Viewer);
    for (const auto& update: last) {
      begins += update.mPhase == PinchPhase::Begin;
      ends += update.mPhase == PinchPhase::End;
    }
  }
  std::optional<PinchUpdate> Latest() const {
    return last.size() > 0 ? std::optional {*(last.end() - 1)} : std::nullopt;
  }
};

}// namespace

int main() {
  Scenario("Thumb and index on the page, spread apart: it starts, commits, and zooms in", [] {
    Run run;
    run.Frame(Pinch(0, 0, 0.015f));
    Check(run.begins == 0, "one frame isn't enough");
    run.Frame(Pinch(0, 0, 0.015f));
    Check(run.begins == 1 && run.Latest() && !run.Latest()->mCommitted, "the second frame starts it, not yet a zoom");
    run.Frame(Pinch(0, 0, 0.018f));
    Check(run.Latest() && !run.Latest()->mCommitted, "3 mm wider: still not a zoom (a thumb resting near a tap)");
    for (float spread = 0.02f; spread <= 0.0601f; spread += 0.005f) {
      run.Frame(Pinch(0, 0, spread));
    }
    const auto update = run.Latest();
    Check(update && update->mCommitted && update->mPhase == PinchPhase::Move, "spread 4.5 cm wider: a zoom");
    Check(update && std::abs(update->mScale - 4.0f) < 0.01f, std::format("1.5 cm to 6 cm: four times ({:.2f})", update ? update->mScale : 0));
    Check(update && std::abs(update->mCenter.x - 0.5f) < 0.001f && std::abs(update->mCenter.y - 0.5f) < 0.001f,
      "the centre between the tips, the page's middle");
    Check(run.tracker.Pinching(Hand::Right) == Page.mID, "the hand pinches the page");
  });

  Scenario("Apart, then closed into a pinch: zooms out, down to the closed spread's scale", [] {
    Run run;
    run.Frame(Pinch(0.05f, 0.05f, 0.06f));
    run.Frame(Pinch(0.05f, 0.05f, 0.06f));
    for (float spread = 0.055f; spread >= 0.0049f; spread -= 0.005f) {
      run.Frame(Pinch(0.05f, 0.05f, spread));
    }
    const auto update = run.Latest();
    Check(update && update->mCommitted, "a zoom");
    Check(update && std::abs(update->mScale - (0.01f / 0.06f)) < 0.01f,
      std::format("6 cm closed to touching (counted as 1 cm): a sixth ({:.3f})", update ? update->mScale : 0));
  });

  Scenario("Moving the pinching hand moves the centre with it (pan while zooming)", [] {
    Run run;
    run.Frame(Pinch(0, 0, 0.03f));
    run.Frame(Pinch(0, 0, 0.03f));
    run.Frame(Pinch(0.06f, -0.08f, 0.03f));
    const auto update = run.Latest();
    Check(update && std::abs(update->mStartCenter.x - 0.5f) < 0.001f && std::abs(update->mCenter.x - 0.7f) < 0.001f
        && std::abs(update->mCenter.y - 0.7f) < 0.001f,
      std::format("6 cm right and 8 cm down on a 30 x 40 cm page: 0.7, 0.7 ({:.3f}, {:.3f})", update ? update->mCenter.x : 0,
        update ? update->mCenter.y : 0));
    Check(update && std::abs(update->mScale - 1.0f) < 0.001f, "the same spread: the same scale");
  });

  Scenario("A tip pulled 4 cm off the page ends it; the zoom stays where it was left", [] {
    Run run;
    run.Frame(Pinch(0, 0, 0.02f));
    run.Frame(Pinch(0, 0, 0.02f));
    run.Frame(Pinch(0, 0, 0.04f));
    run.Frame(RightHand(At(-0.02f, 0, 0.005f), At(0.02f, 0, 0.045f), At(0, -0.02f, 0.06f)));
    const auto update = run.Latest();
    Check(run.ends == 1 && update && update->mPhase == PinchPhase::End, "the index pulled back: it ends");
    Check(update && std::abs(update->mScale - 2.0f) < 0.01f && update->mCommitted, "its end carries the last zoom, twice");
    Check(!run.tracker.Pinching(Hand::Right), "no longer pinching");
  });

  Scenario("Never a pinch: two fingers (scroll pose), one tip alone, off the page's edge, an untracked hand", [] {
    Run scroll;
    for (int i = 0; i < 5; ++i) {
      scroll.Frame(RightHand(At(-0.01f, 0, 0.005f), At(0.01f, 0, 0.005f), At(0.02f, 0, 0.005f)));
    }
    Check(scroll.begins == 0, "the middle finger on the page too: the scroll pose, not a pinch");
    Run one;
    for (int i = 0; i < 5; ++i) {
      one.Frame(RightHand(At(-0.01f, 0, 0.08f), At(0.01f, 0, 0.005f), At(0, -0.02f, 0.06f)));
    }
    Check(one.begins == 0, "the index alone on the page: a tap, not a pinch");
    Run edge;
    for (int i = 0; i < 5; ++i) {
      edge.Frame(Pinch(0.16f, 0, 0.02f));
    }
    Check(edge.begins == 0, "a tip past the page's edge: no pinch");
    Run lost;
    lost.Frame(Pinch(0, 0, 0.02f));
    lost.Frame(Pinch(0, 0, 0.02f));
    auto untracked = Pinch(0, 0, 0.03f);
    untracked[static_cast<std::size_t>(Hand::Right)].mIsTracked = false;
    lost.Frame(untracked);
    Check(lost.begins == 1 && lost.ends == 1, "tracking lost mid-pinch: it ends");
    auto nan = Pinch(0, 0, 0.02f);
    nan[static_cast<std::size_t>(Hand::Right)][Joint::ThumbTip].mPosition.x = std::nanf("");
    Run broken;
    broken.Frame(nan);
    broken.Frame(nan);
    Check(broken.begins == 0, "a tip that isn't a number: never a pinch");
  });

  Scenario("Reset ends a pinch in progress", [] {
    Run run;
    run.Frame(Pinch(0, 0, 0.02f));
    run.Frame(Pinch(0, 0, 0.02f));
    const auto ended = run.tracker.Reset();
    Check(ended.size() == 1 && ended.begin()->mPhase == PinchPhase::End, "one end, for the pinching hand");
    Check(!run.tracker.Pinching(Hand::Right), "and nothing pinched after");
  });

  return Finish();
}
