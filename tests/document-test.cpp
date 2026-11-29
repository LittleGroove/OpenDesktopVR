// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Documents (M8a, ADR-047; doc 04 "Documents"; DOC-3, DOC-7). Every PDF and
// image is made here, so nothing outside the repository is needed.
// - Formats: image extensions from Windows' decoders; Explorer's order
//   ("2 before 10"); drawing widths and sizes, never 0, and Letter's shape
//   for a page with no size (DOC-3).
// - The page cache: within its budget, least recently used first, the page
//   in view never dropped.
// - Pages stepped and kept within the document.
// - PDFs: page count, shapes and colours; damaged, empty, missing and
//   unknown files refused, each with its reason (DOC-3); a page with no
//   size.
// - Images: drawn at the width asked, in their colours.
// - A folder: Explorer's order, a PDF's pages in its place, a damaged PDF's
//   page saying why, hidden and other files left out.
// - The source (the GPU, or WARP): the first page shown and drawn, the next
//   drawn ahead so a flip is instant, a 300-page PDF flipped through briskly
//   never waits (M8's exit), a document that can't open says why on the
//   panel, and removing a panel mid-draw doesn't wait for the page.
//
//   document-test

#include "check.hpp"
#include "make-pdf.hpp"
#include "save-png.hpp"

#include <OpenDesktopVR/Document.hpp>
#include <OpenDesktopVR/DocumentFormats.hpp>
#include <OpenDesktopVR/DocumentSource.hpp>
#include <OpenDesktopVR/DocumentStatus.hpp>
#include <OpenDesktopVR/GpuDevice.hpp>
#include <OpenDesktopVR/PageCache.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <winrt/Windows.Data.Pdf.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <format>
#include <fstream>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace OpenDesktopVR;
using namespace OpenDesktopVR::Documents;
using namespace OpenDesktopVR::Testing;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

int gSkipped = 0;
std::wstring gLastMessage;// the last message seen where a page was wanted

// ---- Making files ------------------------------------------------------------

// An image: the left half one colour, the right half another
void WritePng(const fs::path& path, uint32_t width, uint32_t height, uint32_t left, uint32_t right) {
  std::vector<uint8_t> pixels(static_cast<std::size_t>(width) * height * 4);
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t rgb = x < width / 2 ? left : right;
      auto* p = pixels.data() + (static_cast<std::size_t>(y) * width + x) * 4;
      p[0] = rgb & 0xFF;
      p[1] = (rgb >> 8) & 0xFF;
      p[2] = (rgb >> 16) & 0xFF;
      p[3] = 0xFF;
    }
  }
  TestUtilities::SavePNG(path, width, height, pixels);
}

// ---- Reading pixels ------------------------------------------------------------

uint32_t PixelAt(const PageImage& image, uint32_t x, uint32_t y) {
  const auto* p = image.mPixels.data() + (static_cast<std::size_t>(y) * image.mWidth + x) * 4;
  return (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | p[0];
}

bool Near(uint32_t a, uint32_t b, int tolerance = 10) {
  for (int shift: {0, 8, 16}) {
    if (std::abs(static_cast<int>((a >> shift) & 0xFF) - static_cast<int>((b >> shift) & 0xFF)) > tolerance) {
      return false;
    }
  }
  return true;
}

std::string Hex(uint32_t rgb) {
  return std::format("#{:06X}", rgb);
}

// The middle of the page's top half: clear of the text near its foot
uint32_t PageColor(const PageImage& image) {
  return PixelAt(image, image.mWidth / 2, image.mHeight / 4);
}

// ---- The source on the GPU -------------------------------------------------------

// Asks the source (as the render thread does) until `done`, or `limit`
template <class Done>
bool WaitShown(DocumentSource& source, Done&& done, std::chrono::milliseconds limit) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < end) {
    source.Prepare();
    if (done(source.ShownNow())) {
      return true;
    }
    std::this_thread::sleep_for(1ms);
  }
  return false;
}

// What the source draws: rendered into a texture and read back, at `fx`,
// `fy` across the panel
std::optional<uint32_t> DrawnColor(Render::GpuDevice& gpu, DocumentSource& source, float fx = 0.5f, float fy = 0.25f) {
  const auto size = source.Size();
  auto* context = gpu.D2D();
  winrt::com_ptr<ID2D1Bitmap1> target;
  const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
  if (FAILED(context->CreateBitmap({size.mWidth, size.mHeight}, nullptr, 0,
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, format), target.put()))) {
    return std::nullopt;
  }
  context->SetTarget(target.get());
  context->BeginDraw();
  source.Render(context, size, TimeUtil::Now());
  const HRESULT drawn = context->EndDraw();
  context->SetTarget(nullptr);
  winrt::com_ptr<ID2D1Bitmap1> readable;
  if (FAILED(drawn)
      || FAILED(context->CreateBitmap({size.mWidth, size.mHeight}, nullptr, 0,
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, format), readable.put()))
      || FAILED(readable->CopyFromBitmap(nullptr, target.get(), nullptr))) {
    return std::nullopt;
  }
  D2D1_MAPPED_RECT mapped {};
  if (FAILED(readable->Map(D2D1_MAP_OPTIONS_READ, &mapped))) {
    return std::nullopt;
  }
  const auto x = std::min(size.mWidth - 1, static_cast<uint32_t>(fx * size.mWidth));
  const auto y = std::min(size.mHeight - 1, static_cast<uint32_t>(fy * size.mHeight));
  const auto* p = mapped.bits + static_cast<std::size_t>(y) * mapped.pitch + x * 4;
  const uint32_t rgb = (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | p[0];
  readable->Unmap();
  return rgb;
}

// Windows.Data.Pdf is there (Windows Server without the desktop may lack it)
bool PdfAvailable() {
  try {
    winrt::Windows::Data::Pdf::PdfPageRenderOptions options;
    return true;
  } catch (...) {
    return false;
  }
}

constexpr uint32_t Colors[] {0xD03030, 0x30A040, 0x3050D0, 0xE0C020, 0x9040B0, 0x20B0B0};

}// namespace

int wmain() {
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  TempFolder temp;
  const fs::path root {temp.Path()};

  Scenario("Formats: images from Windows' decoders, Explorer's order, sizes never 0 (DOC-3)", [&] {
    const auto& extensions = ImageExtensions();
    const auto has = [&](const wchar_t* e) { return std::ranges::binary_search(extensions, std::wstring {e}); };
    Check(has(L".png") && has(L".jpg") && has(L".bmp") && has(L".gif") && has(L".tif"),
      std::format("Windows' decoders give PNG, JPEG, BMP, GIF and TIFF ({} extensions)", extensions.size()));
    Check(!has(L".pdf") && std::ranges::all_of(extensions, [](const auto& e) { return e.starts_with(L"."); }),
      "never .pdf; each with its dot");
    Check(KindOf(L"C:\\a\\Manual.PDF") == FileKind::Pdf && KindOf(L"x.Png") == FileKind::Image
        && KindOf(L"notes.txt") == FileKind::None && KindOf(L"noextension") == FileKind::None,
      "a file's kind by its extension, case ignored");
    Check(NaturalLess(L"page2.png", L"page10.png") && !NaturalLess(L"page10.png", L"page2.png")
        && NaturalLess(L"Alpha", L"beta") && !NaturalLess(L"a", L"A") && !NaturalLess(L"A", L"a"),
      "2 before 10, and case ignored");
    Check(PageWidthFor(0.36f) == 1260 && PageWidthFor(0.01f) == MinPageWidth && PageWidthFor(5.0f) == MaxPageWidth
        && PageWidthFor(0) == MinPageWidth && PageWidthFor(std::nanf("")) == MinPageWidth && PageWidthFor(-1) == MinPageWidth,
      "a page's width from the panel's: 1260 for 36 cm, kept within bounds, any nonsense the smallest");
    const auto letter = DrawSizeFor(PlaceholderAspect, 850);
    const auto none = DrawSizeFor(0, 850);
    const auto nan = DrawSizeFor(std::nanf(""), 850);
    const auto tall = DrawSizeFor(0.01f, 2000);
    const auto wide = DrawSizeFor(100.0f, 2000);
    Check(letter.mWidth == 850 && letter.mHeight == 1100, std::format("Letter at 850: 850 x {}", letter.mHeight));
    Check(none.mWidth == 850 && none.mHeight == 1100 && nan.mHeight == 1100, "no shape, or nonsense: Letter's (DOC-3)");
    Check(tall.mHeight == MaxPageHeight && tall.mWidth >= 1 && tall.mWidth < 2000,
      std::format("a very tall page is drawn narrower: {} x {}", tall.mWidth, tall.mHeight));
    Check(wide.mWidth == 2000 && wide.mHeight == 20, std::format("a very wide one keeps its width: {} x {}", wide.mWidth, wide.mHeight));
    const auto zero = DrawSizeFor(1.0f, 0);
    Check(zero.mWidth >= 1 && zero.mHeight >= 1, "no width asked: still at least 1 x 1");
  });

  Scenario("The page cache: within its budget, least recently used first, the page in view kept", [&] {
    const auto image = [](std::size_t bytes) {
      auto page = std::make_shared<PageImage>();
      page->mWidth = 1;
      page->mHeight = static_cast<uint32_t>(bytes / 4);
      page->mPixels.resize(bytes);
      return std::shared_ptr<const PageImage>(std::move(page));
    };
    PageCache cache {1000};
    cache.Put(0, 100, image(400), 0);
    cache.Put(1, 100, image(400), 0);
    Check(cache.Count() == 2 && cache.Bytes() == 800, "two pages in");
    cache.Get(1, 100);// 1 is now the most recent, 0 the least, and 0 in view
    cache.Put(2, 100, image(400), 0);
    Check(cache.Has(0, 100) && !cache.Has(1, 100) && cache.Has(2, 100) && cache.Bytes() == 800,
      "over budget: the least recently used goes, but never the page in view");
    cache.Put(2, 100, image(200), 0);
    Check(cache.Bytes() == 600 && cache.Count() == 2, "the same page again replaces it, bytes counted again");
    Check(!cache.Has(2, 200), "a page is kept per width");
    cache.Put(5, 100, image(5000), 5);
    Check(cache.Has(5, 100) && !cache.Has(0, 100) && !cache.Has(2, 100),
      "a page in view larger than the budget stays, alone");
    cache.Put(6, 100, image(5000), 5);
    Check(!cache.Has(6, 100) && cache.Has(5, 100), "one ahead that can't fit isn't kept");
    cache.Clear();
    Check(cache.Count() == 0 && cache.Bytes() == 0, "cleared");
  });

  Scenario("Pages stepped, kept within the document", [&] {
    Check(StepPage(0, 1, 5) == 1 && StepPage(4, 1, 5) == 4 && StepPage(0, -1, 5) == 0, "next and previous stop at the ends");
    Check(StepPage(9, -1, 5) == 3 && ClampPage(9, 5) == 4, "a page past the end (the file shrank) steps from the last");
    Check(StepPage(3, 1, 0) == 4 && StepPage(0, -1, 0) == 0 && ClampPage(7, 0) == 7, "not counted yet: never below the first");
    Check(StepPage(1, 10, 5) == 4 && StepPage(4, -10, 5) == 0, "big steps stop at the ends too");
  });

  Scenario("M8d: the zoomed view: kept within the page; a pinch keeps its point under the fingers; two fingers pan (ADR-050)", [&] {
    const auto whole = Clamped({});
    Check(whole.mZoom == 1 && whole.mCenter.mU == 0.5f && whole.mCenter.mV == 0.5f && !whole.Zoomed(), "unzoomed: the whole page");
    Check(Clamped({9, {0.1f, 0.9f}}).mZoom == MaxZoom, "at most 4 times");
    const auto corner = Clamped({2, {0, 0}});
    Check(corner.mCenter.mU == 0.25f && corner.mCenter.mV == 0.25f, "at 2x, never past the top-left: centred a quarter in");
    Check(Clamped({std::nanf(""), {0.5f, 0.5f}}) == PageZoom {}, "nonsense: unzoomed");
    // Spread to twice, at the panel's top-left quarter's centre
    const auto pinched = Pinched({}, 2.0f, {0.25f, 0.25f}, {0.25f, 0.25f});
    const auto under = PageAt(pinched, 0.25f, 0.25f);
    Check(pinched.mZoom == 2 && std::abs(under.mU - 0.25f) < 1e-5f && std::abs(under.mV - 0.25f) < 1e-5f,
      std::format("twice, the page point under the fingers still under them ({:.3f}, {:.3f})", under.mU, under.mV));
    const auto rect = InView(pinched);
    Check(std::abs(rect.mLeft - 0.125f) < 1e-5f && std::abs(rect.mRight - 0.625f) < 1e-5f,
      "half the page in view each way, around the pinched point");
    const auto quarter = InView(Pinched({}, 2.0f, {0, 0}, {0, 0}));
    Check(std::abs(quarter.mLeft) < 1e-5f && std::abs(quarter.mRight - 0.5f) < 1e-5f && std::abs(quarter.mBottom - 0.5f) < 1e-5f,
      "pinched at the top-left corner: the top-left quarter in view");
    const auto panned = Panned(Pinched({}, 2.0f, {0.5f, 0.5f}, {0.5f, 0.5f}), -0.2f, 0);
    Check(std::abs(panned.mCenter.mU - 0.6f) < 1e-5f,
      std::format("fingers moving left 0.2 at 2x: the page follows, its centre 0.1 further right ({:.3f})", panned.mCenter.mU));
    Check(Panned({}, 0.3f, 0.3f) == PageZoom {}, "unzoomed, nothing pans");
    Check(Pinched(pinched, 0.25f, {0.5f, 0.5f}, {0.5f, 0.5f}) == PageZoom {}, "closed back past 1x: the whole page again");
    ZoomBoard board;
    int told = 0;
    board.Listen(3, [&] { ++told; });
    board.SetView(3, {2, {0.3f, 0.3f}});
    board.SetView(3, {2, {0.3f, 0.3f}});
    board.SetHover(3, HoverEdge::Left);
    Check(told == 2 && board.Get(3).mHover == HoverEdge::Left && board.Get(3).mView.mZoom == 2,
      "the board: each change tells its source once; the same again tells nothing");
    board.Forget(3);
    board.SetView(3, {3, {0.5f, 0.5f}});
    Check(told == 2, "forgotten: not told");
  });

  const bool pdf = PdfAvailable();
  if (!pdf) {
    ++gSkipped;
    std::printf("\n  skip: Windows.Data.Pdf isn't on this machine, so the PDF scenarios don't run\n");
  }
  Canceller canceller;

  if (pdf) {
    Scenario("A PDF: its pages counted, drawn in their shapes and colours", [&] {
      const PageSpec pages[] {{612, 792, Colors[0]}, {792, 612, Colors[1]}, {300, 300, Colors[2]}};
      const auto path = root / L"Three pages.pdf";
      WriteBytes(path, MakePdf(pages));
      auto opened = Document::Open(path, canceller);
      if (!Check(opened.has_value(), opened ? "opened" : "opened: " + opened.error().mText)) {
        return;
      }
      auto& document = **opened;
      Check(document.PageCount() == 3, std::format("3 pages ({})", document.PageCount()));
      const auto portrait = document.Draw(0, 612, canceller);
      const auto landscape = document.Draw(1, 612, canceller);
      const auto square = document.Draw(2, 400, canceller);
      Check(portrait && portrait->mWidth == 612 && portrait->mHeight == 792,
        portrait ? std::format("portrait at 612 wide: {} x {}", portrait->mWidth, portrait->mHeight) : portrait.error());
      Check(landscape && landscape->mWidth == 612 && landscape->mHeight == 473,
        landscape ? std::format("landscape: {} x {}", landscape->mWidth, landscape->mHeight) : landscape.error());
      Check(square && square->mWidth == 400 && square->mHeight == 400,
        square ? std::format("square at 400: {} x {}", square->mWidth, square->mHeight) : square.error());
      if (portrait && landscape && square) {
        Check(Near(PageColor(*portrait), Colors[0]) && Near(PageColor(*landscape), Colors[1]) && Near(PageColor(*square), Colors[2]),
          std::format("each in its colour ({}, {}, {})", Hex(PageColor(*portrait)), Hex(PageColor(*landscape)), Hex(PageColor(*square))));
        Check(portrait->mPixels[3] == 0xFF && portrait->mPixels[portrait->mPixels.size() - 1] == 0xFF, "opaque");
      }
      const auto beyond = document.Draw(3, 612, canceller);
      Check(!beyond && beyond.error() == "There's no such page", "a page past the end: refused, with why");
    });

    Scenario("Damaged, empty, missing and unknown files: refused, each with its reason (DOC-3)", [&] {
      const auto damaged = root / L"damaged.pdf";
      const auto whole = MakePdf(std::array {PageSpec {}});
      WriteBytes(damaged, "%PDF-1.4\nthis isn't a PDF at all\n" + whole.substr(0, whole.size() / 3));
      const auto empty = root / L"empty.pdf";
      WriteBytes(empty, "");
      const auto notes = root / L"notes.txt";
      WriteBytes(notes, "hello");
      const auto a = Document::Open(damaged, canceller);
      const auto b = Document::Open(empty, canceller);
      const auto c = Document::Open(root / L"not there.pdf", canceller);
      const auto d = Document::Open(notes, canceller);
      Check(!a && a.error().mText.find("can't read it as a PDF") != std::string::npos,
        a ? "a damaged PDF opened" : "damaged: " + a.error().mText);
      Check(!b && b.error().mText == "It's empty" && b.error().mRetry, b ? "an empty file opened" : "empty: " + b.error().mText);
      Check(!c && c.error().mText == "Can't find it" && c.error().mRetry, c ? "a missing file opened" : "missing: " + c.error().mText);
      Check(!d && !d.error().mRetry, d ? "a text file opened" : "not a document: " + d.error().mText + " (not tried again)");
    });

    Scenario("A page with no size: why, never a divide by zero (DOC-3)", [&] {
      const PageSpec pages[] {{612, 792, Colors[0]}, {0, 0, Colors[1], false}};
      const auto path = root / L"no size.pdf";
      WriteBytes(path, MakePdf(pages));
      auto opened = Document::Open(path, canceller);
      if (!opened) {
        Check(true, "Windows refuses the whole file: " + opened.error().mText);
        return;
      }
      const auto first = (*opened)->Draw(0, 400, canceller);
      const auto second = (*opened)->Draw(1, 400, canceller);
      Check(first.has_value(), "the page with a size is drawn");
      Check(!second || (second->mWidth >= 1 && second->mHeight >= 1 && second->mHeight <= MaxPageHeight),
        second ? std::format("Windows gives it a size: {} x {}", second->mWidth, second->mHeight) : "refused: " + second.error());
    });
  }

  Scenario("An image: drawn at the width asked, in its colours", [&] {
    const auto path = root / L"Map.png";
    WritePng(path, 64, 32, 0xC02020, 0x2040C0);
    auto opened = Document::Open(path, canceller);
    if (!Check(opened.has_value(), opened ? "opened" : "opened: " + opened.error().mText)) {
      return;
    }
    Check((*opened)->PageCount() == 1, "one page");
    const auto drawn = (*opened)->Draw(0, 256, canceller);
    if (!Check(drawn && drawn->mWidth == 256 && drawn->mHeight == 128,
          drawn ? std::format("256 x 128 ({} x {})", drawn->mWidth, drawn->mHeight) : drawn.error())) {
      return;
    }
    Check(Near(PixelAt(*drawn, 32, 64), 0xC02020) && Near(PixelAt(*drawn, 224, 64), 0x2040C0),
      std::format("left and right in their colours ({}, {})", Hex(PixelAt(*drawn, 32, 64)), Hex(PixelAt(*drawn, 224, 64))));
    // M8d: only a part, for a zoomed view: decoded larger, then cropped
    const auto right = (*opened)->DrawPart(0, 256, {0.5f, 0.0f, 1.0f, 1.0f}, canceller);
    Check(right && right->mWidth >= 250 && right->mWidth <= 260 && Near(PixelAt(*right, 4, right->mHeight / 2), 0x2040C0)
        && Near(PixelAt(*right, right->mWidth - 4, right->mHeight / 2), 0x2040C0),
      right ? std::format("its right half alone, about 256 wide ({} x {}), all blue", right->mWidth, right->mHeight) : right.error());
    const auto broken = root / L"broken.png";
    WriteBytes(broken, "\x89PNG\r\n\x1A\nnot really");
    auto brokenOpened = Document::Open(broken, canceller);
    Check(brokenOpened.has_value(), "a damaged image opens (it's read when drawn)");
    if (brokenOpened) {
      const auto page = (*brokenOpened)->Draw(0, 256, canceller);
      Check(!page && page.error().find("can't read this image") != std::string::npos,
        page ? "a damaged image was drawn" : "drawn: no, " + page.error());
    }
  });

  Scenario("A folder: Explorer's order, a PDF's pages in its place, other files left out", [&] {
    const auto folder = root / L"Binder";
    fs::create_directories(folder);
    WritePng(folder / L"page10.png", 20, 20, Colors[3], Colors[3]);
    WritePng(folder / L"page2.png", 20, 20, Colors[4], Colors[4]);
    WriteBytes(folder / L"notes.txt", "not a page");
    WritePng(folder / L"hidden.png", 20, 20, Colors[5], Colors[5]);
    SetFileAttributesW((folder / L"hidden.png").c_str(), FILE_ATTRIBUTE_HIDDEN);
    fs::create_directories(folder / L"sub");
    WritePng(folder / L"sub" / L"page1.png", 20, 20, Colors[5], Colors[5]);
    if (pdf) {
      const PageSpec two[] {{612, 792, Colors[0]}, {612, 792, Colors[1]}};
      WriteBytes(folder / L"a-checklist.pdf", MakePdf(two));
      WriteBytes(folder / L"b-damaged.pdf", "%PDF-1.4\nnothing here\n");
    }
    auto opened = Document::Open(folder, canceller);
    if (!Check(opened.has_value(), opened ? "opened" : "opened: " + opened.error().mText)) {
      return;
    }
    auto& document = **opened;
    const uint32_t expected = pdf ? 5 : 2;
    Check(document.PageCount() == expected,
      std::format("{} pages: the PDF's 2, the damaged one's 1, the two images; not the text, hidden or subfolder files ({})",
        expected, document.PageCount()));
    std::vector<uint32_t> expectedColors {Colors[4], Colors[3]};
    if (pdf) {
      expectedColors = {Colors[0], Colors[1], 0, Colors[4], Colors[3]};
    }
    std::string seen;
    bool inOrder = document.PageCount() == expected;
    for (uint32_t i = 0; inOrder && i < expected; ++i) {
      const auto page = document.Draw(i, 100, canceller);
      if (expectedColors[i] == 0) {
        inOrder = inOrder && !page && page.error().find("b-damaged.pdf") != std::string::npos;
        seen += page ? " drawn!" : " (" + page.error() + ")";
      } else {
        inOrder = inOrder && page && Near(PageColor(*page), expectedColors[i]);
        seen += page ? " " + Hex(PageColor(*page)) : " " + page.error();
      }
    }
    Check(inOrder, "in order: a-checklist's two pages, the damaged PDF saying why, page2, page10:" + seen);
    const auto empty = root / L"Empty folder";
    fs::create_directories(empty);
    const auto none = Document::Open(empty, canceller);
    Check(!none && none.error().mRetry, none ? "an empty folder opened" : "an empty folder: " + none.error().mText + " (tried again)");
  });

  auto gpu = Render::GpuDevice::Create({.mAllowWarp = true});
  if (!gpu) {
    Check(false, "no GPU device, not even WARP");
    return Finish();
  }

  if (pdf) {
    const auto manual = root / L"Manual.pdf";
    std::vector<PageSpec> pages(300);
    for (std::size_t i = 0; i < pages.size(); ++i) {
      pages[i].mColor = Colors[i % std::size(Colors)];
    }
    WriteBytes(manual, MakePdf(pages));
    const auto board = std::make_shared<StatusBoard>();
    std::atomic<int> dirty {0};

    Scenario("The source: the first page shown, the next drawn ahead, a flip instant", [&] {
      DocumentSource source {*gpu, {.mPath = manual, .mName = L"Manual", .mPanelID = 7, .mView = {0, 630}, .mBoard = board},
        [&dirty] { ++dirty; }};
      Check(WaitShown(source, [](const auto& shown) { return shown.mImage && shown.mPage == 0; }, 20s), "page 1 shown");
      const auto status = board->Get(7);
      Check(status && status->mState == DocumentState::Ready && status->mPageCount == 300,
        std::format("the board: ready, 300 pages ({})", status ? status->mPageCount : 0));
      Check(dirty > 0, "it asked to be drawn");
      const auto size = source.Size();
      Check(size.mWidth == 630 && size.mHeight == 815, std::format("drawn 630 wide: {} x {}", size.mWidth, size.mHeight));
      const auto color = DrawnColor(*gpu, source);
      Check(color && Near(*color, Colors[0]), color ? "on the panel, in its colour: " + Hex(*color) : "drawn on the panel");
      // Pages 2 and 3 are drawn ahead meanwhile
      Check(WaitShown(source, [&](const auto&) { return source.PagesDrawn() >= 3; }, 10s),
        std::format("drawn ahead ({} pages drawn)", source.PagesDrawn()));
      const auto start = std::chrono::steady_clock::now();
      source.SetPageView({1, 630});
      const auto result = source.Prepare();
      const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      Check(result == Render::Readiness::Ready && source.ShownNow().mPage == 1 && source.ShownNow().mImage,
        std::format("the flip to page 2 is there at once ({:.1f} ms)", ms));
      const auto second = DrawnColor(*gpu, source);
      Check(second && Near(*second, Colors[1]), second ? "page 2 on the panel: " + Hex(*second) : "page 2 drawn");
      Check(!source.Describe().empty() && source.Describe() == L"page 2 of 300", "it describes itself: page 2 of 300");
    });
    Check(!board->Get(7).has_value(), "gone from the board once removed");

    Scenario("A 300-page PDF flipped through briskly never waits (M8's exit: no visible stall)", [&] {
      DocumentSource source {*gpu, {.mPath = manual, .mName = L"Manual", .mPanelID = 8, .mView = {0, 1260}}, [] {}};
      if (!Check(WaitShown(source, [](const auto& shown) { return shown.mImage && shown.mPage == 0; }, 20s), "page 1 shown")) {
        return;
      }
      std::vector<double> waits;
      for (uint32_t page = 1; page <= 40; ++page) {
        std::this_thread::sleep_for(250ms);// a page every quarter second: faster than anyone reads
        const auto start = std::chrono::steady_clock::now();
        source.SetPageView({page, 1260});
        WaitShown(source, [&](const auto& shown) { return shown.mImage && shown.mPage == page; }, 5s);
        waits.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
      }
      std::ranges::sort(waits);
      const auto slowest = waits.back();
      const auto waited = std::ranges::count_if(waits, [](double ms) { return ms > 11.0; });
      std::printf("    flips: median %.1f ms, slowest %.1f ms, %d over a 90 Hz frame (11 ms)\n", waits[waits.size() / 2], slowest,
        static_cast<int>(waited));
      std::printf("    %s\n", source.StatsText().c_str());
      Check(slowest <= 50.0, std::format("every flip shown within 50 ms: a page drawn ahead each time (slowest {:.1f} ms)", slowest));
    });

    Scenario("A document that can't open says why on the panel; a wider panel draws the page again", [&] {
      const auto damaged = root / L"Broken manual.pdf";
      WriteBytes(damaged, "%PDF-1.4\nnothing\n");
      DocumentSource broken {*gpu, {.mPath = damaged, .mName = L"Broken manual", .mPanelID = 9, .mView = {0, 630}}, [] {}};
      Check(WaitShown(broken, [](const auto& shown) { return shown.mMessage.starts_with(L"Can't show Broken manual"); }, 10s),
        "the panel says it can't show it, and why");
      const auto size = broken.Size();
      Check(size.mWidth > 0 && size.mHeight > size.mWidth, std::format("in Letter's shape ({} x {})", size.mWidth, size.mHeight));
      const auto color = DrawnColor(*gpu, broken);
      Check(color.has_value(), "the message is drawn");

      DocumentSource source {*gpu, {.mPath = manual, .mName = L"Manual", .mPanelID = 10, .mView = {4, 630}}, [] {}};
      Check(WaitShown(source, [](const auto& shown) { return shown.mImage && shown.mPage == 4; }, 20s), "page 5 shown at 630");
      source.SetPageView({4, 900});
      Check(WaitShown(source, [](const auto& shown) { return shown.mImage && shown.mImage->mWidth == 900; }, 20s),
        "wider: drawn again at 900");
      Check(source.Size().mWidth == 900, "and its size follows");
    });

    Scenario("A document not there yet opens once it is; trying again changes nothing until then", [&] {
      const auto later = root / L"Later.pdf";
      auto watched = std::make_shared<StatusBoard>();
      std::atomic<int> changes {0};
      watched->SetOnChange([&changes] { ++changes; });
      DocumentSource source {*gpu, {.mPath = later, .mName = L"Later", .mPanelID = 12, .mView = {0, 630}, .mBoard = watched},
        [] {}};
      Check(WaitShown(source, [](const auto& shown) { return shown.mMessage.starts_with(L"Can't show Later\nCan't find it"); }, 10s),
        "it says it can't find it");
      const int before = changes;
      const auto now = TimeUtil::Now();
      for (int second = 0; second < RetrySeconds; ++second) {
        source.Maintain(now);// as the render loop does, once a second
      }
      std::this_thread::sleep_for(300ms);
      Check(source.Prepare() == Render::Readiness::Unchanged && changes == before,
        std::format("tried again: nothing redrawn, the board unchanged ({} changes)", changes - before));
      const PageSpec one[] {{612, 792, Colors[2]}};
      WriteBytes(later, MakePdf(one));
      for (int second = 0; second < RetrySeconds; ++second) {
        source.Maintain(now);
      }
      Check(WaitShown(source, [](const auto& shown) { return shown.mImage && shown.mPage == 0; }, 10s),
        "once it's there, it opens and shows");
      watched->SetOnChange({});
    });

    Scenario("Removing a panel while its page is drawn doesn't wait for the page", [&] {
      const auto start = std::chrono::steady_clock::now();
      {
        DocumentSource source {*gpu, {.mPath = manual, .mName = L"Manual", .mPanelID = 11, .mView = {150, MaxPageWidth}}, [] {}};
        std::this_thread::sleep_for(30ms);// opening, or drawing the first page
      }
      const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      Check(ms < 2000, std::format("gone in {:.0f} ms", ms));
    });

    Scenario("M8d: a zoomed page: scaled at once, then the part in view drawn sharp; an edge's arrow (ADR-050)", [&] {
      const auto path = root / L"Quarter.pdf";
      // A blue page with a red top-left quarter, no text
      const PageSpec quarter[] {{.mWidth = 612, .mHeight = 792, .mColor = Colors[2], .mText = false, .mCorner = Colors[0]}};
      WriteBytes(path, MakePdf(quarter));
      auto zoom = std::make_shared<ZoomBoard>();
      DocumentSource source {*gpu, {.mPath = path, .mName = L"Quarter", .mPanelID = 30, .mView = {0, 630}, .mZoom = zoom}, [] {}};
      if (!Check(WaitShown(source, [](const auto& shown) { return shown.mImage != nullptr; }, 20s), "the page shown")) {
        return;
      }
      const auto topLeft = DrawnColor(*gpu, source, 0.25f, 0.25f);
      const auto bottomRight = DrawnColor(*gpu, source, 0.75f, 0.75f);
      Check(topLeft && Near(*topLeft, Colors[0]) && bottomRight && Near(*bottomRight, Colors[2]), "unzoomed: red top-left, blue elsewhere");
      zoom->SetView(30, {2, {0.25f, 0.25f}});// the top-left quarter
      source.Prepare();
      Check(source.ShownNow().mView.mZoom == 2 && !source.ShownNow().mSharp, "zoomed at once: the page scaled, not yet drawn sharp");
      const auto scaled = DrawnColor(*gpu, source, 0.75f, 0.75f);
      Check(scaled && Near(*scaled, Colors[0]), "the top-left quarter fills the panel: red where it was blue");
      const auto start = std::chrono::steady_clock::now();
      Check(WaitShown(source, [](const auto& shown) { return shown.mSharp != nullptr; }, 5s), "then the part in view, drawn sharp");
      const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      Check(ms >= 100, std::format("once the view had been still for 150 ms ({:.0f} ms)", ms));
      const auto& sharp = *source.ShownNow().mSharp;
      Check(sharp.mWidth == source.ShownNow().mImage->mWidth && sharp.mHeight == source.ShownNow().mImage->mHeight
          && Near(PixelAt(sharp, 2, 2), Colors[0]) && Near(PixelAt(sharp, sharp.mWidth - 3, sharp.mHeight - 3), Colors[0]),
        "at the panel's own size, all red: just the quarter");
      const auto drawn = DrawnColor(*gpu, source, 0.95f, 0.95f);
      Check(drawn && Near(*drawn, Colors[0]), "and that's what the panel shows");
      zoom->SetHover(30, HoverEdge::Left);
      source.Prepare();
      const auto arrow = DrawnColor(*gpu, source, 0.055f, 0.5f);
      Check(source.ShownNow().mHover == HoverEdge::Left && arrow && ((*arrow >> 16) & 0xFF) < 0xC0,
        std::format("a fingertip at the left edge: a faint arrow there ({})", arrow ? Hex(*arrow) : "none"));
      zoom->SetView(30, {});
      zoom->SetHover(30, HoverEdge::None);
      source.Prepare();
      Check(!source.ShownNow().mView.Zoomed() && !source.ShownNow().mSharp, "zoomed out: the whole page again");
    });

    // ---- M8b: reloads (ADR-048) ----

    // `count` pages, page i in Colors[(i + shift) % 6]
    const auto pdfOf = [](std::size_t count, std::size_t shift) {
      std::vector<PageSpec> specs(count);
      for (std::size_t i = 0; i < count; ++i) {
        specs[i].mColor = Colors[(i + shift) % std::size(Colors)];
      }
      return MakePdf(specs);
    };
    // A page shown, in that colour; a message ever shown meanwhile is noted
    const auto showsPage = [](uint32_t page, uint32_t color, bool& message) {
      return [page, color, &message](const DocumentSource::Shown& shown) {
        if (!shown.mImage) {
          message = true;
          gLastMessage = shown.mMessage;
          return false;
        }
        return shown.mPage == page && Near(PageColor(*shown.mImage), color);
      };
    };

    Scenario("M8b: a PDF rewritten in place is shown again on its page, never a message between (DOC-1, ADR-048)", [&] {
      const auto path = root / L"Checklist.pdf";
      WriteBytes(path, pdfOf(5, 0));
      DocumentSource source {*gpu, {.mPath = path, .mName = L"Checklist", .mPanelID = 20, .mView = {3, 630}}, [] {}};
      bool message = false;
      if (!Check(WaitShown(source, [](const auto& shown) { return shown.mImage && shown.mPage == 3; }, 20s), "page 4 shown")) {
        return;
      }
      const auto opened = source.Status().mLayout;
      const auto start = std::chrono::steady_clock::now();
      WriteBytes(path, pdfOf(6, 1));
      Check(WaitShown(source, showsPage(3, Colors[4], message), 10s), "rewritten: page 4 again, in its new colour");
      const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      Check(!message, "never a message in between: the old page stayed up until the new one was drawn");
      Check(ms < 2000, std::format("seen and shown in {:.0f} ms (a change waits 250 ms for more)", ms));
      const auto status = source.Status();
      Check(status.mState == DocumentState::Ready && status.mPageCount == 6 && status.mPage == 3 && status.mLayout == opened + 1,
        std::format("the board: 6 pages, page 4, reloaded once ({} pages, page {}, layout {} after {})", status.mPageCount,
          status.mPage + 1, status.mLayout, opened));
      Check(source.StatsText().find("reloaded 1 time") != std::string::npos, "the stats line counts the reload: " + source.StatsText());

      WriteBytes(path, pdfOf(2, 2));
      message = false;
      Check(WaitShown(source, showsPage(1, Colors[3], message), 10s), "rewritten shorter: its last page, page 2");
      Check(!message && source.Status().mPage == 1, "no message, and the board says page 2: the host follows it there");

      // A burst of writes, 20 ms apart: covered by one reload, or two if
      // the last came in during the first (DOC-4)
      const auto before = source.Status().mLayout;
      for (int i = 0; i < 10; ++i) {
        WriteBytes(path, pdfOf(4, static_cast<std::size_t>(i)));
        std::this_thread::sleep_for(20ms);
      }
      std::this_thread::sleep_for(1500ms);
      const auto reloads = source.Status().mLayout - before;
      Check(reloads >= 1 && reloads <= 2, std::format("ten writes in 200 ms: {} reload{}", reloads, reloads == 1 ? "" : "s"));
      Check(WaitShown(source, showsPage(1, Colors[(1 + 9) % std::size(Colors)], message), 10s), "the last write's page 2 shown");
    });

    Scenario("M8b: a folder keeps the page by its file: one added before it, then its file removed (DOC-1, DOC-4)", [&] {
      const auto folder = root / L"Charts";
      fs::create_directories(folder);
      WriteBytes(folder / L"b.pdf", pdfOf(3, 0));
      WriteBytes(folder / L"c.pdf", pdfOf(2, 3));// pages 4 and 5: Colors[3], Colors[4]
      WriteBytes(folder / L"d.pdf", pdfOf(1, 5));// page 6: Colors[5]
      DocumentSource source {*gpu, {.mPath = folder, .mName = L"Charts", .mPanelID = 21, .mView = {4, 630}}, [] {}};
      bool message = false;
      if (!Check(WaitShown(source, showsPage(4, Colors[4], message), 20s), "page 5 shown: c.pdf's second")) {
        return;
      }
      message = false;// "Opening..." came first
      auto status = source.Status();
      Check(status.mFile == L"c.pdf" && status.mFilePage == 1, "its identity on the board: c.pdf, its page 2");
      const auto drawnImage = source.ShownNow().mImage;
      const auto drawn = source.PagesDrawn();

      WriteBytes(folder / L"a.pdf", pdfOf(2, 0));
      Check(WaitShown(source, [](const auto& shown) { return shown.mPage == 6; }, 10s), "a.pdf added: now page 7, the same page");
      Check(!message && source.ShownNow().mImage == drawnImage,
        "unchanged files stay drawn: the very same image, under its new number, no message");
      status = source.Status();
      Check(status.mPageCount == 8 && status.mPage == 6 && status.mFile == L"c.pdf" && status.mFilePage == 1,
        std::format("the board: 8 pages, page 7, still c.pdf's page 2 ({} pages, page {})", status.mPageCount, status.mPage + 1));
      std::printf("    pages drawn across the reload: %llu (the one in view wasn't drawn again)\n",
        static_cast<unsigned long long>(source.PagesDrawn() - drawn));

      // Opened again with the saved identity: it comes first
      {
        DocumentSource again {*gpu, {.mPath = folder, .mName = L"Charts", .mPanelID = 22, .mView = {0, 630}, .mStartKey = {L"c.pdf", 1}},
          [] {}};
        Check(WaitShown(again, showsPage(6, Colors[4], message), 20s), "a saved c.pdf page 2 opens on page 7, whatever page says");
        DocumentSource gone {*gpu, {.mPath = folder, .mName = L"Charts", .mPanelID = 23, .mView = {0, 630}, .mStartKey = {L"bb.pdf", 0}},
          [] {}};
        Check(WaitShown(gone, showsPage(5, Colors[3], message), 20s), "a saved file that's gone: the first page of the one after it");
      }

      message = false;// the two opened again said "Opening..." first
      fs::remove(folder / L"c.pdf");
      Check(WaitShown(source, showsPage(5, Colors[5], message), 10s), "c.pdf removed: the first page of d.pdf, the file after it");
      Check(!message, message ? "a message in between: " + StringUtil::Narrow(gLastMessage) : "no message in between");
    });

    Scenario("M8b: a file held without sharing: the old page stays up, then the new one; after about 5 s it's said (DOC-5)", [&] {
      const auto path = root / L"Held.pdf";
      WriteBytes(path, pdfOf(3, 0));
      DocumentSource source {*gpu, {.mPath = path, .mName = L"Held", .mPanelID = 24, .mView = {1, 630}}, [] {}};
      bool message = false;
      if (!Check(WaitShown(source, showsPage(1, Colors[1], message), 20s), "page 2 shown")) {
        return;
      }
      message = false;// "Opening..." came first
      WriteBytes(path, pdfOf(3, 2));
      winrt::file_handle held {CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
      Check(static_cast<bool>(held), "rewritten, then held by a program that shares nothing");
      std::this_thread::sleep_for(1500ms);
      source.Prepare();
      Check(source.ShownNow().mImage && Near(PageColor(*source.ShownNow().mImage), Colors[1]),
        "1.5 s later: the old page still up, no message");
      held.close();
      Check(WaitShown(source, showsPage(1, Colors[3], message), 3s), "let go: the new page 2 within a moment");
      Check(!message, "no message all along");

      WriteBytes(path, pdfOf(3, 4));
      held.attach(CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
      Check(static_cast<bool>(held), std::format("rewritten again, and held again (error {})", held ? 0 : GetLastError()));
      const auto start = std::chrono::steady_clock::now();
      const bool said = WaitShown(source, [](const auto& shown) { return shown.mMessage.find(L"Another program has it open") != std::wstring::npos; }, 10s);
      const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      const auto heldStatus = source.Status();
      Check(said && seconds >= 4.5, std::format("held on: said after {:.1f} s (about 5){}", seconds,
        said ? "" : std::format("; the board: state {}, layout {}, '{}'", static_cast<int>(heldStatus.mState), heldStatus.mLayout, heldStatus.mProblem)));
      held.close();
      const auto now = TimeUtil::Now();
      for (int second = 0; second < RetrySeconds; ++second) {
        source.Maintain(now);
      }
      Check(WaitShown(source, showsPage(1, Colors[5], message), 10s), "let go, the 5 s retry shows the new page");
    });

    Scenario("M8b: a deleted file coming back is seen at once, well within the 5 s retry (DOC-5)", [&] {
      const auto path = root / L"Comes back.pdf";
      WriteBytes(path, pdfOf(2, 0));
      DocumentSource source {*gpu, {.mPath = path, .mName = L"Comes back", .mPanelID = 25, .mView = {1, 630}}, [] {}};
      bool message = false;
      if (!Check(WaitShown(source, showsPage(1, Colors[1], message), 20s), "page 2 shown")) {
        return;
      }
      fs::remove(path);
      const auto start = std::chrono::steady_clock::now();
      const bool said = WaitShown(source, [](const auto& shown) { return shown.mMessage.find(L"Can't find it") != std::wstring::npos; }, 10s);
      const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      Check(said && seconds >= 4.5, std::format("deleted: the old page stays up, and it's said after {:.1f} s", seconds));
      const auto back = std::chrono::steady_clock::now();
      WriteBytes(path, pdfOf(2, 2));
      Check(WaitShown(source, showsPage(1, Colors[3], message), 3s), "back: shown again, with no retry asked for");
      const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - back).count();
      Check(ms < 2000, std::format("in {:.0f} ms: seen by the watch, not the 5 s retry", ms));
    });

    Scenario("M8b: page counts are remembered, so a reopen counts nothing (DOC-12)", [&] {
      ForgetPageCounts();
      const auto first = Document::Open(manual, canceller);
      const auto second = Document::Open(manual, canceller);
      if (!Check(first && second, "opened twice")) {
        return;
      }
      Check((*first)->Stats().mCounted == 1 && (*first)->Stats().mRemembered == 0, "the first open counts the PDF");
      Check((*second)->Stats().mCounted == 0 && (*second)->Stats().mRemembered == 1 && (*second)->PageCount() == 300,
        "the second remembers its 300 pages");
      const auto folder = root / L"Charts";
      const auto listed = Document::Open(folder, canceller);
      const auto again = Document::Open(folder, canceller);
      if (Check(listed && again, "a folder opened twice")) {
        Check((*again)->Stats().mCounted == 0 && (*again)->Stats().mRemembered == (*again)->Files().size(),
          std::format("the second time, all {} files remembered", (*again)->Files().size()));
        Check((*again)->KeyOf(0) == PageKey {L"a.pdf", 0} && (*again)->PageFor({L"b.pdf", 2}) == 4
            && (*again)->PageFor({L"b.pdf", 99}) == 4 && (*again)->PageFor({L"zz.pdf", 0}) == (*again)->PageCount() - 1,
          "identities: a.pdf's first page is page 1; b.pdf's third is page 5, and past its end too; after the last file, the last page");
      }
      const auto single = Document::Open(manual, canceller);
      Check(single && (*single)->KeyOf(41) == PageKey {{}, 41} && (*single)->PageFor({{}, 999}) == 299,
        "a single file: a page is known by its number alone, kept within the document");
      // Changed: counted again
      std::this_thread::sleep_for(20ms);
      WriteBytes(manual, MakePdf(std::array {PageSpec {}, PageSpec {}}));
      const auto changed = Document::Open(manual, canceller);
      Check(changed && (*changed)->Stats().mCounted == 1 && (*changed)->PageCount() == 2, "rewritten: counted again, 2 pages");
    });

    Scenario("M8b: removing panels while their watches wait, and while files change (DOC-6, DOC-11)", [&] {
      const auto folder = root / L"Busy";
      fs::create_directories(folder);
      WriteBytes(folder / L"one.pdf", pdfOf(2, 0));
      const auto start = std::chrono::steady_clock::now();
      for (int i = 0; i < 20; ++i) {
        DocumentSource source {*gpu, {.mPath = folder, .mName = L"Busy", .mPanelID = 26, .mView = {0, 256}}, [] {}};
        WriteBytes(folder / std::format(L"page{}.pdf", i), pdfOf(1, static_cast<std::size_t>(i)));
        std::this_thread::sleep_for(std::chrono::milliseconds(5 * (i % 4)));
      }
      const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      Check(ms < 10'000, std::format("20 made and removed, mid-change, in {:.0f} ms: no crash, no wait", ms));
    });
  }

  if (gSkipped > 0) {
    std::printf("\n%d skipped\n", gSkipped);
  }
  return Finish();
}
