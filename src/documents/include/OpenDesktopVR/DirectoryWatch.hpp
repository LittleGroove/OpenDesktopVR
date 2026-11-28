// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Watches one folder, never its subfolders, for files added, removed,
// renamed, written or resized (M8b, ADR-048). For a single-file document it
// watches the file's folder and counts only changes to that file (DOC-5).
//
// Used on one thread only, the one that waits on Event(): the read is
// started, re-armed, cancelled and drained there. Its buffer is freed only
// after a cancelled read has completed (DOC-6: Windows wrote into freed
// memory).
#pragma once

#include <Windows.h>

#include <winrt/base.h>

#include <array>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>

namespace OpenDesktopVR::Documents {

class DirectoryWatch {
 public:
  // `only`: a file name, the only one whose changes count. Fails where
  // changes can't be watched (some network drives) or the folder is missing:
  // why, for the log
  static std::expected<std::unique_ptr<DirectoryWatch>, std::string> Start(const std::filesystem::path& folder, std::wstring only = {});
  ~DirectoryWatch();
  DirectoryWatch(const DirectoryWatch&) = delete;
  DirectoryWatch& operator=(const DirectoryWatch&) = delete;

  // Signalled when changes are in (manual reset: Take resets it)
  HANDLE Event() const noexcept {
    return mEvent.get();
  }

  enum class Result {
    Nothing,// nothing in yet, or nothing that counts
    Changed,// something that counts changed (or too much to list: anything may have)
    Broken,// it can't go on (the folder went): start another later
  };
  // Takes what came in, if anything, and watches on. Never waits.
  Result Take();

 private:
  DirectoryWatch() = default;
  bool Arm();

  winrt::file_handle mFolder;
  winrt::handle mEvent;
  OVERLAPPED mOverlapped {};
  bool mPending {false};
  std::wstring mOnly;
  // FILE_NOTIFY_INFORMATION records are DWORD-aligned
  alignas(DWORD) std::array<std::byte, 16 * 1024> mBuffer {};
};

}// namespace OpenDesktopVR::Documents
