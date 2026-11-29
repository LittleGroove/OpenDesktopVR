// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// PDFs written by hand for the document tests (M8): each page filled with
// one colour and a line of text, with the cross-reference table's byte
// offsets, so no file from outside the repository is needed.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace OpenDesktopVR::Testing {

struct PageSpec {
  float mWidth {612};// points, as PDF counts them
  float mHeight {792};
  uint32_t mColor {0xFF0000};// 0xRRGGBB, the whole page
  bool mText {true};
  // Nonzero: the page's top-left quarter in this colour (zoom tests)
  uint32_t mCorner {0};
};

inline std::string MakePdf(std::span<const PageSpec> pages) {
  std::string out = "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n";
  std::vector<std::size_t> offsets;
  const auto object = [&](const std::string& body) {
    offsets.push_back(out.size());
    out += std::format("{} 0 obj\n{}\nendobj\n", offsets.size(), body);
  };
  const auto pageObject = [](std::size_t i) { return 4 + 2 * i; };
  object("<< /Type /Catalog /Pages 2 0 R >>");
  std::string kids;
  for (std::size_t i = 0; i < pages.size(); ++i) {
    kids += std::format("{} 0 R ", pageObject(i));
  }
  object(std::format("<< /Type /Pages /Kids [{}] /Count {} >>", kids, pages.size()));
  object("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
  for (std::size_t i = 0; i < pages.size(); ++i) {
    const auto& page = pages[i];
    object(std::format("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 {:g} {:g}] /Contents {} 0 R "
                       "/Resources << /Font << /F1 3 0 R >> >> >>",
      page.mWidth, page.mHeight, pageObject(i) + 1));
    auto content = std::format("{:.4f} {:.4f} {:.4f} rg 0 0 {:g} {:g} re f", ((page.mColor >> 16) & 0xFF) / 255.0,
      ((page.mColor >> 8) & 0xFF) / 255.0, (page.mColor & 0xFF) / 255.0, page.mWidth, page.mHeight);
    if (page.mCorner != 0) {
      // PDF counts up from the bottom: the top-left quarter starts half way up
      content += std::format("\n{:.4f} {:.4f} {:.4f} rg 0 {:g} {:g} {:g} re f", ((page.mCorner >> 16) & 0xFF) / 255.0,
        ((page.mCorner >> 8) & 0xFF) / 255.0, (page.mCorner & 0xFF) / 255.0, page.mHeight / 2, page.mWidth / 2, page.mHeight / 2);
    }
    if (page.mText) {
      content += std::format("\nBT 0 0 0 rg /F1 18 Tf 36 36 Td (Page {} of {}) Tj ET", i + 1, pages.size());
    }
    object(std::format("<< /Length {} >>\nstream\n{}\nendstream", content.size(), content));
  }
  const auto xref = out.size();
  out += std::format("xref\n0 {}\n0000000000 65535 f \n", offsets.size() + 1);
  for (const auto offset: offsets) {
    out += std::format("{:010} 00000 n \n", offset);
  }
  out += std::format("trailer\n<< /Size {} /Root 1 0 R >>\nstartxref\n{}\n%%EOF\n", offsets.size() + 1, xref);
  return out;
}

// `count` plain pages
inline std::string MakePdf(std::size_t count) {
  return MakePdf(std::vector<PageSpec>(count));
}

inline void WriteBytes(const std::filesystem::path& path, std::string_view bytes) {
  std::ofstream file {path, std::ios::binary | std::ios::trunc};
  file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

}// namespace OpenDesktopVR::Testing
