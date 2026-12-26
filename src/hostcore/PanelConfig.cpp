// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/PanelConfig.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>

namespace OpenDesktopVR::Host::PanelConfig {

using JsonUtil::Json;

namespace {

// A document's path, as stored (UTF-8): Windows' longest, with room
constexpr std::size_t MaxDocumentPathBytes = 4 * 32767;
// A file's name in a folder (UTF-8): 255 characters at most, with room
constexpr std::size_t MaxDocumentFileBytes = 4 * 260;

std::optional<uint64_t> ParseID(const std::string& text) {
  if (text.empty() || text.size() > 16) {
    return std::nullopt;
  }
  uint64_t value = 0;
  for (const char c: text) {
    value <<= 4;
    if (c >= '0' && c <= '9') {
      value |= static_cast<uint64_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      value |= static_cast<uint64_t>(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      value |= static_cast<uint64_t>(c - 'A' + 10);
    } else {
      return std::nullopt;
    }
  }
  return value == 0 ? std::nullopt : std::optional {value};
}

bool Finite(float v) {
  return std::isfinite(v);
}

}// namespace

std::string FormatColor(uint32_t rgb) {
  return std::format("#{:06X}", rgb & 0xFFFFFF);
}

std::optional<uint32_t> ParseColor(const std::string& text) {
  if (text.size() != 7 || text[0] != '#') {
    return std::nullopt;
  }
  uint32_t value = 0;
  for (std::size_t i = 1; i < text.size(); ++i) {
    const char c = text[i];
    value <<= 4;
    if (c >= '0' && c <= '9') {
      value |= static_cast<uint32_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      value |= static_cast<uint32_t>(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      value |= static_cast<uint32_t>(c - 'A' + 10);
    } else {
      return std::nullopt;
    }
  }
  return value;
}

// Streams (ADR-053): the stream block. Untrusted (hand-edited files):
// numbers are brought into range, not refused.
StreamConfig StreamFromJson(const Json& json) {
  StreamConfig stream;
  const auto role = JsonUtil::GetOr<std::string>(json, "role", "");
  stream.mRole = role == "sending" ? StreamRole::Sending : role == "receiving" ? StreamRole::Receiving : StreamRole::Unset;
  const auto hex = [&](const char* key, std::size_t size) {
    auto text = JsonUtil::GetOr<std::string>(json, key, "");
    const bool ok = text.size() == size && std::ranges::all_of(text, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
    return ok ? text : std::string {};
  };
  stream.mLink = hex("link", 32);
  stream.mPeerKey = hex("peerKey", 64);
  stream.mPeerName = StringUtil::Widen(JsonUtil::GetOr<std::string>(json, "peerName", "").substr(0, 200));
  stream.mPeerAddress = JsonUtil::GetOr<std::string>(json, "peerAddress", "").substr(0, 64);
  stream.mUnlinked = JsonUtil::GetOr<bool>(json, "unlinked", false);
  stream.mReceiverPanelName = StringUtil::Widen(JsonUtil::GetOr<std::string>(json, "receiverPanelName", "").substr(0, 200));
  const auto number = [&](const Json& from, const char* key, double fallback, double low, double high) {
    const double value = JsonUtil::GetOr<double>(from, key, fallback);
    return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
  };
  stream.mVolume = static_cast<float>(number(json, "volume", 1.0, 0.0, 2.0));// up to 200% (ADR-056)
  stream.mMuted = JsonUtil::GetOr<bool>(json, "muted", false);
  stream.mMuteWhileHidden = JsonUtil::GetOr<bool>(json, "muteWhileHidden", false);
  const auto tuning = JsonUtil::GetOr<Json>(json, "tuning", Json::object());
  const StreamConfig defaults;
  stream.mBufferMs = number(tuning, "bufferMs", defaults.mBufferMs, 50, 3000);
  stream.mMaxBufferMs = number(tuning, "maxBufferMs", defaults.mMaxBufferMs, 50, 5000);
  stream.mUnderrunStepMs = number(tuning, "underrunStepMs", defaults.mUnderrunStepMs, 0, 1000);
  stream.mMaxRatePpm = number(tuning, "maxRatePpm", defaults.mMaxRatePpm, 0, 5000);
  stream.mSoundDelayMs = number(tuning, "soundDelayMs", defaults.mSoundDelayMs, -1000, 1000);
  stream.mHeadsetTiming = JsonUtil::GetOr<bool>(tuning, "headsetTiming", defaults.mHeadsetTiming);
  stream.mMeanMbps = static_cast<int>(number(tuning, "meanMbps", defaults.mMeanMbps, 2, 60));
  stream.mPeakMbps = static_cast<int>(number(tuning, "peakMbps", defaults.mPeakMbps, 2, 80));
  stream.mKeyframeSeconds = number(tuning, "keyframeSeconds", defaults.mKeyframeSeconds, 0.5, 10);
  stream.mMaxWidth = static_cast<int>(number(tuning, "maxWidth", defaults.mMaxWidth, 0, 8192));
  stream.mSilenceAfterMs = static_cast<int>(number(tuning, "silenceAfterMs", defaults.mSilenceAfterMs, 30, 2000));
  stream.mReleaseAfterSeconds = number(tuning, "releaseAfterSeconds", defaults.mReleaseAfterSeconds, 1, 120);
  stream.mAddress = StringUtil::Widen(JsonUtil::GetOr<std::string>(json, "address", "").substr(0, 64));
  return stream;
}

Json StreamToJson(const StreamConfig& stream) {
  const char* role = stream.mRole == StreamRole::Sending ? "sending" : stream.mRole == StreamRole::Receiving ? "receiving" : "unset";
  return Json {
    {"role", role},
    {"link", stream.mLink},
    {"peerKey", stream.mPeerKey},
    {"peerName", StringUtil::Narrow(stream.mPeerName)},
    {"peerAddress", stream.mPeerAddress},
    {"unlinked", stream.mUnlinked},
    {"receiverPanelName", StringUtil::Narrow(stream.mReceiverPanelName)},
    {"volume", stream.mVolume},
    {"muted", stream.mMuted},
    {"muteWhileHidden", stream.mMuteWhileHidden},
    {"address", StringUtil::Narrow(stream.mAddress)},
    {"tuning",
      Json {
        {"bufferMs", stream.mBufferMs},
        {"maxBufferMs", stream.mMaxBufferMs},
        {"underrunStepMs", stream.mUnderrunStepMs},
        {"maxRatePpm", stream.mMaxRatePpm},
        {"soundDelayMs", stream.mSoundDelayMs},
        {"headsetTiming", stream.mHeadsetTiming},
        {"meanMbps", stream.mMeanMbps},
        {"peakMbps", stream.mPeakMbps},
        {"keyframeSeconds", stream.mKeyframeSeconds},
        {"maxWidth", stream.mMaxWidth},
        {"silenceAfterMs", stream.mSilenceAfterMs},
        {"releaseAfterSeconds", stream.mReleaseAfterSeconds},
      }},
  };
}

std::optional<PanelDefinition> FromJson(const Json& json) noexcept {
  try {
    if (!json.is_object()) {
      return std::nullopt;
    }
    PanelDefinition panel;
    panel.mExtra = json;
    const auto id = ParseID(JsonUtil::GetOr<std::string>(json, "id", ""));
    if (!id) {
      return std::nullopt;
    }
    panel.mID = *id;
    panel.mName = StringUtil::Widen(JsonUtil::GetOr<std::string>(json, "name", ""));
    const auto kind = JsonUtil::GetOr<std::string>(json, "kind", "");
    if (kind == "window") {
      panel.mKind = PanelKind::Window;
      const auto rule = WindowMatch::FromJson(JsonUtil::GetOr<Json>(json, "window", Json {}));
      if (!rule) {
        return std::nullopt;
      }
      panel.mWindow = *rule;
    } else if (kind == "testPattern") {
      panel.mKind = PanelKind::TestPattern;
      panel.mAnimated = JsonUtil::GetOr<bool>(json, "animated", true);
    } else if (kind == "document") {
      // {"path": "...", "page": 1}: the page counted from 1, as people do.
      // A folder's also {"file": "...", "filePage": 1}: the page's identity
      // (M8b, DOC-1), used first
      panel.mKind = PanelKind::Document;
      const auto document = JsonUtil::GetOr<Json>(json, "document", Json {});
      const auto path = JsonUtil::GetOr<std::string>(document, "path", "");
      if (path.empty() || path.size() > MaxDocumentPathBytes) {
        return std::nullopt;
      }
      panel.mDocumentPath = StringUtil::Widen(path);
      const auto page = JsonUtil::GetOr<double>(document, "page", 1);
      panel.mPage = std::isfinite(page) && page >= 1 && page <= UINT32_MAX ? static_cast<uint32_t>(page) - 1 : 0;
      const auto file = JsonUtil::GetOr<std::string>(document, "file", "");
      const auto filePage = JsonUtil::GetOr<double>(document, "filePage", 1);
      if (!file.empty() && file.size() <= MaxDocumentFileBytes && std::isfinite(filePage) && filePage >= 1 && filePage <= UINT32_MAX) {
        panel.mPageFile = StringUtil::Widen(file);
        panel.mFilePage = static_cast<uint32_t>(filePage) - 1;
      }
      // Turning pages by hand (M8d): both on unless turned off
      panel.mPageEdgeTaps = JsonUtil::GetOr<bool>(document, "edgeTaps", true);
      panel.mPageFlicks = JsonUtil::GetOr<bool>(document, "flicks", true);
    } else if (kind == "stream") {
      panel.mKind = PanelKind::Stream;
      panel.mStream = StreamFromJson(JsonUtil::GetOr<Json>(json, "stream", Json::object()));
      // The sending side's window, chosen like a window panel's
      if (const auto rule = WindowMatch::FromJson(JsonUtil::GetOr<Json>(json, "window", Json {}))) {
        panel.mWindow = *rule;
      }
    } else {
      return std::nullopt;// a kind this version doesn't have: skipped, kept on disk
    }
    if (const auto position = JsonUtil::Get<Json>(json, "position"); position && position->is_array() && position->size() == 3) {
      for (std::size_t i = 0; i < 3; ++i) {
        if (!(*position)[i].is_number()) {
          return std::nullopt;
        }
        panel.mPosition[i] = (*position)[i].get<float>();
      }
    }
    panel.mFaceOrigin = JsonUtil::GetOr<bool>(json, "faceOrigin", true);
    panel.mYawDegrees = JsonUtil::GetOr<float>(json, "yawDegrees", 0.0f);
    panel.mPitchDegrees = JsonUtil::GetOr<float>(json, "pitchDegrees", 0.0f);
    panel.mWidthMeters = JsonUtil::GetOr<float>(json, "widthMeters", 0.4f);
    panel.mMaxHeightMeters = JsonUtil::GetOr<float>(json, "maxHeightMeters", 0.0f);
    panel.mMaxUpdatesPerSecond = JsonUtil::GetOr<double>(json, "maxUpdatesPerSecond", 0.0);
    // How it looks: odd values are brought into range, not refused
    const auto level = [&](const char* key) {
      const float value = JsonUtil::GetOr<float>(json, key, 1.0f);
      return std::isfinite(value) ? std::clamp(value, PanelDefinition::MinimumLevel, 1.0f) : 1.0f;
    };
    panel.mOpacity = level("opacity");
    panel.mFocusedOpacity = level("focusedOpacity");
    panel.mBrightness = level("brightness");
    panel.mTintEnabled = JsonUtil::GetOr<bool>(json, "tintEnabled", false);
    panel.mTintColor = ParseColor(JsonUtil::GetOr<std::string>(json, "tintColor", "")).value_or(PanelDefinition::DefaultTintColor);
    panel.mKeepUpdatingWhenCovered = JsonUtil::GetOr<bool>(json, "keepUpdatingWhenCovered", true);
    panel.mTouch = JsonUtil::GetOr<bool>(json, "touch", true);
    panel.mScroll = JsonUtil::GetOr<bool>(json, "scroll", true);
    if (const auto keybinds = JsonUtil::Get<Json>(json, "keybinds"); keybinds && keybinds->is_object()) {
      for (std::size_t i = 0; i < Keybinds::PanelActions.size(); ++i) {
        panel.mKeybinds[i] = Keybinds::SlotsFromJson(JsonUtil::GetOr<Json>(*keybinds, Keybinds::ActionKey(Keybinds::PanelActions[i]), Json {}));
      }
    }
    panel.mEnabled = JsonUtil::GetOr<bool>(json, "enabled", true);
    // Trims in pixels (left, top, right, bottom). Fractions ("crop", test
    // rounds 4 and 5) are dropped: their size in pixels isn't known here.
    panel.mExtra.erase("crop");
    if (const auto crop = JsonUtil::Get<Json>(json, "cropPixels"); crop && crop->is_array() && crop->size() == 4) {
      uint32_t edges[4] {};
      for (std::size_t i = 0; i < 4; ++i) {
        const auto& edge = (*crop)[i];
        if (edge.is_number()) {
          const double value = edge.get<double>();
          edges[i] = std::isfinite(value) && value > 0
            ? static_cast<uint32_t>(std::min(value, static_cast<double>(Render::Crop::MaximumEdge)))
            : 0;
        }
      }
      panel.mCrop = Render::Crop {edges[0], edges[1], edges[2], edges[3]};
    }
    // Untrusted (hand-edited files): finite numbers in sensible ranges
    if (!Finite(panel.mPosition[0]) || !Finite(panel.mPosition[1]) || !Finite(panel.mPosition[2])
        || std::abs(panel.mPosition[0]) > 20 || std::abs(panel.mPosition[1]) > 20 || std::abs(panel.mPosition[2]) > 20
        || !Finite(panel.mYawDegrees) || !Finite(panel.mPitchDegrees) || std::abs(panel.mPitchDegrees) > 90
        || !Finite(panel.mWidthMeters) || panel.mWidthMeters < 0.02f || panel.mWidthMeters > 10
        || !Finite(panel.mMaxHeightMeters) || panel.mMaxHeightMeters < 0 || panel.mMaxHeightMeters > 10
        || !std::isfinite(panel.mMaxUpdatesPerSecond) || panel.mMaxUpdatesPerSecond < 0) {
      return std::nullopt;
    }
    return panel;
  } catch (...) {
    return std::nullopt;
  }
}

Json ToJson(const PanelDefinition& panel) {
  // Start from what was read, so unknown fields survive (ST-5)
  Json json = panel.mExtra.is_object() ? panel.mExtra : Json::object();
  json["id"] = std::format("{:016x}", panel.mID);
  json["name"] = StringUtil::Narrow(panel.mName);
  if (panel.mKind == PanelKind::Window) {
    json["kind"] = "window";
    json["window"] = WindowMatch::ToJson(panel.mWindow);
    json.erase("animated");
    json.erase("document");
  } else if (panel.mKind == PanelKind::Document) {
    json["kind"] = "document";
    // Into what was read: a newer version's fields in it stay (ST-5)
    auto& document = json["document"];
    if (!document.is_object()) {
      document = Json::object();
    }
    document["path"] = StringUtil::Narrow(panel.mDocumentPath);
    document["page"] = static_cast<uint64_t>(panel.mPage) + 1;
    if (panel.mPageFile.empty()) {
      document.erase("file");
      document.erase("filePage");
    } else {
      document["file"] = StringUtil::Narrow(panel.mPageFile);
      document["filePage"] = static_cast<uint64_t>(panel.mFilePage) + 1;
    }
    document["edgeTaps"] = panel.mPageEdgeTaps;
    document["flicks"] = panel.mPageFlicks;
    json.erase("animated");
    json.erase("window");
  } else if (panel.mKind == PanelKind::Stream) {
    json["kind"] = "stream";
    json["stream"] = StreamToJson(panel.mStream);
    if (panel.mWindow == WindowMatch::Rule {}) {
      json.erase("window");
    } else {
      json["window"] = WindowMatch::ToJson(panel.mWindow);
    }
    json.erase("animated");
    json.erase("document");
  } else {
    json["kind"] = "testPattern";
    json["animated"] = panel.mAnimated;
    json.erase("window");
    json.erase("document");
    json.erase("stream");
  }
  json["position"] = Json::array({panel.mPosition[0], panel.mPosition[1], panel.mPosition[2]});
  json["faceOrigin"] = panel.mFaceOrigin;
  json["yawDegrees"] = panel.mYawDegrees;
  json["pitchDegrees"] = panel.mPitchDegrees;
  json["widthMeters"] = panel.mWidthMeters;
  if (panel.mMaxHeightMeters > 0) {
    json["maxHeightMeters"] = panel.mMaxHeightMeters;
  } else {
    json.erase("maxHeightMeters");
  }
  json["maxUpdatesPerSecond"] = panel.mMaxUpdatesPerSecond;
  json["enabled"] = panel.mEnabled;
  const auto& crop = panel.mCrop;
  json["cropPixels"] = Json::array({crop.mLeft, crop.mTop, crop.mRight, crop.mBottom});
  json["opacity"] = panel.mOpacity;
  json["focusedOpacity"] = panel.mFocusedOpacity;
  json["brightness"] = panel.mBrightness;
  json["tintEnabled"] = panel.mTintEnabled;
  json["tintColor"] = FormatColor(panel.mTintColor);
  json["keepUpdatingWhenCovered"] = panel.mKeepUpdatingWhenCovered;
  json["touch"] = panel.mTouch;
  json["scroll"] = panel.mScroll;
  Json keybinds = Json::object();
  for (std::size_t i = 0; i < Keybinds::PanelActions.size(); ++i) {
    keybinds[Keybinds::ActionKey(Keybinds::PanelActions[i])] = Keybinds::ToJson(panel.mKeybinds[i]);
  }
  json["keybinds"] = std::move(keybinds);
  return json;
}

Keybinds::Slots ReadGlobalKeybinds(const Json& settings, Keybinds::ActionKind kind) {
  const auto keybinds = JsonUtil::GetOr<Json>(settings, "keybinds", Json {});
  return Keybinds::SlotsFromJson(JsonUtil::GetOr<Json>(keybinds, Keybinds::ActionKey(kind), Json {}));
}

void WriteGlobalKeybinds(Json& settings, Keybinds::ActionKind kind, const Keybinds::Slots& slots) {
  // Other entries in "keybinds" (a newer version's) are kept (ST-5)
  Json keybinds = JsonUtil::GetOr<Json>(settings, "keybinds", Json::object());
  if (!keybinds.is_object()) {
    keybinds = Json::object();
  }
  keybinds[Keybinds::ActionKey(kind)] = Keybinds::ToJson(slots);
  settings["keybinds"] = std::move(keybinds);
}

std::optional<std::vector<PanelDefinition>> Read(const Json& settings, std::size_t* skipped) {
  const auto list = JsonUtil::Get<Json>(settings, "panels");
  if (!list || !list->is_array()) {
    if (skipped) {
      *skipped = 0;
    }
    return std::nullopt;
  }
  return JsonUtil::ParseEach<PanelDefinition>(*list, [](const Json& entry) { return FromJson(entry); }, skipped);
}

void Write(Json& settings, std::span<const PanelDefinition> panels) {
  // Entries this version couldn't read stay in the list, untouched (ST-5)
  Json list = Json::array();
  for (const auto& panel: panels) {
    list.push_back(ToJson(panel));
  }
  if (const auto old = JsonUtil::Get<Json>(settings, "panels"); old && old->is_array()) {
    for (const auto& entry: *old) {
      if (!FromJson(entry)) {
        list.push_back(entry);
      }
    }
  }
  settings["panels"] = std::move(list);
}

}// namespace OpenDesktopVR::Host::PanelConfig
