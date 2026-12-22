// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/Redaction.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <Windows.h>

#include <ShlObj.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>

namespace OpenDesktopVR::Diagnostics {

namespace {

char Lower(char c) noexcept {
  return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

bool MatchesAt(std::string_view text, std::size_t at, std::string_view word) noexcept {
  if (at + word.size() > text.size()) {
    return false;
  }
  for (std::size_t i = 0; i < word.size(); ++i) {
    if (Lower(text[at + i]) != Lower(word[i])) {
      return false;
    }
  }
  return true;
}

std::string ReplaceAll(std::string_view text, std::string_view from, std::string_view to) {
  if (from.empty()) {
    return std::string {text};
  }
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    if (MatchesAt(text, i, from)) {
      out += to;
      i += from.size();
    } else {
      out += text[i++];
    }
  }
  return out;
}

bool IsSeparator(char c) noexcept {
  return c == '\\' || c == '/';
}

// "<sep>Users<sep>" then a name: the name becomes <user>
std::string RedactUserFolders(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    if (IsSeparator(text[i]) && MatchesAt(text, i + 1, "users")) {
      // the separators after "Users"
      std::size_t j = i + 1 + 5;
      std::size_t separators = 0;
      while (j < text.size() && IsSeparator(text[j])) {
        ++j;
        ++separators;
      }
      if (separators > 0) {
        std::size_t end = j;
        while (end < text.size() && !IsSeparator(text[end]) && text[end] != '"' && text[end] != '\'' && text[end] != '\r'
               && text[end] != '\n' && text[end] != ';' && text[end] != ',' && text[end] != ')') {
          ++end;
        }
        const auto name = text.substr(j, end - j);
        out.append(text.substr(i, j - i));
        const bool keep = name.empty() || MatchesAt(name, 0, "public") || MatchesAt(name, 0, "default")
          || MatchesAt(name, 0, "all users") || name.front() == '<' || name.front() == '%';
        out.append(keep ? std::string {name} : std::string {"<user>"});
        i = end;
        continue;
      }
    }
    out += text[i++];
  }
  return out;
}

bool IsWordChar(char c) noexcept {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || static_cast<unsigned char>(c) >= 0x80;
}

// `word` where it stands alone (not inside a longer word), in any case
std::string ReplaceWord(std::string_view text, std::string_view word, std::string_view to) {
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    if (MatchesAt(text, i, word) && (i == 0 || !IsWordChar(text[i - 1]))
        && (i + word.size() == text.size() || !IsWordChar(text[i + word.size()]))) {
      out += to;
      i += word.size();
    } else {
      out += text[i++];
    }
  }
  return out;
}

// The string value after `"key"` and a colon; its bounds in `text`
struct JsonValue {
  std::size_t mBegin {0};
  std::size_t mEnd {0};
};
std::optional<JsonValue> JsonStringAfter(std::string_view text, std::size_t keyEnd) {
  std::size_t i = keyEnd;
  while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) {
    ++i;
  }
  if (i >= text.size() || text[i] != ':') {
    return std::nullopt;
  }
  ++i;
  while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) {
    ++i;
  }
  if (i >= text.size() || text[i] != '"') {
    return std::nullopt;
  }
  const std::size_t begin = ++i;
  while (i < text.size() && text[i] != '"') {
    i += text[i] == '\\' ? 2 : 1;
  }
  if (i >= text.size()) {
    return std::nullopt;
  }
  return JsonValue {begin, i};
}

constexpr std::string_view StreamFields[] {"\"peerName\"", "\"peerAddress\"", "\"address\""};

// Streams' names and addresses in settings: their values go
std::string RedactStreamFields(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    bool replaced = false;
    for (const auto field: StreamFields) {
      if (text.compare(i, field.size(), field) != 0) {
        continue;
      }
      if (const auto value = JsonStringAfter(text, i + field.size())) {
        out.append(text.substr(i, value->mBegin - i));
        if (value->mEnd > value->mBegin) {
          out += field == StreamFields[0] ? "<computer>" : "<address>";
        }
        i = value->mEnd;
        replaced = true;
      }
      break;
    }
    if (!replaced) {
      out += text[i++];
    }
  }
  return out;
}

// A dotted IPv4 address at `at` (not part of a longer number or version):
// its length, and its four parts
std::optional<std::size_t> Ipv4At(std::string_view text, std::size_t at, std::array<int, 4>& parts) {
  if (at > 0 && (std::isdigit(static_cast<unsigned char>(text[at - 1])) || text[at - 1] == '.')) {
    return std::nullopt;
  }
  std::size_t i = at;
  for (int part = 0; part < 4; ++part) {
    if (part > 0) {
      if (i >= text.size() || text[i] != '.') {
        return std::nullopt;
      }
      ++i;
    }
    const std::size_t start = i;
    int value = 0;
    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i])) && i - start < 3) {
      value = value * 10 + (text[i] - '0');
      ++i;
    }
    if (i == start || value > 255) {
      return std::nullopt;
    }
    parts[part] = value;
  }
  if (i < text.size() && (std::isdigit(static_cast<unsigned char>(text[i]))
        || (text[i] == '.' && i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1]))))) {
    return std::nullopt;// a longer number, or a five-part version
  }
  return i - at;
}

bool IsPrivate(const std::array<int, 4>& a) noexcept {
  return a[0] == 10 || (a[0] == 172 && a[1] >= 16 && a[1] <= 31) || (a[0] == 192 && a[1] == 168)
    || (a[0] == 169 && a[1] == 254) || (a[0] == 100 && a[1] >= 64 && a[1] <= 127);
}

std::string RedactPrivateAddresses(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    std::array<int, 4> parts {};
    if (std::isdigit(static_cast<unsigned char>(text[i]))) {
      if (const auto length = Ipv4At(text, i, parts); length && IsPrivate(parts)) {
        out += "<address>";
        i += *length;
        continue;
      }
    }
    out += text[i++];
  }
  return out;
}

std::string Doubled(std::string_view path) {
  std::string out;
  for (const char c: path) {
    out += c;
    if (c == '\\') {
      out += '\\';
    }
  }
  return out;
}

}// namespace

Redaction Redaction::ForProfile(std::string_view profileFolder) {
  Redaction redaction;
  std::string folder {profileFolder};
  while (!folder.empty() && IsSeparator(folder.back())) {
    folder.pop_back();
  }
  if (folder.size() < 4) {
    return redaction;// not a real profile path: nothing to do
  }
  std::string forward = folder;
  std::ranges::replace(forward, '\\', '/');
  // The longest spelling first, so a doubled one isn't half-replaced
  redaction.mFolders.emplace_back(Doubled(folder), "%USERPROFILE%");
  redaction.mFolders.emplace_back(folder, "%USERPROFILE%");
  redaction.mFolders.emplace_back(forward, "%USERPROFILE%");
  return redaction;
}

Redaction Redaction::ForThisUser() {
  PWSTR path = nullptr;
  std::string profile;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &path)) && path) {
    profile = StringUtil::Narrow(path);
  }
  CoTaskMemFree(path);
  return ForProfile(profile);
}

std::string Redact(std::string_view text, const Redaction& redaction) {
  std::string out {text};
  for (const auto& [from, to]: redaction.mFolders) {
    out = ReplaceAll(out, from, to);
  }
  out = RedactStreamFields(out);
  for (const auto& name: redaction.mComputerNames) {
    if (name.size() >= 3) {
      out = ReplaceWord(out, name, "<computer>");
    }
  }
  out = RedactPrivateAddresses(out);
  return RedactUserFolders(out);
}

std::vector<std::string> StreamPeerNames(std::string_view json) {
  std::vector<std::string> names;
  constexpr std::string_view key = "\"peerName\"";
  for (std::size_t at = json.find(key); at != std::string_view::npos; at = json.find(key, at + key.size())) {
    if (const auto value = JsonStringAfter(json, at + key.size()); value && value->mEnd > value->mBegin) {
      std::string name {json.substr(value->mBegin, value->mEnd - value->mBegin)};
      if (std::ranges::find(names, name) == names.end()) {
        names.push_back(std::move(name));
      }
    }
  }
  return names;
}

}// namespace OpenDesktopVR::Diagnostics
