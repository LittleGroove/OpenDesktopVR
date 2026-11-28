// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// The real host keeping a folder panel's page by its identity (M8b,
// ADR-048, DOC-1), in a private data folder (OPENDESKTOPVR_DATA_FOLDER), so
// no real settings are touched:
// - started with a stale page number and a saved identity (c.pdf, its page
//   2), it opens on that page and saves the page's number;
// - a file added before it while the host runs: the panel stays on c.pdf's
//   page 2, and the new number is saved.
// That's the path from a source's report to settings: the status board,
// the tray window's message, the panel manager, the debounced save.
//
//   document-host-test <host exe>

#include "check.hpp"
#include "make-pdf.hpp"

#include <OpenDesktopVR/FileUtil.hpp>
#include <OpenDesktopVR/JsonUtil.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <Windows.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace OpenDesktopVR;
using namespace OpenDesktopVR::Testing;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

std::string HostLog(const fs::path& data) {
  return FileUtil::ReadAll(data / L"logs" / L"host.log").value_or("");
}

template <class Done>
bool WaitFor(std::chrono::milliseconds limit, Done&& done) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < end) {
    if (done()) {
      return true;
    }
    std::this_thread::sleep_for(50ms);
  }
  return done();
}

// The first panel's "document" object in the profile's file
std::optional<JsonUtil::Json> SavedDocument(const fs::path& data) {
  std::error_code error;
  for (const auto& entry: fs::directory_iterator(data / L"profiles", error)) {
    if (entry.path().extension() != L".json") {
      continue;
    }
    const auto text = FileUtil::ReadAll(entry.path());
    const auto profile = text ? JsonUtil::Parse(*text) : std::nullopt;
    if (!profile) {
      continue;
    }
    const auto panels = JsonUtil::GetOr<JsonUtil::Json>(*profile, "panels", JsonUtil::Json::array());
    if (!panels.empty() && panels[0].contains("document")) {
      return panels[0]["document"];
    }
  }
  return std::nullopt;
}

std::string Describe(const std::optional<JsonUtil::Json>& document) {
  return document ? document->dump() : std::string {"nothing saved"};
}

bool Saved(const std::optional<JsonUtil::Json>& document, int page, const char* file, int filePage) {
  return document && JsonUtil::GetOr<int>(*document, "page", 0) == page && JsonUtil::GetOr<std::string>(*document, "file", "") == file
    && JsonUtil::GetOr<int>(*document, "filePage", 0) == filePage;
}

}// namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("Usage: document-host-test <host exe>\n");
    return 2;
  }
  const fs::path host = fs::absolute(argv[1]);
  TempFolder dataTemp;
  TempFolder filesTemp;
  const fs::path data {dataTemp.Path()};
  const fs::path folder = fs::path {filesTemp.Path()} / L"Charts";
  fs::create_directories(folder);
  WriteBytes(folder / L"b.pdf", MakePdf(3));
  WriteBytes(folder / L"c.pdf", MakePdf(2));

  // Version 1's form (the host moves it into a profile): page 1 is stale,
  // the identity says c.pdf's page 2, which is page 5
  JsonUtil::Json panel {{"id", "00000000000000d1"}, {"name", "Charts"}, {"kind", "document"},
    {"document", {{"path", StringUtil::Narrow(folder.wstring())}, {"page", 1}, {"file", "c.pdf"}, {"filePage", 2}}},
    {"position", {0.0, 0.0, -0.6}}, {"widthMeters", 0.3}, {"enabled", true}};
  JsonUtil::Json settings {{"schemaVersion", 1}, {"panels", JsonUtil::Json::array({panel})}, {"layer", {{"enabled", true}}}};
  std::ofstream {data / L"settings.json", std::ios::binary} << settings.dump(1);

  SetEnvironmentVariableW(L"OPENDESKTOPVR_DATA_FOLDER", data.c_str());
  SetEnvironmentVariableW(L"OPENDESKTOPVR_INSTANCE", std::format(L"document-host-{}", GetCurrentProcessId()).c_str());
  std::wstring command = std::format(L"\"{}\" --no-register --warp --exit-after 10", host.wstring());
  STARTUPINFOW startup {sizeof(startup)};
  PROCESS_INFORMATION process {};
  if (!Check(CreateProcessW(host.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process),
        "the host started")) {
    return Finish();
  }

  Scenario("Started with a stale page and a saved identity: opened on c.pdf's page 2, and page 5 saved (DOC-1)", [&] {
    Check(WaitFor(20s, [&] { return HostLog(data).find("Documents: 'Charts' opened") != std::string::npos; }), "the folder opened");
    const bool saved = WaitFor(10s, [&] { return Saved(SavedDocument(data), 5, "c.pdf", 2); });
    Check(saved, "saved: page 5, c.pdf, its page 2 (" + Describe(SavedDocument(data)) + ")");
  });

  Scenario("A file added before it: the same page, now page 7, saved (DOC-1, DOC-4)", [&] {
    WriteBytes(folder / L"a.pdf", MakePdf(2));
    Check(WaitFor(10s, [&] { return HostLog(data).find("Documents: 'Charts' changed: shown again, 7 pages, on page 7") != std::string::npos; }),
      "the host's log: changed, shown again, 7 pages, on page 7");
    const bool saved = WaitFor(10s, [&] { return Saved(SavedDocument(data), 7, "c.pdf", 2); });
    Check(saved, "saved: page 7, still c.pdf's page 2 (" + Describe(SavedDocument(data)) + ")");
  });

  const bool exited = WaitForSingleObject(process.hProcess, 40'000) == WAIT_OBJECT_0;
  if (!exited) {
    TerminateProcess(process.hProcess, 1);
  }
  Check(exited, "the host exited by itself");
  CloseHandle(process.hProcess);
  CloseHandle(process.hThread);
  if (Testing::gFailures > 0) {
    std::printf("\nThe host's log:\n%s\n", HostLog(data).c_str());
  } else {
    // What a user's log would say
    const auto log = HostLog(data);
    for (auto at = log.find("Documents:"); at != std::string::npos; at = log.find("Documents:", at + 1)) {
      std::printf("    %s\n", log.substr(at, log.find('\n', at) - at).c_str());
    }
  }
  return Finish();
}
