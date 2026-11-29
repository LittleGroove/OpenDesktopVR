// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/Document.hpp>
#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <Windows.h>

#include <MemoryBuffer.h>
#include <winrt/Windows.Data.Pdf.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace OpenDesktopVR::Documents {

namespace fs = std::filesystem;
using namespace winrt::Windows::Data::Pdf;
using namespace winrt::Windows::Graphics::Imaging;
using namespace winrt::Windows::Storage::Streams;

// ---- Canceller -------------------------------------------------------------

void Canceller::Cancel() noexcept {
  std::scoped_lock lock(mMutex);
  mCancelled = true;
  if (mRunning) {
    try {
      mRunning.Cancel();
    } catch (...) {
    }
  }
}

bool Canceller::Cancelled() const noexcept {
  std::scoped_lock lock(mMutex);
  return mCancelled;
}

void Canceller::Begin(const winrt::Windows::Foundation::IAsyncInfo& info) {
  std::scoped_lock lock(mMutex);
  if (mCancelled) {
    try {
      info.Cancel();
    } catch (...) {
    }
    throw winrt::hresult_canceled();
  }
  mRunning = info;
}

void Canceller::End() noexcept {
  std::scoped_lock lock(mMutex);
  mRunning = nullptr;
}

namespace {

// ---- Reading files -----------------------------------------------------------

Problem Missing() {
  return {.mText = "Can't find it", .mRetry = true, .mMissing = true};
}

Problem InUse() {
  return {.mText = "Another program has it open", .mRetry = true, .mInUse = true};
}

std::expected<std::vector<uint8_t>, Problem> ReadWhole(const fs::path& path) {
  // Shared every way: a writer, or a sync tool replacing the file, isn't
  // stopped by us
  winrt::file_handle file {CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
  if (!file) {
    const auto error = GetLastError();
    switch (error) {
      case ERROR_FILE_NOT_FOUND:
      case ERROR_PATH_NOT_FOUND:
      case ERROR_NOT_READY:
      case ERROR_BAD_NETPATH:
        return std::unexpected(Missing());
      case ERROR_SHARING_VIOLATION:
      case ERROR_LOCK_VIOLATION:
        return std::unexpected(InUse());
      case ERROR_ACCESS_DENIED:
        return std::unexpected(Problem {"Windows won't let it be read (access denied)", false});
      default:
        return std::unexpected(Problem {std::format("Couldn't read it (error {})", error), true});
    }
  }
  LARGE_INTEGER size {};
  if (!GetFileSizeEx(file.get(), &size) || size.QuadPart < 0) {
    return std::unexpected(Problem {std::format("Couldn't read it (error {})", GetLastError()), true});
  }
  if (static_cast<std::uintmax_t>(size.QuadPart) > MaxFileBytes) {
    return std::unexpected(Problem {std::format("It's larger than {} MB", MaxFileBytes >> 20), false});
  }
  std::vector<uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
  std::size_t done = 0;
  while (done < bytes.size()) {
    DWORD read = 0;
    const auto chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - done, 16u << 20));
    if (!ReadFile(file.get(), bytes.data() + done, chunk, &read, nullptr)) {
      return std::unexpected(Problem {std::format("Couldn't read it (error {})", GetLastError()), true});
    }
    if (read == 0) {
      break;// it shrank while being read: what was there is used (doc 04)
    }
    done += read;
  }
  bytes.resize(done);
  if (bytes.empty()) {
    return std::unexpected(Problem {"It's empty", true});
  }
  return bytes;
}

InMemoryRandomAccessStream ToStream(std::span<const uint8_t> bytes, Canceller& canceller) {
  InMemoryRandomAccessStream stream;
  DataWriter writer {stream};
  writer.WriteBytes(winrt::array_view<const uint8_t>(bytes.data(), bytes.data() + bytes.size()));
  canceller.Wait(writer.StoreAsync());
  writer.DetachStream();
  stream.Seek(0);
  return stream;
}

// ---- Pixels ------------------------------------------------------------------

// The bitmap's pixels, row by row as its buffer lays them out (its stride
// may be wider than the row)
std::expected<PageImage, std::string> ToImage(const SoftwareBitmap& bitmap, bool opaque) {
  PageImage image;
  image.mWidth = static_cast<uint32_t>(bitmap.PixelWidth());
  image.mHeight = static_cast<uint32_t>(bitmap.PixelHeight());
  if (image.mWidth == 0 || image.mHeight == 0 || image.mWidth > MaxPageWidth || image.mHeight > MaxPageHeight) {
    return std::unexpected(std::format("It came out {} x {} pixels", image.mWidth, image.mHeight));
  }
  const auto buffer = bitmap.LockBuffer(BitmapBufferAccessMode::Read);
  const auto plane = buffer.GetPlaneDescription(0);
  const auto reference = buffer.CreateReference();
  uint8_t* data = nullptr;
  UINT32 capacity = 0;
  winrt::check_hresult(reference.as<::Windows::Foundation::IMemoryBufferByteAccess>()->GetBuffer(&data, &capacity));
  const std::size_t row = static_cast<std::size_t>(image.mWidth) * 4;
  const auto stride = static_cast<std::size_t>(std::max(plane.Stride, 0));
  const auto start = static_cast<std::size_t>(std::max(plane.StartIndex, 0));
  if (!data || stride < row || start + stride * (image.mHeight - 1) + row > capacity) {
    return std::unexpected(std::string {"Its pixels didn't add up"});
  }
  image.mPixels.resize(row * image.mHeight);
  for (uint32_t y = 0; y < image.mHeight; ++y) {
    std::memcpy(image.mPixels.data() + row * y, data + start + stride * y, row);
  }
  if (opaque) {
    // A PDF page is drawn on white; the BMP in between may carry no alpha
    for (std::size_t i = 3; i < image.mPixels.size(); i += 4) {
      image.mPixels[i] = 0xFF;
    }
  }
  return image;
}

std::string Hresult(const winrt::hresult_error& error) {
  return std::format("{:08X}", static_cast<uint32_t>(error.code().value));
}

// ---- PDF ---------------------------------------------------------------------

struct OpenPdf {
  PdfDocument mPdf {nullptr};
  InMemoryRandomAccessStream mStream {nullptr};
  std::size_t mBytes {0};// the private copy's size
};

// Why Windows' PDF reader refused a file
Problem PdfProblem(const fs::path& path, const winrt::hresult_error& error) {
  const auto code = error.code();
  if (code == HRESULT_FROM_WIN32(ERROR_WRONG_PASSWORD)) {
    return {"It needs a password, which isn't supported yet", false};
  }
  if (code == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || code == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) {
    return Missing();
  }
  if (code == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) || code == HRESULT_FROM_WIN32(ERROR_LOCK_VIOLATION)) {
    return InUse();
  }
  if (code == E_ACCESSDENIED) {
    // Windows' file stream says this for a file another program holds
    // too: opening it plainly tells the two apart
    winrt::file_handle probe {CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    const auto why = probe ? ERROR_SHARING_VIOLATION : GetLastError();
    if (why == ERROR_ACCESS_DENIED) {
      return {"Windows won't let it be read (access denied)", false};
    }
    return why == ERROR_FILE_NOT_FOUND || why == ERROR_PATH_NOT_FOUND ? Missing() : InUse();
  }
  Log::Info("Documents: Windows couldn't read {} as a PDF ({})", StringUtil::Narrow(path.filename().wstring()), Hresult(error));
  return {"Windows can't read it as a PDF (damaged?)", true};
}

// Read whole, for drawing (DOC-7: the private copy)
std::expected<OpenPdf, Problem> LoadPdf(const fs::path& path, Canceller& canceller) {
  auto bytes = ReadWhole(path);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  try {
    OpenPdf open;
    open.mBytes = bytes->size();
    open.mStream = ToStream(*bytes, canceller);
    bytes->clear();
    bytes->shrink_to_fit();
    open.mPdf = canceller.Wait(PdfDocument::LoadFromStreamAsync(open.mStream));
    if (open.mPdf.PageCount() == 0) {
      return std::unexpected(Problem {"It has no pages", true});
    }
    return open;
  } catch (const winrt::hresult_canceled&) {
    throw;
  } catch (const winrt::hresult_error& error) {
    if (canceller.Cancelled()) {
      throw winrt::hresult_canceled();
    }
    return std::unexpected(PdfProblem(path, error));
  }
}

// Counted in place (ADR-048): the reader reads only what it needs, through
// a stream that lets other programs read, write and rename over the file,
// and lets go at once. Ten 215 MB PDFs: 45 ms, against 1.5 s read whole.
std::expected<uint32_t, Problem> CountPdfPages(const fs::path& path, Canceller& canceller) {
  try {
    auto stream = canceller.Wait(FileRandomAccessStream::OpenAsync(path.wstring(), winrt::Windows::Storage::FileAccessMode::Read,
      winrt::Windows::Storage::StorageOpenOptions::AllowReadersAndWriters, FileOpenDisposition::OpenExisting));
    auto pdf = canceller.Wait(PdfDocument::LoadFromStreamAsync(stream));
    const uint32_t pages = pdf.PageCount();
    pdf = nullptr;
    stream.Close();
    if (pages == 0) {
      return std::unexpected(Problem {"It has no pages", true});
    }
    return pages;
  } catch (const winrt::hresult_canceled&) {
    throw;
  } catch (const winrt::hresult_error& error) {
    if (canceller.Cancelled()) {
      throw winrt::hresult_canceled();
    }
    return std::unexpected(PdfProblem(path, error));
  }
}

// ---- Page counts remembered (DOC-12) -------------------------------------------

constexpr std::size_t MaxRememberedCounts = 4096;

struct CountMemory {
  struct Remembered {
    uint64_t mSize {0};
    int64_t mWriteTime {0};
    uint32_t mPages {0};
    uint64_t mUsed {0};// when last used, by mClock
  };
  std::mutex mMutex;
  std::unordered_map<std::wstring, Remembered> mCounts;
  uint64_t mClock {0};
  std::atomic<uint64_t> mHits {0};
};

CountMemory& Counts() {
  static CountMemory memory;
  return memory;
}

std::optional<uint32_t> RememberedCount(const fs::path& path, const DocumentFile& file) {
  auto& memory = Counts();
  std::scoped_lock lock(memory.mMutex);
  const auto found = memory.mCounts.find(path.wstring());
  if (found == memory.mCounts.end() || found->second.mSize != file.mSize || found->second.mWriteTime != file.mWriteTime) {
    return std::nullopt;
  }
  found->second.mUsed = ++memory.mClock;
  memory.mHits.fetch_add(1, std::memory_order_relaxed);
  return found->second.mPages;
}

void RememberCount(const fs::path& path, const DocumentFile& file, uint32_t pages) {
  auto& memory = Counts();
  std::scoped_lock lock(memory.mMutex);
  auto key = path.wstring();
  if (memory.mCounts.size() >= MaxRememberedCounts && !memory.mCounts.contains(key)) {
    const auto oldest =
      std::ranges::min_element(memory.mCounts, [](const auto& a, const auto& b) { return a.second.mUsed < b.second.mUsed; });
    memory.mCounts.erase(oldest);
  }
  memory.mCounts[std::move(key)] = {file.mSize, file.mWriteTime, pages, ++memory.mClock};
}

// A file's size and last write time, or nothing if it can't be read
std::optional<DocumentFile> Identify(const fs::path& path) {
  WIN32_FILE_ATTRIBUTE_DATA data {};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) || (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    return std::nullopt;
  }
  DocumentFile file;
  file.mName = path.filename().wstring();
  file.mSize = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
  file.mWriteTime = static_cast<int64_t>((static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32)
    | data.ftLastWriteTime.dwLowDateTime);
  return file;
}

bool SameName(const std::wstring& a, const std::wstring& b) noexcept {
  return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// `part`: only that part of the page, at the size the whole page gets
// (a zoomed view, ADR-050); null: the whole page
std::expected<PageImage, std::string> DrawPdfPage(
  const PdfDocument& pdf, uint32_t index, uint32_t width, const PageRect* part, Canceller& canceller) {
  const auto page = pdf.GetPage(index);
  const auto size = page.Size();// its crop box, rotated, in 1/96 inch
  if (!(size.Width > 0 && size.Height > 0) || !std::isfinite(size.Width) || !std::isfinite(size.Height)) {
    return std::unexpected(std::string {"This page has no size"});
  }
  const auto draw = DrawSizeFor(size.Width / size.Height, width);
  PdfPageRenderOptions options;
  options.DestinationWidth(draw.mWidth);
  options.DestinationHeight(draw.mHeight);
  if (part) {
    options.SourceRect({part->mLeft * size.Width, part->mTop * size.Height, (part->mRight - part->mLeft) * size.Width,
      (part->mBottom - part->mTop) * size.Height});
  }
  // Uncompressed in between: the fastest way to the pixels
  options.BitmapEncoderId(BitmapEncoder::BmpEncoderId());
  InMemoryRandomAccessStream drawn;
  canceller.Wait(page.RenderToStreamAsync(drawn, options));
  drawn.Seek(0);
  const auto decoder = canceller.Wait(BitmapDecoder::CreateAsync(BitmapDecoder::BmpDecoderId(), drawn));
  const auto bitmap = canceller.Wait(decoder.GetSoftwareBitmapAsync(BitmapPixelFormat::Bgra8, BitmapAlphaMode::Ignore));
  return ToImage(bitmap, true);
}

// ---- Images ------------------------------------------------------------------

// The part of a drawn image in `part` (fractions of it), copied out
PageImage Cropped(const PageImage& whole, const PageRect& part) {
  const auto x0 = std::min(whole.mWidth - 1, static_cast<uint32_t>(std::max(0.0f, part.mLeft) * whole.mWidth));
  const auto y0 = std::min(whole.mHeight - 1, static_cast<uint32_t>(std::max(0.0f, part.mTop) * whole.mHeight));
  const auto x1 = std::clamp(static_cast<uint32_t>(std::ceil(std::min(1.0f, part.mRight) * whole.mWidth)), x0 + 1, whole.mWidth);
  const auto y1 = std::clamp(static_cast<uint32_t>(std::ceil(std::min(1.0f, part.mBottom) * whole.mHeight)), y0 + 1, whole.mHeight);
  PageImage image;
  image.mWidth = x1 - x0;
  image.mHeight = y1 - y0;
  image.mPixels.resize(static_cast<std::size_t>(image.mWidth) * image.mHeight * 4);
  for (uint32_t y = 0; y < image.mHeight; ++y) {
    std::memcpy(image.mPixels.data() + static_cast<std::size_t>(y) * image.mWidth * 4,
      whole.mPixels.data() + (static_cast<std::size_t>(y0 + y) * whole.mWidth + x0) * 4, static_cast<std::size_t>(image.mWidth) * 4);
  }
  return image;
}

// `part`: decoded larger, so that part comes out about `width` wide (at
// most MaxPageWidth for the whole image), then cropped (ADR-050)
std::expected<PageImage, std::string> DrawImage(const fs::path& path, uint32_t width, const PageRect* part, Canceller& canceller) {
  if (part) {
    const float across = std::max(0.01f, part->mRight - part->mLeft);
    const auto larger = static_cast<uint32_t>(std::min<float>(MaxPageWidth, std::ceil(static_cast<float>(width) / across)));
    auto whole = DrawImage(path, std::max(width, larger), nullptr, canceller);
    if (!whole) {
      return whole;
    }
    return Cropped(*whole, *part);
  }
  auto bytes = ReadWhole(path);
  if (!bytes) {
    return std::unexpected(bytes.error().mText);
  }
  const auto stream = ToStream(*bytes, canceller);
  bytes->clear();
  BitmapDecoder decoder {nullptr};
  try {
    decoder = canceller.Wait(BitmapDecoder::CreateAsync(stream));
  } catch (const winrt::hresult_canceled&) {
    throw;
  } catch (const winrt::hresult_error& error) {
    if (canceller.Cancelled()) {
      throw winrt::hresult_canceled();
    }
    Log::Info("Documents: Windows couldn't read {} as an image ({})", StringUtil::Narrow(path.filename().wstring()), Hresult(error));
    return std::unexpected(std::string {"Windows can't read this image (damaged?)"});
  }
  const uint32_t pixelWidth = decoder.PixelWidth();
  const uint32_t pixelHeight = decoder.PixelHeight();
  const uint32_t orientedWidth = decoder.OrientedPixelWidth();
  const uint32_t orientedHeight = decoder.OrientedPixelHeight();
  if (pixelWidth == 0 || pixelHeight == 0 || orientedWidth == 0 || orientedHeight == 0) {
    return std::unexpected(std::string {"This image has no size"});
  }
  if (static_cast<uint64_t>(pixelWidth) * pixelHeight >= MaxImagePixels) {
    return std::unexpected(std::format("This image is too large ({} x {} pixels)", pixelWidth, pixelHeight));
  }
  const auto draw = DrawSizeFor(static_cast<float>(orientedWidth) / static_cast<float>(orientedHeight), width);
  // One scale both ways, so it doesn't matter whether the turn the photo
  // asks for comes before or after the scaling
  const double scale = static_cast<double>(draw.mWidth) / orientedWidth;
  BitmapTransform transform;
  transform.ScaledWidth(static_cast<uint32_t>(std::max(1.0, std::round(pixelWidth * scale))));
  transform.ScaledHeight(static_cast<uint32_t>(std::max(1.0, std::round(pixelHeight * scale))));
  transform.InterpolationMode(scale < 1.0 ? BitmapInterpolationMode::Fant : BitmapInterpolationMode::Cubic);
  const auto bitmap = canceller.Wait(decoder.GetSoftwareBitmapAsync(BitmapPixelFormat::Bgra8, BitmapAlphaMode::Premultiplied,
    transform, ExifOrientationMode::RespectExifOrientation, ColorManagementMode::ColorManageToSRgb));
  return ToImage(bitmap, false);
}

}// namespace

// ---- Document ----------------------------------------------------------------

bool DocumentFile::SameAs(const DocumentFile& other) const noexcept {
  return mSize == other.mSize && mWriteTime == other.mWriteTime && SameName(mName, other.mName);
}

uint64_t PageCountsRemembered() noexcept {
  return Counts().mHits.load(std::memory_order_relaxed);
}

void ForgetPageCounts() noexcept {
  auto& memory = Counts();
  std::scoped_lock lock(memory.mMutex);
  memory.mCounts.clear();
}

struct Document::Impl {
  struct Entry {
    fs::path mPath;
    FileKind mKind {FileKind::None};
    std::string mProblem;// it couldn't be opened: its one page says why
  };
  std::vector<Entry> mEntries;// alongside mFiles
  std::vector<DocumentFile> mFiles;
  uint32_t mPageCount {0};
  bool mFolder {false};
  OpenStats mStats;
  // PDFs read for drawing, the last used first: two at most, together
  // within one file's limit, so pages drawn ahead across the boundary
  // between two files don't read them again and again
  struct Opened {
    std::size_t mEntry {0};
    OpenPdf mPdf;
  };
  std::vector<Opened> mOpen;
};

Document::Document() : mImpl(std::make_unique<Impl>()) {
}

// Here, on the document's thread (DOC-7)
Document::~Document() = default;

uint32_t Document::PageCount() const noexcept {
  return mImpl->mPageCount;
}

bool Document::IsFolder() const noexcept {
  return mImpl->mFolder;
}

const std::vector<DocumentFile>& Document::Files() const noexcept {
  return mImpl->mFiles;
}

const OpenStats& Document::Stats() const noexcept {
  return mImpl->mStats;
}

std::size_t Document::FileOf(uint32_t page) const {
  const auto& files = mImpl->mFiles;
  const auto after = std::ranges::upper_bound(files, page, {}, &DocumentFile::mFirstPage);
  return after == files.begin() ? 0 : static_cast<std::size_t>(after - files.begin()) - 1;
}

PageKey Document::KeyOf(uint32_t page) const {
  if (!mImpl->mFolder || mImpl->mFiles.empty()) {
    return {{}, page};
  }
  const auto& file = mImpl->mFiles[FileOf(page)];
  return {file.mName, page - file.mFirstPage};
}

uint32_t Document::PageFor(const PageKey& key) const {
  const auto& impl = *mImpl;
  if (impl.mPageCount == 0) {
    return 0;
  }
  if (!impl.mFolder) {
    return std::min(key.mPage, impl.mPageCount - 1);
  }
  for (const auto& file: impl.mFiles) {
    if (SameName(file.mName, key.mFile)) {
      return file.mFirstPage + std::min(key.mPage, file.mPageCount - 1);
    }
  }
  // Gone: the file after it takes its place
  for (const auto& file: impl.mFiles) {
    if (NaturalLess(key.mFile, file.mName)) {
      return file.mFirstPage;
    }
  }
  return impl.mPageCount - 1;
}

std::expected<std::unique_ptr<Document>, Problem> Document::Open(const fs::path& given, Canceller& canceller) {
  std::unique_ptr<Document> document {new Document()};
  auto& impl = *document->mImpl;
  std::error_code error;
  // Windows' file streams want a whole path
  auto path = fs::absolute(given, error);
  if (error) {
    path = given;
  }
  const bool folder = fs::is_directory(path, error);
  impl.mFolder = folder;
  std::vector<std::pair<Impl::Entry, DocumentFile>> found;
  if (folder) {
    // Its documents and images, not its subfolders, in Explorer's order
    for (fs::directory_iterator it {path, fs::directory_options::skip_permission_denied, error}, end; !error && it != end;
         it.increment(error)) {
      std::error_code fileError;
      if (!it->is_regular_file(fileError)) {
        continue;
      }
      const auto attributes = GetFileAttributesW(it->path().c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) {
        continue;
      }
      const auto kind = KindOf(it->path());
      if (kind == FileKind::None) {
        continue;
      }
      // From the folder's listing: no file is opened for these
      DocumentFile file;
      file.mName = it->path().filename().wstring();
      file.mSize = it->file_size(fileError);
      file.mWriteTime = it->last_write_time(fileError).time_since_epoch().count();
      found.push_back({{it->path(), kind, {}}, std::move(file)});
    }
    if (error && found.empty()) {
      return std::unexpected(Problem {"Can't read the folder", true});
    }
    std::ranges::sort(found, [](const auto& a, const auto& b) { return NaturalLess(a.second.mName, b.second.mName); });
    if (found.size() > MaxFolderFiles) {
      Log::Info("Documents: a folder has {} files to show; the first {} are used", found.size(), MaxFolderFiles);
      found.resize(MaxFolderFiles);
    }
    if (found.empty()) {
      return std::unexpected(Problem {"There are no PDFs or images in the folder", true});
    }
  } else {
    const auto file = Identify(path);
    if (!file) {
      return std::unexpected(Missing());
    }
    const auto kind = KindOf(path);
    if (kind == FileKind::None) {
      return std::unexpected(Problem {"It isn't a PDF or an image Windows can read", false});
    }
    found.push_back({{path, kind, {}}, *file});
  }
  // Page counts: remembered, or counted in place
  uint64_t pages = 0;
  for (auto& [entry, file]: found) {
    file.mFirstPage = static_cast<uint32_t>(pages);
    file.mPageCount = 1;
    if (entry.mKind == FileKind::Pdf) {
      std::expected<uint32_t, Problem> count = std::unexpected(Problem {});
      if (file.mSize == 0) {
        count = std::unexpected(Problem {"It's empty", true});
      } else if (file.mSize > MaxFileBytes) {
        count = std::unexpected(Problem {std::format("It's larger than {} MB", MaxFileBytes >> 20), false});
      } else if (const auto remembered = RememberedCount(entry.mPath, file)) {
        count = *remembered;
        ++impl.mStats.mRemembered;
      } else {
        count = CountPdfPages(entry.mPath, canceller);
        if (count) {
          RememberCount(entry.mPath, file, *count);
          ++impl.mStats.mCounted;
        }
      }
      if (!count) {
        if (!folder) {
          return std::unexpected(count.error());
        }
        if (count.error().mMissing) {
          continue;// deleted since the folder was listed: the next rescan has it right
        }
        entry.mProblem = std::format("{}: {}", StringUtil::Narrow(file.mName), count.error().mText);
      } else {
        file.mPageCount = *count;
      }
    }
    pages += file.mPageCount;
    if (pages > UINT32_MAX / 2) {
      return std::unexpected(Problem {"It has too many pages", false});
    }
    impl.mEntries.push_back(std::move(entry));
    impl.mFiles.push_back(std::move(file));
  }
  if (impl.mFiles.empty()) {
    return std::unexpected(Problem {"There are no PDFs or images in the folder", true});
  }
  impl.mPageCount = static_cast<uint32_t>(pages);
  return document;
}

std::expected<PageImage, std::string> Document::Draw(uint32_t page, uint32_t width, Canceller& canceller) {
  return DrawAny(page, width, nullptr, canceller);
}

std::expected<PageImage, std::string> Document::DrawPart(uint32_t page, uint32_t width, const PageRect& part, Canceller& canceller) {
  return DrawAny(page, width, &part, canceller);
}

std::expected<PageImage, std::string> Document::DrawAny(uint32_t page, uint32_t width, const PageRect* part, Canceller& canceller) {
  auto& impl = *mImpl;
  if (page >= impl.mPageCount) {
    return std::unexpected(std::string {"There's no such page"});
  }
  const auto index = FileOf(page);
  const auto& entry = impl.mEntries[index];
  const auto& file = impl.mFiles[index];
  if (!entry.mProblem.empty()) {
    return std::unexpected(entry.mProblem);
  }
  try {
    if (entry.mKind == FileKind::Image) {
      return DrawImage(entry.mPath, width, part, canceller);
    }
    auto open = std::ranges::find(impl.mOpen, index, &Impl::Opened::mEntry);
    if (open == impl.mOpen.end()) {
      // Room for it: the last used one stays only if both fit one file's
      // limit; the others go, here (DOC-7)
      if (!impl.mOpen.empty() && impl.mOpen.front().mPdf.mBytes + file.mSize <= MaxFileBytes) {
        impl.mOpen.resize(1);
      } else {
        impl.mOpen.clear();
      }
      auto loaded = LoadPdf(entry.mPath, canceller);
      if (!loaded) {
        return std::unexpected(loaded.error().mText);
      }
      impl.mOpen.insert(impl.mOpen.begin(), Impl::Opened {index, std::move(*loaded)});
    } else if (open != impl.mOpen.begin()) {
      std::rotate(impl.mOpen.begin(), open, open + 1);
    }
    const auto& pdf = impl.mOpen.front().mPdf.mPdf;
    const uint32_t inFile = page - file.mFirstPage;
    if (inFile >= pdf.PageCount()) {
      return std::unexpected(std::string {"There's no such page"});
    }
    return DrawPdfPage(pdf, inFile, width, part, canceller);
  } catch (const winrt::hresult_canceled&) {
    throw;
  } catch (const winrt::hresult_error& error) {
    if (canceller.Cancelled()) {
      throw winrt::hresult_canceled();
    }
    Log::Info("Documents: page {} of {} couldn't be drawn ({})", page + 1, StringUtil::Narrow(entry.mPath.filename().wstring()),
      Hresult(error));
    return std::unexpected(std::string {"This page can't be drawn"});
  }
}

}// namespace OpenDesktopVR::Documents
