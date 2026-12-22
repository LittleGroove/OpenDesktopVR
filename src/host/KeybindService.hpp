// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Keybinds in the host (doc 09, UI-2, UI-3): the bindings from settings go
// to the input thread (Keybinds::InputThread), and what fires comes back to
// the UI thread as a posted message (never SendMessage), where it shows or
// hides panels (PN-6), changes a panel's brightness or tint (PN-5), or
// shows or hides the keyboard (K5).
// Bindings are rebuilt whenever the panels or keybinds change.
#pragma once

#include "PanelManager.hpp"

#include <OpenDesktopVR/Events.hpp>
#include <OpenDesktopVR/InputThread.hpp>

#include <Windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace OpenDesktopVR::Host {

class KeybindService {
 public:
  // On the UI thread. `listen` false (lite mode, ADR-053): nothing reads the
  // keyboard or controllers; the bindings are kept
  KeybindService(HINSTANCE instance, PanelManager& panels, bool listen = true);
  ~KeybindService();
  KeybindService(const KeybindService&) = delete;
  KeybindService& operator=(const KeybindService&) = delete;

  std::shared_ptr<Keybinds::CaptureSession> StartCapture() {
    return mInput ? mInput->StartCapture() : nullptr;
  }
  std::vector<Keybinds::ControllerInfo> Controllers() const {
    return mInput ? mInput->Controllers() : std::vector<Keybinds::ControllerInfo> {};
  }
  bool KeyboardReady() const noexcept {
    return mInput && mInput->KeyboardReady();
  }

  // What a binding is already used for, other than `except` (conflicts)
  std::optional<Keybinds::Action> UsedBy(const Keybinds::Binding& binding, const Keybinds::Action& except) const;
  // "Show or hide all panels", "Notepad: Brighter"
  std::string Describe(const Keybinds::Action& action) const;

  // Runs an action now, as if its keybind fired (UI thread)
  void Run(const Keybinds::Action& action);

  // "Show or hide the keyboard": returns whether it now shows
  void SetKeyboardToggle(std::function<bool()> toggle) {
    mToggleKeyboard = std::move(toggle);
  }
  // "Recenter": panels where the head is now (ADR-037)
  void SetRecenter(std::function<void()> recenter) {
    mRecenter = std::move(recenter);
  }
  // "Open or close the quick menu": returns whether it's now open
  void SetQuickMenuToggle(std::function<bool()> toggle) {
    mToggleQuickMenu = std::move(toggle);
  }

 private:
  static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
  void Rebuild();

  HINSTANCE mInstance {nullptr};
  PanelManager& mPanels;
  // Message-only, on the UI thread: receives fired actions. Read by the
  // input thread, hence atomic.
  std::atomic<HWND> mWindow {nullptr};
  std::unique_ptr<Keybinds::InputThread> mInput;
  Events::Subscription mChanged;
  std::function<bool()> mToggleKeyboard;
  std::function<void()> mRecenter;
  std::function<bool()> mToggleQuickMenu;
};

}// namespace OpenDesktopVR::Host
