// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams in the real host (ADR-053): two copies of the program on this PC,
// each a test instance with a private data folder, linked beforehand (each
// one's key made here, the link written into both settings), over loopback
// on a port of their own:
// - the sending copy has only a sending panel, so it runs in lite mode, and
//   the receiving copy doesn't (SM-9);
// - the sending copy finds the receiving one and connects by itself, sends
//   a click-target window's picture, and the receiving copy decodes it;
// - the link's news reaches the sending copy's settings through its UI
//   thread: the receiving panel's name, and the address that answered;
// - the receiving copy's stream window (decided 2026-12-22) shows the
//   stream, and a click in it lands on the sending side's real window;
// - the receiving copy starts again while another program holds its first
//   port, as a receiving PC did after a restart (round 32, 2026-12-25): it
//   listens on the next port, says who held the first, and the sending
//   copy finds it again by itself (ADR-054, SM-14).
// The service-level details (pairing, unlinking, sync numbers) are
// streams-test's; this is the host's wiring.
//
//   streams-host-test <host exe> <click-target exe>

#include "check.hpp"

#include <OpenDesktopVR/FileUtil.hpp>
#include <OpenDesktopVR/JsonUtil.hpp>
#include <OpenDesktopVR/ProcessUtil.hpp>
#include <OpenDesktopVR/StreamCrypto.hpp>
#include <OpenDesktopVR/StreamKeys.hpp>
#include <OpenDesktopVR/StreamLink.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <Windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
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
    std::this_thread::sleep_for(100ms);
  }
  return done();
}

bool Logged(const fs::path& data, const std::string& text) {
  return HostLog(data).find(text) != std::string::npos;
}

// How often a line is in the log: host.log runs on across starts
std::size_t Count(const fs::path& data, const std::string& text) {
  const auto log = HostLog(data);
  std::size_t count = 0;
  for (auto at = log.find(text); at != std::string::npos; at = log.find(text, at + 1)) {
    ++count;
  }
  return count;
}

// The first panel's "stream" object in the data folder's profile
std::optional<JsonUtil::Json> SavedStream(const fs::path& data) {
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
    if (!panels.empty() && panels[0].contains("stream")) {
      return panels[0]["stream"];
    }
  }
  return std::nullopt;
}

// A click-target window in its own process, animated so it keeps sending
struct Target {
  PROCESS_INFORMATION mInfo {};
  Target(const fs::path& exe, const fs::path& log) {
    std::wstring command = std::format(L"\"{}\" \"{}\" 0 30", exe.wstring(), log.wstring());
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

struct Host {
  PROCESS_INFORMATION mInfo {};
  bool Start(const fs::path& exe, const fs::path& data, const std::wstring& instance, uint16_t port, const wchar_t* extra, int exitAfter) {
    SetEnvironmentVariableW(L"OPENDESKTOPVR_DATA_FOLDER", data.c_str());
    SetEnvironmentVariableW(L"OPENDESKTOPVR_INSTANCE", instance.c_str());
    SetEnvironmentVariableW(L"OPENDESKTOPVR_STREAMS_PORT", std::to_wstring(port).c_str());
    std::wstring command = std::format(L"\"{}\" --no-register --exit-after {}{}", exe.wstring(), exitAfter, extra);
    STARTUPINFOW startup {sizeof(startup)};
    return CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &mInfo) != FALSE;
  }
  bool Exited(DWORD ms) {
    if (!mInfo.hProcess) {
      return true;
    }
    const bool exited = WaitForSingleObject(mInfo.hProcess, ms) == WAIT_OBJECT_0;
    if (!exited) {
      TerminateProcess(mInfo.hProcess, 1);
      // Gone for good (its ports and its single-instance lock let go) before
      // anything starts again
      WaitForSingleObject(mInfo.hProcess, 10'000);
    }
    CloseHandle(mInfo.hProcess);
    CloseHandle(mInfo.hThread);
    mInfo = {};
    return exited;
  }
  ~Host() {
    Exited(0);
  }
};

void WriteSettings(const fs::path& data, const JsonUtil::Json& panel) {
  // Version 1's form: the host moves it into a profile
  JsonUtil::Json settings {{"schemaVersion", 1}, {"panels", JsonUtil::Json::array({panel})}, {"layer", {{"enabled", true}}}};
  std::ofstream {data / L"settings.json", std::ios::binary} << settings.dump(1);
}

void PrintStreamLines(const char* who, const fs::path& data) {
  std::printf("  %s:\n", who);
  const auto log = HostLog(data);
  for (const char* topic: {"Streams:", "Lite mode", "Stream window:"}) {
    for (auto at = log.find(topic); at != std::string::npos; at = log.find(topic, at + 1)) {
      std::printf("    %s\n", log.substr(at, log.find('\n', at) - at).c_str());
    }
  }
}

// A top-level window of a process, by its class or its title
HWND WindowOfProcess(DWORD process, const wchar_t* className, const wchar_t* title) {
  struct Search {
    DWORD mProcess;
    const wchar_t* mClass;
    const wchar_t* mTitle;
    HWND mFound;
  } search {process, className, title, nullptr};
  EnumWindows([](HWND window, LPARAM parameter) -> BOOL {
    auto& search = *reinterpret_cast<Search*>(parameter);
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    wchar_t text[128] {};
    if (owner != search.mProcess || !IsWindowVisible(window)) {
      return TRUE;
    }
    if (search.mClass) {
      GetClassNameW(window, text, static_cast<int>(std::size(text)));
      if (std::wstring_view {text} != search.mClass) {
        return TRUE;
      }
    }
    if (search.mTitle) {
      GetWindowTextW(window, text, static_cast<int>(std::size(text)));
      if (std::wstring_view {text} != search.mTitle) {
        return TRUE;
      }
    }
    search.mFound = window;
    return FALSE;
  }, reinterpret_cast<LPARAM>(&search));
  return search.mFound;
}

// A window's inside as Windows composes it (PW_RENDERFULLCONTENT: flip-model
// swap chains too), top-down BGRA; saved as a .bmp too when `save` is set
std::vector<uint8_t> CaptureClient(HWND window, int& width, int& height, const fs::path& save) {
  RECT client {};
  GetClientRect(window, &client);
  width = client.right;
  height = client.bottom;
  std::vector<uint8_t> pixels;
  if (width <= 0 || height <= 0) {
    return pixels;
  }
  const HDC screen = GetDC(nullptr);
  const HDC memory = CreateCompatibleDC(screen);
  BITMAPINFO info {};
  info.bmiHeader = {sizeof(BITMAPINFOHEADER), width, -height, 1, 32, BI_RGB};
  void* bits = nullptr;
  const HBITMAP bitmap = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
  const auto old = SelectObject(memory, bitmap);
  if (PrintWindow(window, memory, PW_CLIENTONLY | PW_RENDERFULLCONTENT)) {
    pixels.assign(static_cast<uint8_t*>(bits), static_cast<uint8_t*>(bits) + static_cast<std::size_t>(width) * height * 4);
  }
  SelectObject(memory, old);
  DeleteObject(bitmap);
  DeleteDC(memory);
  ReleaseDC(nullptr, screen);
  if (!save.empty() && !pixels.empty()) {
    BITMAPFILEHEADER file {};
    file.bfType = 0x4D42;
    file.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    file.bfSize = static_cast<DWORD>(file.bfOffBits + pixels.size());
    std::ofstream out {save, std::ios::binary};
    out.write(reinterpret_cast<const char*>(&file), sizeof(file));
    out.write(reinterpret_cast<const char*>(&info.bmiHeader), sizeof(info.bmiHeader));
    out.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
  }
  return pixels;
}

}// namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("Usage: streams-host-test <host exe> <click-target exe>\n");
    return 2;
  }
  const fs::path exe = fs::absolute(argv[1]);
  const fs::path targetExe = fs::absolute(argv[2]);
  TempFolder temp;
  const fs::path desk = fs::path {temp.Path()} / L"desk";  // receives: the PC with the headset
  const fs::path laptop = fs::path {temp.Path()} / L"laptop";// sends
  fs::create_directories(desk);
  fs::create_directories(laptop);

  // Linked beforehand, as pairing would leave them (pairing itself is streams-test's)
  bool created = false;
  const auto deskKey = Streams::LoadOrCreateMachineKey(desk / L"streams-key.bin", created);
  const auto laptopKey = Streams::LoadOrCreateMachineKey(laptop / L"streams-key.bin", created);
  if (!Check(deskKey && laptopKey, "each copy's key made")) {
    return Finish();
  }
  const auto link = Streams::LinkIdText(Streams::NewLinkId());
  const auto hex = [](const Streams::Key32& key) { return Streams::Crypto::ToHex(key); };
  WriteSettings(desk,
    {{"id", "00000000000000f1"}, {"name", "Shows"}, {"kind", "stream"},
      {"stream", {{"role", "receiving"}, {"link", link}, {"peerKey", hex(laptopKey->mPublic)}, {"peerName", "Test laptop"}}},
      {"position", {0.0, 0.0, -0.7}}, {"widthMeters", 0.45}, {"enabled", true}});
  WriteSettings(laptop,
    {{"id", "00000000000000f2"}, {"name", "Stream"}, {"kind", "stream"},
      {"window", {{"executable", ""}, {"class", ""}, {"title", "Click Target (animated)"}, {"titleMode", "exact"}}},
      {"stream", {{"role", "sending"}, {"link", link}, {"peerKey", hex(deskKey->mPublic)}, {"peerName", "Test desk"}}},
      {"position", {0.0, 0.0, -0.7}}, {"widthMeters", 0.45}, {"enabled", true}});

  Target target {targetExe, fs::path {temp.Path()} / L"target.log"};
  // Ten ports of its own, below Windows' dynamic range as the real ones are
  const auto port = static_cast<uint16_t>(40000 + (GetCurrentProcessId() % 500) * 10);
  Host receiving;
  Host sending;
  const auto id = GetCurrentProcessId();
  if (!Check(receiving.Start(exe, desk, std::format(L"streams-desk-{}", id), port, L" --warp --test-stream-window 241", 60),
        "the receiving copy started")
      || !Check(sending.Start(exe, laptop, std::format(L"streams-laptop-{}", id), port, L"", 100), "the sending copy started")) {
    return Finish();
  }

  Scenario("Lite mode follows the panels: the sending-only copy runs light, the other doesn't (SM-9)", [&] {
    Check(WaitFor(15s, [&] { return Logged(laptop, "Lite mode: this computer only sends streams"); }),
      "the sending copy: lite mode");
    Check(WaitFor(15s, [&] { return Logged(desk, "Streams: this computer's key"); }), "the receiving copy's streams started");
    Check(!Logged(desk, "Lite mode"), "the receiving copy: full");
  });

  Scenario("The link comes up by itself, and the window's picture arrives (SM-14)", [&] {
    Check(WaitFor(30s, [&] { return Logged(laptop, "Streams: linked to 'Test desk'"); }), "the sending copy connected by itself");
    Check(WaitFor(10s, [&] { return Logged(desk, "is streaming to panel 00000000000000f1"); }), "the receiving copy took the session");
    Check(WaitFor(15s, [&] { return Logged(laptop, "Streams: sending "); }), "the window is being sent");
    Check(WaitFor(15s, [&] { return Logged(desk, "Streams: decoding "); }), "and decoded on the receiving side");
  });

  Scenario("The link's news reaches the sending copy's settings, through its UI thread", [&] {
    const bool named = WaitFor(15s, [&] {
      const auto stream = SavedStream(laptop);
      return stream && JsonUtil::GetOr<std::string>(*stream, "receiverPanelName", "") == "Shows"
        && !JsonUtil::GetOr<std::string>(*stream, "peerAddress", "").empty();
    });
    const auto stream = SavedStream(laptop);
    Check(named, "saved: the receiving panel's name and the address that answered (" + (stream ? stream->dump() : std::string {"nothing"}) + ")");
  });

  Scenario("The stream in a window on the desktop: shown, and a click in it reaches the sending side's window", [&] {
    Check(WaitFor(5s, [&] { return Logged(desk, "Stream window: 'Shows' opened"); }), "the receiving copy opened the stream window");
    Check(WaitFor(15s, [&] { return Logged(desk, "Stream window: 'Shows' shows the stream ("); }), "it shows the stream");
    const HWND window = WindowOfProcess(receiving.mInfo.dwProcessId, L"OpenDesktopVR.StreamWindow", nullptr);
    const HWND clickTarget = WindowOfProcess(target.mInfo.dwProcessId, nullptr, L"Click Target (animated)");
    if (!Check(window && clickTarget, "the stream window and the sending side's window are found")) {
      return;
    }
    wchar_t title[128] {};
    GetWindowTextW(window, title, static_cast<int>(std::size(title)));
    Check(std::wstring_view {title} == L"Shows - Open Desktop VR", "titled with the panel's name");
    // Side by side, so the click on the sending side's window isn't covered
    // (its injection clicks only where that window is on top)
    MONITORINFO monitor {sizeof(monitor)};
    GetMonitorInfoW(MonitorFromWindow(clickTarget, MONITOR_DEFAULTTOPRIMARY), &monitor);
    const auto& work = monitor.rcWork;
    RECT targetRect {};
    GetWindowRect(clickTarget, &targetRect);
    const int targetWidth = targetRect.right - targetRect.left;
    if (work.right - work.left < targetWidth + 500) {
      std::printf("  (the screen is too narrow to put them side by side: the click isn't checked)\n");
      return;
    }
    SetWindowPos(clickTarget, HWND_TOPMOST, work.left, work.top, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(window, nullptr, work.left + targetWidth + 20, work.top, 480, 360, SWP_NOZORDER | SWP_NOACTIVATE);
    std::this_thread::sleep_for(1500ms);// redrawn at its new size
    // The picture really drawn: its middle isn't the black of the bars
    // (STREAMS_HOST_TEST_SHOT=<file.bmp> keeps what was captured, to look at)
    int width = 0;
    int height = 0;
    const auto shot = CaptureClient(window, width, height,
      StringUtil::Widen(ProcessUtil::GetEnvironment("STREAMS_HOST_TEST_SHOT").value_or("")));
    if (Check(!shot.empty(), std::format("the window's inside captured ({}x{})", width, height))) {
      const auto* middle = &shot[(static_cast<std::size_t>(height / 2) * width + width / 2) * 4];
      const int brightness = middle[0] + middle[1] + middle[2];
      Check(brightness > 60, std::format("the stream is drawn in it: its middle isn't black (B {} G {} R {})", middle[0], middle[1], middle[2]));
    }
    const auto before = FileUtil::ReadAll(fs::path {temp.Path()} / L"target.log").value_or("");
    RECT client {};
    GetClientRect(window, &client);
    const LPARAM middle = MAKELPARAM(client.right / 2, client.bottom / 2);
    PostMessageW(window, WM_MOUSEMOVE, 0, middle);
    PostMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, middle);
    PostMessageW(window, WM_LBUTTONUP, 0, middle);
    std::string added;
    const bool clicked = WaitFor(10s, [&] {
      const auto now = FileUtil::ReadAll(fs::path {temp.Path()} / L"target.log").value_or("");
      added = now.size() > before.size() ? now.substr(before.size()) : std::string {};
      return added.find("DOWN") != std::string::npos && added.find("UP") != std::string::npos;
    });
    int x = -1;
    int y = -1;
    if (const auto down = added.find("DOWN "); down != std::string::npos) {
      sscanf_s(added.c_str() + down, "DOWN %d %d", &x, &y);
    }
    RECT inside {};
    GetClientRect(clickTarget, &inside);
    Check(clicked && std::abs(x - inside.right / 2) <= 6 && std::abs(y - inside.bottom / 2) <= 6,
      std::format("the click landed in the middle of the sending side's window ({}, {}; its middle {}, {})", x, y, inside.right / 2,
        inside.bottom / 2));
    SetWindowPos(clickTarget, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    PostMessageW(window, WM_CLOSE, 0, 0);
    Check(WaitFor(5s, [&] { return Logged(desk, "Stream window: 'Shows' closed"); }), "closed, on its own thread");
  });

  Scenario("The receiving copy starts again with its first port taken: the link comes back by itself (ADR-054, SM-14)", [&] {
    const auto linked = Count(laptop, "Streams: linked to 'Test desk'");
    const auto took = Count(desk, "is streaming to panel 00000000000000f1");
    const auto decoding = Count(desk, "Streams: decoding ");
    receiving.Exited(0);// ended at once, as a crash or a power cut would
    // Another program got the first port meanwhile
    Streams::Winsock winsock;
    int error = 0;
    auto held = Streams::Listen(Streams::Loopback(), port, error);
    Check(held.Valid(), "something else holds the first port");
    if (!Check(receiving.Start(exe, desk, std::format(L"streams-desk-{}", id), port, L" --warp", 40), "the receiving copy started again")) {
      return;
    }
    Check(WaitFor(15s, [&] { return Logged(desk, std::format("waiting for sending computers on port {} (", port + 1)); }),
      "it listens on the next port");
    Check(Logged(desk, "streams-host-test.exe (process "), "and its log names the program holding the first");
    Check(WaitFor(30s, [&] { return Count(laptop, "Streams: linked to 'Test desk'") > linked; }), "the sending copy found it again by itself");
    Check(WaitFor(15s, [&] { return Count(desk, "is streaming to panel 00000000000000f1") > took; }), "the receiving copy took the session");
    Check(WaitFor(15s, [&] { return Count(desk, "Streams: decoding ") > decoding; }), "and decodes its pictures again");
  });

  Check(sending.Exited(105'000), "the sending copy exited by itself");
  Check(receiving.Exited(45'000), "the receiving copy exited by itself");
  PrintStreamLines("The sending copy's log", laptop);
  PrintStreamLines("The receiving copy's log", desk);
  if (Testing::gFailures > 0) {
    std::printf("\nThe sending copy's log:\n%s\n\nThe receiving copy's log:\n%s\n", HostLog(laptop).c_str(), HostLog(desk).c_str());
  }
  return Finish();
}
