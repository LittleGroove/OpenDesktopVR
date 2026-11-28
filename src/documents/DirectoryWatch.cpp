// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/DirectoryWatch.hpp>

#include <format>

namespace OpenDesktopVR::Documents {

namespace {

// Names, sizes and write times: what a document's pages depend on
constexpr DWORD Filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;

bool SameName(const wchar_t* name, std::size_t length, const std::wstring& other) noexcept {
  return CompareStringOrdinal(name, static_cast<int>(length), other.c_str(), static_cast<int>(other.size()), TRUE) == CSTR_EQUAL;
}

}// namespace

std::expected<std::unique_ptr<DirectoryWatch>, std::string> DirectoryWatch::Start(const std::filesystem::path& folder, std::wstring only) {
  std::unique_ptr<DirectoryWatch> watch {new DirectoryWatch()};
  watch->mOnly = std::move(only);
  // Shared every way: the folder can still be renamed or its files replaced
  watch->mFolder.attach(CreateFileW(folder.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  if (!watch->mFolder) {
    return std::unexpected(std::format("its folder can't be opened (error {})", GetLastError()));
  }
  watch->mEvent.attach(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!watch->mEvent) {
    return std::unexpected(std::format("no event (error {})", GetLastError()));
  }
  watch->mOverlapped.hEvent = watch->mEvent.get();
  if (!watch->Arm()) {
    return std::unexpected(std::format("Windows can't watch it there (error {})", GetLastError()));
  }
  return watch;
}

DirectoryWatch::~DirectoryWatch() {
  // DOC-6: cancelled, then waited for, before mBuffer goes with this object
  if (mPending) {
    CancelIoEx(mFolder.get(), &mOverlapped);
    DWORD bytes = 0;
    GetOverlappedResult(mFolder.get(), &mOverlapped, &bytes, TRUE);
    mPending = false;
  }
}

bool DirectoryWatch::Arm() {
  ResetEvent(mEvent.get());
  if (!ReadDirectoryChangesW(mFolder.get(), mBuffer.data(), static_cast<DWORD>(mBuffer.size()), FALSE, Filter, nullptr, &mOverlapped,
        nullptr)) {
    return false;
  }
  mPending = true;
  return true;
}

DirectoryWatch::Result DirectoryWatch::Take() {
  if (!mPending) {
    return Result::Broken;
  }
  DWORD bytes = 0;
  if (!GetOverlappedResult(mFolder.get(), &mOverlapped, &bytes, FALSE)) {
    const auto error = GetLastError();
    if (error == ERROR_IO_INCOMPLETE) {
      return Result::Nothing;
    }
    mPending = false;
    if (error == ERROR_NOTIFY_ENUM_DIR) {
      // Too much to list: anything may have changed
      return Arm() ? Result::Changed : Result::Broken;
    }
    return Result::Broken;// the folder went, or the drive did
  }
  mPending = false;
  bool changed = bytes == 0;// 0: too much to list
  for (std::size_t offset = 0; !changed && bytes >= sizeof(FILE_NOTIFY_INFORMATION) && offset < bytes;) {
    const auto* record = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(mBuffer.data() + offset);
    const std::size_t length = record->FileNameLength / sizeof(wchar_t);
    if (offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) + record->FileNameLength > bytes) {
      changed = true;// a record cut short: take it as a change
      break;
    }
    changed = mOnly.empty() || SameName(record->FileName, length, mOnly);
    if (record->NextEntryOffset == 0) {
      break;
    }
    offset += record->NextEntryOffset;
  }
  if (!Arm()) {
    // Seen now; broken from the next call on
    return changed ? Result::Changed : Result::Broken;
  }
  return changed ? Result::Changed : Result::Nothing;
}

}// namespace OpenDesktopVR::Documents
