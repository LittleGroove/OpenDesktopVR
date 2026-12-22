// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053) (sender, stage 3): real input into the streamed window.
// Written from Microsoft's documentation of SendInput (MOUSEINPUT with
// MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, KEYBDINPUT with
// KEYEVENTF_SCANCODE), GetForegroundWindow, SetForegroundWindow and
// GetAncestor. The blocked combinations follow design/docs/06-input-injection.md.

#include <OpenDesktopVR/StreamInputInjector.hpp>

#include <OpenDesktopVR/StreamClock.hpp>

#include <algorithm>
#include <cmath>
#include <format>

namespace OpenDesktopVR::Streams {

namespace {

constexpr int MaxLoggedInputs = 40;
constexpr uint16_t ShiftScan = 0x2A;
constexpr uint16_t ControlScan = 0x1D;
constexpr uint16_t AltScan = 0x38;

DWORD ButtonFlag(uint8_t button, bool down) {
  switch (button) {
  case 1:
    return down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
  case 2:
    return down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
  case 3:
    return down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
  case 4:
  case 5:
    return down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
  default:
    return 0;
  }
}

DWORD ButtonData(uint8_t button) {
  return button == 4 ? XBUTTON1 : button == 5 ? XBUTTON2 : 0;
}

const wchar_t* ButtonName(uint8_t button) {
  switch (button) {
  case 1:
    return L"left";
  case 2:
    return L"right";
  case 3:
    return L"middle";
  case 4:
    return L"back";
  default:
    return L"forward";
  }
}

std::wstring ModText(uint8_t mods) {
  std::wstring text;
  if (mods & ModControl) {
    text += L"Ctrl+";
  }
  if (mods & ModAlt) {
    text += L"Alt+";
  }
  if (mods & ModShift) {
    text += L"Shift+";
  }
  return text;
}

// Never sent (design/docs/06): they close, switch or open the system's own things
bool Blocked(uint8_t vk, uint8_t mods) {
  if (vk == VK_LWIN || vk == VK_RWIN) {
    return true;
  }
  if ((mods & ModAlt) && (vk == VK_F4 || vk == VK_TAB || vk == VK_ESCAPE || vk == VK_SPACE)) {
    return true;
  }
  return (mods & ModControl) && vk == VK_ESCAPE;// the Start menu
}

}// namespace

InputInjector::InputInjector(HWND window, bool logOnly) : mWindow(window), mLogOnly(logOnly) {
}

void InputInjector::SetWindow(HWND window) {
  std::scoped_lock lock(mMutex);
  if (window != mWindow) {
    ReleaseAllLocked(L"the window changed");
    mWindow = window;
  }
}

void InputInjector::SetReleaseAfter(double seconds) noexcept {
  std::scoped_lock lock(mMutex);
  mReleaseAfterSeconds = std::clamp(seconds, 1.0, 120.0);
}

InputInjector::Target InputInjector::Locate(float x, float y) {
  Target target;
  RECT client {};
  if (!mWindow || !GetClientRect(mWindow, &client) || client.right <= 0 || client.bottom <= 0) {
    return target;
  }
  target.valid = true;
  // The receiving side sends fractions of the window's inside
  const double px = static_cast<double>(x) * client.right;
  const double py = static_cast<double>(y) * client.bottom;
  target.inside = px >= 0 && px < client.right && py >= 0 && py < client.bottom;
  target.client.x = std::clamp(static_cast<LONG>(std::floor(px)), 0L, client.right - 1);
  target.client.y = std::clamp(static_cast<LONG>(std::floor(py)), 0L, client.bottom - 1);
  target.screen = target.client;
  ClientToScreen(mWindow, &target.screen);
  mLastPoint = target.client;
  return target;
}

void InputInjector::Mouse(const Target& target, DWORD flags, DWORD data, bool move) {
  INPUT inputs[2] {};
  UINT count = 0;
  if (move) {
    const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int width = std::max(GetSystemMetrics(SM_CXVIRTUALSCREEN), 2);
    const int height = std::max(GetSystemMetrics(SM_CYVIRTUALSCREEN), 2);
    inputs[count].type = INPUT_MOUSE;
    inputs[count].mi.dx = MulDiv(target.screen.x - left, 65535, width - 1);
    inputs[count].mi.dy = MulDiv(target.screen.y - top, 65535, height - 1);
    inputs[count].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    ++count;
  }
  if (flags) {
    inputs[count].type = INPUT_MOUSE;
    inputs[count].mi.dwFlags = flags;
    inputs[count].mi.mouseData = data;
    ++count;
  }
  if (count) {
    Send(inputs, count);
  }
}

void InputInjector::Key(uint16_t scan, uint8_t vk, bool up) {
  INPUT input {};
  input.type = INPUT_KEYBOARD;
  if (scan & 0xFF) {
    input.ki.wScan = scan & 0xFF;
    input.ki.dwFlags = KEYEVENTF_SCANCODE | ((scan & 0xFF00) == 0xE000 ? KEYEVENTF_EXTENDEDKEY : 0);
  } else {
    input.ki.wVk = vk;
  }
  if (up) {
    input.ki.dwFlags |= KEYEVENTF_KEYUP;
  }
  Send(&input, 1);
}

// The modifiers come with each key and button (Open Desktop VR's keyboard
// holds them in the key state); this computer's are pressed or let go to match
void InputInjector::SyncModifiers(uint8_t wanted) {
  const struct {
    uint8_t bit;
    uint16_t scan;
  } modifiers[] = {{ModControl, ControlScan}, {ModAlt, AltScan}, {ModShift, ShiftScan}};
  for (const auto& modifier : modifiers) {
    const bool want = (wanted & modifier.bit) != 0;
    const bool have = (mMods & modifier.bit) != 0;
    if (want != have) {
      Key(modifier.scan, 0, !want);
      mMods = static_cast<uint8_t>(want ? (mMods | modifier.bit) : (mMods & ~modifier.bit));
    }
  }
}

bool InputInjector::InFront() {
  const HWND ours = GetAncestor(mWindow, GA_ROOTOWNER);
  HWND front = GetForegroundWindow();
  if (front && GetAncestor(front, GA_ROOTOWNER) == ours) {
    return true;// the window, or one of its pop-ups
  }
  if (mLogOnly) {
    return true;// a self-test: say what would be typed regardless
  }
  // Windows lets us bring it forward once our own input was the last
  // (a click on the picture lands on it and does that anyway)
  SetForegroundWindow(mWindow);
  front = GetForegroundWindow();
  return front && GetAncestor(front, GA_ROOTOWNER) == ours;
}

// Real clicks land on whatever is on top at that spot: the streamed window
// (or one of its pop-ups) must be. If something covers it, bring it forward.
bool InputInjector::Reachable(const Target& target) {
  if (mLogOnly) {
    return true;
  }
  const HWND ours = GetAncestor(mWindow, GA_ROOTOWNER);
  const auto onTop = [&] {
    const HWND at = WindowFromPoint(target.screen);
    return at && GetAncestor(at, GA_ROOTOWNER) == ours;
  };
  if (onTop()) {
    return true;
  }
  SetForegroundWindow(mWindow);
  if (onTop()) {
    return true;
  }
  ++mStats.covered;
  const int64_t now = Clock::QpcNow();
  if (now - mLastWarning > Clock::QpcFrequency() * 10) {
    mLastWarning = now;
    wchar_t name[256] = L"";
    const HWND at = WindowFromPoint(target.screen);
    GetClassNameW(at ? GetAncestor(at, GA_ROOT) : nullptr, name, 256);
    ReportLine(std::format(L"Input: a click was held back: another window (class {}) is on top of that spot. Minimize it.",
                                    name));
  }
  return false;
}

void InputInjector::Send(INPUT* inputs, UINT count) {
  if (mLogOnly) {
    return;
  }
  if (SendInput(count, inputs, sizeof(INPUT)) != count) {
    ++mStats.failed;
    const int64_t now = Clock::QpcNow();
    if (now - mLastWarning > Clock::QpcFrequency() * 10) {
      mLastWarning = now;
      ReportLine(L"Input: Windows refused it (" + HrText(HRESULT_FROM_WIN32(GetLastError()))
                          + L"). Is this computer locked, or the window run as administrator?");
    }
  }
}

void InputInjector::Log(const std::wstring& line) {
  if (mLogOnly && mLogLines < MaxLoggedInputs) {
    ++mLogLines;
    ReportLine(L"Input (logged, not sent): " + line);
  }
}

void InputInjector::Handle(const InputEvent& message) {
  std::scoped_lock lock(mMutex);
  mLastInput = Clock::QpcNow();
  if (!mAnnounced) {
    mAnnounced = true;
    ReportLine(mLogOnly ? L"Input from the receiving side arrived (logged only, not sent)."
                                 : L"Remote control: the receiving side's clicks and keys now go to the streamed window.");
  }
  switch (message.mKind) {
  case InputMove: {
    const auto target = Locate(message.mX, message.mY);
    if (!target.valid) {
      return;
    }
    Mouse(target, 0, 0, true);// clamped to the window's edge: drags can run past it
    ++mStats.moves;
    return;
  }
  case InputButtonDown: {
    const auto target = Locate(message.mX, message.mY);
    if (!target.inside || !ButtonFlag(message.mButton, true)) {
      return;// beside the window (the picture's black bars)
    }
    if (!Reachable(target)) {
      return;
    }
    SyncModifiers(message.mMods);
    Mouse(target, ButtonFlag(message.mButton, true), ButtonData(message.mButton), true);
    mButtons.insert(message.mButton);
    ++mStats.buttons;
    Log(std::format(L"{}{} button down at {},{} in the window (screen {},{})", ModText(message.mMods), ButtonName(message.mButton),
                    target.client.x, target.client.y, target.screen.x, target.screen.y));
    return;
  }
  case InputButtonUp: {
    if (!mButtons.erase(message.mButton)) {
      return;// its press wasn't sent
    }
    const auto target = Locate(message.mX, message.mY);
    Mouse(target, ButtonFlag(message.mButton, false), ButtonData(message.mButton), target.valid);
    Log(std::format(L"{} button up at {},{} in the window", ButtonName(message.mButton), target.client.x, target.client.y));
    if (!Holding()) {
      SyncModifiers(0);
    }
    return;
  }
  case InputWheel:
  case InputHWheel: {
    const auto target = Locate(message.mX, message.mY);
    if (!target.inside || !Reachable(target)) {
      return;
    }
    SyncModifiers(message.mMods);
    Mouse(target, message.mKind == InputWheel ? MOUSEEVENTF_WHEEL : MOUSEEVENTF_HWHEEL,
          static_cast<DWORD>(static_cast<int32_t>(message.mWheel)), true);
    if (!Holding()) {
      SyncModifiers(0);
    }
    ++mStats.wheels;
    Log(std::format(L"{}wheel {:+} at {},{} in the window", message.mKind == InputHWheel ? L"sideways " : L"", message.mWheel,
                    target.client.x, target.client.y));
    return;
  }
  case InputKeyDown: {
    if (Blocked(message.mVk, message.mMods)) {
      ++mStats.blocked;
      Log(std::format(L"{}key 0x{:02X} blocked", ModText(message.mMods), message.mVk));
      return;
    }
    if (!InFront()) {
      ++mStats.notInFront;
      const int64_t now = Clock::QpcNow();
      if (now - mLastWarning > Clock::QpcFrequency() * 10) {
        mLastWarning = now;
        ReportLine(L"Input: a key was held back, as the streamed window isn't in front. Click in the picture first.");
      }
      return;
    }
    SyncModifiers(message.mMods);
    Key(message.mScan, message.mVk, false);
    mKeys.insert((message.mScan & 0xFF) ? message.mScan : 0x10000u | message.mVk);// a repeat is already in
    ++mStats.keys;
    Log(std::format(L"{}key 0x{:02X} (scan 0x{:04X}) down", ModText(message.mMods), message.mVk, message.mScan));
    return;
  }
  case InputKeyUp: {
    if (!mKeys.erase((message.mScan & 0xFF) ? message.mScan : 0x10000u | message.mVk)) {
      return;// its press wasn't sent
    }
    Key(message.mScan, message.mVk, true);
    if (!Holding()) {
      SyncModifiers(0);
    }
    return;
  }
  case InputReleaseAll:
    ReleaseAllLocked(L"the receiving side let go");
    return;
  case InputText: {
    if (message.mScan == 0 || !InFront()) {
      ++mStats.notInFront;
      return;
    }
    INPUT inputs[2] {};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wScan = message.mScan;
    inputs[0].ki.dwFlags = KEYEVENTF_UNICODE;
    inputs[1] = inputs[0];
    inputs[1].ki.dwFlags |= KEYEVENTF_KEYUP;
    Send(inputs, 2);
    ++mStats.keys;
    return;
  }
  default:
    return;
  }
}

void InputInjector::ReleaseAllLocked(const std::wstring& why) {
  if (!Holding() && mMods == 0) {
    return;
  }
  for (const uint8_t button : mButtons) {
    Mouse({}, ButtonFlag(button, false), ButtonData(button), false);
  }
  for (const uint32_t key : mKeys) {
    if (key & 0x10000) {
      Key(0, static_cast<uint8_t>(key & 0xFF), true);
    } else {
      Key(static_cast<uint16_t>(key), 0, true);
    }
  }
  const auto count = mButtons.size() + mKeys.size();
  mButtons.clear();
  mKeys.clear();
  SyncModifiers(0);
  ReportLine(std::format(L"Input: let go of {} held button(s) and key(s): {}.", count, why));
}

void InputInjector::ReleaseAll(const std::wstring& why) {
  std::scoped_lock lock(mMutex);
  ReleaseAllLocked(why);
}

void InputInjector::CheckIdle() {
  std::scoped_lock lock(mMutex);
  if (Holding() && Clock::QpcNow() - mLastInput > static_cast<int64_t>(static_cast<double>(Clock::QpcFrequency()) * mReleaseAfterSeconds)) {
    ReleaseAllLocked(std::format(L"nothing from the receiving side for {:g} s", mReleaseAfterSeconds));
  }
}

InputInjector::Stats InputInjector::TakeStats() {
  std::scoped_lock lock(mMutex);
  const Stats stats = mStats;
  mStats = {};
  return stats;
}

}// namespace OpenDesktopVR::Streams
