// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Open Desktop VR host app (doc 02): a tray app, single instance, that
// renders panels and shares them with the layer in each game.
//
//   OpenDesktopVR.exe [--no-register] [--exit-after <s>] [--fence-delay-ms <n>] [--static-panels]
//                     [--resizing-panels] [--overlapping-panels] [--window <title>] [--warp] [--settings]
//                     [--settings-screenshot <png>] [--picker-screenshot <png>] [--settings-delay <ms>]
//
// --no-register      don't register the layer (tests, side-by-side builds)
// --exit-after <s>   quit after this many seconds (tests)
// --fence-delay-ms   test only: announce frames before their GPU work is
//                    signalled, to exercise the layer's bounded staleness
// --static-panels    test panels that never change (the idle bench gate)
// --resizing-panels  test panels that change size every frame (RN-7)
// --test-keybind <vk>  test instances: this key shows or hides all panels
// --test-look        the static test panel tinted red at half brightness
//                    (PN-5: its pixels are checked)
// --overlapping-panels  test instances: the test panels one in front of the
//                    other, nearest first (doc 11's depth-order scenario)
// --window <title>   test instances: a window panel matching this title
//                    (repeat it for more)
// --warp             allow software rendering if there's no GPU (CI)
// --settings         open the settings window at start
// --settings-screenshot <png>, --picker-screenshot <png>
//                    tests: open the settings window (with the window
//                    picker), save it as a PNG, check that it stops
//                    painting when idle, then quit (SettingsWindow.hpp)
// --settings-keybinds   tests: open the settings window on its Keybinds tab
// --settings-hands      tests: open the settings window on its Hands tab
// --settings-profiles   tests: open the settings window on its Profiles tab
// --settings-general    tests: open the settings window on its General tab
// --settings-cycle-tabs tests: show each tab once, one a frame, and report
//                    the longest page switch (DU-3)
// --settings-delay <ms>  tests: open the settings window this long after
//                    start, as a user would (its device is made by then)
// --show-keyboard    test instances: the keyboard shows from the start, as
//                    its keybind would show it (sim-keyboard)
// --test-recenter-after <s>  test instances: recenter this long after the
//                    start, as the keybind would (sim-recenter)
// --settings-diagnostics  tests: open the settings window on its
//                    Diagnostics tab
// --save-debug-info <zip>  tests: save the debug bundle there once
//                    started, as "Save debug info" would (M6c)
// --select-panel <id>  open the settings window on this panel (after a
//                    restart into or out of lite mode, ADR-053)
// --test-stream-window <id>  test instances: open this receiving panel's
//                    stream window, as a double-click on its preview would
// --allow-streams <port>, --remove-streams-rule
//                    run as administrator by the host itself (or the
//                    uninstaller): add or remove the firewall rule streams
//                    need (SM-8), then end. Never a host.

#include "AutomationService.hpp"
#include "KeybindService.hpp"
#include "PanelManager.hpp"
#include "QuickMenuController.hpp"
#include "SettingsWindow.hpp"
#include "Support.hpp"
#include "TrayIcon.hpp"
#include "UpdateService.hpp"

#include <OpenDesktopVR/AppHelperService.hpp>
#include <OpenDesktopVR/ClickSound.hpp>
#include <OpenDesktopVR/CrashHandler.hpp>
#include <OpenDesktopVR/InjectingSink.hpp>
#include <OpenDesktopVR/DocumentSource.hpp>
#include <OpenDesktopVR/DocumentStatus.hpp>
#include <OpenDesktopVR/Installer.hpp>
#include <OpenDesktopVR/Version.hpp>
#include <OpenDesktopVR/KeyboardService.hpp>
#include <OpenDesktopVR/KeyboardSource.hpp>
#include <OpenDesktopVR/LayerRegistration.hpp>
#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/LogRing.hpp>
#include <OpenDesktopVR/ProcessUtil.hpp>
#include <OpenDesktopVR/DocumentHands.hpp>
#include <OpenDesktopVR/QuickMenuHands.hpp>
#include <OpenDesktopVR/QuickMenuSource.hpp>
#include <OpenDesktopVR/Product.hpp>
#include <OpenDesktopVR/RenderLoop.hpp>
#include <OpenDesktopVR/SharedAbi.hpp>
#include <OpenDesktopVR/SharedMemory.hpp>
#include <OpenDesktopVR/StreamClock.hpp>
#include <OpenDesktopVR/StreamHands.hpp>
#include <OpenDesktopVR/StreamKeys.hpp>
#include <OpenDesktopVR/StreamService.hpp>
#include <OpenDesktopVR/StreamSource.hpp>
#include <OpenDesktopVR/StreamWindow.hpp>
#include <OpenDesktopVR/StringUtil.hpp>
#include <OpenDesktopVR/SystemInfo.hpp>
#include <OpenDesktopVR/TestPatternSource.hpp>
#include <OpenDesktopVR/WindowCaptureSource.hpp>
#include <OpenDesktopVR/ThreadUtil.hpp>

#include <Windows.h>

#include <shellapi.h>

#include <algorithm>
#include <condition_variable>
#include <cwchar>
#include <format>
#include <mutex>
#include <thread>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

using namespace OpenDesktopVR;

namespace {

struct Options {
  bool mRegister {true};
  double mExitAfterSeconds {0};
  int mFenceDelayMs {0};
  bool mAllowWarp {false};
  bool mStaticPanels {false};
  // Tests (M9, ADR-051): the test panels all hidden, for emotes with no panel
  bool mHiddenPanels {false};
  bool mResizingPanels {false};
  bool mTestLook {false};
  bool mOverlappingPanels {false};
  UINT mTestKeybind {0};
  bool mTestInstance {false};
  // Test instances: behave as if run as administrator with UAC on (Q9)
  bool mFakeAdministrator {false};
  std::vector<std::wstring> mTestWindowTitles;
  bool mOpenSettings {false};
  int mSettingsDelayMs {0};
  bool mSettingsKeybinds {false};
  bool mSettingsHands {false};
  bool mSettingsProfiles {false};
  bool mSettingsCycleTabs {false};
  bool mSettingsGeneral {false};
  bool mSettingsDiagnostics {false};
  bool mSettingsCommands {false};
  bool mSettingsWelcome {false};
  std::wstring mDebugInfoZip;
  // The setup program started this after replacing that version, and how
  // the update came about (ADR-045, UP-8)
  std::string mUpdatedFrom;
  Install::UpdatedBy mUpdatedBy {Install::UpdatedBy::Setup};
  bool mShowKeyboard {false};
  bool mShowQuickMenu {false};
  double mTestRecenterAfterSeconds {0};
  std::wstring mScreenshot;
  bool mScreenshotPicker {false};
  uint64_t mSelectPanel {0};
  uint64_t mTestStreamWindow {0};
};

Options ParseOptions() {
  Options options;
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  for (int i = 1; argv && i < argc; ++i) {
    const std::wstring_view arg {argv[i]};
    if (arg == L"--no-register") {
      options.mRegister = false;
    } else if (arg == L"--exit-after" && i + 1 < argc) {
      options.mExitAfterSeconds = std::wcstod(argv[++i], nullptr);
    } else if (arg == L"--fence-delay-ms" && i + 1 < argc) {
      options.mFenceDelayMs = std::max(0, _wtoi(argv[++i]));
    } else if (arg == L"--window" && i + 1 < argc) {
      options.mTestWindowTitles.emplace_back(argv[++i]);
    } else if (arg == L"--static-panels") {
      options.mStaticPanels = true;
    } else if (arg == L"--hidden-panels") {
      options.mHiddenPanels = true;
    } else if (arg == L"--resizing-panels") {
      options.mResizingPanels = true;
    } else if (arg == L"--test-look") {
      options.mTestLook = true;
    } else if (arg == L"--overlapping-panels") {
      options.mOverlappingPanels = true;
    } else if (arg == L"--test-keybind" && i + 1 < argc) {
      options.mTestKeybind = static_cast<UINT>(std::clamp(_wtoi(argv[++i]), 0, 0xFE));
    } else if (arg == L"--warp") {
      options.mAllowWarp = true;
    } else if (arg == L"--settings") {
      options.mOpenSettings = true;
    } else if (arg == L"--settings-keybinds") {
      options.mSettingsKeybinds = true;
    } else if (arg == L"--settings-hands") {
      options.mSettingsHands = true;
    } else if (arg == L"--settings-profiles") {
      options.mSettingsProfiles = true;
    } else if (arg == L"--settings-general") {
      options.mSettingsGeneral = true;
    } else if (arg == L"--settings-cycle-tabs") {
      options.mSettingsCycleTabs = true;
    } else if (arg == L"--settings-diagnostics") {
      options.mSettingsDiagnostics = true;
    } else if (arg == L"--settings-commands") {
      options.mSettingsCommands = true;
    } else if (arg == L"--settings-welcome") {
      options.mSettingsWelcome = true;
    } else if (arg == L"--save-debug-info" && i + 1 < argc) {
      options.mDebugInfoZip = argv[++i];
    } else if (arg == L"--show-keyboard") {
      options.mShowKeyboard = true;
    } else if (arg == L"--updated-from" && i + 1 < argc) {
      const auto from = StringUtil::Narrow(argv[++i]);
      options.mUpdatedFrom = Install::ParseVersion(from) ? from : std::string {};
    } else if (arg == L"--updated-by" && i + 1 < argc) {
      options.mUpdatedBy = Install::ParseUpdatedBy(argv[++i]);
    } else if (arg == L"--show-quick-menu") {
      options.mShowQuickMenu = true;
    } else if (arg == L"--test-recenter-after" && i + 1 < argc) {
      options.mTestRecenterAfterSeconds = std::clamp(std::wcstod(argv[++i], nullptr), 0.0, 600.0);
    } else if (arg == L"--settings-delay" && i + 1 < argc) {
      options.mSettingsDelayMs = std::clamp(_wtoi(argv[++i]), 0, 10'000);
    } else if (arg == L"--test-stream-window" && i + 1 < argc) {
      options.mTestStreamWindow = _wcstoui64(argv[++i], nullptr, 10);
    } else if (arg == L"--select-panel" && i + 1 < argc) {
      options.mSelectPanel = _wcstoui64(argv[++i], nullptr, 10);
      options.mOpenSettings = true;
    } else if ((arg == L"--settings-screenshot" || arg == L"--picker-screenshot") && i + 1 < argc) {
      options.mScreenshotPicker = arg == L"--picker-screenshot";
      options.mScreenshot = argv[++i];
      options.mOpenSettings = true;
    }
  }
  LocalFree(argv);
  // A test instance never touches the real registration
  if (const auto instance = ProcessUtil::GetEnvironment("OPENDESKTOPVR_INSTANCE"); instance && !instance->empty()) {
    options.mRegister = false;
    options.mTestInstance = true;// built-in test panels; the user's settings untouched
    // A host the setup program starts, in setup-test, gets no options
    if (ProcessUtil::GetEnvironment("OPENDESKTOPVR_ALLOW_WARP") == "1") {
      options.mAllowWarp = true;
    }
    options.mFakeAdministrator = ProcessUtil::GetEnvironment("OPENDESKTOPVR_FAKE_ADMINISTRATOR") == "1";
  }
  return options;
}

// Registers the layer next to this exe on every start (doc 02 "Process
// lifecycle"); repairs a moved install and disables our stale entries
void RegisterLayer() {
  const auto manifest = ProcessUtil::ExecutablePath().parent_path() / Product::LayerManifestName;
  const auto result = Registration::Register(manifest);
  if (result.mOk) {
    Log::Info(
      "Layer registered: {}{}",
      StringUtil::Narrow(manifest.wstring()),
      result.mStaleDisabled ? " (older entries of ours disabled)" : "");
  } else {
    Log::Warning("Couldn't register the layer ({}): {}", result.mError, StringUtil::Narrow(manifest.wstring()));
  }
}

// Streams' firewall rule (SM-8), in a copy of this program Windows ran as
// administrator; nullopt if the command line isn't that
std::optional<int> RunFirewallStep(const std::vector<std::wstring>& words) {
  if (words.size() == 2 && words[0] == L"--allow-streams") {
    const auto port = _wtoi(words[1].c_str());
    if (port < 1024 || port > 65535) {
      return 2;
    }
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const auto result = Streams::Firewall::AddRules(ProcessUtil::ExecutablePath(), static_cast<uint16_t>(port));
    return SUCCEEDED(result) ? 0 : 1;
  }
  if (words.size() == 1 && words[0] == L"--remove-streams-rule") {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    return SUCCEEDED(Streams::Firewall::RemoveRules()) ? 0 : 1;
  }
  return std::nullopt;
}

// When a picture made ready now will be seen in the headset (QPC, 100 ns),
// from the layer's newest frames (SM-12): the first display time at least
// 8 ms away, for the renderer and the layer to pass it on. Nullopt with no
// game running, or one whose runtime can't convert its times.
std::optional<int64_t> HeadsetSeenAt(Host::TrackingChannel& tracking) {
  const auto newest = tracking.Written();
  if (newest < 2) {
    return std::nullopt;
  }
  SharedAbi::TrackingSample last {};
  SharedAbi::TrackingSample before {};
  if (!tracking.Read(newest, last) || !tracking.Read(newest - 1, before) || last.mDisplayQpc == 0) {
    return std::nullopt;
  }
  const int64_t frequency = Streams::Clock::QpcFrequency();
  const int64_t now = Streams::Clock::QpcNow();
  if (now - last.mWrittenAt > frequency / 4) {
    return std::nullopt;// no frames for a quarter second: no game showing
  }
  int64_t period = last.mDisplayQpc - before.mDisplayQpc;
  if (period <= 0 || period > frequency / 20) {
    period = frequency / 90;
  }
  int64_t seen = last.mDisplayQpc;
  const int64_t soonest = now + frequency * 8 / 1000;
  for (int step = 0; seen < soonest && step < 100; ++step) {
    seen += period;
  }
  return Streams::Clock::QpcTo100ns(seen);
}

// Calls from streams' threads to objects the UI thread makes later and
// lets go of first (the tray; the service, for the renderer's sources):
// each call holds the lock, so once cleared, none is still in progress
template <typename T>
class LateBound {
 public:
  void Set(T* object) noexcept {
    std::scoped_lock lock(mMutex);
    mObject = object;
  }
  template <typename F>
  std::invoke_result_t<F, T&> With(F&& call, std::invoke_result_t<F, T&> otherwise = {}) {
    std::scoped_lock lock(mMutex);
    return mObject ? call(*mObject) : otherwise;
  }

 private:
  std::mutex mMutex;
  T* mObject {nullptr};
};

// After a switch into or out of lite mode (ADR-053): this program again,
// once this one has gone
void StartAgain(const Options& options, bool withSettings, uint64_t panel) {
  std::wstring command = L"\"" + ProcessUtil::ExecutablePath().wstring() + L"\"";
  if (!options.mRegister && !options.mTestInstance) {
    command += L" --no-register";
  }
  if (withSettings) {
    command += panel != 0 ? std::format(L" --select-panel {}", panel) : std::wstring {L" --settings"};
  }
  STARTUPINFOW startup {sizeof(startup)};
  PROCESS_INFORMATION process {};
  if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
  }
}

}// namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  // A command for the running host (UI-9: "OpenDesktopVR.exe toggle
  // Discord"): sent, and this process ends. It never becomes a host.
  {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> words;
    for (int i = 1; argv && i < argc; ++i) {
      words.emplace_back(argv[i]);
    }
    LocalFree(argv);
    if (const auto firewall = RunFirewallStep(words)) {
      return *firewall;
    }
    if (Automation::IsCommand(words)) {
      return Host::SendCommand(words);
    }
  }
  // First, so a crash anywhere after leaves a report (TH-10)
  if (const auto dumps = Product::CrashDumpsFolder(); !dumps.empty()) {
    CrashHandler::Install(dumps, L"OpenDesktopVR");
  }
  // Window rectangles and capture crops in physical pixels (doc 04 "DPI")
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const auto options = ParseOptions();

  // Single instance (doc 02)
  const auto mutexName = SharedObjectName(L"Host", SharedAbi::AbiVersion);
  HANDLE single = CreateMutexW(nullptr, TRUE, mutexName.c_str());
  if (!single || GetLastError() == ERROR_ALREADY_EXISTS) {
    // Already running: started again from the Start menu or a shortcut, so
    // the running one shows its settings window (its tray icon may be out
    // of sight in the overflow). A test instance just stops, as before.
    if (!options.mTestInstance) {
      const std::vector<std::wstring> settingsCommand {L"settings"};
      Host::SendCommand(settingsCommand);
    }
    return 0;
  }

  // The Diagnostics tab's log viewer (LG-3): from the first line on
  Log::LogRing logRing;
  Log::Config logConfig;
  if (const auto folder = Product::LogsFolder(); !folder.empty()) {
    logConfig.mFile = folder / L"host.log";
  }
  Log::Start(logConfig);
  Log::Info("Build: {}", Product::BuildDescription());

  // Elevation and UAC are the top cause of support requests (CMP-8)
  const auto uac = ProcessUtil::UacEnabled();
  Log::Info(
    "Host process: {}; token: {}; UAC: {}",
    ProcessUtil::ElevationName(ProcessUtil::CurrentProcessElevation()),
    ProcessUtil::CurrentElevationType(),
    uac ? (*uac ? "on" : "off") : "unknown");
  // Q9 (decided 2026-11-19): as administrator it warns, never refuses. With
  // UAC on, a game that runs normally may not show the panels; with UAC off
  // every app runs that way, and only the Diagnostics tab says so
  const bool asAdministrator = options.mFakeAdministrator
    || (ProcessUtil::CurrentProcessElevation() == ProcessUtil::Elevation::Elevated && uac.value_or(true));
  if (asAdministrator) {
    Log::Warning("Running as administrator with UAC on: a game that runs normally may not show the panels "
                 "(a warning, not a block: Q9)");
  }
  // Doc 09 "Environment checks at startup": explained, never blocking
  const auto environment = Diagnostics::CheckEnvironment();
  for (const auto& fact: environment.mFacts) {
    Log::Info("{}", fact);
  }
  for (const auto& problem: environment.mProblems) {
    Log::Warning("{}", problem);
  }

  int exitCode = 0;
  // A switch into or out of lite mode: with the settings window, on that panel
  std::optional<std::pair<bool, uint64_t>> restartAfter;
  ThreadUtil::CatchAll("host main", [&] {
    if (options.mRegister) {
      RegisterLayer();
    }
    // Files an update set aside because a game or an app had them loaded
    // (M7a, ADR-043): gone once nothing holds them
    if (const auto left = Install::CleanAside(ProcessUtil::ExecutablePath().parent_path()); left > 0) {
      Log::Info("Update: {} old files are still loaded by a game or an app; they're deleted on a later start", left);
    }

    Host::RenderLoopOptions loopOptions;
    loopOptions.mAllowWarp = options.mAllowWarp;
    loopOptions.mFenceDelay = std::chrono::milliseconds(options.mFenceDelayMs);
    if (options.mFenceDelayMs > 0) {
      Log::Warning("Test mode: frames are announced {} ms before their GPU work is signalled", options.mFenceDelayMs);
    }
    // Keeps captured browsers updating while the game covers them (CT-3).
    // Made before the renderer, whose capture sources hold its leases.
    AppHelper::AppHelperService appHelper;
    // What the keyboard panel draws: changed by the keyboard service, drawn
    // by the renderer (ADR-036)
    const auto keyboardModel = std::make_shared<VirtualKeyboard::KeyboardModel>();
    const auto quickMenuModel = std::make_shared<Host::QuickMenuModel>();
    // What the document panels' sources know (page counts), for the UI (M8a)
    const auto documentStatus = std::make_shared<Documents::StatusBoard>();
    // Documents' zoom and pan, from the hands to their sources (ADR-050)
    const auto zoomBoard = std::make_shared<Documents::ZoomBoard>();
    // Streams (ADR-053): made after the renderer, which asks it for a
    // receiving panel's pictures through this
    LateBound<Streams::StreamService> streamsForRenderer;
    // What each kind of panel shows
    const bool staticPanels = options.mStaticPanels;
    const bool resizingPanels = options.mResizingPanels;
    Host::RenderLoop renderer {loopOptions,
      [staticPanels, resizingPanels, &appHelper, keyboardModel, quickMenuModel, documentStatus, zoomBoard,
        &streamsForRenderer](const Host::PanelDefinition& definition, Render::GpuDevice& gpu,
        Render::MarkDirty markDirty) -> std::unique_ptr<Render::ContentSource> {
        if (definition.mKind == Host::PanelKind::Stream) {
          const auto id = definition.mID;
          return std::make_unique<Streams::StreamSource>(gpu,
            [&streamsForRenderer, id] {
              return streamsForRenderer.With([id](Streams::StreamService& streams) { return streams.ReceiverFor(id); });
            },
            [&streamsForRenderer, id] {
              return streamsForRenderer.With([id](Streams::StreamService& streams) { return streams.Describe(id); });
            },
            std::move(markDirty));
        }
        if (definition.mKind == Host::PanelKind::Keyboard) {
          return std::make_unique<VirtualKeyboard::KeyboardSource>(gpu, keyboardModel, std::move(markDirty));
        }
        if (definition.mKind == Host::PanelKind::QuickMenu) {
          return std::make_unique<Host::QuickMenuSource>(gpu, quickMenuModel, std::move(markDirty));
        }
        if (definition.mKind == Host::PanelKind::Document) {
          return std::make_unique<Documents::DocumentSource>(gpu,
            Documents::DocumentSourceOptions {
              .mPath = definition.mDocumentPath,
              .mName = definition.mName,
              .mPanelID = definition.mID,
              .mView = Host::PageViewFor(definition),
              .mStartKey = {definition.mPageFile, definition.mFilePage},
              .mBoard = documentStatus,
              .mZoom = zoomBoard,
            },
            std::move(markDirty));
        }
        if (definition.mKind == Host::PanelKind::Window) {
          Capture::WindowCaptureOptions capture {definition.mWindow, definition.mName};
          capture.mKeepUpdating = [&appHelper, id = definition.mID](HWND window) { return appHelper.KeepPainting(id, window); };
          capture.mInput = [&appHelper, id = definition.mID](HWND window) { return appHelper.Input(id, window); };
          return std::make_unique<Capture::WindowCaptureSource>(gpu, std::move(capture), std::move(markDirty));
        }
        return std::make_unique<Render::TestPatternSource>(
          gpu, Render::TestPatternOptions {
            .mTitle = definition.mName,
            .mAnimated = (definition.mAnimated && !staticPanels) || resizingPanels,
            .mResizing = resizingPanels,
          });
      }};
    // HK-11: never the game. Asked of the renderer, so forgotten before the
    // renderer goes (this guard is destroyed first)
    appHelper.SetGameProcess([&renderer] { return renderer.Stats().mLayerProcessID; });
    struct ForgetGame {
      AppHelper::AppHelperService& mService;
      ~ForgetGame() {
        mService.SetGameProcess({});
      }
    } forgetGame {appHelper};
    if (!Capture::IsCaptureSupported()) {
      Log::Warning("Windows.Graphics.Capture isn't available here: window panels can't show");
    }
    std::vector<Host::PanelDefinition> testPanels;
    for (const auto& title: options.mTestWindowTitles) {
      WindowUtil::WindowInfo match {nullptr, title};
      auto panel = Host::NewWindowPanel(match, testPanels.size());
      panel.mWindow = {L"", L"", title, WindowMatch::TitleMode::Contains};
      if (options.mTestWindowTitles.size() == 1) {
        panel.mPosition[0] = 0;
      }
      testPanels.push_back(std::move(panel));
    }
    if (options.mOverlappingPanels && testPanels.empty()) {
      testPanels = Host::OverlappingTestPanels();
    }
    if (options.mTestLook && testPanels.empty()) {
      testPanels = Host::DefaultTestPanels();
      auto& still = testPanels.back();
      still.mBrightness = 0.5f;
      still.mTintEnabled = true;
      still.mTintColor = 0xFF0000;
    }
    if (options.mHiddenPanels && options.mTestInstance) {
      if (testPanels.empty()) {
        testPanels = Host::DefaultTestPanels();
      }
      for (auto& panel: testPanels) {
        panel.mEnabled = false;
      }
    }
    // A test instance keeps its panels in memory, unless it has a data
    // folder of its own (OPENDESKTOPVR_DATA_FOLDER: settings-migration-test)
    const bool privateFolder = ProcessUtil::GetEnvironment("OPENDESKTOPVR_DATA_FOLDER").has_value();
    Host::PanelManager panels {renderer, !options.mTestInstance || privateFolder, std::move(testPanels)};
    panels.SetDocumentStatus(documentStatus);
    panels.Load();
    if (options.mTestInstance && !privateFolder && !options.mShowQuickMenu) {
      // Tests that count panels see only theirs: no menu button
      auto menu = panels.QuickMenu();
      menu.mButton = false;
      panels.SetQuickMenu(menu);
    }
    // Lite mode (ADR-053): a computer that only sends streams runs no VR
    // panels, hands or keybinds; the panels it has decide, at each start
    const bool lite = Host::OnlySendingStreams(panels.Panels());
    if (lite) {
      Log::Info("Lite mode: this computer only sends streams, so the VR panels, hands and keybinds don't run");
    } else {
      renderer.Start();
    }

    // Hands (doc 05): samples from the layer, touches into the captured
    // windows (doc 06), typing on the keyboard (doc 07). Made after the
    // renderer, whose shared block they read, so they stop first; the hand
    // thread stops before the keyboard and the injector, which then posts
    // any release still held (INJ-4).
    Pointer::Injector injector;
    VirtualKeyboard::ClickSound click;
    Host::KeyboardService keyboard {injector, keyboardModel, [&click](float volume) { click.Play(volume); }};
    Host::InjectingSink injectingSink {injector, &keyboard};
    // The quick menu's pointer goes to it (ADR-041), documents' to their
    // gestures (ADR-050), the rest to the injector
    Host::QuickMenuHands quickMenuHands {quickMenuModel};
    Host::DocumentHands documentHands {zoomBoard};
    // Streams (ADR-053, doc 16): every stream panel's link. Its threads tell
    // the UI thread through the tray, made later.
    LateBound<Host::TrayIcon> trayForStreams;
    Streams::StreamService::Options streamOptions;
    if (const auto data = Product::DataFolder(); !data.empty() && (!options.mTestInstance || privateFolder)) {
      streamOptions.mKeyFile = data / L"streams-key.bin";
    } else if (options.mTestInstance) {
      Log::Info("Streams: a test instance without a data folder of its own has no key, so streams are off");
    }
    if (const auto port = ProcessUtil::GetEnvironment("OPENDESKTOPVR_STREAMS_PORT"); port && options.mTestInstance) {
      streamOptions.mPort = static_cast<uint16_t>(std::clamp(std::atoi(port->c_str()), 1024, 65535));
    }
    streamOptions.mTestInstance = options.mTestInstance;
    streamOptions.mProgram = ProcessUtil::ExecutablePath();
    streamOptions.mNotifyUi = [&trayForStreams] {
      trayForStreams.With([](Host::TrayIcon& tray) {
        tray.PostStreamsChanged();
        return true;
      });
    };
    streamOptions.mSeenAt = [&renderer] { return HeadsetSeenAt(renderer.Tracking()); };
    streamOptions.mKeepPainting = [&appHelper](uint64_t panel, HWND window) { return appHelper.KeepPainting(panel, window); };
    streamOptions.mText = [&keyboard, &streamsForRenderer](uint64_t panel, const Streams::RemoteText& text) {
      const auto size = streamsForRenderer.With([panel](Streams::StreamService& streams) {
        const auto receiver = streams.ReceiverFor(panel);
        return receiver ? receiver->ContentSize() : std::pair<uint32_t, uint32_t> {};
      });
      keyboard.StreamText(panel, text.mTyping, text.mCaret, size.first, size.second);
    };
    Streams::StreamService streams {std::move(streamOptions)};
    streamsForRenderer.Set(&streams);
    struct ForgetStreams {
      LateBound<Streams::StreamService>& mBound;
      ~ForgetStreams() {
        mBound.Set(nullptr);
      }
    } forgetStreams {streamsForRenderer};
    Streams::StreamHands streamHands {streams,
      [&keyboard](const Host::TouchPanel& panel, float x, float y, uint32_t width, uint32_t height) {
        keyboard.PressedStream(panel, x, y, width, height);
      }};
    keyboard.SetStreamKeys([&streams](uint64_t panel, const VirtualKeyStroke& stroke) { streams.Key(panel, stroke); });
    // A receiving panel's stream in a desktop window (decided 2026-12-22):
    // opened from its preview in the settings window
    Streams::StreamWindows streamWindows {streams, {.mInstance = instance, .mAllowWarp = options.mAllowWarp}};
    Host::PointerRouter pointerRouter {injectingSink, quickMenuHands, Host::QuickMenuPanelID, &documentHands, &streamHands};
    Host::HandService hands {
      renderer.Tracking(), [&renderer] { return renderer.TouchablePanels(); }, &pointerRouter, {}, &keyboard};
    const auto applyHands = [&] {
      hands.SetSettings(panels.Hands());
      renderer.SetHandsEnabled(panels.Hands().mEnabled);
      auto keyboardSettings = panels.Keyboard();
      keyboardSettings.mEnabled = keyboardSettings.mEnabled && panels.Hands().mEnabled;
      keyboard.SetSettings(keyboardSettings);
    };
    applyHands();
    const auto handSettings = panels.Changed().Subscribe(applyHands);
    // Hiding all panels dismisses the keyboard (doc 09)
    const auto allHidden = panels.AllHidden().Subscribe([&keyboard] { keyboard.Dismiss("all panels were hidden"); });
    if (options.mShowKeyboard && options.mTestInstance) {
      keyboard.Toggle();
    }
    Host::QuickMenuController quickMenu {instance, panels, renderer, quickMenuModel, quickMenuHands};
    quickMenu.SetKeyboardPreview([&keyboard](bool show) {
      if (!show) {
        keyboard.Dismiss("its position page closed");
        return true;
      }
      if (keyboard.IsShown()) {
        return false;// already up: left up afterwards
      }
      keyboard.Toggle();
      return true;
    });
    if (options.mShowQuickMenu && options.mTestInstance) {
      quickMenu.Open("--show-quick-menu");
    }
    if (!lite) {
      hands.Start();
    }

    // Keybinds: the keyboard and game controllers, on their own thread (not
    // in lite mode: the keyboard's keys aren't watched at all)
    Host::KeybindService keybinds {instance, panels, !lite};
    keybinds.SetKeyboardToggle([&keyboard] { return keyboard.Toggle(); });
    keybinds.SetRecenter([&renderer] { renderer.Recenter(); });
    keybinds.SetQuickMenuToggle([&quickMenu] { return quickMenu.Toggle("its keybind"); });
    // Tests: the keybind's recenter, at a known time
    std::jthread testRecenter;
    if (options.mTestRecenterAfterSeconds > 0 && options.mTestInstance) {
      const auto after = std::chrono::duration<double>(options.mTestRecenterAfterSeconds);
      testRecenter = std::jthread([&renderer, after](std::stop_token stop) {
        std::mutex mutex;
        std::condition_variable_any wake;
        std::unique_lock lock(mutex);
        if (!wake.wait_for(lock, stop, after, [] { return false; }) && !stop.stop_requested()) {
          Log::Info("Test: recentering, as the keybind would");
          renderer.Recenter();
        }
      });
    }
    if (options.mTestKeybind != 0 && options.mTestInstance) {
      Keybinds::Slots slots;
      slots[0] = Keybinds::Binding::From({Keybinds::Button {Keybinds::DeviceKind::Keyboard, {}, options.mTestKeybind}});
      panels.SetGlobalKeybinds(Keybinds::ActionKind::ToggleAllPanels, slots);// in memory: a test instance saves nothing
    }
    // Commands from Stream Deck, VoiceAttack and the like (UI-9)
    Host::AutomationService automation {instance, panels, renderer, keyboard, quickMenu};
    Host::SettingsWindow settings {instance, renderer, panels, keybinds, appHelper, logRing};
    settings.SetCommandRunner([&automation](std::span<const std::wstring> words) { return automation.Try(words); });
    automation.SetSettingsOpener([&settings] { settings.Show(); });
    if (panels.IsFirstRun() && !options.mTestInstance) {
      // A fresh install: the way in, open, with a welcome (M6f). Test
      // instances only log the decision (PanelManager::Load)
      Log::Info("First start: the settings window opens by itself");
      settings.ShowWelcome();
      settings.Show();
    }
    settings.SetQuickMenuOpener([&quickMenu] { quickMenu.Open("the settings window"); });
    // New versions from GitHub (ADR-045): installed by themselves only while
    // no game runs and the settings window is closed
    Host::UpdateService updates {instance, panels, options.mUpdatedFrom, asAdministrator};
    updates.SetBusy([&panels, &settings, &streams]() -> std::string {
      if (!panels.AttachedGame().empty()) {
        return "a game is running";
      }
      if (streams.Streaming()) {
        return "a stream is being sent";// SM-11
      }
      return settings.IsOpen() ? "the settings window is open" : "";
    });
    updates.SetOnChange([&settings] { settings.Invalidate(); });
    settings.SetUpdates(&updates);
    Host::TrayIcon tray {instance, renderer, panels, settings};
    trayForStreams.Set(&tray);
    struct ForgetTray {
      LateBound<Host::TrayIcon>& mBound;
      Host::TrayIcon& mTray;
      ~ForgetTray() {
        mBound.Set(nullptr);
        mTray.SetOnStreams({});
      }
    } forgetTray {trayForStreams, tray};
    settings.SetStreams(&streams);
    settings.SetLite(lite);
    // Streams follow the panels: links made or lost come back as edits, saved
    // like any other (ADR-053); a change into or out of lite mode starts the
    // program again, with the settings window if it was open. Out of it at
    // once (the VR side is wanted); into it once the window closes.
    bool restart = false;
    bool restartWithSettings = false;
    const auto followLite = [&] {
      const bool wantLite = Host::OnlySendingStreams(panels.Panels());
      if (restart || wantLite == lite || (wantLite && settings.IsOpen())) {
        return;
      }
      if (options.mTestInstance) {
        Log::Info("Lite mode would now be {}; a test instance doesn't start again", wantLite ? "on" : "off");
        return;
      }
      restart = true;
      restartWithSettings = settings.IsOpen();
      Log::Info("Lite mode is now {}: starting again", wantLite ? "on" : "off");
      PostQuitMessage(0);
    };
    const auto followPanels = [&] {
      streams.SetPanels(panels.Panels(), panels.StreamPanelsElsewhere());
      // The sound shows while the panel shows in VR or its window is open
      streamWindows.Follow(panels.Panels(), [&panels](uint64_t id) { return panels.IsHidden(id); });
      followLite();
    };
    followPanels();
    settings.SetStreamWindowOpener([&panels, &streamWindows](uint64_t id) {
      if (const auto panel = panels.Find(id)) {
        streamWindows.Open(*panel);
      }
    });
    if (options.mTestStreamWindow != 0 && options.mTestInstance) {
      if (const auto panel = panels.Find(options.mTestStreamWindow)) {
        Log::Info("Test: opening the stream window of '{}', as a double-click on its preview would", StringUtil::Narrow(panel->mName));
        streamWindows.Open(*panel);
      }
    }
    const auto streamPanels = panels.Changed().Subscribe(followPanels);
    settings.SetOnClosed(followLite);
    tray.SetOnStreams([&panels, &streams, &settings] {
      for (auto& update: streams.TakeUpdates()) {
        panels.UpdatePanel(update.mPanel, update.mApply);
      }
      settings.Invalidate();
    });
    // A document's page count arrived, or a reload moved its page: the
    // panels take the page (M8b, DOC-1), and the settings window and the
    // quick menu show it. Cleared before any of them goes (it waits for a
    // call in progress), as the documents' threads outlive them.
    documentStatus->SetOnChange([&settings, &quickMenu, &tray] {
      tray.PostDocumentsChanged();
      settings.PostInvalidate();
      quickMenu.PostRebuild();
    });
    struct ForgetDocumentStatus {
      Documents::StatusBoard& mBoard;
      ~ForgetDocumentStatus() {
        mBoard.SetOnChange({});
      }
    } forgetDocumentStatus {*documentStatus};
    // A hand turned a page (ADR-050): queued on the hand thread, turned here
    tray.SetOnDocuments([&panels, &documentHands] {
      while (const auto turn = documentHands.TakeTurn()) {
        if (const auto page = panels.StepPage(turn->mPanelID, turn->mStep)) {
          const auto panel = panels.Find(turn->mPanelID);
          Log::Info("Hands: '{}' page {}", panel ? StringUtil::Narrow(panel->mName) : std::string {"?"}, *page + 1);
        }
      }
    });
    documentHands.SetNotify([&tray] { tray.PostDocumentsChanged(); });
    struct ForgetDocumentHands {
      Host::DocumentHands& mHands;
      Host::TrayIcon& mTray;
      ~ForgetDocumentHands() {
        mHands.SetNotify({});
        mTray.SetOnDocuments({});
      }
    } forgetDocumentHands {documentHands, tray};
    // What came in before
    panels.SyncDocumentPages();
    settings.PostInvalidate();
    // Test instances only log notifications: tests never put them on the
    // desktop
    const auto notify = [&](Host::TrayIcon::Notice notice, const char* name, std::wstring_view title,
                          std::wstring_view text) {
      if (options.mTestInstance) {
        Log::Info("Tray: {} isn't shown in a test instance", name);
      } else {
        tray.ShowNotice(notice, title, text);
      }
    };
    if (asAdministrator) {
      // Once a start; clicking it opens the Diagnostics tab
      notify(Host::TrayIcon::Notice::Administrator, "the administrator warning",
        L"Open Desktop VR is running as administrator",
        L"It doesn't need to, and a game that runs normally may not show its panels. Next time, start it "
        L"normally: not with \"Run as administrator\", and not from a launcher that runs as administrator.");
    }
    // An update says so (UP-8; round 25: a silent one gave no sign). One by
    // itself: a notification, which opens the General tab. One asked for
    // with "Install now": that tab again, as the update closed the window
    if (!options.mUpdatedFrom.empty() && options.mUpdatedBy == Install::UpdatedBy::Itself) {
      Log::Info("Updates: this update installed by itself");
      notify(Host::TrayIcon::Notice::Updated, "the update notice",
        std::format(L"Open Desktop VR updated itself to {}", StringUtil::Widen(Product::Version)),
        L"It installed while no game was running. Click to see what's new.");
    } else if (!options.mUpdatedFrom.empty() && options.mUpdatedBy == Install::UpdatedBy::Request) {
      Log::Info("Updates: this update was asked for in the settings window, so it opens again");
      settings.ShowGeneralTab();
      settings.Show();
    }
    if (options.mExitAfterSeconds > 0) {
      tray.QuitAfter(options.mExitAfterSeconds);
    }
    if (!options.mScreenshot.empty()) {
      settings.RequestScreenshot(options.mScreenshot, options.mScreenshotPicker);
    }
    if (options.mOpenSettings) {
      // Tests only: the message loop hasn't started, so nothing waits on this
      Sleep(static_cast<DWORD>(options.mSettingsDelayMs));
      if (options.mSettingsKeybinds) {
        settings.ShowKeybindsTab();
      }
      if (options.mSettingsProfiles) {
        settings.ShowProfilesTab();
      }
      if (options.mSettingsGeneral) {
        settings.ShowGeneralTab();
      }
      if (options.mSettingsCycleTabs) {
        settings.CycleTabs();
      }
      if (options.mSettingsHands) {
        settings.ShowHandsTab();
      }
      if (options.mSettingsDiagnostics) {
        settings.ShowDiagnosticsTab();
      }
      if (options.mSettingsCommands) {
        settings.ShowCommandBuilder();
      }
      if (options.mSettingsWelcome) {
        settings.ShowWelcome();
      }
      if (options.mSelectPanel != 0) {
        settings.Select(options.mSelectPanel);
      }
      settings.Show();
    }
    if (!options.mDebugInfoZip.empty()) {
      // Tests: as "Save debug info" would, without the dialogs
      const auto stats = renderer.Stats();
      Host::Support::BundleRequest request;
      request.mZip = options.mDebugInfoZip;
      request.mSelfTest = Host::Support::FromHost(stats, panels);
      request.mStatus = Host::Support::FormatRows(Host::Support::DescribeGame(stats));
      request.mHelpers = Host::Support::FormatRows(Host::Support::DescribeHelpers(panels, appHelper));
      request.mRecentLog = logRing.Text();
      Host::Support::SaveBundle(std::move(request));
    }
    exitCode = tray.Run();
    if (restart) {
      panels.FlushSettings();
      restartAfter = std::pair {restartWithSettings, settings.SelectedPanel()};
    }
    hands.Stop();
    keyboard.LogLastStats();
    injectingSink.LogLastStats();
    renderer.Stop();
  });

  Log::Info("Host exiting{}", restartAfter ? ", to start again" : "");
  Log::Stop();
  ReleaseMutex(single);
  CloseHandle(single);
  if (restartAfter) {
    StartAgain(options, restartAfter->first, restartAfter->second);
  }
  return exitCode;
}
