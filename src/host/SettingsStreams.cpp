// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// The settings window's stream panel page (ADR-053, doc 16 "What the user
// sees"). At the top, whether this computer sends or receives. Receiving:
// the code that links it, then the usual sections (where it is, trims, how
// it looks, hands, updates), Sound, and Fine tuning. Sending: the code the
// receiving computer shows, which window, and Fine tuning. Remove (on
// either side) ends the link; the other side keeps its panel.

#include "SettingsWindow.hpp"

#include "SettingsControls.hpp"

#include <OpenDesktopVR/Autostart.hpp>
#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/ProcessUtil.hpp>
#include <OpenDesktopVR/StreamPairing.hpp>
#include <OpenDesktopVR/StreamService.hpp>

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <format>

namespace OpenDesktopVR::Host {

using namespace SettingsControls;
using Streams::StreamService;

namespace {

std::string CodeText(const std::string& code) {
  return code.size() == 6 ? code.substr(0, 3) + " " + code.substr(3) : code;
}

std::wstring PeerName(const PanelDefinition& panel) {
  return panel.mStream.mPeerName.empty() ? std::wstring {L"the other computer"} : panel.mStream.mPeerName;
}

// A fine-tuning number, with its default beside it
bool TuneDouble(const char* label, double* value, double minimum, double maximum, double defaultValue, const char* format,
  float speed, const char* help) {
  bool changed = ImGui::DragScalar(label, ImGuiDataType_Double, value, DragSpeed(speed), &minimum, &maximum, format, Clamp);
  Help(help);
  if (*value != defaultValue) {
    ImGui::SameLine();
    ImGui::PushID(label);
    if (ImGui::SmallButton("Default")) {
      *value = defaultValue;
      changed = true;
    }
    ImGui::PopID();
  }
  return changed;
}

bool TuneInt(const char* label, int* value, int minimum, int maximum, int defaultValue, const char* format, float speed,
  const char* help) {
  bool changed = ImGui::DragInt(label, value, DragSpeed(speed), minimum, maximum, format, Clamp);
  Help(help);
  if (*value != defaultValue) {
    ImGui::SameLine();
    ImGui::PushID(label);
    if (ImGui::SmallButton("Default")) {
      *value = defaultValue;
      changed = true;
    }
    ImGui::PopID();
  }
  return changed;
}

}// namespace

// The list's second line
std::string SettingsWindow::StreamLine(const PanelDefinition& panel) const {
  const auto& stream = panel.mStream;
  const bool linked = StreamService::IsLinked(panel);
  if (IsReceivingStream(panel)) {
    if (!linked) {
      return stream.mUnlinked ? "Unlinked: link again" : "Not linked yet";
    }
    const bool connected = mStreams && mStreams->Connected(panel.mID);
    return std::format("From {}{}", Utf8(PeerName(panel)), connected ? "" : " (not connected)");
  }
  if (IsSendingStream(panel)) {
    if (!linked) {
      return stream.mUnlinked ? "Unlinked: type a new code" : "Not linked yet";
    }
    const auto program = StringUtil::FileNamePart(panel.mWindow.mExecutablePath);
    const auto what = !program.empty() ? Utf8(program) : !panel.mWindow.mTitle.empty() ? Utf8(panel.mWindow.mTitle) : "A window";
    return std::format("{} to {}", what, Utf8(PeerName(panel)));
  }
  return "Stream: choose sending or receiving";
}

// "This computer...": chosen once; a linked panel keeps its side
bool SettingsWindow::StreamRoleSection(PanelDefinition& panel, bool& changed) {
  auto& stream = panel.mStream;
  if (!mStreams || !mStreams->Ready()) {
    ImGui::TextWrapped("Streams are off on this computer: its key for linking couldn't be made. The log says why.");
    return false;
  }
  if (stream.mRole != StreamRole::Unset) {
    if (stream.mLink.empty()) {
      // Not linked yet: the side can still change
      ImGui::SeparatorText("This computer");
      int role = stream.mRole == StreamRole::Sending ? 0 : 1;
      if (ImGui::RadioButton("Sends a window", &role, 0)) {
        stream.mRole = StreamRole::Sending;
        changed = true;
      }
      ImGui::SameLine();
      if (ImGui::RadioButton("Shows a window from another computer", &role, 1)) {
        stream.mRole = StreamRole::Receiving;
        changed = true;
      }
    }
    return true;
  }
  ImGui::SeparatorText("This computer...");
  ImGui::TextWrapped(
    "A stream shows a window from one computer at home on another, with its sound, and sends your clicks and typing "
    "back. Set it up on both: the computer with the window sends it, the one with the headset shows it.");
  ImGui::Spacing();
  if (ImGui::Button("Sends a window")) {
    stream.mRole = StreamRole::Sending;
    changed = true;
  }
  Help("This computer has the window: a laptop's video, for example. Pick the window after linking.");
  if (ImGui::Button("Shows a window from another computer")) {
    stream.mRole = StreamRole::Receiving;
    changed = true;
  }
  Help("This computer has the headset: the window shows here, as a panel in VR.");
  if (changed) {
    Log::Info("Panels: '{}' {}", Utf8(panel.mName), stream.mRole == StreamRole::Sending ? "sends a window" : "shows a stream");
  }
  return false;
}

// Receiving: the link, or the code that makes it
void SettingsWindow::StreamLinkSection(const PanelDefinition& panel) {
  ImGui::SeparatorText("Link");
  if (!mStreams) {
    return;
  }
  StreamFirewall();
  // No free port (ADR-054): said here, as nothing else would work
  const auto problem = mStreams->ListenProblem();
  if (!problem.empty()) {
    ImGui::TextWrapped("%s", Utf8(problem).c_str());
    ImGui::Spacing();
    RepaintInASecond();
  }
  if (StreamService::IsLinked(panel)) {
    ImGui::TextWrapped("Linked with %s.", Utf8(PeerName(panel)).c_str());
    if (problem.empty()) {
      ImGui::TextDisabled("%s", Utf8(mStreams->Describe(panel.mID)).c_str());
    }
    ImGui::TextDisabled("It reconnects by itself whenever both computers are on. Remove this panel to end the link.");
    return;
  }
  if (panel.mStream.mUnlinked) {
    ImGui::TextWrapped("%s removed its panel. To link this one again, use this code there.", Utf8(PeerName(panel)).c_str());
  }
  if (mStreams->PairingLocked()) {
    ImGui::TextWrapped("Too many wrong codes were typed. Wait a minute for a new one.");
    RepaintInASecond();
    return;
  }
  const auto code = mStreams->PairingCode(panel.mID);
  if (!code) {
    ImGui::TextDisabled("Making a code...");
    RepaintInASecond();
    return;
  }
  ImGui::TextWrapped("On the computer with the window, open Open Desktop VR, choose Add a stream..., then Sends a window, and type:");
  ImGui::PushFont(mFonts.mHeading);
  ImGui::TextUnformatted(CodeText(*code).c_str());
  ImGui::PopFont();
  const auto left = mStreams->PairingSecondsLeft().count();
  ImGui::TextDisabled("It works once, for %lld:%02lld more. Both computers need to be on the same home network.",
    static_cast<long long>(left / 60), static_cast<long long>(left % 60));
  RepaintInASecond();
}

// Receiving needs Windows' firewall to let the other computer in (SM-8):
// the one step that needs an administrator, asked for here
void SettingsWindow::StreamFirewall() {
  if (!mStreams) {
    return;
  }
  if (!mFirewallChecked) {
    mFirewallChecked = true;
    mStreams->CheckFirewall();
  }
  using Firewall = StreamService::Firewall;
  switch (mStreams->FirewallState()) {
    case Firewall::Present:
    case Firewall::Unknown:
      return;
    case Firewall::Asking:
      ImGui::TextDisabled("Waiting for Windows to allow it...");
      return;
    case Firewall::Missing:
    case Firewall::Refused:
      break;
  }
  ImGui::TextWrapped(
    "Windows' firewall doesn't let other computers reach this one yet. Allowing it adds a rule for Open Desktop VR "
    "on home networks only; Windows asks first.");
  if (mStreams->FirewallState() == Firewall::Refused) {
    ImGui::TextDisabled("Windows didn't add it. Try again, and answer Yes when Windows asks.");
  }
  if (ImGui::Button("Allow other computers at home...")) {
    mStreams->AllowStreams();
  }
  ImGui::Spacing();
}

// Sending: the code from the receiving computer, then the link's state
void SettingsWindow::StreamSendingSection(PanelDefinition& panel, bool& changed) {
  (void)changed;
  ImGui::SeparatorText("Link");
  if (!mStreams) {
    return;
  }
  if (StreamService::IsLinked(panel)) {
    if (!panel.mStream.mReceiverPanelName.empty()) {
      ImGui::TextWrapped(
        "Linked with %s, as its panel \"%s\".", Utf8(PeerName(panel)).c_str(), Utf8(panel.mStream.mReceiverPanelName).c_str());
    } else {
      ImGui::TextWrapped("Linked with %s.", Utf8(PeerName(panel)).c_str());
    }
    ImGui::TextDisabled("%s", Utf8(mStreams->Describe(panel.mID)).c_str());
    ImGui::TextDisabled("It reconnects by itself whenever both computers are on. Remove this panel to end the link.");
  } else {
    if (panel.mStream.mUnlinked) {
      ImGui::TextWrapped("%s removed its panel. Type a new code from a panel there to link again.", Utf8(PeerName(panel)).c_str());
    } else {
      ImGui::TextWrapped(
        "On the computer with the headset, add a stream that shows a window from another computer. Type the code it shows:");
    }
    if (mPairCodeFor != panel.mID) {
      mPairCodeFor = panel.mID;
      mPairCode = {};
    }
    const bool running = mStreams->PairingRunning(panel.mID);
    ImGui::BeginDisabled(running);
    ImGui::SetNextItemWidth(ImGui::CalcTextSize("000 0000").x + ImGui::GetStyle().FramePadding.x * 2);
    const bool entered = ImGui::InputText("##code", mPairCode.data(), mPairCode.size(),
      ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    std::string digits;
    for (const char c: std::string_view {mPairCode.data()}) {
      if (c >= '0' && c <= '9') {
        digits += c;
      }
    }
    ImGui::BeginDisabled(!Streams::IsPairingCode(digits));
    if ((ImGui::Button("Link") || entered) && Streams::IsPairingCode(digits)) {
      CommitTextFields();
      mStreams->Pair(panel.mID, digits);
      mPairCode = {};
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    const auto state = mStreams->PairState(panel.mID);
    if (running) {
      ImGui::TextDisabled("Linking...");
    } else if (!state.empty()) {
      ImGui::TextWrapped("%s", Utf8(state).c_str());
    }
  }
  // It sends only while Open Desktop VR runs here (decided 2026-12-21: the
  // user decides about starting with Windows; this only says so)
  if (!mAutostartOn) {
    mAutostartOn = Autostart::IsEnabled(ProcessUtil::ExecutablePath());
  }
  if (!*mAutostartOn) {
    ImGui::TextDisabled("It sends only while Open Desktop VR runs here. \"Start with Windows\" is on the General tab.");
  }
}

// Sending: where the other computer is, only if it isn't found by itself
void SettingsWindow::StreamAddressSection(PanelDefinition& panel, bool& changed) {
  ImGui::Spacing();
  if (!ImGui::CollapsingHeader("Fine tuning")) {
    return;
  }
  if (ImGui::InputText("The other computer's address", mStreamAddress.data(), mStreamAddress.size())) {
    mFieldsEdited = true;
  }
  if (ImGui::IsItemDeactivatedAfterEdit()) {
    ApplyTextFields(panel);
    mFieldsEdited = false;
    changed = true;
  }
  Help("Leave it empty: the other computer is found by itself on your home network, wherever its address moves. An "
       "address here, like 192.168.1.20, is tried as well, after that search: for a network the search doesn't get "
       "through. It must be on your home network.");
  const auto& found = panel.mStream.mPeerAddress;
  ImGui::TextDisabled("%s", found.empty() ? "Not found yet." : std::format("Last found at {}.", found).c_str());
  ImGui::TextDisabled("The picture and sound settings are on the receiving computer's panel.");
}

// Receiving: the sound's own volume, and what it does while the panel hides
void SettingsWindow::StreamSoundSection(PanelDefinition& panel, bool& changed) {
  auto& stream = panel.mStream;
  ImGui::SeparatorText("Sound");
  float volume = stream.mVolume * 100.0f;
  if (ImGui::SliderFloat("Volume", &volume, 0.0f, 100.0f, "%.0f%%", Clamp)) {
    stream.mVolume = volume / 100.0f;
    changed = true;
  }
  changed |= ImGui::Checkbox("Mute", &stream.mMuted);
  int hidden = stream.mMuteWhileHidden ? 1 : 0;
  const char* choices[] {"Keeps playing", "Mutes"};
  if (ImGui::Combo("While the panel is hidden", &hidden, choices, 2)) {
    stream.mMuteWhileHidden = hidden == 1;
    changed = true;
  }
  Help("Hiding a panel to see past it can keep its sound going.");
}

// Receiving: every value the prototype showed might need adjusting, so an
// issue can be tuned by hand (decided 2026-12-21). The picture's values go
// to the sending computer.
void SettingsWindow::StreamTuningSection(PanelDefinition& panel, bool& changed) {
  auto& stream = panel.mStream;
  const StreamConfig defaults;
  ImGui::Spacing();
  if (!ImGui::CollapsingHeader("Fine tuning")) {
    return;
  }
  // The ranges are the settings file's (PanelConfig's StreamFromJson)
  ImGui::TextWrapped("For when something's off. Each value has a button back to its default.");
  ImGui::SeparatorText("Sound and picture together");
  changed |= TuneDouble("Sound delay", &stream.mSoundDelayMs, -1000, 1000, defaults.mSoundDelayMs, "%.0f ms", 1.0f,
    "Positive plays the sound later than the picture: for sound that comes before the picture (wireless headphones "
    "make the sound later; set a negative value then).");
  changed |= ImGui::Checkbox("Time pictures to the headset", &stream.mHeadsetTiming);
  Help("Pictures are timed to when the headset shows them, where the game's runtime can say. Untick it if pictures "
       "seem late or jumpy in VR.");
  ImGui::SeparatorText("Sound buffer");
  changed |= TuneDouble("Buffer", &stream.mBufferMs, 50, 3000, defaults.mBufferMs, "%.0f ms", 2.0f,
    "How much sound is kept ready. More rides out network hiccups; the picture waits the same amount, to stay in step.");
  stream.mMaxBufferMs = std::max(stream.mMaxBufferMs, stream.mBufferMs);
  changed |= TuneDouble("Buffer at most", &stream.mMaxBufferMs, stream.mBufferMs, 5000, defaults.mMaxBufferMs, "%.0f ms", 5.0f,
    "Each gap in the sound grows the buffer, up to this.");
  changed |= TuneDouble("Growth for each gap", &stream.mUnderrunStepMs, 0, 1000, defaults.mUnderrunStepMs, "%.0f ms", 1.0f,
    "How much a gap in the sound adds to the buffer.");
  changed |= TuneDouble("Speed correction at most", &stream.mMaxRatePpm, 0, 5000, defaults.mMaxRatePpm, "%.0f ppm", 5.0f,
    "The two computers' clocks drift apart; the sound plays this much faster or slower at most to keep the buffer steady. "
    "1000 ppm is 0.1%: not heard.");
  ImGui::SeparatorText("Picture (set on the sending computer)");
  changed |= TuneInt("Average bitrate", &stream.mMeanMbps, 2, 60, defaults.mMeanMbps, "%d Mbps", 0.2f,
    "Higher is sharper, and needs a faster network.");
  stream.mPeakMbps = std::max(stream.mPeakMbps, stream.mMeanMbps);
  changed |= TuneInt("Peak bitrate", &stream.mPeakMbps, stream.mMeanMbps, 80, defaults.mPeakMbps, "%d Mbps", 0.2f,
    "The most for a moment, when the picture changes a lot.");
  changed |= TuneDouble("Full picture every", &stream.mKeyframeSeconds, 0.5, 10, defaults.mKeyframeSeconds, "%.1f s", 0.05f,
    "A lost picture is fixed by the next full one. Sooner recovers faster; later is sharper at the same bitrate.");
  changed |= TuneInt("Widest picture", &stream.mMaxWidth, 0, 8192, defaults.mMaxWidth, stream.mMaxWidth == 0 ? "The window's own" : "%d px",
    4.0f, "Smaller is lighter on both computers and the network. 0: the window's own size.");
  changed |= TuneInt("Silence after", &stream.mSilenceAfterMs, 30, 2000, defaults.mSilenceAfterMs, "%d ms", 1.0f,
    "When the window plays nothing for this long, silence is sent instead, so the sound never stalls.");
  changed |= TuneDouble("Let go of held input after", &stream.mReleaseAfterSeconds, 1, 120, defaults.mReleaseAfterSeconds, "%.0f s",
    0.1f, "A press or key held this long with nothing new is let go on the other computer, in case the link dropped.");
}

}// namespace OpenDesktopVR::Host
