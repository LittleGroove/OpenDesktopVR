// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// A document a panel shows (M8a, ADR-047): one PDF, one image, or a folder
// of them as one run of pages. Used on its source's own thread only:
// - every file is read whole into memory before it's drawn, so the user's
//   file is never held open (DOC-7: a private copy) and can change under
//   us. Counting a PDF's pages reads only what that needs, in place,
//   shared every way, and lets go at once (ADR-048);
// - PDFs through Windows' own reader (Windows.Data.Pdf), images through
//   Windows' decoders (Windows.Graphics.Imaging), both drawn to memory;
// - the PDF objects are released on that thread, never on the UI or the
//   render thread (DOC-7: their release can pump messages, reported);
// - a page that can't be drawn says why, for a placeholder (DOC-3).
#pragma once

#include <OpenDesktopVR/DocumentFormats.hpp>
#include <OpenDesktopVR/PageCache.hpp>
#include <OpenDesktopVR/PageZoom.hpp>

#include <winrt/Windows.Foundation.h>

#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

namespace OpenDesktopVR::Documents {

// Lets another thread stop what the document thread waits on (a page being
// drawn), and anything it starts afterwards: a panel being removed never
// waits for a slow page
class Canceller {
 public:
  // Any thread
  void Cancel() noexcept;
  bool Cancelled() const noexcept;

  // Waits for a WinRT operation; throws winrt::hresult_canceled once
  // cancelled
  template <class Async>
  auto Wait(const Async& async) {
    Begin(async);
    struct Ending {
      Canceller& mCanceller;
      ~Ending() {
        mCanceller.End();
      }
    } ending {*this};
    return async.get();
  }

 private:
  void Begin(const winrt::Windows::Foundation::IAsyncInfo& info);
  void End() noexcept;

  mutable std::mutex mMutex;
  winrt::Windows::Foundation::IAsyncInfo mRunning {nullptr};
  bool mCancelled {false};
};

// Why a document can't be opened, in the user's words
struct Problem {
  std::string mText;
  bool mRetry {false};// it may open later (not there yet, or in use)
  bool mInUse {false};// another program holds it: worth a few quick tries (DOC-5)
  bool mMissing {false};// it isn't there (perhaps only for a moment)
};

// A page's identity across reloads (M8b, DOC-1): its file's name in the
// folder (empty for a single file) and its page within that file, from 0
struct PageKey {
  std::wstring mFile;
  uint32_t mPage {0};
  bool operator==(const PageKey&) const = default;
};

// One file of a document, as a reload knows it (DOC-4): unchanged if its
// name, size and last write time are
struct DocumentFile {
  std::wstring mName;// its name (in the folder)
  uint64_t mSize {0};
  int64_t mWriteTime {0};// 100 ns since 1601, as Windows keeps it
  uint32_t mFirstPage {0};
  uint32_t mPageCount {1};
  bool SameAs(const DocumentFile& other) const noexcept;
};

// What an open took (for the log): PDFs counted, and counts remembered
struct OpenStats {
  uint32_t mCounted {0};
  uint32_t mRemembered {0};
};

class Document {
 public:
  // A PDF, an image, or a folder of them. PDFs' pages are counted without
  // reading them whole, and counts are remembered for the host's life by
  // path, size and last write time (ADR-048, DOC-12)
  static std::expected<std::unique_ptr<Document>, Problem> Open(const std::filesystem::path& path, Canceller& canceller);
  ~Document();
  Document(const Document&) = delete;
  Document& operator=(const Document&) = delete;

  uint32_t PageCount() const noexcept;
  bool IsFolder() const noexcept;
  const std::vector<DocumentFile>& Files() const noexcept;
  const OpenStats& Stats() const noexcept;
  // A page's identity (DOC-1), and the page with an identity: the same
  // file and page, or that file's last; if the file is gone, the first page
  // of the file after it in Explorer's order (or the last page)
  PageKey KeyOf(uint32_t page) const;
  uint32_t PageFor(const PageKey& key) const;
  // The file a page is in (an index into Files())
  std::size_t FileOf(uint32_t page) const;

  // Draws a page (from 0) `width` pixels wide (DrawSizeFor); or why it
  // can't (DOC-3)
  std::expected<PageImage, std::string> Draw(uint32_t page, uint32_t width, Canceller& canceller);
  // Draws only `part` of a page (fractions of it), at the size the whole page
  // gets at `width`: a zoomed view, sharp (M8d, ADR-050)
  std::expected<PageImage, std::string> DrawPart(uint32_t page, uint32_t width, const PageRect& part, Canceller& canceller);

 private:
  Document();
  std::expected<PageImage, std::string> DrawAny(uint32_t page, uint32_t width, const PageRect* part, Canceller& canceller);
  struct Impl;
  std::unique_ptr<Impl> mImpl;
};

// Tests: page counts taken from memory so far (any document), and
// forgetting them all
uint64_t PageCountsRemembered() noexcept;
void ForgetPageCounts() noexcept;

}// namespace OpenDesktopVR::Documents
