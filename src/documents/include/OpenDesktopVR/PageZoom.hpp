// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Zoom and pan inside a document panel's page (M8d, ADR-050), as on a
// tablet: the panel stays put, the page is magnified within it.
// - A view is a zoom (1 to 4 times) and the page point at the panel's
//   centre, in fractions of the page (0 to 1 across, top to bottom). The
//   panel shows the page at its own shape, so at 1x the panel is the page.
// - It's kept within the page: at zoom z, a 1/z part of the page is in view
//   each way, and the view never shows past the page's edges.
// - A pinch keeps the page point between the fingers between them as they
//   move and spread; two fingers pan the page with them.
// - The board shares each panel's view (and which edge a fingertip hovers
//   at) from the hand thread with the panel's source on the render thread,
//   and tells the source when it changes.
#pragma once

#include <OpenDesktopVR/ContentSource.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>

namespace OpenDesktopVR::Documents {

inline constexpr float MaxZoom = 4.0f;

struct PagePoint {
  float mU {0.5f};
  float mV {0.5f};
  bool operator==(const PagePoint&) const = default;
};

struct PageZoom {
  float mZoom {1.0f};
  PagePoint mCenter {};// the page point at the panel's centre
  bool operator==(const PageZoom&) const = default;
  bool Zoomed() const noexcept {
    return mZoom > 1.0001f;
  }
};

// Within 1x to MaxZoom, and within the page; nonsense becomes 1x
PageZoom Clamped(PageZoom view) noexcept;
// The page point under a panel point (0 to 1 across the panel)
PagePoint PageAt(const PageZoom& view, float panelU, float panelV) noexcept;
// A pinch: from the view at its start, scaled by `scale`, with the page
// point that was under `startCenter` now under `center` (panel points)
PageZoom Pinched(const PageZoom& start, float scale, PagePoint startCenter, PagePoint center) noexcept;
// Two fingers moved `du`, `dv` across the panel; the page follows them
PageZoom Panned(const PageZoom& view, float du, float dv) noexcept;
// The part of the page in view: left, top, right, bottom, in page fractions
struct PageRect {
  float mLeft {0};
  float mTop {0};
  float mRight {1};
  float mBottom {1};
  bool operator==(const PageRect&) const = default;
};
PageRect InView(const PageZoom& view) noexcept;

// Which edge zone a fingertip hovers at (an arrow shows there)
enum class HoverEdge : uint8_t { None, Left, Right };

class ZoomBoard {
 public:
  struct Entry {
    PageZoom mView;
    HoverEdge mHover {HoverEdge::None};
    bool operator==(const Entry&) const = default;
  };

  // The source, on its panel: told (from any thread) when its entry
  // changes; it only marks itself dirty. Cleared when the source goes
  void Listen(uint64_t panelID, Render::MarkDirty changed);
  void Forget(uint64_t panelID);
  // The hand thread
  void SetView(uint64_t panelID, const PageZoom& view);
  void SetHover(uint64_t panelID, HoverEdge hover);
  // Any thread
  Entry Get(uint64_t panelID) const;

 private:
  void Change(uint64_t panelID, const std::function<void(Entry&)>& edit);

  mutable std::mutex mMutex;
  std::map<uint64_t, Entry> mEntries;
  std::map<uint64_t, Render::MarkDirty> mListeners;
};

}// namespace OpenDesktopVR::Documents
