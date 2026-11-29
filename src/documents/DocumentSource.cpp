// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/DirectoryWatch.hpp>
#include <OpenDesktopVR/Document.hpp>
#include <OpenDesktopVR/DocumentSource.hpp>
#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/StringUtil.hpp>
#include <OpenDesktopVR/Theme.hpp>
#include <OpenDesktopVR/ThreadUtil.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <expected>
#include <format>
#include <map>
#include <mutex>
#include <optional>

namespace OpenDesktopVR::Documents {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {

D2D1_COLOR_F Rgb(uint32_t rgb) {
  const auto c = Theme::ToRgba(rgb);
  return {c.r, c.g, c.b, c.a};
}

// The pages drawn ahead, in this order, after the one in view
constexpr int Ahead[] {1, 2, -1, 3};

// ADR-048: a reload starts this long after the first change it covers
// (DOC-4); a reload that fails is tried again this often, and reported after
// this long (DOC-5)
constexpr auto ReloadDelay = 250ms;
constexpr auto QuickRetry = 100ms;
constexpr auto ReportAfter = 5s;
// Reloads after the first are logged at most this often
constexpr auto ReloadLogEvery = 60s;
// ADR-050: a zoomed view is drawn sharp once it has been still this long
constexpr auto SharpAfter = 150ms;

// Each open or reload's layout number, unique in the process: a source made
// again for the same panel (a profile switched back to) never repeats one
// the host has seen, so a page it moved is always taken (DOC-1)
std::atomic<uint32_t> gLayouts {0};

std::string FilesText(const Document& document) {
  const auto& stats = document.Stats();
  if (document.IsFolder()) {
    return std::format(", {} file{} ({} counted, {} remembered)", document.Files().size(), document.Files().size() == 1 ? "" : "s",
      stats.mCounted, stats.mRemembered);
  }
  return stats.mRemembered > 0 ? ", its count remembered" : "";
}

}// namespace

struct DocumentSource::Shared {
  explicit Shared(std::size_t cacheBytes) : mCache(cacheBytes) {
  }

  std::mutex mMutex;
  // Wakes the document's thread (auto-reset): a new view, the panel coming
  // into use, a retry, the end
  winrt::handle mWake {CreateEventW(nullptr, FALSE, FALSE, nullptr)};
  Canceller mCanceller;
  // Asked for (render thread); the page may be moved by a reload (DOC-1)
  Render::PageView mView;
  bool mActive {true};
  bool mReload {false};
  // Found (the document's thread)
  DocumentStatus mStatus;
  bool mRetry {false};
  PageCache mCache;
  std::map<uint32_t, std::string> mPageProblems;// pages that can't be drawn, and why (DOC-3)
  uint64_t mVersion {0};// a change the render thread should see
  // A zoomed view drawn sharp (ADR-050): for this page, view and width
  std::shared_ptr<const PageImage> mSharp;
  uint32_t mSharpPage {UINT32_MAX};
  PageZoom mSharpView;
  uint32_t mSharpWidth {0};
  // For the stats line
  uint32_t mReloads {0};
  uint64_t mDrawn {0};
  uint64_t mDrawnAhead {0};
  double mDrawMsTotal {0};
  double mDrawMsMax {0};

  void Wake() noexcept {
    SetEvent(mWake.get());
  }
};

DocumentSource::DocumentSource(Render::GpuDevice& gpu, DocumentSourceOptions options, Render::MarkDirty markDirty)
  : mOptions(std::move(options)), mMarkDirty(std::move(markDirty)),
    mShared(std::make_shared<Shared>(mOptions.mCacheBytes)) {
  mDWrite.copy_from(gpu.DWrite());
  if (mOptions.mView.mWidth == 0) {
    mOptions.mView.mWidth = PageWidthFor(0.36f);
  }
  mShared->mView = mOptions.mView;
  if (mOptions.mBoard) {
    mOptions.mBoard->Set(mOptions.mPanelID, {});
  }
  if (mOptions.mZoom) {
    // A new view: Prepare looks again, the thread may draw it sharp. Weak:
    // the board may call after this source has gone
    std::weak_ptr<Shared> weak = mShared;
    mOptions.mZoom->Listen(mOptions.mPanelID, [weak, dirty = mMarkDirty] {
      if (const auto shared = weak.lock()) {
        {
          std::scoped_lock lock(shared->mMutex);
          ++shared->mVersion;
        }
        shared->Wake();
        dirty();
      }
    });
  }
  mWorker = std::jthread([this](std::stop_token stop) { Work(std::move(stop)); });
}

DocumentSource::~DocumentSource() {
  // Whatever the thread waits on stops now; the jthread then joins it
  mShared->mCanceller.Cancel();
  mWorker.request_stop();
  mShared->Wake();
  if (mOptions.mBoard) {
    mOptions.mBoard->Remove(mOptions.mPanelID);
  }
  if (mOptions.mZoom) {
    mOptions.mZoom->Forget(mOptions.mPanelID);
  }
}

// ---- The document's thread ---------------------------------------------------

void DocumentSource::Work(std::stop_token stop) {
  ThreadUtil::SetCurrentThreadName(L"Document");
  ThreadUtil::CatchAll("document thread", [&] {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    auto& shared = *mShared;
    const auto name = StringUtil::Narrow(mOptions.mName);
    // Both released here, on this thread, whatever ends the loop: the
    // document (DOC-7), and the watch after its read is drained (DOC-6)
    std::unique_ptr<DirectoryWatch> watch;
    std::unique_ptr<Document> document;
    bool watchIsFolder = false;
    bool watchProblemLogged = false;
    // A page too large to keep ahead: drawing ahead stops until the view
    // changes, rather than drawing it again and again
    std::optional<Render::PageView> noRoomFor;
    // A change seen: reload then (DOC-4). A reload failing: since when
    std::optional<Clock::time_point> reloadAt;
    std::optional<Clock::time_point> failingSince;
    // The page in view's identity (DOC-1), from the saved one at first
    std::optional<PageKey> anchor;
    if (!mOptions.mStartKey.mFile.empty()) {
      anchor = mOptions.mStartKey;
    }
    uint32_t layout = 0;// this source's latest
    // The zoomed view, and since when it's been still (ADR-050)
    PageZoom seenView;
    Clock::time_point viewSince {};
    Clock::time_point lastReloadLog {};
    uint32_t reloadsNotLogged = 0;
    const auto publish = [&](const DocumentStatus& status) {
      if (mOptions.mBoard) {
        mOptions.mBoard->Set(mOptions.mPanelID, status);
      }
      mMarkDirty();
    };
    // DOC-5: a file's own folder, counting only its changes; a folder itself
    const auto startWatch = [&](bool folder) {
      const auto& path = mOptions.mPath;
      const auto where = folder ? path : path.parent_path();
      auto started = folder ? DirectoryWatch::Start(where) : DirectoryWatch::Start(where, path.filename().wstring());
      if (started) {
        watch = std::move(*started);
        return;
      }
      // Missing: tried again at the next open. Can't be watched (some
      // network drives): said once, and no crash
      std::error_code error;
      if (!watchProblemLogged && fs::exists(where, error)) {
        watchProblemLogged = true;
        Log::Info("Documents: changes to '{}' can't be seen ({}); it stays as it was opened", name, started.error());
      }
    };
    while (!stop.stop_requested()) {
      if (watch) {
        switch (watch->Take()) {
          case DirectoryWatch::Result::Changed:
            if (!reloadAt) {
              reloadAt = Clock::now() + ReloadDelay;
            }
            break;
          case DirectoryWatch::Result::Broken:
            // Its folder went: the reload says why, and a new watch is
            // started once it's back
            watch.reset();
            if (!reloadAt) {
              reloadAt = Clock::now();
            }
            break;
          case DirectoryWatch::Result::Nothing:
            break;
        }
      }
      // Open it, or open it again
      bool open = false;
      Render::PageView view;
      DocumentStatus before;
      {
        std::unique_lock lock(shared.mMutex);
        open = shared.mReload || (reloadAt && Clock::now() >= *reloadAt)
          || (!document && !reloadAt && shared.mStatus.mState == DocumentState::Loading);
        shared.mReload = false;
        view = shared.mView;
        before = shared.mStatus;
      }
      if (open) {
        reloadAt.reset();
        const bool reload = document != nullptr;
        if (document) {
          // Its identity now, as the user may have turned pages
          anchor = document->KeyOf(ClampPage(view.mPage, document->PageCount()));
        }
        const auto start = Clock::now();
        std::expected<std::unique_ptr<Document>, Problem> opened = std::unexpected(Problem {"Couldn't open it", true});
        try {
          opened = Document::Open(mOptions.mPath, shared.mCanceller);
        } catch (const winrt::hresult_canceled&) {
          break;
        } catch (...) {
          if (stop.stop_requested() || shared.mCanceller.Cancelled()) {
            break;
          }
          Log::Warning("Documents: opening '{}' failed: {}", name, ThreadUtil::DescribeCurrentException());
        }
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        std::error_code error;
        const bool folder = opened ? (*opened)->IsFolder() : fs::is_directory(mOptions.mPath, error);
        if (watch && watchIsFolder != folder) {
          watch.reset();// a folder that was missing is back: watched as a folder now
        }
        if (!watch) {
          startWatch(folder);
          watchIsFolder = folder;
        }
        // ADR-048: a reload keeps what's shown and tries again quickly, as
        // does a first open of a file in use; reported after about 5 s
        // (DOC-5). Once reported, the 5 s retry tries once each time.
        if (!opened && before.mState != DocumentState::Failed && (reload || opened.error().mInUse)) {
          if (!failingSince) {
            failingSince = start;
          }
          if (Clock::now() - *failingSince < ReportAfter) {
            reloadAt = Clock::now() + QuickRetry;
            continue;
          }
        }
        failingSince.reset();
        DocumentStatus status;
        std::unique_ptr<Document> old;
        {
          std::unique_lock lock(shared.mMutex);
          if (opened) {
            auto& next = *opened;
            // DOC-1: the same page, by its identity
            const uint32_t page =
              anchor && next->IsFolder() ? next->PageFor(*anchor) : ClampPage(shared.mView.mPage, next->PageCount());
            // DOC-4: unchanged files' pages stay drawn, under their new
            // numbers; the page in view stays up until it's drawn again
            if (document) {
              const auto& was = document->Files();
              const auto& fresh = next->Files();
              shared.mCache.Renumber([&](uint32_t p) -> std::optional<uint32_t> {
                const auto& file = was[document->FileOf(p)];
                const auto same = std::ranges::find_if(fresh, [&](const DocumentFile& f) { return f.SameAs(file); });
                if (same == fresh.end() || p - file.mFirstPage >= same->mPageCount) {
                  return std::nullopt;
                }
                return same->mFirstPage + (p - file.mFirstPage);
              });
            } else {
              shared.mCache.Clear();
            }
            shared.mPageProblems.clear();
            shared.mView.mPage = page;// the host follows, through the board
            const auto key = next->KeyOf(page);
            anchor = key;
            layout = ++gLayouts;
            shared.mStatus = {DocumentState::Ready, next->PageCount(), {}, page, key.mFile, key.mPage, layout};
            shared.mReloads += reload ? 1 : 0;
            shared.mRetry = false;
            old = std::move(document);
            document = std::move(next);
          } else {
            shared.mStatus = {DocumentState::Failed, 0, opened.error().mText, 0, {}, 0, layout};
            shared.mRetry = opened.error().mRetry;
            shared.mCache.Clear();
            shared.mPageProblems.clear();
            old = std::move(document);
          }
          noRoomFor.reset();
          status = shared.mStatus;
          if (status != before) {
            ++shared.mVersion;
          }
        }
        old.reset();// outside the lock: letting a PDF go may take a while
        // A retry after a failure changes nothing that shows unless its
        // result differs: no repaint of the settings window, no line in the
        // log
        if (status == before) {
          continue;
        }
        if (opened && !reload) {
          Log::Info("Documents: '{}' opened: {} page{}{} ({:.0f} ms)", name, status.mPageCount, status.mPageCount == 1 ? "" : "s",
            FilesText(*document), ms);
        } else if (opened) {
          const auto now = Clock::now();
          if (now - lastReloadLog >= ReloadLogEvery) {
            Log::Info("Documents: '{}' changed: shown again, {} page{}, on page {}{} ({:.0f} ms){}", name, status.mPageCount,
              status.mPageCount == 1 ? "" : "s", status.mPage + 1, FilesText(*document), ms,
              reloadsNotLogged > 0 ? std::format("; {} more reload{} since the last line", reloadsNotLogged, reloadsNotLogged == 1 ? "" : "s")
                                   : "");
            lastReloadLog = now;
            reloadsNotLogged = 0;
          } else {
            ++reloadsNotLogged;
          }
        } else {
          Log::Info("Documents: '{}' can't be shown: {}{}", name, status.mProblem,
            shared.mRetry ? std::format("; tried again every {} s", RetrySeconds) : "");
        }
        publish(status);
        continue;
      }

      // What to draw: the page in view, then a zoomed view sharp, then the
      // pages around it
      std::optional<uint32_t> job;
      bool inView = false;
      bool sharp = false;
      std::optional<Clock::time_point> sharpAt;// a zoomed view settles then
      const PageZoom zoom = mOptions.mZoom ? mOptions.mZoom->Get(mOptions.mPanelID).mView : PageZoom {};
      if (zoom != seenView) {
        seenView = zoom;
        viewSince = Clock::now();
      }
      std::optional<DocumentStatus> turned;// the page in view changed: its identity goes to the host
      {
        std::unique_lock lock(shared.mMutex);
        view = shared.mView;
        const auto count = shared.mStatus.mPageCount;
        if (document && count > 0) {
          const auto page = ClampPage(view.mPage, count);
          if (shared.mStatus.mState == DocumentState::Ready && page != shared.mStatus.mPage) {
            const auto key = document->KeyOf(page);
            anchor = key;
            shared.mStatus.mPage = page;
            shared.mStatus.mFile = key.mFile;
            shared.mStatus.mFilePage = key.mPage;
            turned = shared.mStatus;
          }
          const auto wanted = [&](uint32_t p) { return !shared.mCache.Has(p, view.mWidth) && !shared.mPageProblems.contains(p); };
          const bool sharpWanted = zoom.Zoomed() && shared.mStatus.mState == DocumentState::Ready
            && !(shared.mSharpPage == page && shared.mSharpView == zoom && shared.mSharpWidth == view.mWidth)
            && !shared.mPageProblems.contains(page);
          if (wanted(page)) {
            job = page;
            inView = true;
          } else if (sharpWanted && Clock::now() - viewSince >= SharpAfter) {
            job = page;
            sharp = true;
          } else if (sharpWanted) {
            sharpAt = viewSince + SharpAfter;
          } else if (shared.mActive && noRoomFor != view) {
            for (const int step: Ahead) {
              const int64_t p = static_cast<int64_t>(page) + step;
              if (p >= 0 && p < count && wanted(static_cast<uint32_t>(p))) {
                job = static_cast<uint32_t>(p);
                break;
              }
            }
          }
        }
      }
      if (turned && mOptions.mBoard) {
        mOptions.mBoard->Set(mOptions.mPanelID, *turned);
      }
      if (!job) {
        // Until the view changes, the panel comes into use, a change comes
        // in, a reload is due, or it ends
        const HANDLE handles[] {shared.mWake.get(), watch ? watch->Event() : nullptr};
        DWORD timeout = INFINITE;
        for (const auto& at: {reloadAt, sharpAt}) {
          if (at) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(*at - Clock::now()).count();
            timeout = std::min(timeout, static_cast<DWORD>(std::clamp<int64_t>(left, 0, 60'000)));
          }
        }
        WaitForMultipleObjects(watch ? 2 : 1, handles, FALSE, timeout);
        continue;
      }

      const auto start = Clock::now();
      std::expected<PageImage, std::string> drawn = std::unexpected(std::string {"This page can't be drawn"});
      try {
        drawn = sharp ? document->DrawPart(*job, view.mWidth, InView(zoom), shared.mCanceller)
                      : document->Draw(*job, view.mWidth, shared.mCanceller);
      } catch (const winrt::hresult_canceled&) {
        break;
      } catch (...) {
        if (stop.stop_requested() || shared.mCanceller.Cancelled()) {
          break;
        }
        Log::Warning("Documents: drawing page {} of '{}' failed: {}", *job + 1, name, ThreadUtil::DescribeCurrentException());
      }
      const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
      bool show = false;
      if (sharp) {
        // Kept for that page, view and width; shown while they're current
        std::unique_lock lock(shared.mMutex);
        shared.mSharp = drawn ? std::make_shared<const PageImage>(std::move(*drawn)) : nullptr;
        shared.mSharpPage = *job;
        shared.mSharpView = zoom;
        shared.mSharpWidth = view.mWidth;
        ++shared.mVersion;
        lock.unlock();
        mMarkDirty();
        continue;
      }
      {
        std::unique_lock lock(shared.mMutex);
        ++shared.mDrawn;
        shared.mDrawnAhead += inView ? 0 : 1;
        shared.mDrawMsTotal += ms;
        shared.mDrawMsMax = std::max(shared.mDrawMsMax, ms);
        const auto inViewNow = ClampPage(shared.mView.mPage, shared.mStatus.mPageCount);
        if (drawn) {
          shared.mCache.Put(*job, view.mWidth, std::make_shared<const PageImage>(std::move(*drawn)), inViewNow);
          if (!shared.mCache.Has(*job, view.mWidth)) {
            noRoomFor = view;
          }
        } else {
          shared.mPageProblems[*job] = drawn.error();
        }
        // Wanted now (perhaps flipped to while it was drawn ahead)
        show = *job == inViewNow && view.mWidth == shared.mView.mWidth;
        if (show) {
          ++shared.mVersion;
        }
      }
      if (show) {
        mMarkDirty();
      }
    }
    document.reset();
    watch.reset();
  });
}

// ---- The render thread -------------------------------------------------------

void DocumentSource::SetPageView(const Render::PageView& view) {
  {
    std::scoped_lock lock(mShared->mMutex);
    if (mShared->mView == view) {
      return;
    }
    mShared->mView = view;
    ++mShared->mVersion;// Prepare looks again: the page may be ready already
  }
  mShared->Wake();
  mMarkDirty();
}

void DocumentSource::SetActive(bool active) {
  {
    std::scoped_lock lock(mShared->mMutex);
    mShared->mActive = active;
  }
  mShared->Wake();
}

void DocumentSource::Maintain(TimeUtil::TimePoint) {
  bool retry = false;
  {
    std::scoped_lock lock(mShared->mMutex);
    if (mShared->mStatus.mState == DocumentState::Failed && mShared->mRetry) {
      if (++mFailedSeconds >= RetrySeconds) {
        mFailedSeconds = 0;
        mShared->mReload = true;
        retry = true;
      }
    } else {
      mFailedSeconds = 0;
    }
  }
  if (retry) {
    mShared->Wake();
  }
}

Render::Readiness DocumentSource::Prepare() {
  Shown next;
  // Read before this source's lock: the board's own lock is never held
  // while taking it
  const auto zoom = mOptions.mZoom ? mOptions.mZoom->Get(mOptions.mPanelID) : ZoomBoard::Entry {};
  {
    std::scoped_lock lock(mShared->mMutex);
    if (mShared->mVersion == mSeenVersion) {
      return Render::Readiness::Unchanged;
    }
    mSeenVersion = mShared->mVersion;
    const auto& status = mShared->mStatus;
    const auto& view = mShared->mView;
    next.mPage = ClampPage(view.mPage, status.mPageCount);
    if (status.mState == DocumentState::Failed) {
      next.mMessage = StringUtil::Widen(std::format("Can't show {}\n{}", StringUtil::Narrow(mOptions.mName), status.mProblem));
    } else if (status.mState == DocumentState::Loading) {
      next.mMessage = std::format(L"Opening {}...", mOptions.mName);
    } else if (auto image = mShared->mCache.Get(next.mPage, view.mWidth)) {
      next.mImage = std::move(image);
      next.mView = zoom.mView;
      next.mHover = zoom.mHover;
      const auto& s = *mShared;
      if (zoom.mView.Zoomed() && s.mSharpPage == next.mPage && s.mSharpView == zoom.mView && s.mSharpWidth == view.mWidth) {
        next.mSharp = s.mSharp;
      }
    } else if (const auto problem = mShared->mPageProblems.find(next.mPage); problem != mShared->mPageProblems.end()) {
      next.mMessage = StringUtil::Widen(std::format("Page {} of {}\n{}", next.mPage + 1, status.mPageCount, problem->second));
    } else if (mShown.mImage) {
      // Being drawn: the last page stays up meanwhile, with the view as it
      // is now
      next = mShown;
      next.mView = zoom.mView;
      next.mHover = zoom.mHover;
      next.mSharp = nullptr;
    } else {
      next.mMessage = std::format(L"Page {} of {}...", next.mPage + 1, status.mPageCount);
    }
  }
  if (next.mImage == mShown.mImage && next.mMessage == mShown.mMessage && next.mPage == mShown.mPage && next.mView == mShown.mView
      && next.mSharp == mShown.mSharp && next.mHover == mShown.mHover) {
    return Render::Readiness::Unchanged;
  }
  mShown = std::move(next);
  return Render::Readiness::Ready;
}

Render::PixelSize DocumentSource::Size() const {
  if (mShown.mImage) {
    return {mShown.mImage->mWidth, mShown.mImage->mHeight};
  }
  // A message, in Letter's shape, until there's a page
  uint32_t width = 0;
  {
    std::scoped_lock lock(mShared->mMutex);
    width = mShared->mView.mWidth;
  }
  const auto size = DrawSizeFor(PlaceholderAspect, std::min(width, 1024u));
  return {size.mWidth, size.mHeight};
}

void DocumentSource::CreateResources(ID2D1DeviceContext2* context) {
  mBrush = nullptr;
  mTextFormat = nullptr;
  mBitmap = nullptr;// made by the old context's device
  mUploaded = nullptr;
  mSharpBitmap = nullptr;
  mSharpUploaded = nullptr;
  mArrowBack = nullptr;
  mArrowFore = nullptr;
  winrt::check_hresult(context->CreateSolidColorBrush(Rgb(Theme::Text), mBrush.put()));
  winrt::check_hresult(context->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.35f), mArrowBack.put()));
  winrt::check_hresult(context->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.9f), mArrowFore.put()));
  winrt::check_hresult(mDWrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
    DWRITE_FONT_STRETCH_NORMAL, 28.0f, L"", mTextFormat.put()));
  mTextFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
  mTextFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  mTextFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  mResourcesFor = context;
}

void DocumentSource::Render(ID2D1DeviceContext2* context, Render::PixelSize size, TimeUtil::TimePoint) {
  if (mResourcesFor != context || !mBrush) {
    CreateResources(context);
  }
  const D2D1_RECT_F all {0, 0, static_cast<float>(size.mWidth), static_cast<float>(size.mHeight)};
  const auto& image = mShown.mImage;
  if (image && image->mWidth == size.mWidth && image->mHeight == size.mHeight) {
    Upload(context, image, mBitmap, mUploaded);
    // White under a page with see-through parts (an image), as viewers do
    context->Clear(D2D1::ColorF(D2D1::ColorF::White));
    if (mShown.mSharp && mShown.mView.Zoomed() && Upload(context, mShown.mSharp, mSharpBitmap, mSharpUploaded)) {
      // The part in view, drawn sharp for this view
      context->DrawBitmap(mSharpBitmap.get(), all, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
    } else {
      // The page drawn already, scaled to the view: at once, softer
      const auto part = InView(mShown.mView);
      const D2D1_RECT_F source {part.mLeft * image->mWidth, part.mTop * image->mHeight, part.mRight * image->mWidth,
        part.mBottom * image->mHeight};
      context->DrawBitmap(mBitmap.get(), all, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, &source);
    }
    if (mShown.mHover != HoverEdge::None) {
      DrawEdgeArrow(context, all, mShown.mHover == HoverEdge::Right);
    }
    return;
  }
  context->Clear(Rgb(Theme::Background));
  const auto& message = mShown.mMessage.empty() ? std::wstring {L"..."} : mShown.mMessage;
  const float margin = all.right / 12;
  context->DrawText(message.c_str(), static_cast<UINT32>(message.size()), mTextFormat.get(),
    {margin, margin, all.right - margin, all.bottom - margin}, mBrush.get());
}

// Onto the GPU once per image: into the same bitmap if it fits, else a new one
bool DocumentSource::Upload(ID2D1DeviceContext2* context, const std::shared_ptr<const PageImage>& image,
  winrt::com_ptr<ID2D1Bitmap1>& bitmap, std::shared_ptr<const PageImage>& uploaded) {
  if (!image || image->mWidth == 0 || image->mHeight == 0) {
    return false;
  }
  if (uploaded != image) {
    const D2D1_SIZE_U pixels {image->mWidth, image->mHeight};
    const UINT32 pitch = image->mWidth * 4;
    if (bitmap && bitmap->GetPixelSize().width == pixels.width && bitmap->GetPixelSize().height == pixels.height) {
      winrt::check_hresult(bitmap->CopyFromMemory(nullptr, image->mPixels.data(), pitch));
    } else {
      bitmap = nullptr;
      const auto properties = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
      winrt::check_hresult(context->CreateBitmap(pixels, image->mPixels.data(), pitch, properties, bitmap.put()));
    }
    uploaded = image;
  }
  return true;
}

// A faint arrow at an edge a fingertip hovers at: a tap there turns the page
// (ADR-050, doc 05)
void DocumentSource::DrawEdgeArrow(ID2D1DeviceContext2* context, const D2D1_RECT_F& all, bool right) {
  const float w = all.right * 0.07f;
  const float h = std::min(all.bottom * 0.12f, w * 2.2f);
  const float margin = all.right * 0.02f;
  const float left = right ? all.right - margin - w : margin;
  const float top = (all.bottom - h) / 2;
  context->FillRoundedRectangle({{left, top, left + w, top + h}, w * 0.3f, w * 0.3f}, mArrowBack.get());
  // A chevron pointing the way the page turns
  const float cx = left + w / 2;
  const float cy = top + h / 2;
  const float dx = w * 0.18f * (right ? 1.0f : -1.0f);
  const float dy = h * 0.22f;
  const float stroke = std::max(2.0f, w * 0.12f);
  context->DrawLine({cx - dx, cy - dy}, {cx + dx, cy}, mArrowFore.get(), stroke);
  context->DrawLine({cx + dx, cy}, {cx - dx, cy + dy}, mArrowFore.get(), stroke);
}

// ---- Any thread ----------------------------------------------------------------

std::wstring DocumentSource::Describe() const {
  std::scoped_lock lock(mShared->mMutex);
  const auto& status = mShared->mStatus;
  switch (status.mState) {
    case DocumentState::Loading:
      return L"opening";
    case DocumentState::Failed:
      return StringUtil::Widen("can't show it: " + status.mProblem);
    case DocumentState::Ready:
      break;
  }
  return std::format(L"page {} of {}", ClampPage(mShared->mView.mPage, status.mPageCount) + 1, status.mPageCount);
}

std::string DocumentSource::StatsText() const {
  std::scoped_lock lock(mShared->mMutex);
  const auto& s = *mShared;
  if (s.mDrawn == 0) {
    return {};
  }
  const auto reloads = s.mReloads;
  return std::format("pages drawn {} ({} ahead), {:.0f} ms average, {:.0f} ms at most; {} kept, {} MB{}", s.mDrawn, s.mDrawnAhead,
    s.mDrawMsTotal / static_cast<double>(s.mDrawn), s.mDrawMsMax, s.mCache.Count(), s.mCache.Bytes() >> 20,
    reloads > 0 ? std::format("; reloaded {} time{}", reloads, reloads == 1 ? "" : "s") : "");
}

uint64_t DocumentSource::PagesDrawn() const {
  std::scoped_lock lock(mShared->mMutex);
  return mShared->mDrawn;
}

DocumentStatus DocumentSource::Status() const {
  std::scoped_lock lock(mShared->mMutex);
  return mShared->mStatus;
}

}// namespace OpenDesktopVR::Documents
