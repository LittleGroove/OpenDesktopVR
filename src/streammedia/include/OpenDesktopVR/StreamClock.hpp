// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053): the one clock every timestamp uses (QPC: the same on
// every process, and what Windows.Graphics.Capture and WASAPI stamp with),
// and small helpers for the media code's logs.
#pragma once

#include <cstdint>
#include <string>

namespace OpenDesktopVR::Streams {

namespace Clock {
int64_t QpcNow() noexcept;
int64_t QpcFrequency() noexcept;
double QpcToMs(int64_t ticks) noexcept;
int64_t QpcTo100ns(int64_t ticks) noexcept;
int64_t MsToQpc(double ms) noexcept;
inline int64_t Now100ns() noexcept {
  return QpcTo100ns(QpcNow());
}
}// namespace Clock

inline double HnsToMs(int64_t hns) noexcept {
  return static_cast<double>(hns) / 10000.0;
}

// "0x887A0005 (The GPU device instance has been suspended...)"
std::wstring HrText(long hr);
// Into the program's log
void ReportLine(const std::wstring& line);
void ReportWarning(const std::wstring& line);

}// namespace OpenDesktopVR::Streams
