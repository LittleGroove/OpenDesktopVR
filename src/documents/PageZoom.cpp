// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/PageZoom.hpp>

#include <algorithm>
#include <cmath>

namespace OpenDesktopVR::Documents {

PageZoom Clamped(PageZoom view) noexcept {
  if (!std::isfinite(view.mZoom) || !std::isfinite(view.mCenter.mU) || !std::isfinite(view.mCenter.mV)) {
    return {};
  }
  view.mZoom = std::clamp(view.mZoom, 1.0f, MaxZoom);
  const float half = 0.5f / view.mZoom;// half the part in view
  view.mCenter.mU = std::clamp(view.mCenter.mU, half, 1.0f - half);
  view.mCenter.mV = std::clamp(view.mCenter.mV, half, 1.0f - half);
  return view;
}

PagePoint PageAt(const PageZoom& view, float panelU, float panelV) noexcept {
  return {view.mCenter.mU + (panelU - 0.5f) / view.mZoom, view.mCenter.mV + (panelV - 0.5f) / view.mZoom};
}

PageZoom Pinched(const PageZoom& start, float scale, PagePoint startCenter, PagePoint center) noexcept {
  if (!std::isfinite(scale) || scale <= 0) {
    return Clamped(start);
  }
  const auto anchor = PageAt(start, startCenter.mU, startCenter.mV);
  PageZoom view;
  view.mZoom = std::clamp(start.mZoom * scale, 1.0f, MaxZoom);
  // The anchor stays under the fingers: anchor = centre + (center - 0.5) / zoom
  view.mCenter = {anchor.mU - (center.mU - 0.5f) / view.mZoom, anchor.mV - (center.mV - 0.5f) / view.mZoom};
  return Clamped(view);
}

PageZoom Panned(const PageZoom& view, float du, float dv) noexcept {
  if (!std::isfinite(du) || !std::isfinite(dv)) {
    return Clamped(view);
  }
  PageZoom moved = view;
  moved.mCenter = {view.mCenter.mU - du / view.mZoom, view.mCenter.mV - dv / view.mZoom};
  return Clamped(moved);
}

PageRect InView(const PageZoom& view) noexcept {
  const auto clamped = Clamped(view);
  const float half = 0.5f / clamped.mZoom;
  return {clamped.mCenter.mU - half, clamped.mCenter.mV - half, clamped.mCenter.mU + half, clamped.mCenter.mV + half};
}

void ZoomBoard::Listen(uint64_t panelID, Render::MarkDirty changed) {
  std::scoped_lock lock(mMutex);
  mListeners[panelID] = std::move(changed);
}

void ZoomBoard::Forget(uint64_t panelID) {
  std::scoped_lock lock(mMutex);
  mListeners.erase(panelID);
  mEntries.erase(panelID);
}

void ZoomBoard::SetView(uint64_t panelID, const PageZoom& view) {
  Change(panelID, [&](Entry& entry) { entry.mView = Clamped(view); });
}

void ZoomBoard::SetHover(uint64_t panelID, HoverEdge hover) {
  Change(panelID, [&](Entry& entry) { entry.mHover = hover; });
}

ZoomBoard::Entry ZoomBoard::Get(uint64_t panelID) const {
  std::scoped_lock lock(mMutex);
  const auto found = mEntries.find(panelID);
  return found == mEntries.end() ? Entry {} : found->second;
}

void ZoomBoard::Change(uint64_t panelID, const std::function<void(Entry&)>& edit) {
  Render::MarkDirty listener;
  {
    std::scoped_lock lock(mMutex);
    auto& entry = mEntries[panelID];
    const auto before = entry;
    edit(entry);
    if (entry == before) {
      return;
    }
    if (const auto found = mListeners.find(panelID); found != mListeners.end()) {
      listener = found->second;
    }
  }
  // Outside the lock: it only marks the panel dirty and wakes the renderer
  if (listener) {
    listener();
  }
}

}// namespace OpenDesktopVR::Documents
