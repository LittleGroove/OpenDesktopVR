// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Small Dear ImGui helpers the settings window's pages share (its own file,
// and the stream pages' file).
#pragma once

#include <OpenDesktopVR/StringUtil.hpp>

#include <imgui.h>

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace OpenDesktopVR::Host::SettingsControls {

inline constexpr auto Clamp = ImGuiSliderFlags_AlwaysClamp;

inline std::string Utf8(std::wstring_view text) {
  return StringUtil::Narrow(text);
}

template <std::size_t N>
void Fill(std::array<char, N>& buffer, std::wstring_view text) {
  StringUtil::CopyTruncated(StringUtil::Narrow(text), buffer);
}

// A dim "(?)" after the last item, explaining it on hover
inline void Help(const char* text) {
  ImGui::SameLine();
  ImGui::TextDisabled("(?)");
  ImGui::SetItemTooltip("%s", text);
}

// Drag fields: drag left or right to change the number, hold Shift for 4x
// faster or Alt for 5x finer, double-click (or Ctrl+click) to type one.
// Dear ImGui's own modifiers are 10x and 100x; 100x finer was too slow to
// use, so the speed passed in undoes them (test round 5 asked how precise
// placement can be before it gets cumbersome).
inline float DragSpeed(float speed) {
  const auto& io = ImGui::GetIO();
  if (io.KeyAlt) {
    speed *= 0.2f / 0.01f;
  }
  if (io.KeyShift) {
    speed *= 4.0f / 10.0f;
  }
  return speed;
}

}// namespace OpenDesktopVR::Host::SettingsControls
