// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams end to end (ADR-053, doc 16) on this computer's loopback: a
// receiving and a sending stream service in one process, as two computers
// would be. Pairing with the code the receiving panel shows (SM-6), the
// link stored on both sides, a test source's pictures and sound through the
// encoder, the link, the decoder and the audio player, timed to the sound
// (SM-1, SM-12), input back in log-only mode (SM-7), the link coming back
// after the sending side restarts (SM-14), and removing one side leaving the
// other's panel unlinked (SM-13). Sound plays as silence.
// Reconnecting (ADR-054, 2026-12-25): after either side restarts, the
// pictures and the sound come back timed to the new run (SM-17); a receiving
// side whose first port is taken listens on the next, and one with all ten
// taken says so and names who, then listens once one is free; a receiving
// panel that isn't on (another profile, turned off) keeps its link; an
// address typed by hand that no longer answers doesn't stop the search.
// The network report (ADR-055, SM-19): each side's report says what it sees,
// names what holds each streams port (a port only bound too, which Windows'
// tables don't list), finds the other side as a sending computer would, and
// changes nothing.
//
// Needs a GPU encoder and decoder and a sound output: a desktop test.

#include "check.hpp"

#include <OpenDesktopVR/HostPanel.hpp>
#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/NetworkReport.hpp>
#include <OpenDesktopVR/StreamCrypto.hpp>
#include <OpenDesktopVR/StreamService.hpp>
#include <OpenDesktopVR/StreamWindow.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <regex>
#include <thread>

using namespace OpenDesktopVR;
using namespace OpenDesktopVR::Host;
using namespace OpenDesktopVR::Streams;
using namespace OpenDesktopVR::Testing;
using namespace std::chrono_literals;

namespace {

bool WaitFor(const std::function<bool()>& condition, std::chrono::milliseconds timeout) {
  const auto until = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < until) {
    if (condition()) {
      return true;
    }
    std::this_thread::sleep_for(50ms);
  }
  return condition();
}

// One computer: its service and its panels, saved as the UI thread would
struct Computer {
  std::vector<PanelDefinition> mPanels;
  std::unique_ptr<StreamService> mService;

  void Apply() {
    for (const auto& update: mService->TakeUpdates()) {
      for (auto& panel: mPanels) {
        if (panel.mID == update.mPanel) {
          update.mApply(panel);
        }
      }
    }
    mService->SetPanels(mPanels);
  }
  PanelDefinition& Panel() {
    return mPanels.front();
  }
};

StreamService::Options OptionsFor(const std::filesystem::path& keyFile, uint16_t port) {
  StreamService::Options options;
  options.mKeyFile = keyFile;
  options.mPort = port;
  options.mTestInstance = true;
  options.mLogInput = true;
  options.mSilent = true;
  options.mTestSource = true;
  return options;
}

// A UDP port held, as another program might hold it
Socket HoldUdp(uint16_t port) {
  Socket s {socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)};
  BOOL exclusive = TRUE;
  setsockopt(s.Get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
  sockaddr_in local {};
  local.sin_family = AF_INET;
  local.sin_port = htons(port);
  local.sin_addr = Loopback();
  if (bind(s.Get(), reinterpret_cast<sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
    s.Close();
  }
  return s;
}

double NumberAfter(const std::string& text, const char* label) {
  const std::regex pattern(std::string(label) + R"( ([0-9.]+))");
  std::smatch match;
  return std::regex_search(text, match, pattern) ? std::stod(match[1]) : -1;
}

}// namespace

int main() {
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  TempFolder folder;
  const std::filesystem::path root = folder.Path();
  // The services' log, beside the test program: what happened, if a check fails
  wchar_t exe[MAX_PATH] {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  Log::Start({.mFile = std::filesystem::path(exe).replace_extension(L".log"), .mDebuggerOutput = false});
  // Ten ports of its own, below Windows' dynamic range as the real ones are
  const auto port = static_cast<uint16_t>(40000 + (GetCurrentProcessId() % 500) * 10);
  Winsock winsock;

  Scenario("Looking again: soon, then every 5 s, every 15 s after ten minutes (ADR-054)", [] {
    Check(RetryDelay(1, 0s) == 2s && RetryDelay(2, 4s) == 3s && RetryDelay(3, 9s) == 5s && RetryDelay(100, 9min) == 5s,
      "2 s, 3 s, then every 5 s");
    Check(RetryDelay(130, 10min) == 15s, "every 15 s after ten minutes");
  });

  Scenario("A stream window: the picture fitted with bars, and points on it (decided 2026-12-22)", [] {
    const auto wide = FitPicture(1000, 1000, 1920, 1080);
    Check(wide.mLeft == 0 && wide.mWidth == 1000 && wide.mHeight == 563 && wide.mTop == 218,
      std::format("16:9 in a square: full width, bars above and below ({} {} {} {})", wide.mLeft, wide.mTop, wide.mWidth, wide.mHeight));
    const auto tall = FitPicture(1600, 900, 600, 900);
    Check(tall.mTop == 0 && tall.mHeight == 900 && tall.mWidth == 600 && tall.mLeft == 500, "a tall picture: bars at the sides");
    const auto middle = PicturePoint(wide, 499, 499);
    Check(middle && std::abs(middle->first - 0.5f) < 0.002f && std::abs(middle->second - 0.5f) < 0.002f, "the middle is the middle");
    const auto corner = PicturePoint(wide, 0, 218);
    Check(corner && corner->first < 0.001f && corner->second < 0.001f, "the picture's first pixel is its top left");
    Check(!PicturePoint(wide, 500, 100) && !PicturePoint(tall, 100, 450), "on the bars: no point");
    const auto [u, v] = PicturePointClamped(wide, 1200, -40);
    Check(u == 1.0f && v == 0.0f, "a drag past the edge stays on the picture's edge");
    Check(!PicturePoint(FitPicture(0, 0, 1920, 1080), 0, 0) && !PicturePoint(FitPicture(800, 600, 0, 0), 10, 10),
      "a minimized window, or no picture: no point");
  });

  Scenario("netsh's port ranges, read by their numbers in any language (ADR-055)", [] {
    const auto english = ParseExcludedRanges(
      "\r\nProtocol tcp Port Exclusion Ranges\r\n\r\nStart Port    End Port\r\n----------    --------\r\n"
      "      5357        5357\r\n     50000       50059     *\r\n\r\n* - Administered port exclusions.\r\n");
    Check(english.size() == 2 && english[0].mFirst == 5357 && english[0].mLast == 5357 && english[1].mFirst == 50000
            && english[1].mLast == 50059,
      std::format("English: two ranges ({})", english.size()));
    const auto german = ParseExcludedRanges("Protokoll tcp Portausschlussbereiche\r\n\r\nStartport    Endport\r\n"
                                            "----------    --------\r\n     45100       45199\r\n");
    Check(german.size() == 1 && german[0].mFirst == 45100 && german[0].mLast == 45199, "another language: the same");
    Check(ParseExcludedRanges("Protocol udp Port Exclusion Ranges\r\n\r\nStart Port    End Port\r\n").empty(), "none: none");
    const auto dynamic = ParseDynamicRange("Protocol tcp Dynamic Port Range\r\n---------------------------------\r\n"
                                           "Start Port      : 49152\r\nNumber of Ports : 16384\r\n");
    Check(dynamic && dynamic->mFirst == 49152 && dynamic->mLast == 65535, "the dynamic range: 49152-65535");
    Check(!ParseDynamicRange("The requested operation requires elevation.") && !ParseDynamicRange("Start Port : 60000\r\nNumber of Ports : 9000"),
      "nothing, or past 65535: not a range");
  });

  Computer receiving;
  receiving.mService = std::make_unique<StreamService>(OptionsFor(root / "receiving-key.bin", port));
  auto shows = NewStreamPanel(0);
  shows.mName = L"Shows";
  shows.mStream.mRole = StreamRole::Receiving;
  receiving.mPanels = {shows};
  receiving.mService->SetPanels(receiving.mPanels);

  Computer sending;
  sending.mService = std::make_unique<StreamService>(OptionsFor(root / "sending-key.bin", port));
  auto browser = NewStreamPanel(0);
  browser.mStream.mRole = StreamRole::Sending;
  sending.mPanels = {browser};
  sending.mService->SetPanels(sending.mPanels);

  Scenario("Pairing with the receiving panel's code links both sides (SM-6)", [&] {
    Check(receiving.mService->Ready() && sending.mService->Ready(), "both have a key");
    const auto code = receiving.mService->PairingCode(receiving.Panel().mID);
    Check(code && code->size() == 6, "the receiving panel shows a 6-digit code");
    Check(receiving.mService->Describe(receiving.Panel().mID).find(L"type") != std::wstring::npos, "and says what to do with it");
    const std::string wrong = *code == "000000" ? "000001" : "000000";
    sending.mService->Pair(sending.Panel().mID, wrong);
    WaitFor([&] { return !sending.mService->PairingRunning(sending.Panel().mID); }, 10s);
    Check(sending.mService->PairState(sending.Panel().mID).find(L"didn't match") != std::wstring::npos,
      "a wrong code says so: " + StringUtil::Narrow(sending.mService->PairState(sending.Panel().mID)));
    sending.mService->Pair(sending.Panel().mID, *code);
    WaitFor([&] { return !sending.mService->PairingRunning(sending.Panel().mID); }, 10s);
    Check(sending.mService->PairState(sending.Panel().mID).find(L"Linked") != std::wstring::npos,
      "the right code links: " + StringUtil::Narrow(sending.mService->PairState(sending.Panel().mID)));
    sending.Apply();
    receiving.Apply();
    Check(sending.Panel().mStream.mLink.size() == 32 && sending.Panel().mStream.mLink == receiving.Panel().mStream.mLink,
      "both panels hold the same link");
    Check(sending.Panel().mStream.mReceiverPanelName == L"Shows", "the sending side has the receiving panel's name");
    Check(!sending.Panel().mStream.mPeerKey.empty() && !receiving.Panel().mStream.mPeerKey.empty()
            && sending.Panel().mStream.mPeerKey != receiving.Panel().mStream.mPeerKey,
      "each has the other's key");
  });

  Scenario("A test source streams through, timed to its sound (SM-1, SM-12)", [&] {
    const auto receiver = receiving.mService->ReceiverFor(receiving.Panel().mID);
    Check(receiver != nullptr, "the receiving panel has a receiver");
    if (!receiver) {
      return;
    }
    Check(WaitFor([&] { return receiver->Connected(); }, 20s), "the sending side connected by itself");
    const bool shown = WaitFor([&] { return receiver->Latest().mPicture > 30; }, 20s);
    Check(shown, std::format("pictures are shown ({})", receiver->Latest().mPicture));
    const auto [width, height] = receiver->ContentSize();
    Check(width == 1280 && height == 720, std::format("at the window's size ({}x{})", width, height));
    Check(sending.mService->Streaming(), "the sending side says it's streaming");
    std::this_thread::sleep_for(4s);
    const auto stats = receiver->StatsText();
    Log::Info("streams-test: {}", stats);
    const double drawn = NumberAfter(stats, "drawn");
    Check(drawn >= 0 && drawn < 5, std::format("pictures go up within a few ms of their moment ({:.1f} ms)", drawn));
    Check(stats.find("sound buffer") != std::string::npos, "the sound plays (silently) as the clock");
    Check(receiving.mService->Describe(receiving.Panel().mID).find(L"Streaming") != std::wstring::npos,
      "the receiving panel says it's streaming: " + StringUtil::Narrow(receiving.mService->Describe(receiving.Panel().mID)));
  });

  Scenario("Input goes back to the sending side (SM-7, log-only)", [&] {
    InputEvent move {};
    move.mKind = InputMove;
    move.mX = 0.5f;
    move.mY = 0.5f;
    for (int i = 0; i < 5; ++i) {
      receiving.mService->Input(receiving.Panel().mID, move);
    }
    InputEvent press = move;
    press.mKind = InputButtonDown;
    press.mButton = 1;
    receiving.mService->Input(receiving.Panel().mID, press);
    press.mKind = InputButtonUp;
    receiving.mService->Input(receiving.Panel().mID, press);
    // The sending side's 10 s stats line comes back with its input count
    const auto receiver = receiving.mService->ReceiverFor(receiving.Panel().mID);
    std::string stats;
    const bool counted = WaitFor([&] {
      stats += receiver ? receiver->StatsText() : "";
      return stats.find("presses") != std::string::npos && NumberAfter(stats, "moves,") >= 0;
    }, 15s);
    Check(counted, "the sending side counted input");
  });

  // After a reconnect: pictures shown again, timed to the new run's sound
  // (SM-17). Before the fix the sound's old timeline refused every new
  // sample, and pictures were timed against it.
  const auto flowsAgain = [&](const std::string& after) {
    const auto receiver = receiving.mService->ReceiverFor(receiving.Panel().mID);
    if (!Check(receiver != nullptr, "the receiving panel has a receiver")) {
      return;
    }
    const auto before = receiver->Latest().mPicture;
    Check(WaitFor([&] { return receiver->Latest().mPicture > before + 30; }, 20s), "pictures are shown again " + after);
    Check(WaitFor([&] { return receiver->SoundPlaying(); }, 10s), "and the sound plays again");
    receiver->StatsText();// a fresh interval
    std::this_thread::sleep_for(3s);
    const auto stats = receiver->StatsText();
    Log::Info("streams-test: {}", stats);
    const double drawn = NumberAfter(stats, "drawn");
    Check(drawn >= 0 && drawn < 5 && stats.find("came after their time") == std::string::npos,
      std::format("timed to the new run's sound: drawn {:.1f} ms after their moment, no sound refused as old", drawn));
  };
  const auto connected = [&] {
    const auto receiver = receiving.mService->ReceiverFor(receiving.Panel().mID);
    return receiver && receiver->Connected();
  };

  Scenario("The link comes back after the sending side restarts, sound and all (SM-14, SM-17)", [&] {
    sending.mService.reset();
    const auto receiver = receiving.mService->ReceiverFor(receiving.Panel().mID);
    Check(WaitFor([&] { return receiver && !receiver->Connected(); }, 20s), "the receiving side sees it go");
    sending.mService = std::make_unique<StreamService>(OptionsFor(root / "sending-key.bin", port));
    sending.mService->SetPanels(sending.mPanels);
    Check(WaitFor([&] { return receiver && receiver->Connected(); }, 30s), "and come back, with no one doing anything");
    flowsAgain("after the sending side restarted");
  });

  Scenario("The receiving side restarts with its first port taken: it listens on the next, and the link comes back (ADR-054)", [&] {
    receiving.mService.reset();
    // Another program took the first port meanwhile, as on a receiving PC
    // after a restart (round 32, 2026-12-25)
    int error = 0;
    auto heldTcp = Streams::Listen(Loopback(), port, error);
    auto heldUdp = HoldUdp(port);
    Check(heldTcp.Valid() && heldUdp.Valid(), "something else holds the first port, TCP and UDP");
    receiving.mService = std::make_unique<StreamService>(OptionsFor(root / "receiving-key.bin", port));
    receiving.mService->SetPanels(receiving.mPanels);
    const bool moved = WaitFor([&] { return receiving.mService->ListeningPort() == port + 1; }, 5s);
    Check(moved, std::format("it listens on the next port ({} of {}-{})", receiving.mService->ListeningPort(), port, port + PortCount - 1));
    Check(receiving.mService->ListenProblem().empty(), "with nothing to say on its page");
    Check(WaitFor(connected, 30s), "the sending side found it there by itself");
    flowsAgain("after the receiving side restarted");
  });

  Scenario("All ten ports taken: its page says so and names who; it listens once one is free (ADR-054)", [&] {
    receiving.mService.reset();
    std::vector<Socket> held;
    for (uint16_t i = 0; i < PortCount; ++i) {
      int error = 0;
      held.push_back(Streams::Listen(Loopback(), static_cast<uint16_t>(port + i), error));
    }
    Check(std::ranges::all_of(held, [](const Socket& s) { return s.Valid(); }), "something else holds all ten");
    receiving.mService = std::make_unique<StreamService>(OptionsFor(root / "receiving-key.bin", port));
    receiving.mService->SetPanels(receiving.mPanels);
    Check(WaitFor([&] { return !receiving.mService->ListenProblem().empty(); }, 5s), "it can't listen");
    const auto problem = receiving.mService->ListenProblem();
    Check(problem.find(L"streams-test.exe (process ") != std::wstring::npos, "its page names the program: " + StringUtil::Narrow(problem));
    const auto card = receiving.mService->Describe(receiving.Panel().mID);
    Check(card.find(L"can't reach") != std::wstring::npos, "and the panel's card says it: " + StringUtil::Narrow(card));
    held.clear();
    Check(WaitFor([&] { return receiving.mService->ListeningPort() == port; }, 8s), "once they're free it listens, within seconds");
    Check(receiving.mService->ListenProblem().empty(), "and its page clears");
    Check(WaitFor(connected, 30s), "the link comes back by itself");
  });

  Scenario("A receiving panel that isn't on keeps its link: the sending side waits, then comes back (ADR-054)", [&] {
    const auto id = sending.Panel().mID;
    const auto isOff = [&] { return sending.mService->Describe(id).find(L"isn't on there") != std::wstring::npos; };
    // In a profile that isn't showing: a game's profile came up
    const auto kept = receiving.mPanels;
    receiving.mService->SetPanels({}, kept);
    const bool off = WaitFor(isOff, 20s);
    Check(off, "the sending side says the panel isn't on: " + StringUtil::Narrow(sending.mService->Describe(id)));
    sending.Apply();
    Check(!sending.Panel().mStream.mUnlinked, "and stays linked (it was told 'unlinked' before, for good)");
    receiving.mService->SetPanels(kept);
    Check(WaitFor(connected, 20s), "its profile back, the link comes back by itself");
    // Turned off
    receiving.mPanels.front().mEnabled = false;
    receiving.mService->SetPanels(receiving.mPanels);
    Check(WaitFor(isOff, 20s), "turned off: the same");
    sending.Apply();
    Check(!sending.Panel().mStream.mUnlinked, "still linked");
    receiving.mPanels.front().mEnabled = true;
    receiving.mService->SetPanels(receiving.mPanels);
    Check(WaitFor(connected, 20s), "turned on: back");
  });

  Scenario("An address typed by hand that no longer answers doesn't stop the search (ADR-054)", [&] {
    sending.mService.reset();
    sending.Panel().mStream.mAddress = std::format(L"127.0.0.2:{}", port);// nobody there
    sending.mService = std::make_unique<StreamService>(OptionsFor(root / "sending-key.bin", port));
    sending.mService->SetPanels(sending.mPanels);
    Check(WaitFor(connected, 30s), "the search found the receiving side anyway (it was the only place tried before)");
    sending.Panel().mStream.mAddress.clear();
    sending.mService->SetPanels(sending.mPanels);
  });

  Scenario("The network report: what each side sees, and it changes nothing (ADR-055, SM-19)", [&] {
    Check(WaitFor(connected, 30s), "linked and connected to start with");
    const auto listening = receiving.mService->ListeningPort();
    const auto last = static_cast<uint16_t>(port + PortCount - 1);
    // A TCP port only bound, never listening: Windows' tables don't list it,
    // yet a listener can't have it (found 2026-12-25)
    Socket boundOnly {socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    sockaddr_in local {};
    local.sin_family = AF_INET;
    local.sin_port = htons(last);
    local.sin_addr = Loopback();
    Check(bind(boundOnly.Get(), reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0, "a port only bound");
    const auto save = [&](const char* name, const std::string& text) {
      std::ofstream(std::filesystem::path(exe).replace_filename(name), std::ios::binary) << text;
    };
    auto receivingInput = receiving.mService->ReportInput();
    receivingInput.mVersion = "test";
    const auto started = std::chrono::steady_clock::now();
    const auto received = MakeNetworkReport(receivingInput);
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    save("streams-test-report-receiving.txt", received);
    Check(received.starts_with("Open Desktop VR: network report") && received.find("It only looks") != std::string::npos,
      std::format("the receiving side's report says what it is (made in {} ms)", took));
    const auto ports = std::format("The streams ports ({}-{})", port, last);
    for (const auto& part: {std::string {"This computer"}, std::string {"Networks"}, std::string {"Windows' firewall"}, ports,
           std::string {"Open Desktop VR's streams here"}, std::string {"The search"}}) {
      Check(received.find("\r\n" + part + "\r\n---") != std::string::npos, std::format("it has its part \"{}\"", part));
    }
    Check(received.find(std::format("{}  TCP: this program, listening.", listening)) != std::string::npos,
      std::format("it names this program on its listening port, {}", listening));
    Check(received.find(std::format("Waiting for sending computers on port {}", listening)) != std::string::npos, "and says it waits there");
    Check(received.find(std::format("{}  TCP: in use by another program (one holding it without listening", last)) != std::string::npos,
      "a port only bound shows as taken, though Windows doesn't name it");
    Check(received.find("\"Shows\" shows a window from another computer") != std::string::npos, "it lists the receiving panel");
    auto sendingInput = sending.mService->ReportInput();
    sendingInput.mVersion = "test";
    const auto sent = MakeNetworkReport(sendingInput);
    save("streams-test-report-sending.txt", sent);
    Check(sent.find("answered from 127.0.0.1 (port " + std::to_string(listening) + ")") != std::string::npos,
      "the sending side's search finds the receiving side, as a sending computer looks");
    Check(sent.find("Not waiting for sending computers") != std::string::npos, "and says the sending side doesn't wait");
    boundOnly.Close();
    Check(receiving.mService->ListeningPort() == listening && connected(), "nothing changed: the same port, still connected");
    sending.Apply();
    receiving.Apply();
    Check(!sending.Panel().mStream.mUnlinked && !receiving.Panel().mStream.mUnlinked, "and both still linked");
  });

  Scenario("Removing the sending panel leaves the receiving one, unlinked (SM-13)", [&] {
    sending.mService->Unlink(sending.Panel().mID);
    sending.mPanels.clear();
    sending.mService->SetPanels(sending.mPanels);
    const bool marked = WaitFor([&] {
      receiving.Apply();
      return receiving.Panel().mStream.mUnlinked;
    }, 15s);
    Check(marked, "the receiving panel is marked unlinked");
    Check(receiving.mPanels.size() == 1, "and kept");
    receiving.Apply();
    Check(receiving.mService->Describe(receiving.Panel().mID).find(L"Unlinked") != std::wstring::npos,
      "it says so: " + StringUtil::Narrow(receiving.mService->Describe(receiving.Panel().mID)));
    const auto code = receiving.mService->PairingCode(receiving.Panel().mID);
    Check(code.has_value(), "and can be linked again with a new code");
    const auto report = MakeNetworkReport(receiving.mService->ReportInput());
    Check(code && report.find(*code) == std::string::npos && report.find(code->substr(0, 3) + " " + code->substr(3)) == std::string::npos
            && report.find("its page shows a code to link again") != std::string::npos,
      "the network report says a code shows, but never holds it");
  });

  sending.mService.reset();
  receiving.mService.reset();
  Log::Stop();
  return Finish();
}
