// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// The real host capturing only what someone sees (ADR-049), in a private
// data folder (OPENDESKTOPVR_DATA_FOLDER), with no game running:
// - two window panels, on two click-target windows; the settings window open
//   on the first: only that one's window is captured (its preview), the
//   other isn't even looked for;
// - the settings window closed: that capture pauses about 3 s later.
// That's the path from the settings window's preview to the renderer and
// the window's source.
//
//   capture-host-test <host exe> <click-target exe>

#include "check.hpp"

#include <OpenDesktopVR/FileUtil.hpp>
#include <OpenDesktopVR/JsonUtil.hpp>

#include <Windows.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <thread>

using namespace OpenDesktopVR;
using namespace OpenDesktopVR::Testing;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

fs::path gData;

std::string HostLog() {
  return FileUtil::ReadAll(gData / L"logs" / L"host.log").value_or("");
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

bool Logged(const char* text) {
  return HostLog().find(text) != std::string::npos;
}

// A click-target window in its own process; `extra`: "0 30" animates it
struct Target {
  PROCESS_INFORMATION mInfo {};
  Target(const fs::path& exe, const fs::path& log, const std::wstring& extra) {
    std::wstring command = std::format(L"\"{}\" \"{}\"{}", exe.wstring(), log.wstring(), extra);
    STARTUPINFOW startup {sizeof(startup)};
    CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &mInfo);
    WaitForInputIdle(mInfo.hProcess, 5000);
  }
  ~Target() {
    if (mInfo.hProcess) {
      TerminateProcess(mInfo.hProcess, 0);
      WaitForSingleObject(mInfo.hProcess, 5000);
      CloseHandle(mInfo.hProcess);
      CloseHandle(mInfo.hThread);
    }
  }
};

JsonUtil::Json WindowPanel(const char* id, const char* name, const char* title, double x) {
  return {{"id", id}, {"name", name}, {"kind", "window"},
    {"window", {{"executable", ""}, {"class", ""}, {"title", title}, {"titleMode", "exact"}}},
    {"position", {x, 0.1, -0.7}}, {"widthMeters", 0.4}, {"enabled", true}};
}

// The host's settings window (not another copy's)
HWND SettingsWindowOf(DWORD processID) {
  struct Search {
    DWORD mProcess;
    HWND mFound;
  } search {processID, nullptr};
  EnumWindows([](HWND window, LPARAM parameter) -> BOOL {
    auto& search = *reinterpret_cast<Search*>(parameter);
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    wchar_t name[64] {};
    GetClassNameW(window, name, static_cast<int>(std::size(name)));
    if (owner == search.mProcess && std::wstring_view {name} == L"OpenDesktopVR.Settings" && IsWindowVisible(window)) {
      search.mFound = window;
      return FALSE;
    }
    return TRUE;
  }, reinterpret_cast<LPARAM>(&search));
  return search.mFound;
}

}// namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("Usage: capture-host-test <host exe> <click-target exe>\n");
    return 2;
  }
  const fs::path host = fs::absolute(argv[1]);
  const fs::path targetExe = fs::absolute(argv[2]);
  TempFolder temp;
  gData = fs::path {temp.Path()} / L"data";
  fs::create_directories(gData);
  Target still {targetExe, fs::path {temp.Path()} / L"still.log", L""};
  Target animated {targetExe, fs::path {temp.Path()} / L"animated.log", L" 0 30"};

  // Version 1's form (the host moves it into a profile): the first panel is
  // the one the settings window selects, and previews
  JsonUtil::Json settings {{"schemaVersion", 1},
    {"panels",
      JsonUtil::Json::array({WindowPanel("00000000000000e1", "Still", "Click Target", -0.3),
        WindowPanel("00000000000000e2", "Animated", "Click Target (animated)", 0.3)})},
    {"layer", {{"enabled", true}}}};
  std::ofstream {gData / L"settings.json", std::ios::binary} << settings.dump(1);

  SetEnvironmentVariableW(L"OPENDESKTOPVR_DATA_FOLDER", gData.c_str());
  SetEnvironmentVariableW(L"OPENDESKTOPVR_INSTANCE", std::format(L"capture-host-{}", GetCurrentProcessId()).c_str());
  std::wstring command = std::format(L"\"{}\" --no-register --warp --settings --exit-after 16", host.wstring());
  STARTUPINFOW startup {sizeof(startup)};
  PROCESS_INFORMATION process {};
  if (!Check(CreateProcessW(host.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process),
        "the host started")) {
    return Finish();
  }

  Scenario("The settings window open, no game: only the previewed panel's window is captured (ADR-049)", [&] {
    Check(WaitFor(15s, [] { return Logged("Settings window: previewing panel E1"); }), "the settings window previews the first panel");
    Check(WaitFor(10s, [] { return Logged("Capture: started on 'Click Target' ("); }), "its window is captured, for the preview");
    std::this_thread::sleep_for(4s);
    Check(!Logged("Capture: started on 'Click Target (animated)'"), "the other panel's window isn't captured: nobody sees it");
  });

  Scenario("The settings window closed: its capture pauses about 3 s later (ADR-049)", [&] {
    const HWND window = SettingsWindowOf(process.dwProcessId);
    if (!Check(window != nullptr, "the host's settings window is found")) {
      return;
    }
    PostMessageW(window, WM_CLOSE, 0, 0);
    Check(WaitFor(5s, [] { return Logged("Settings window: no preview"); }), "closed: no preview");
    const auto start = std::chrono::steady_clock::now();
    const bool paused = WaitFor(10s, [] { return Logged("Capture: 'Still' paused (not shown for 3 s)"); });
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    Check(paused && seconds >= 1.5, std::format("its capture paused {:.1f} s later (3 s, checked once a second)", seconds));
    Check(!Logged("Capture: started on 'Click Target (animated)'"), "and the other was never captured");
  });

  const bool exited = WaitForSingleObject(process.hProcess, 40'000) == WAIT_OBJECT_0;
  if (!exited) {
    TerminateProcess(process.hProcess, 1);
  }
  Check(exited, "the host exited by itself");
  CloseHandle(process.hProcess);
  CloseHandle(process.hThread);
  if (Testing::gFailures > 0) {
    std::printf("\nThe host's log:\n%s\n", HostLog().c_str());
  } else {
    const auto log = HostLog();
    for (const char* topic: {"Capture:", "Settings window: "}) {
      for (auto at = log.find(topic); at != std::string::npos; at = log.find(topic, at + 1)) {
        std::printf("    %s\n", log.substr(at, log.find('\n', at) - at).c_str());
      }
    }
  }
  return Finish();
}
