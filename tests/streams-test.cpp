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
//
// Needs a GPU encoder and decoder and a sound output: a desktop test.

#include "check.hpp"

#include <OpenDesktopVR/HostPanel.hpp>
#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/StreamCrypto.hpp>
#include <OpenDesktopVR/StreamService.hpp>
#include <OpenDesktopVR/StreamWindow.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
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
  const auto port = static_cast<uint16_t>(52000 + GetCurrentProcessId() % 3000);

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

  Scenario("The link comes back after the sending side restarts (SM-14)", [&] {
    sending.mService.reset();
    const auto receiver = receiving.mService->ReceiverFor(receiving.Panel().mID);
    Check(WaitFor([&] { return receiver && !receiver->Connected(); }, 20s), "the receiving side sees it go");
    sending.mService = std::make_unique<StreamService>(OptionsFor(root / "sending-key.bin", port));
    sending.mService->SetPanels(sending.mPanels);
    Check(WaitFor([&] { return receiver && receiver->Connected(); }, 30s), "and come back, with no one doing anything");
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
    Check(receiving.mService->PairingCode(receiving.Panel().mID).has_value(), "and can be linked again with a new code");
  });

  sending.mService.reset();
  receiving.mService.reset();
  Log::Stop();
  return Finish();
}
