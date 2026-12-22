// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/StreamClock.hpp>

#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <Windows.h>

#include <format>
#include <system_error>

namespace OpenDesktopVR::Streams {

namespace Clock {

int64_t QpcNow() noexcept {
  LARGE_INTEGER now {};
  QueryPerformanceCounter(&now);
  return now.QuadPart;
}

int64_t QpcFrequency() noexcept {
  static const int64_t frequency = [] {
    LARGE_INTEGER value {};
    QueryPerformanceFrequency(&value);
    return value.QuadPart;
  }();
  return frequency;
}

double QpcToMs(int64_t ticks) noexcept {
  return static_cast<double>(ticks) * 1000.0 / static_cast<double>(QpcFrequency());
}

int64_t QpcTo100ns(int64_t ticks) noexcept {
  const int64_t frequency = QpcFrequency();
  return ticks / frequency * 10'000'000 + ticks % frequency * 10'000'000 / frequency;
}

int64_t MsToQpc(double ms) noexcept {
  return static_cast<int64_t>(ms * static_cast<double>(QpcFrequency()) / 1000.0);
}

}// namespace Clock

std::wstring HrText(long hr) {
  auto text = std::system_category().message(hr);
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '.')) {
    text.pop_back();
  }
  return std::format(L"0x{:08X} ({})", static_cast<unsigned long>(hr), StringUtil::Widen(text));
}

void ReportLine(const std::wstring& line) {
  Log::Info("Streams: {}", StringUtil::Narrow(line));
}

void ReportWarning(const std::wstring& line) {
  Log::Warning("Streams: {}", StringUtil::Narrow(line));
}

}// namespace OpenDesktopVR::Streams
