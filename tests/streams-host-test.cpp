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
//   thread: the receiving panel's name, and the address that answered.
// The service-level details (pairing, unlinking, sync numbers) are
// streams-test's; this is the host's wiring.
//
//   streams-host-test <host exe> <click-target exe>

#include "check.hpp"

#include <OpenDesktopVR/FileUtil.hpp>
#include <OpenDesktopVR/JsonUtil.hpp>
#include <OpenDesktopVR/StreamCrypto.hpp>
#include <OpenDesktopVR/StreamKeys.hpp>
#include <OpenDesktopVR/StreamLink.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <Windows.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <thread>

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

bool Logged(const fs::path& data, const char* text) {
  return HostLog(data).find(text) != std::string::npos;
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
  bool Start(const fs::path& exe, const fs::path& data, const std::wstring& instance, uint16_t port, const wchar_t* extra) {
    SetEnvironmentVariableW(L"OPENDESKTOPVR_DATA_FOLDER", data.c_str());
    SetEnvironmentVariableW(L"OPENDESKTOPVR_INSTANCE", instance.c_str());
    SetEnvironmentVariableW(L"OPENDESKTOPVR_STREAMS_PORT", std::to_wstring(port).c_str());
    std::wstring command = std::format(L"\"{}\" --no-register --exit-after 40{}", exe.wstring(), extra);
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
  for (const char* topic: {"Streams:", "Lite mode"}) {
    for (auto at = log.find(topic); at != std::string::npos; at = log.find(topic, at + 1)) {
      std::printf("    %s\n", log.substr(at, log.find('\n', at) - at).c_str());
    }
  }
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
  const auto port = static_cast<uint16_t>(52000 + GetCurrentProcessId() % 2000);
  Host receiving;
  Host sending;
  const auto id = GetCurrentProcessId();
  if (!Check(receiving.Start(exe, desk, std::format(L"streams-desk-{}", id), port, L" --warp"), "the receiving copy started")
      || !Check(sending.Start(exe, laptop, std::format(L"streams-laptop-{}", id), port, L""), "the sending copy started")) {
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

  Check(sending.Exited(45'000), "the sending copy exited by itself");
  Check(receiving.Exited(15'000), "the receiving copy exited by itself");
  PrintStreamLines("The sending copy's log", laptop);
  PrintStreamLines("The receiving copy's log", desk);
  if (Testing::gFailures > 0) {
    std::printf("\nThe sending copy's log:\n%s\n\nThe receiving copy's log:\n%s\n", HostLog(laptop).c_str(), HostLog(desk).c_str());
  }
  return Finish();
}
