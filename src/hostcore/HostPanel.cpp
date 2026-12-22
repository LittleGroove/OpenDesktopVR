// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/DocumentFormats.hpp>
#include <OpenDesktopVR/HostPanel.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <numbers>
#include <utility>
#include <random>

namespace OpenDesktopVR::Host {

std::vector<PanelDefinition> DefaultTestPanels() {
  PanelDefinition animated;
  animated.mID = 0x0D0E'0001;
  animated.mName = L"Animated test pattern";
  animated.mKind = PanelKind::TestPattern;
  animated.mAnimated = true;
  animated.mPosition[0] = -0.22f;
  animated.mPosition[1] = -0.12f;
  animated.mPosition[2] = -0.55f;

  PanelDefinition still = animated;
  still.mID = 0x0D0E'0002;
  still.mName = L"Static test pattern";
  still.mAnimated = false;
  still.mPosition[0] = 0.22f;
  return {animated, still};
}

std::vector<PanelDefinition> OverlappingTestPanels() {
  auto panels = DefaultTestPanels();
  auto behind = panels[0];
  auto inFront = panels[1];
  behind.mPosition[0] = -0.08f;
  behind.mPosition[2] = -0.75f;
  inFront.mPosition[0] = 0.08f;
  inFront.mPosition[1] = -0.08f;
  inFront.mPosition[2] = -0.45f;
  return {inFront, behind};
}

namespace {

// A grid in front of the viewer: three across, then a row lower
void PlaceInGrid(PanelDefinition& panel, std::size_t index) {
  const auto column = static_cast<float>(index % 3);
  const auto row = static_cast<float>((index / 3) % 3);
  panel.mPosition[0] = (column - 1.0f) * 0.5f;
  panel.mPosition[1] = 0.05f - row * 0.35f;
  panel.mPosition[2] = -0.7f;
}

}// namespace

PanelDefinition NewWindowPanel(const WindowUtil::WindowInfo& window, std::size_t existingWindowPanels) {
  PanelDefinition panel;
  panel.mID = NewPanelID();
  panel.mName = window.mTitle.empty() ? WindowUtil::ExecutableName(window) : window.mTitle;
  panel.mKind = PanelKind::Window;
  panel.mWindow = WindowMatch::FromWindow(window);
  PlaceInGrid(panel, existingWindowPanels);
  panel.mWidthMeters = 0.45f;
  return panel;
}

PanelDefinition NewDocumentPanel(const std::wstring& path, std::size_t existingPanels) {
  // A window's spot in the grid, but narrower: pages are usually portrait
  PanelDefinition panel;
  panel.mID = NewPanelID();
  PlaceInGrid(panel, existingPanels);
  panel.mName = DocumentPanelName(path);
  panel.mKind = PanelKind::Document;
  panel.mDocumentPath = path;
  panel.mPage = 0;
  panel.mWidthMeters = 0.32f;
  return panel;
}

PanelDefinition NewStreamPanel(std::size_t existingPanels) {
  PanelDefinition panel;
  panel.mID = NewPanelID();
  PlaceInGrid(panel, existingPanels);
  panel.mName = L"Stream";
  panel.mKind = PanelKind::Stream;
  panel.mWidthMeters = 0.45f;
  return panel;
}

bool OnlySendingStreams(const std::vector<PanelDefinition>& panels) noexcept {
  const auto unset = [](const PanelDefinition& panel) {
    return panel.mKind == PanelKind::Stream && panel.mStream.mRole == StreamRole::Unset;
  };
  return std::ranges::any_of(panels, IsSendingStream)
    && std::ranges::all_of(panels, [&](const PanelDefinition& panel) { return IsSendingStream(panel) || unset(panel); });
}

std::wstring DocumentPanelName(const std::wstring& path) {
  const std::filesystem::path file {path};
  std::error_code error;
  auto name = file.has_stem() && !std::filesystem::is_directory(file, error) ? file.stem().wstring() : file.filename().wstring();
  return name.empty() ? path : name;// a drive's root: its path
}

Render::PageView PageViewFor(const PanelDefinition& definition) noexcept {
  return {definition.mPage, Documents::PageWidthFor(definition.mWidthMeters)};
}

bool TakeDocumentStatus(PanelDefinition& definition, const Documents::DocumentStatus& status, uint32_t& seenLayout) {
  if (definition.mKind != PanelKind::Document || status.mState != Documents::DocumentState::Ready) {
    return false;
  }
  bool changed = false;
  // Opened or reloaded: the source kept the page's identity, so its number
  // is the one to show (a page turned meanwhile may be lost: ADR-048)
  if (status.mLayout != seenLayout) {
    seenLayout = status.mLayout;
    if (definition.mPage != status.mPage) {
      definition.mPage = status.mPage;
      changed = true;
    }
  }
  // Its identity, for saving: only once it's the definition's page, never
  // a pair that doesn't match
  if (status.mPage == definition.mPage && (definition.mPageFile != status.mFile || definition.mFilePage != status.mFilePage)) {
    definition.mPageFile = status.mFile;
    definition.mFilePage = status.mFilePage;
    changed = true;
  }
  return changed;
}

PanelSize PanelSizeFor(const PanelDefinition& definition, uint32_t contentWidth, uint32_t contentHeight) noexcept {
  if (contentWidth == 0 || contentHeight == 0) {
    return {};
  }
  if (definition.mMetersPerPixel > 0) {
    return {definition.mMetersPerPixel * static_cast<float>(contentWidth),
      definition.mMetersPerPixel * static_cast<float>(contentHeight)};
  }
  PanelSize size {definition.mWidthMeters,
    definition.mWidthMeters * static_cast<float>(contentHeight) / static_cast<float>(contentWidth)};
  if (definition.mMaxHeightMeters > 0 && size.mHeight > definition.mMaxHeightMeters) {
    const float scale = definition.mMaxHeightMeters / size.mHeight;
    size.mWidth *= scale;
    size.mHeight = definition.mMaxHeightMeters;
  }
  return size;
}

uint64_t NewPanelID() noexcept {
  static std::random_device device;
  std::mt19937_64 generator {(static_cast<uint64_t>(device()) << 32) ^ device()};
  uint64_t id = 0;
  while (id == 0) {
    id = generator();
  }
  return id;
}

namespace {
constexpr float DegreesPerRadian = 180.0f / std::numbers::pi_v<float>;
}

const Keybinds::Slots& PanelDefinition::KeybindsFor(Keybinds::ActionKind kind) const {
  for (std::size_t i = 0; i < Keybinds::PanelActions.size(); ++i) {
    if (Keybinds::PanelActions[i] == kind) {
      return mKeybinds[i];
    }
  }
  return mKeybinds[0];
}

Keybinds::Slots& PanelDefinition::KeybindsFor(Keybinds::ActionKind kind) {
  return const_cast<Keybinds::Slots&>(std::as_const(*this).KeybindsFor(kind));
}

std::array<float, 4> LookMultipliers(const PanelDefinition& definition, bool focused) noexcept {
  const float brightness = std::clamp(definition.mBrightness, PanelDefinition::MinimumLevel, 1.0f);
  const float opacity = std::clamp(focused ? definition.mFocusedOpacity : definition.mOpacity, PanelDefinition::MinimumLevel, 1.0f);
  float red = 1;
  float green = 1;
  float blue = 1;
  if (definition.mTintEnabled) {
    red = static_cast<float>((definition.mTintColor >> 16) & 0xFF) / 255.0f;
    green = static_cast<float>((definition.mTintColor >> 8) & 0xFF) / 255.0f;
    blue = static_cast<float>(definition.mTintColor & 0xFF) / 255.0f;
  }
  return {brightness * red, brightness * green, brightness * blue, opacity};
}

Facing FacingOrigin(const float position[3]) noexcept {
  // Toward the origin: turned by the horizontal direction, tilted by the
  // vertical one (a panel below the eyes faces up)
  const float horizontal = std::sqrt(position[0] * position[0] + position[2] * position[2]);
  return {
    std::atan2(-position[0], -position[2]) * DegreesPerRadian,
    std::atan2(-position[1], horizontal) * DegreesPerRadian,
  };
}

void PanelOrientation(const PanelDefinition& definition, float out[4]) noexcept {
  // Yaw 0, pitch 0 faces +Z (toward a viewer at the origin looking down -Z)
  const auto facing = definition.mFaceOrigin ? FacingOrigin(definition.mPosition)
                                             : Facing {definition.mYawDegrees, definition.mPitchDegrees};
  const float yaw = facing.mYawDegrees / DegreesPerRadian;
  // A rotation of -pitch about +X turns the +Z normal up for a positive pitch
  const float pitch = -facing.mPitchDegrees / DegreesPerRadian;
  // Turn about Y, then tilt about the panel's own X: q = qYaw * qPitch
  const float sy = std::sin(yaw / 2);
  const float cy = std::cos(yaw / 2);
  const float sx = std::sin(pitch / 2);
  const float cx = std::cos(pitch / 2);
  out[0] = cy * sx;
  out[1] = sy * cx;
  out[2] = -sy * sx;
  out[3] = cy * cx;
}

}// namespace OpenDesktopVR::Host
