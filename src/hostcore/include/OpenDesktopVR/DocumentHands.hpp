// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Hands on document panels (M8d, ADR-050), on the hand thread:
// - each document panel's pointer and pinches run through its own
//   DocumentGestures;
// - a new view or hovered edge goes straight to the zoom board, which tells
//   the panel's source (the render thread draws it; nothing waits on the UI
//   thread);
// - a page turn is queued for the UI thread (the panel's page is in its
//   definition, and saved), which is told with `notify` (a posted message:
//   never waits). The queue holds 32 and is never merged; it only fills if
//   the UI thread is stuck, and then the newest is dropped and counted
//   rather than the hand thread waiting (TH-5).
#pragma once

#include <OpenDesktopVR/DocumentGestures.hpp>
#include <OpenDesktopVR/HandService.hpp>
#include <OpenDesktopVR/PageZoom.hpp>

#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace OpenDesktopVR::Host {

struct PageTurn {
  uint64_t mPanelID {0};
  int mStep {0};
};

class DocumentHands final : public PointerSink {
 public:
  static constexpr std::size_t QueueCapacity = 32;

  explicit DocumentHands(std::shared_ptr<Documents::ZoomBoard> board);

  // Before the hand thread starts; any thread
  void SetNotify(std::function<void()> notify);

  // PointerSink: the hand thread
  void Pointer(const TouchPanel* panel, const HandInteraction::CursorUpdate& update) override;
  void Pinch(const TouchPanel* panel, const HandInteraction::PinchUpdate& update) override;

  // UI thread: the next page turn, oldest first
  std::optional<PageTurn> TakeTurn();
  uint64_t Dropped() const noexcept {
    return mDropped.load(std::memory_order_relaxed);
  }

 private:
  void Apply(uint64_t panelID, const DocumentGestureResult& result);
  void Push(const PageTurn& turn);
  static double Now();

  std::shared_ptr<Documents::ZoomBoard> mBoard;
  std::map<uint64_t, DocumentGestures> mGestures;// hand thread only
  std::mutex mMutex;
  std::array<PageTurn, QueueCapacity> mQueue {};
  std::size_t mHead {0};
  std::size_t mCount {0};
  std::function<void()> mNotify;
  std::atomic<uint64_t> mDropped {0};
};

}// namespace OpenDesktopVR::Host
