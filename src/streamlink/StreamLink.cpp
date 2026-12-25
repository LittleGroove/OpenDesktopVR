// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough

#include <OpenDesktopVR/StreamLink.hpp>

#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/StreamPairing.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <nlohmann/json.hpp>

#include <cstring>
#include <format>

namespace OpenDesktopVR::Streams {

namespace {

using Json = nlohmann::json;

constexpr char PrefaceMagic[8] = {'O', 'D', 'V', 'R', 'S', 'T', 'R', 'M'};
constexpr uint8_t KindPair = 1;
constexpr uint8_t KindSession = 2;
constexpr std::size_t HandshakeLimit = 8 * 1024;
constexpr std::string_view Prologue = "Open Desktop VR streams, protocol 1";

// Plain one-byte answers, before anything is sealed
enum : uint8_t {
  StatusOk = 0,
  StatusNoCode = 1,
  StatusLocked = 2,
  StatusVersion = 3,
  StatusWrongCode = 4,
  StatusRefused = 5,
};

std::vector<uint8_t> Preface(uint8_t kind) {
  std::vector<uint8_t> bytes(PrefaceMagic, PrefaceMagic + sizeof(PrefaceMagic));
  bytes.push_back(kind);
  bytes.push_back(static_cast<uint8_t>(ProtocolVersion));
  bytes.push_back(static_cast<uint8_t>(ProtocolVersion >> 8));
  return bytes;
}

bool SendStatus(SOCKET s, uint8_t status) {
  return SendRecord(s, Bytes(&status, 1));
}

Json Parse(Bytes bytes) {
  auto json = Json::parse(bytes.begin(), bytes.end(), nullptr, false);
  return json.is_object() ? json : Json::object();
}

std::string Text(const Json& json, const char* key, std::size_t limit = 200) {
  const auto it = json.find(key);
  if (it == json.end() || !it->is_string()) {
    return {};
  }
  auto text = it->get<std::string>();
  return std::string(StringUtil::TruncateUtf8(text, limit));
}

std::vector<uint8_t> Encode(const Json& json) {
  const auto text = json.dump(-1, ' ', false, Json::error_handler_t::replace);
  return {text.begin(), text.end()};
}

Json DetailsJson(const PairDetails& details) {
  return Json {{"key", Crypto::ToHex(details.mKey)}, {"name", StringUtil::Narrow(details.mName)},
    {"panel", StringUtil::Narrow(details.mPanel)}, {"link", LinkIdText(details.mLink)}, {"app", details.mApp}};
}

bool DetailsFrom(const Json& json, PairDetails& details, bool needLink) {
  if (!Crypto::FromHex(Text(json, "key"), details.mKey)) {
    return false;
  }
  details.mName = StringUtil::Widen(Text(json, "name"));
  details.mPanel = StringUtil::Widen(Text(json, "panel"));
  details.mApp = Text(json, "app", 64);
  const bool hasLink = ParseLinkId(Text(json, "link"), details.mLink);
  return hasLink || !needLink;
}

PairResult FromStatus(uint8_t status) {
  switch (status) {
    case StatusNoCode:
      return PairResult::NoCodeOpen;
    case StatusLocked:
      return PairResult::Locked;
    case StatusVersion:
      return PairResult::Version;
    case StatusWrongCode:
      return PairResult::WrongCode;
    default:
      return PairResult::Failed;
  }
}

}// namespace

LinkId NewLinkId() {
  LinkId id {};
  Crypto::Random(id);
  return id;
}

std::string LinkIdText(const LinkId& id) {
  return Crypto::ToHex(id);
}

bool ParseLinkId(std::string_view text, LinkId& id) noexcept {
  return Crypto::FromHex(text, id);
}

std::string_view PairResultName(PairResult result) noexcept {
  switch (result) {
    case PairResult::Paired:
      return "paired";
    case PairResult::WrongCode:
      return "wrong code";
    case PairResult::NoCodeOpen:
      return "no code open";
    case PairResult::Locked:
      return "locked after too many wrong tries";
    case PairResult::Version:
      return "another version";
    case PairResult::Failed:
      return "failed";
  }
  return "?";
}

std::string_view SessionStatusName(SessionStatus status) noexcept {
  switch (status) {
    case SessionStatus::Ok:
      return "ok";
    case SessionStatus::Unlinked:
      return "unlinked";
    case SessionStatus::Version:
      return "another version";
    case SessionStatus::Refused:
      return "refused";
    case SessionStatus::Inactive:
      return "its panel isn't on";
  }
  return "?";
}

// ---- The pairing desk ------------------------------------------------------

std::chrono::steady_clock::time_point PairingDesk::Now() const {
  return mClock ? mClock() : std::chrono::steady_clock::now();
}

void PairingDesk::SetClockForTests(std::function<std::chrono::steady_clock::time_point()> clock) {
  std::scoped_lock lock(mMutex);
  mClock = std::move(clock);
}

std::string PairingDesk::Open(uint64_t panel) {
  std::scoped_lock lock(mMutex);
  const auto now = Now();
  if (mPanel != panel || mCode.empty() || now >= mExpiry) {
    mPanel = panel;
    mCode = NewPairingCode();
    mExpiry = now + CodeLife;
  }
  return mCode;
}

std::optional<std::string> PairingDesk::CodeFor(uint64_t panel) {
  std::scoped_lock lock(mMutex);
  if (mPanel != panel || mCode.empty()) {
    return std::nullopt;
  }
  if (Now() >= mExpiry) {
    mCode = NewPairingCode();
    mExpiry = Now() + CodeLife;
  }
  return mCode;
}

void PairingDesk::Close(uint64_t panel) {
  std::scoped_lock lock(mMutex);
  if (mPanel == panel) {
    Crypto::Wipe(mCode.data(), mCode.size());
    mCode.clear();
    mPanel = 0;
  }
}

bool PairingDesk::IsOpen() const {
  std::scoped_lock lock(mMutex);
  return !mCode.empty() && Now() >= mLockedUntil;
}

bool PairingDesk::IsLocked() const {
  std::scoped_lock lock(mMutex);
  return Now() < mLockedUntil;
}

std::chrono::steady_clock::time_point PairingDesk::Expiry() const {
  std::scoped_lock lock(mMutex);
  return mExpiry;
}

PairingDesk::Attempt PairingDesk::Begin() {
  std::scoped_lock lock(mMutex);
  Attempt attempt;
  const auto now = Now();
  if (now < mLockedUntil) {
    attempt.mRefusal = PairResult::Locked;
    return attempt;
  }
  if (mCode.empty()) {
    attempt.mRefusal = PairResult::NoCodeOpen;
    return attempt;
  }
  if (now >= mExpiry) {
    mCode = NewPairingCode();
    mExpiry = now + CodeLife;
  }
  attempt.mRefusal = PairResult::Paired;
  attempt.mCode = mCode;
  attempt.mPanel = mPanel;
  return attempt;
}

void PairingDesk::Finish(uint64_t panel, bool rightCode) {
  std::scoped_lock lock(mMutex);
  if (rightCode) {
    mWrongTries = 0;
    if (mPanel == panel) {
      Crypto::Wipe(mCode.data(), mCode.size());
      mCode.clear();
      mPanel = 0;
    }
    return;
  }
  if (++mWrongTries >= MaxTries) {
    mWrongTries = 0;
    mLockedUntil = Now() + LockTime;
    // A new code after a lock: the guesses so far tell nothing about it
    if (!mCode.empty()) {
      mCode = NewPairingCode();
      mExpiry = Now() + CodeLife;
    }
  }
}

// ---- Pairing over a connection -------------------------------------------

PairResult PairAsSender(const Endpoint& endpoint, std::string_view code, const PairDetails& mine, PairDetails& theirs,
  int timeoutMs, std::string& why) {
  if (!IsPairingCode(code)) {
    why = "a code is six digits";
    return PairResult::WrongCode;
  }
  int error = 0;
  auto socket = ConnectTo(endpoint, timeoutMs, error);
  if (!socket.Valid()) {
    why = "couldn't connect: " + SocketErrorText(error);
    return PairResult::Failed;
  }
  SetTimeouts(socket.Get(), timeoutMs, timeoutMs);
  const auto s = socket.Get();
  Nonce16 senderNonce {};
  Crypto::Random(senderNonce);
  std::vector<uint8_t> record;
  if (!SendRecord(s, Preface(KindPair)) || !SendRecord(s, senderNonce) || !ReceiveRecord(s, record, HandshakeLimit)
      || record.empty()) {
    why = "no answer";
    return PairResult::Failed;
  }
  if (record[0] != StatusOk || record.size() != 1 + 16) {
    why = "refused";
    return FromStatus(record[0]);
  }
  Nonce16 receiverNonce {};
  std::memcpy(receiverNonce.data(), record.data() + 1, 16);
  Pairing pairing {code, senderNonce, receiverNonce, true};
  if (!SendRecord(s, pairing.Share()) || !ReceiveRecord(s, record, HandshakeLimit) || record.size() != 32) {
    why = "no share";
    return PairResult::Failed;
  }
  Key32 peerShare {};
  std::memcpy(peerShare.data(), record.data(), 32);
  if (!pairing.Finish(peerShare)) {
    why = "a bad share";
    return PairResult::Failed;
  }
  const auto details = Encode(DetailsJson(mine));
  if (!SendRecord(s, pairing.SealDetails(details)) || !ReceiveRecord(s, record, HandshakeLimit) || record.empty()) {
    why = "no answer to the details";
    return PairResult::Failed;
  }
  if (record[0] != StatusOk) {
    return FromStatus(record[0]);
  }
  std::vector<uint8_t> opened;
  if (!pairing.OpenDetails(Bytes(record).subspan(1), opened)) {
    why = "the answer didn't open";
    return PairResult::Failed;
  }
  if (!DetailsFrom(Parse(opened), theirs, true)) {
    why = "the answer made no sense";
    return PairResult::Failed;
  }
  return PairResult::Paired;
}

namespace {

void PairAsReceiver(SOCKET s, const Crypto::KeyPair& mine, PairingDesk& desk, const AcceptHandlers& handlers) {
  std::vector<uint8_t> record;
  if (!ReceiveRecord(s, record, HandshakeLimit) || record.size() != 16) {
    return;
  }
  Nonce16 senderNonce {};
  std::memcpy(senderNonce.data(), record.data(), 16);
  const auto attempt = desk.Begin();
  if (attempt.mRefusal != PairResult::Paired) {
    SendStatus(s, attempt.mRefusal == PairResult::Locked ? StatusLocked : StatusNoCode);
    return;
  }
  Nonce16 receiverNonce {};
  Crypto::Random(receiverNonce);
  std::vector<uint8_t> answer {StatusOk};
  answer.insert(answer.end(), receiverNonce.begin(), receiverNonce.end());
  Pairing pairing {attempt.mCode, senderNonce, receiverNonce, false};
  if (!SendRecord(s, answer) || !ReceiveRecord(s, record, HandshakeLimit) || record.size() != 32) {
    return;
  }
  Key32 peerShare {};
  std::memcpy(peerShare.data(), record.data(), 32);
  if (!SendRecord(s, pairing.Share()) || !pairing.Finish(peerShare)) {
    return;
  }
  if (!ReceiveRecord(s, record, HandshakeLimit)) {
    return;
  }
  std::vector<uint8_t> opened;
  PairDetails sender;
  if (!pairing.OpenDetails(record, opened) || !DetailsFrom(Parse(opened), sender, false)) {
    desk.Finish(attempt.mPanel, false);
    Log::Info("Streams: a pairing try with the wrong code ({}locked after {})", desk.IsLocked() ? "now " : "", PairingDesk::MaxTries);
    SendStatus(s, StatusWrongCode);
    return;
  }
  desk.Finish(attempt.mPanel, true);
  const auto details = handlers.mPaired ? handlers.mPaired(attempt.mPanel, sender) : std::nullopt;
  if (!details) {
    SendStatus(s, StatusRefused);
    return;
  }
  auto mineDetails = *details;
  mineDetails.mKey = mine.mPublic;
  std::vector<uint8_t> reply {StatusOk};
  const auto sealed = pairing.SealDetails(Encode(DetailsJson(mineDetails)));
  reply.insert(reply.end(), sealed.begin(), sealed.end());
  SendRecord(s, reply);
}

}// namespace

// ---- The sealed channel -----------------------------------------------------

SecureChannel::SecureChannel(Socket socket, const TransportKeys& keys)
  : mSocket(std::move(socket)), mSend(keys.mSend), mReceive(keys.mReceive) {
}

bool SecureChannel::Send(uint8_t type, Bytes head, Bytes body) {
  std::scoped_lock lock(mSendMutex);
  mPlain.resize(1 + head.size() + body.size());
  mPlain[0] = type;
  if (!head.empty()) {
    std::memcpy(mPlain.data() + 1, head.data(), head.size());
  }
  if (!body.empty()) {
    std::memcpy(mPlain.data() + 1 + head.size(), body.data(), body.size());
  }
  mSend.Seal(mPlain, mSealed);
  const bool sent = SendRecord(mSocket.Get(), mSealed);
  if (sent) {
    mBytesSent += mSealed.size() + 4;
  }
  return sent;
}

bool SecureChannel::Receive(uint8_t& type, std::vector<uint8_t>& message) {
  if (!ReceiveRecord(mSocket.Get(), mRecord, MaxRecord + TagSize + 1)) {
    return false;
  }
  mBytesReceived += mRecord.size() + 4;
  if (!mReceive.Open(mRecord, message) || message.empty()) {
    return false;
  }
  type = message[0];
  message.erase(message.begin());
  return true;
}

void SecureChannel::Shutdown() noexcept {
  mSocket.Shutdown();
}

std::optional<Endpoint> SecureChannel::Peer() const {
  return PeerOf(mSocket.Get());
}

// ---- Sessions ---------------------------------------------------------------

std::unique_ptr<SecureChannel> OpenSession(const Endpoint& endpoint, const Crypto::KeyPair& mine, const Key32& theirs,
  const SessionHello& hello, SessionReply& reply, int timeoutMs, std::string& why) {
  reply = {};
  int error = 0;
  auto socket = ConnectTo(endpoint, timeoutMs, error);
  if (!socket.Valid()) {
    why = "couldn't connect: " + SocketErrorText(error);
    return nullptr;
  }
  SetTimeouts(socket.Get(), timeoutMs, timeoutMs);
  auto noise = NoiseIk::Initiator(mine, theirs, AsBytes(Prologue));
  const auto payload = Encode(Json {{"link", LinkIdText(hello.mLink)}, {"name", StringUtil::Narrow(hello.mName)}, {"app", hello.mApp}});
  std::vector<uint8_t> record;
  if (!SendRecord(socket.Get(), Preface(KindSession)) || !SendRecord(socket.Get(), noise.WriteFirst(payload))
      || !ReceiveRecord(socket.Get(), record, HandshakeLimit)) {
    why = "no answer";
    return nullptr;
  }
  if (record.size() == 1) {
    reply.mStatus = record[0] == StatusVersion ? SessionStatus::Version : SessionStatus::Refused;
    why = record[0] == StatusVersion ? "another version" : "refused before the handshake (its key may have changed)";
    return nullptr;
  }
  std::vector<uint8_t> opened;
  if (!noise.ReadSecond(record, opened)) {
    why = "the answer didn't open";
    return nullptr;
  }
  const auto json = Parse(opened);
  const auto status = Text(json, "status");
  reply.mStatus = status == "ok"   ? SessionStatus::Ok
    : status == "unlinked"         ? SessionStatus::Unlinked
    : status == "version"          ? SessionStatus::Version
    : status == "inactive"         ? SessionStatus::Inactive
                                   : SessionStatus::Refused;
  reply.mName = StringUtil::Widen(Text(json, "name"));
  reply.mPanel = StringUtil::Widen(Text(json, "panel"));
  if (reply.mStatus != SessionStatus::Ok) {
    why = std::string(SessionStatusName(reply.mStatus));
    return nullptr;
  }
  // Sessions are kept alive by pings every 2 s: 15 s of silence is a dead link
  SetTimeouts(socket.Get(), 15'000, 15'000);
  return std::make_unique<SecureChannel>(std::move(socket), noise.Split());
}

void AcceptConnection(Socket socket, const Crypto::KeyPair& mine, PairingDesk& desk, const AcceptHandlers& handlers,
  int timeoutMs) {
  SetStreamOptions(socket.Get());
  SetTimeouts(socket.Get(), timeoutMs, timeoutMs);
  std::vector<uint8_t> record;
  if (!ReceiveRecord(socket.Get(), record, HandshakeLimit) || record.size() != sizeof(PrefaceMagic) + 3
      || std::memcmp(record.data(), PrefaceMagic, sizeof(PrefaceMagic)) != 0) {
    return;// not ours
  }
  const uint8_t kind = record[8];
  const uint16_t version = static_cast<uint16_t>(record[9] | record[10] << 8);
  if (version != ProtocolVersion) {
    SendStatus(socket.Get(), StatusVersion);
    Log::Info("Streams: a computer running protocol {} called (this is {})", version, ProtocolVersion);
    return;
  }
  if (kind == KindPair) {
    PairAsReceiver(socket.Get(), mine, desk, handlers);
    return;
  }
  if (kind != KindSession) {
    return;
  }
  auto noise = NoiseIk::Responder(mine, AsBytes(Prologue));
  std::vector<uint8_t> payload;
  if (!ReceiveRecord(socket.Get(), record, HandshakeLimit) || !noise.ReadFirst(record, payload)) {
    SendStatus(socket.Get(), StatusRefused);
    return;
  }
  const auto json = Parse(payload);
  SessionHello hello;
  hello.mName = StringUtil::Widen(Text(json, "name"));
  hello.mApp = Text(json, "app", 64);
  SessionReply reply;
  if (!ParseLinkId(Text(json, "link"), hello.mLink)) {
    reply.mStatus = SessionStatus::Unlinked;
  } else if (handlers.mDecide) {
    reply = handlers.mDecide(noise.RemoteStatic(), hello);
  }
  const auto status = reply.mStatus == SessionStatus::Ok ? "ok"
    : reply.mStatus == SessionStatus::Unlinked           ? "unlinked"
    : reply.mStatus == SessionStatus::Version            ? "version"
    : reply.mStatus == SessionStatus::Inactive           ? "inactive"
                                                         : "refused";
  const auto answer = Encode(Json {{"status", status}, {"name", StringUtil::Narrow(reply.mName)}, {"panel", StringUtil::Narrow(reply.mPanel)}});
  if (!SendRecord(socket.Get(), noise.WriteSecond(answer)) || reply.mStatus != SessionStatus::Ok || !handlers.mSession) {
    return;
  }
  SetTimeouts(socket.Get(), 15'000, 15'000);
  const auto caller = noise.RemoteStatic();
  handlers.mSession(std::make_unique<SecureChannel>(std::move(socket), noise.Split()), caller, hello);
}

}// namespace OpenDesktopVR::Streams
