// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams' link (ADR-053, doc 16): the cryptography against published test
// vectors, pairing with a code (SM-6), sessions (SM-5, SM-13), the sealed
// channel, discovery and the machine key (SM-10). Everything on this
// computer's loopback; the real firewall is never touched.
//
// Test vectors:
// - ChaCha20-Poly1305: RFC 8439, section 2.8.2.
// - Noise_IK_25519_ChaChaPoly_BLAKE2b: the cacophony project's vectors
//   (github.com/haskell-cryptography/cacophony, vectors/cacophony.txt;
//   released into the public domain), the case without a pre-shared key.

#include "check.hpp"

#include <OpenDesktopVR/StreamCrypto.hpp>
#include <OpenDesktopVR/StreamDiscovery.hpp>
#include <OpenDesktopVR/StreamKeys.hpp>
#include <OpenDesktopVR/StreamLink.hpp>
#include <OpenDesktopVR/StreamNet.hpp>
#include <OpenDesktopVR/StreamNoise.hpp>
#include <OpenDesktopVR/StreamPairing.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>

using namespace OpenDesktopVR;
using namespace OpenDesktopVR::Streams;
using namespace OpenDesktopVR::Testing;
using namespace std::chrono_literals;

namespace {

std::vector<uint8_t> Hex(std::string_view text) {
  std::vector<uint8_t> bytes(text.size() / 2);
  Crypto::FromHex(text, bytes);
  return bytes;
}

Key32 Key(std::string_view text) {
  Key32 key {};
  Crypto::FromHex(text, key);
  return key;
}

bool Same(Bytes a, Bytes b) {
  return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
}

// A listener on this computer's loopback, on a port Windows picks
struct LoopbackListener {
  Socket mSocket;
  uint16_t mPort {0};
  LoopbackListener() {
    int error = 0;
    mSocket = Listen(Loopback(), 0, error);
    sockaddr_in local {};
    int size = sizeof(local);
    getsockname(mSocket.Get(), reinterpret_cast<sockaddr*>(&local), &size);
    mPort = ntohs(local.sin_port);
  }
  Socket Accept() {
    return Socket {accept(mSocket.Get(), nullptr, nullptr)};
  }
  Endpoint Where() const {
    return {Loopback(), mPort};
  }
};

}// namespace

int main() {
  Winsock winsock;

  Scenario("ChaCha20-Poly1305 matches RFC 8439's example (2.8.2)", [] {
    Key32 key {};
    for (int i = 0; i < 32; ++i) {
      key[i] = static_cast<uint8_t>(0x80 + i);
    }
    const std::array<uint8_t, 12> nonce {0x07, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47};
    const auto ad = Hex("50515253c0c1c2c3c4c5c6c7");
    const std::string_view plain =
      "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    std::vector<uint8_t> sealed(plain.size() + TagSize);
    Crypto::SealIetf(sealed, key, nonce, ad, AsBytes(plain));
    const auto expected = Hex(
      "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
      "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc3ff4def08e4b7a9de576d26586cec64b6116"
      "1ae10b594f09e26a7e902ecbd0600691");
    Check(Same(sealed, expected), "the cipher text and tag are the RFC's");
    std::vector<uint8_t> opened(plain.size());
    Check(Crypto::OpenIetf(opened, key, nonce, ad, sealed) && Same(opened, AsBytes(plain)), "it opens to the plain text");
    sealed[10] ^= 1;
    Check(!Crypto::OpenIetf(opened, key, nonce, ad, sealed), "a changed byte doesn't open");
  });

  Scenario("Noise IK matches the published vector, message for message", [] {
    const auto prologue = Hex("4a6f686e2047616c74");
    const auto initiatorStatic = Crypto::KeyPairFromSecret(Key("e61ef9919cde45dd5f82166404bd08e38bceb5dfdfded0a34c8df7ed542214d1"));
    const auto responderStatic = Crypto::KeyPairFromSecret(Key("4a3acbfdb163dec651dfa3194dece676d437029c62a408b4c5ea9114246e4893"));
    Check(responderStatic.mPublic == Key("31e0303fd6418d2f8c0e78b91f22e8caed0fbe48656dcf4767e4834f701b8f62"),
      "the responder's public key is the vector's");
    auto initiator = NoiseIk::Initiator(initiatorStatic, responderStatic.mPublic, prologue);
    initiator.SetEphemeralForTests(Key("893e28b9dc6ca8d611ab664754b8ceb7bac5117349a4439a6b0569da977c464a"));
    auto responder = NoiseIk::Responder(responderStatic, prologue);
    responder.SetEphemeralForTests(Key("bbdb4cdbd309f1a1f2e1456967fe288cadd6f712d65dc7b7793d5e63da6b375b"));

    const auto first = initiator.WriteFirst(Hex("4c756477696720766f6e204d69736573"));
    Check(Same(first, Hex("ca35def5ae56cec33dc2036731ab14896bc4c75dbb07a61f879f8e3afa4c7944ba83a447b38c83e327ad936929812f62488484"
                          "7b7831e95e197b2f797088efdd2f88f1db7e1fb0e99c64419097af91cee64e470f4b6fcd9298ce0b56fe20f86e13bf70439c538e"
                          "3602a7127af71a29cc")),
      "message 1 is the vector's");
    std::vector<uint8_t> payload;
    Check(responder.ReadFirst(first, payload) && Same(payload, Hex("4c756477696720766f6e204d69736573")), "the responder reads it");
    Check(responder.RemoteStatic() == initiatorStatic.mPublic, "and learns who's calling");
    const auto second = responder.WriteSecond(Hex("4d757272617920526f746862617264"));
    Check(Same(second, Hex("95ebc60d2b1fa672c1f46a8aa265ef51bfe38e7ccb39ec5be34069f1448088439f069b267a06b3de3ecb1043bcb098e9af91d9c6"
                           "4748d998c7b47890871571")),
      "message 2 is the vector's");
    Check(initiator.ReadSecond(second, payload) && Same(payload, Hex("4d757272617920526f746862617264")), "the initiator reads it");
    const auto initiatorKeys = initiator.Split();
    const auto responderKeys = responder.Split();
    Check(Same(initiatorKeys.mHandshakeHash, Hex("1c8fa891cb414fedba6daa7c6f4ae0a6d98e5f9768cc9cecd27e805614943ee9c8a1b27fbfb76dc1"
                                                 "97255c8aa69f6b4285c423840b8bedf45e652ca64f797d81")),
      "the handshake hash is the vector's");
    CipherState initiatorSends {initiatorKeys.mSend};
    CipherState responderSends {responderKeys.mSend};
    std::vector<uint8_t> sealed;
    initiatorSends.Seal(Hex("462e20412e20486179656b"), sealed);
    Check(Same(sealed, Hex("cd54383060e7a28434cca27fb1cc524cfbabeb18181589df219d07")), "transport message 3 is the vector's");
    responderSends.Seal(Hex("4361726c204d656e676572"), sealed);
    Check(Same(sealed, Hex("a856d3bf0246bfc476c655009cd1ed677b8dcc5b349ae8ef2a05f2")), "transport message 4 is the vector's");
  });

  Scenario("Noise IK refuses the wrong responder key and altered messages", [] {
    const auto alice = Crypto::NewKeyPair();
    const auto bob = Crypto::NewKeyPair();
    const auto mallory = Crypto::NewKeyPair();
    auto initiator = NoiseIk::Initiator(alice, mallory.mPublic, AsBytes("p"));
    auto responder = NoiseIk::Responder(bob, AsBytes("p"));
    std::vector<uint8_t> payload;
    Check(!responder.ReadFirst(initiator.WriteFirst(AsBytes("hi")), payload), "a message for another key doesn't open");
    auto honest = NoiseIk::Initiator(alice, bob.mPublic, AsBytes("p"));
    auto first = honest.WriteFirst(AsBytes("hi"));
    first[40] ^= 1;
    auto responder2 = NoiseIk::Responder(bob, AsBytes("p"));
    Check(!responder2.ReadFirst(first, payload), "an altered first message doesn't open");
    auto responder3 = NoiseIk::Responder(bob, AsBytes("other prologue"));
    auto honest2 = NoiseIk::Initiator(alice, bob.mPublic, AsBytes("p"));
    Check(!responder3.ReadFirst(honest2.WriteFirst(AsBytes("hi")), payload), "another prologue doesn't open");
    Check(!responder2.ReadFirst(std::vector<uint8_t>(10), payload), "a short message is refused");
  });

  Scenario("Pairing: the right code agrees, a wrong one doesn't (SM-6)", [] {
    Nonce16 a {};
    Nonce16 b {};
    Crypto::Random(a);
    Crypto::Random(b);
    Pairing sender {"123456", a, b, true};
    Pairing receiver {"123456", a, b, false};
    Check(sender.Finish(receiver.Share()) && receiver.Finish(sender.Share()), "both finish");
    std::vector<uint8_t> opened;
    Check(receiver.OpenDetails(sender.SealDetails(AsBytes("sender")), opened) && Same(opened, AsBytes("sender")),
      "the receiver opens the sender's details");
    Check(sender.OpenDetails(receiver.SealDetails(AsBytes("receiver")), opened) && Same(opened, AsBytes("receiver")),
      "and the sender the receiver's");
    Check(!sender.OpenDetails(sender.SealDetails(AsBytes("x")), opened), "a side can't open its own (a reflection)");

    Pairing guess {"123457", a, b, true};
    Pairing honest {"123456", a, b, false};
    Check(guess.Finish(honest.Share()) && honest.Finish(guess.Share()), "a wrong code still finishes");
    Check(!honest.OpenDetails(guess.SealDetails(AsBytes("x")), opened), "but its details don't open");
    Check(Pairing("123456", a, b, true).Share() != Pairing("123456", a, b, true).Share(), "every share is fresh");
    Pairing low {"123456", a, b, true};
    Check(!low.Finish(Key32 {}), "a low-order share is refused");
    Check(IsPairingCode("000123") && !IsPairingCode("12345") && !IsPairingCode("12a456") && !IsPairingCode("1234567"),
      "a code is six digits");
    bool allSix = true;
    for (int i = 0; i < 200; ++i) {
      allSix &= IsPairingCode(NewPairingCode());
    }
    Check(allSix, "new codes are six digits");
  });

  Scenario("The pairing desk: one code, used once, 5 tries then a minute's lock (SM-6)", [] {
    PairingDesk desk;
    auto now = std::chrono::steady_clock::now();
    desk.SetClockForTests([&now] { return now; });
    Check(desk.Begin().mRefusal == PairResult::NoCodeOpen, "no code: refused");
    const auto code = desk.Open(7);
    Check(IsPairingCode(code) && desk.CodeFor(7) == code, "panel 7 has a code");
    Check(!desk.CodeFor(8), "panel 8 doesn't");
    const auto other = desk.Open(8);
    Check(!desk.CodeFor(7) && desk.CodeFor(8) == other, "another panel takes the code over");
    for (int i = 0; i < PairingDesk::MaxTries - 1; ++i) {
      desk.Finish(8, false);
    }
    Check(!desk.IsLocked(), "4 wrong tries: not locked");
    desk.Finish(8, false);
    Check(desk.IsLocked() && desk.Begin().mRefusal == PairResult::Locked, "the 5th locks it");
    Check(desk.CodeFor(8) != other, "and the code changed");
    now += PairingDesk::LockTime + 1s;
    Check(!desk.IsLocked() && desk.Begin().mRefusal == PairResult::Paired, "a minute later it's open again");
    const auto before = *desk.CodeFor(8);
    now += PairingDesk::CodeLife + 1s;
    Check(desk.CodeFor(8) != before, "after 10 minutes the code changes");
    const auto attempt = desk.Begin();
    desk.Finish(attempt.mPanel, true);
    Check(!desk.CodeFor(8) && desk.Begin().mRefusal == PairResult::NoCodeOpen, "a right code closes it: used once");
  });

  const auto receiverKey = Crypto::NewKeyPair();
  const auto senderKey = Crypto::NewKeyPair();
  LinkId storedLink {};
  std::atomic<int> paired {0};

  Scenario("Pairing over a connection: right, wrong, none open, locked", [&] {
    LoopbackListener listener;
    PairingDesk desk;
    AcceptHandlers handlers;
    handlers.mPaired = [&](uint64_t panel, const PairDetails& sender) -> std::optional<PairDetails> {
      ++paired;
      Check(panel == 42 && sender.mKey == senderKey.mPublic && sender.mName == L"Laptop", "the receiver got the sender's details");
      PairDetails mine;
      mine.mName = L"Desk PC";
      mine.mPanel = L"Shows";
      mine.mLink = NewLinkId();
      storedLink = mine.mLink;
      return mine;
    };
    std::atomic<bool> stop {false};
    std::thread server([&] {
      while (!stop) {
        auto connection = listener.Accept();
        if (!connection.Valid() || stop) {
          break;
        }
        AcceptConnection(std::move(connection), receiverKey, desk, handlers, 5000);
      }
    });
    PairDetails mine;
    mine.mKey = senderKey.mPublic;
    mine.mName = L"Laptop";
    PairDetails theirs;
    std::string why;
    Check(PairAsSender(listener.Where(), "000000", mine, theirs, 5000, why) == PairResult::NoCodeOpen, "no code open: said so");
    const auto code = desk.Open(42);
    const std::string wrong = code == "000000" ? "000001" : "000000";
    Check(PairAsSender(listener.Where(), wrong, mine, theirs, 5000, why) == PairResult::WrongCode, "a wrong code: said so");
    Check(PairAsSender(listener.Where(), code, mine, theirs, 5000, why) == PairResult::Paired, "the right code pairs");
    Check(theirs.mKey == receiverKey.mPublic && theirs.mName == L"Desk PC" && theirs.mPanel == L"Shows" && theirs.mLink == storedLink,
      "the sender got the receiver's key, names and link");
    Check(PairAsSender(listener.Where(), code, mine, theirs, 5000, why) == PairResult::NoCodeOpen, "the code was used once");
    const auto next = desk.Open(42);
    const std::string wrong2 = next == "111111" ? "222222" : "111111";
    for (int i = 0; i < PairingDesk::MaxTries; ++i) {
      PairAsSender(listener.Where(), wrong2, mine, theirs, 5000, why);
    }
    Check(PairAsSender(listener.Where(), desk.CodeFor(42).value_or(""), mine, theirs, 5000, why) == PairResult::Locked,
      "after 5 wrong tries even the right code waits");
    Check(paired == 1, "only the right code stored a link");
    stop = true;
    listener.mSocket.Shutdown();
    listener.mSocket.Close();
    server.join();
  });

  Scenario("Sessions: a known link is accepted and sealed both ways; others aren't (SM-5, SM-13)", [&] {
    LoopbackListener listener;
    PairingDesk desk;
    std::unique_ptr<SecureChannel> accepted;
    std::mutex acceptedMutex;
    std::condition_variable acceptedReady;
    AcceptHandlers handlers;
    const auto keptLink = NewLinkId();// a link kept, but its panel isn't on (ADR-054)
    handlers.mDecide = [&](const Key32& caller, const SessionHello& hello) {
      SessionReply reply;
      reply.mName = L"Desk PC";
      reply.mPanel = L"Shows";
      reply.mStatus = caller == senderKey.mPublic && hello.mLink == storedLink ? SessionStatus::Ok
        : caller == senderKey.mPublic && hello.mLink == keptLink             ? SessionStatus::Inactive
                                                                             : SessionStatus::Unlinked;
      return reply;
    };
    handlers.mSession = [&](std::unique_ptr<SecureChannel> channel, const Key32&, const SessionHello&) {
      std::scoped_lock lock(acceptedMutex);
      accepted = std::move(channel);
      acceptedReady.notify_all();
    };
    std::atomic<bool> stop {false};
    std::thread server([&] {
      while (!stop) {
        auto connection = listener.Accept();
        if (!connection.Valid() || stop) {
          break;
        }
        AcceptConnection(std::move(connection), receiverKey, desk, handlers, 5000);
      }
    });
    SessionHello hello;
    hello.mLink = storedLink;
    hello.mName = L"Laptop";
    SessionReply reply;
    std::string why;
    auto channel = OpenSession(listener.Where(), senderKey, receiverKey.mPublic, hello, reply, 5000, why);
    Check(channel && reply.mStatus == SessionStatus::Ok && reply.mPanel == L"Shows", "the linked sender gets a session");
    {
      std::unique_lock lock(acceptedMutex);
      acceptedReady.wait_for(lock, 5s, [&] { return accepted != nullptr; });
    }
    Check(accepted != nullptr, "and the receiver gets its channel");
    if (channel && accepted) {
      std::vector<uint8_t> big(3 * 1024 * 1024);
      for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<uint8_t>(i * 7);
      }
      // Received on its own thread, as a session's receiver is: a message
      // larger than the socket's buffers waits for the other end to read
      uint8_t type = 0;
      std::vector<uint8_t> message;
      bool received = false;
      std::thread reader([&] { received = accepted->Receive(type, message); });
      Check(channel->Send(2, AsBytes("head"), big), "a 3 MB message goes");
      reader.join();
      Check(received && type == 2 && message.size() == 4 + big.size() && std::memcmp(message.data(), "head", 4) == 0
              && std::memcmp(message.data() + 4, big.data(), big.size()) == 0,
        "and arrives whole");
      Check(accepted->Send(3, AsBytes("back")) && channel->Receive(type, message) && type == 3 && Same(message, AsBytes("back")),
        "the other way too");
      // A reader waiting on a peer that stays open and says nothing wakes at
      // once when its own side shuts down. Shutting a socket down alone
      // doesn't wake a waiting read on Windows: it waited out its 15 s
      // timeout (found 2026-12-25), and a new session waited behind it.
      std::chrono::steady_clock::time_point woke;
      std::thread waiting([&] {
        uint8_t t = 0;
        std::vector<uint8_t> m;
        channel->Receive(t, m);
        woke = std::chrono::steady_clock::now();
      });
      std::this_thread::sleep_for(300ms);
      const auto shut = std::chrono::steady_clock::now();
      channel->Shutdown();
      waiting.join();
      const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(woke - shut).count();
      Check(took < 1000, std::format("shutting a channel down wakes its waiting reader at once ({} ms)", took));
    }
    SessionHello stranger = hello;
    stranger.mLink = NewLinkId();
    auto refused = OpenSession(listener.Where(), senderKey, receiverKey.mPublic, stranger, reply, 5000, why);
    Check(!refused && reply.mStatus == SessionStatus::Unlinked, "an unknown link is told it's unlinked");
    SessionHello kept = hello;
    kept.mLink = keptLink;
    refused = OpenSession(listener.Where(), senderKey, receiverKey.mPublic, kept, reply, 5000, why);
    Check(!refused && reply.mStatus == SessionStatus::Inactive && reply.mPanel == L"Shows",
      "a link kept but not on now is told so, not unlinked (ADR-054)");
    const auto impostor = Crypto::NewKeyPair();
    refused = OpenSession(listener.Where(), impostor, receiverKey.mPublic, hello, reply, 5000, why);
    Check(!refused && reply.mStatus == SessionStatus::Unlinked, "the right link from another key is refused");
    const auto wrongReceiver = Crypto::NewKeyPair();
    refused = OpenSession(listener.Where(), senderKey, wrongReceiver.mPublic, hello, reply, 5000, why);
    Check(!refused && reply.mStatus == SessionStatus::Refused, "a receiver with another key can't answer");
    stop = true;
    listener.mSocket.Shutdown();
    listener.mSocket.Close();
    server.join();
  });

  Scenario("Another protocol version is told plainly", [&] {
    LoopbackListener listener;
    std::thread server([&] {
      auto connection = listener.Accept();
      PairingDesk desk;
      AcceptConnection(std::move(connection), receiverKey, desk, {}, 5000);
    });
    int error = 0;
    auto s = ConnectTo(listener.Where(), 5000, error);
    const uint8_t preface[] = {'O', 'D', 'V', 'R', 'S', 'T', 'R', 'M', 2, 99, 0};
    std::vector<uint8_t> record;
    Check(SendRecord(s.Get(), preface) && ReceiveRecord(s.Get(), record, 16) && record.size() == 1 && record[0] == 3,
      "version 99 is answered 'another version'");
    server.join();
  });

  Scenario("Discovery on this computer: pairing open, and by key", [&] {
    std::atomic<bool> pairing {true};
    const auto fingerprint = Crypto::Fingerprint(receiverKey.mPublic);
    // A free UDP port: bind, read it back, then let the responder take it
    Socket probe {socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)};
    sockaddr_in local {};
    local.sin_family = AF_INET;
    local.sin_addr = Loopback();
    bind(probe.Get(), reinterpret_cast<sockaddr*>(&local), sizeof(local));
    int size = sizeof(local);
    getsockname(probe.Get(), reinterpret_cast<sockaddr*>(&local), &size);
    const uint16_t udpPort = ntohs(local.sin_port);
    probe.Close();
    // The responder has the fourth of the ten ports, as a receiving PC whose
    // first three were taken would (ADR-054): asking from the first finds it
    const auto firstPort = static_cast<uint16_t>(udpPort - 3);
    DiscoveryResponder responder(Loopback(), udpPort,
      [&] { return DiscoveryInfo {fingerprint, pairing.load(), 12345}; }, true);
    Check(responder.Running(), "the responder runs");
    auto replies = Discover(firstPort, "", 500, {Loopback()}, true, false);
    Check(replies.size() == 1 && replies[0].mPairingOpen && replies[0].mEndpoint.mPort == 12345 && replies[0].mFingerprint == fingerprint,
      "'who has pairing open?' finds it, with its port");
    pairing = false;
    replies = Discover(firstPort, "", 300, {Loopback()}, true, false);
    Check(replies.empty(), "with pairing closed, nobody answers that");
    replies = Discover(firstPort, fingerprint, 500, {Loopback()}, true, false);
    Check(replies.size() == 1 && replies[0].mEndpoint.mPort == 12345, "'who has this key?' finds it");
    replies = Discover(firstPort, "0123456789abcdef", 300, {Loopback()}, true, false);
    Check(replies.empty(), "another key isn't answered");
    replies = Discover(firstPort, fingerprint, 300, {Loopback()}, false, false);
    Check(replies.empty(), "loopback isn't asked unless tests allow it");
  });

  Scenario("The streams ports: outside Windows' dynamic range, and who holds one (ADR-054)", [] {
    Check(DefaultPort + PortCount - 1 < 49152, "all ten are below the range other programs' connections draw from");
    Check(PortRangeText(DefaultPort) == L"45160-45169", "the firewall rule's ports: " + StringUtil::Narrow(PortRangeText(DefaultPort)));
    int error = 0;
    auto held = Streams::Listen(Loopback(), 0, error);
    sockaddr_in local {};
    int size = sizeof(local);
    getsockname(held.Get(), reinterpret_cast<sockaddr*>(&local), &size);
    const uint16_t port = ntohs(local.sin_port);
    const auto user = PortUser(port, true, WSAEADDRINUSE);
    Check(user.find(L"streamlink-test.exe (process ") != std::wstring::npos, "a port in use names its program: " + StringUtil::Narrow(user));
    Check(PortUser(port, true, WSAEACCES) == L"Windows (an excluded port range)", "a port Windows keeps back says so, worded to follow \"by\"");
    held.Close();
    Check(PortUser(port, true, WSAEADDRINUSE).empty(), "a free port names nobody");
    const auto before = NetworkChanges();
    Check(NetworkChanges() >= before, "network changes are counted without waiting");
  });

  Scenario("Addresses: private and on this network only (SM-5)", [] {
    Endpoint endpoint;
    Check(ParseEndpoint(L"192.168.1.20", endpoint) && endpoint.mPort == DefaultPort, "an address alone takes the default port");
    Check(ParseEndpoint(L" 10.0.0.5:6000 ", endpoint) && endpoint.mPort == 6000, "an address and a port");
    Check(!ParseEndpoint(L"gaming-pc", endpoint) && !ParseEndpoint(L"1.2.3.4:99999", endpoint) && !ParseEndpoint(L"", endpoint),
      "names, bad ports and nothing are refused");
    in_addr address {};
    InetPtonW(AF_INET, L"8.8.8.8", &address);
    Check(!IsPrivate(address, false) && !IsHomePeer(address, true), "a public address never passes");
    InetPtonW(AF_INET, L"172.20.1.1", &address);
    Check(IsPrivate(address, false), "172.16/12 is private");
    InetPtonW(AF_INET, L"172.32.1.1", &address);
    Check(!IsPrivate(address, false), "172.32 isn't");
    Check(IsHomePeer(Loopback(), true) && !IsHomePeer(Loopback(), false), "loopback only when tests allow it");
  });

  Scenario("This computer's key: kept, reloaded, and replaced if damaged (SM-10)", [] {
    TempFolder folder;
    const auto file = std::filesystem::path(folder.Path()) / L"streams-key.bin";
    bool created = false;
    const auto first = LoadOrCreateMachineKey(file, created);
    Check(first && created, "made on first use");
    const auto again = LoadOrCreateMachineKey(file, created);
    Check(again && !created && again->mPublic == first->mPublic, "the same key next time");
    std::ifstream in(file, std::ios::binary);
    const std::string stored((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    Check(stored.find(std::string(reinterpret_cast<const char*>(first->mSecret.data()), 32)) == std::string::npos,
      "the secret isn't in the file in the clear");
    std::ofstream(file, std::ios::binary | std::ios::trunc) << "damaged";
    const auto replaced = LoadOrCreateMachineKey(file, created);
    Check(replaced && created && replaced->mPublic != first->mPublic, "a damaged file gets a new key");
    Check(Crypto::Fingerprint(first->mPublic).size() == 16, "a fingerprint is 16 hex digits");
  });

  Scenario("The firewall check needs no rights and doesn't match other programs", [] {
    Check(!Firewall::RulesPresent(L"C:\\Nowhere\\OpenDesktopVR-test-not-installed.exe", DefaultPort),
      "no rule for a program that isn't there");
  });

  return Finish();
}
