// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams' media (ADR-053, doc 16) on this PC: a picture through the
// hardware H.264 encoder and back through the decoder, the audio player's
// media clock (SM-2) across a device reopen, the volume's boost and its
// limiter (SM-20), the sound capture's timeline through silence (SM-3), and
// input placement and guards in log-only mode (SM-7). The audio player
// writes silence: nothing is heard.
//
// Needs a graphics card with an H.264 encoder and a sound output, so it's a
// desktop test (CI skips it).

#include "check.hpp"

#include <OpenDesktopVR/StreamAudioCapture.hpp>
#include <OpenDesktopVR/StreamAudioPlayer.hpp>
#include <OpenDesktopVR/StreamClock.hpp>
#include <OpenDesktopVR/StreamDecoder.hpp>
#include <OpenDesktopVR/StreamEncoder.hpp>
#include <OpenDesktopVR/StreamInputInjector.hpp>
#include <OpenDesktopVR/StreamMedia.hpp>
#include <OpenDesktopVR/StreamProtocol.hpp>
#include <OpenDesktopVR/StreamSoundBoost.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <mutex>
#include <numbers>
#include <thread>
#include <vector>

using namespace OpenDesktopVR;
using namespace OpenDesktopVR::Streams;
using namespace OpenDesktopVR::Testing;
using namespace std::chrono_literals;

namespace {

// A BGRA picture: left half red, right half blue
winrt::com_ptr<ID3D11Texture2D> TwoColours(const VideoDevice& device, UINT width, UINT height) {
  std::vector<uint32_t> pixels(static_cast<size_t>(width) * height);
  for (UINT y = 0; y < height; ++y) {
    for (UINT x = 0; x < width; ++x) {
      pixels[static_cast<size_t>(y) * width + x] = x < width / 2 ? 0xFFFF0000u : 0xFF0000FFu;// BGRA in memory: A R G B as a word
    }
  }
  D3D11_TEXTURE2D_DESC desc {};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  const D3D11_SUBRESOURCE_DATA data {pixels.data(), width * 4, 0};
  winrt::com_ptr<ID3D11Texture2D> texture;
  winrt::check_hresult(device.device->CreateTexture2D(&desc, &data, texture.put()));
  return texture;
}

// The luma at two points of a decoded NV12 picture
std::pair<int, int> LumaAt(const VideoDevice& device, ID3D11Texture2D* picture, UINT subresource, UINT width, UINT height) {
  D3D11_TEXTURE2D_DESC desc {};
  picture->GetDesc(&desc);
  D3D11_TEXTURE2D_DESC staging = desc;
  staging.Width = width;
  staging.Height = height;
  staging.ArraySize = 1;
  staging.MipLevels = 1;
  staging.Usage = D3D11_USAGE_STAGING;
  staging.BindFlags = 0;
  staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  staging.MiscFlags = 0;
  winrt::com_ptr<ID3D11Texture2D> copy;
  if (FAILED(device.device->CreateTexture2D(&staging, nullptr, copy.put()))) {
    return {-1, -1};
  }
  const D3D11_BOX box {0, 0, 0, width, height, 1};
  device.context->CopySubresourceRegion(copy.get(), 0, 0, 0, 0, picture, subresource, &box);
  D3D11_MAPPED_SUBRESOURCE mapped {};
  if (FAILED(device.context->Map(copy.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
    return {-1, -1};
  }
  const auto* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(height / 2) * mapped.RowPitch;
  const std::pair<int, int> result {row[width / 4], row[width * 3 / 4]};
  device.context->Unmap(copy.get(), 0);
  return result;
}

LRESULT CALLBACK PlainWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
  return DefWindowProcW(window, message, wParam, lParam);
}

}// namespace

int main() {
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  MediaFoundation mediaFoundation;

  Scenario("A picture goes through the hardware encoder and back, colours kept", [] {
    const auto device = CreateVideoDevice();
    VideoEncoder encoder;
    std::mutex mutex;
    std::vector<EncodedFrame> frames;
    EncoderSettings settings;
    const bool opened = encoder.Open(device, 640, 360, settings, [&](EncodedFrame&& frame) {
      std::scoped_lock lock(mutex);
      frames.push_back(std::move(frame));
    });
    Check(opened, std::format("the encoder opened ({})", StringUtil::Narrow(encoder.Name())));
    if (!opened) {
      return;
    }
    Check(encoder.Width() == 640 && encoder.Height() == 360, "at the window's own size");
    const auto texture = TwoColours(device, 640, 360);
    for (int i = 0; i < 12; ++i) {
      encoder.Submit(texture.get(), RECT {0, 0, 640, 360}, i * 333'333);
      std::this_thread::sleep_for(34ms);
    }
    for (int i = 0; i < 100; ++i) {
      std::scoped_lock lock(mutex);
      if (!frames.empty()) {
        break;
      }
      std::this_thread::sleep_for(20ms);
    }
    encoder.Close();
    std::scoped_lock lock(mutex);
    Check(!frames.empty() && frames.front().key, std::format("{} frames came out, the first a keyframe", frames.size()));
    if (frames.empty()) {
      return;
    }
    Check(frames.front().content.left == 0 && frames.front().content.right == 640 && frames.front().content.bottom == 360,
      "the window fills the picture");
    VideoDecoder decoder;
    std::wstring detail;
    Check(decoder.Open(device, 640, 360, detail), "the decoder opened: " + StringUtil::Narrow(detail));
    int left = -1;
    int right = -1;
    for (const auto& frame: frames) {
      decoder.Decode(frame.data.data(), frame.data.size(), frame.pts, [&](ID3D11Texture2D* picture, UINT subresource, int64_t) {
        std::tie(left, right) = LumaAt(device, picture, subresource, 640, 360);
      });
    }
    decoder.Close();
    // BT.709 studio range: red's luma is 16 + 219 x 0.2126 = 63, blue's 16 + 219 x 0.0722 = 32
    Check(left >= 53 && left <= 73, std::format("red came back as red (luma {})", left));
    Check(right >= 22 && right <= 42, std::format("blue came back as blue (luma {})", right));
  });

  Scenario("Fine tuning: a narrower picture, and a smaller window fitted with bars", [] {
    const auto device = CreateVideoDevice();
    VideoEncoder encoder;
    std::mutex mutex;
    std::vector<EncodedFrame> frames;
    EncoderSettings settings;
    settings.mMaxWidth = 320;
    settings.mMeanMbps = 4;
    if (!encoder.Open(device, 640, 360, settings, [&](EncodedFrame&& frame) {
          std::scoped_lock lock(mutex);
          frames.push_back(std::move(frame));
        })) {
      Check(false, "the encoder opened");
      return;
    }
    Check(encoder.Width() == 320 && encoder.Height() == 180, std::format("the picture is 320 wide ({}x{})", encoder.Width(), encoder.Height()));
    Check(encoder.Settings().find(L"4 Mbps average") != std::wstring::npos, "at the chosen bitrate");
    const auto texture = TwoColours(device, 640, 360);
    for (int i = 0; i < 8; ++i) {
      encoder.Submit(texture.get(), RECT {0, 0, 360, 360}, i * 333'333);// a square window now
      std::this_thread::sleep_for(34ms);
    }
    std::this_thread::sleep_for(300ms);
    encoder.Close();
    std::scoped_lock lock(mutex);
    const bool any = !frames.empty();
    const auto content = any ? frames.back().content : RECT {};
    Check(any && content.left > 0 && content.right < 320 && content.right - content.left == content.bottom - content.top,
      std::format("the square sits in the middle with bars ({},{} to {},{})", content.left, content.top, content.right, content.bottom));
  });

  Scenario("The media clock keeps real time, and carries on through a device change (SM-2)", [] {
    AudioPlayer player;
    std::wstring detail;
    PlayerSettings settings;
    settings.mStartBufferMs = 200;
    if (!player.Open(true, settings, detail)) {
      Check(false, "the audio player opened: " + StringUtil::Narrow(detail));
      return;
    }
    Check(true, "the audio player opened: " + StringUtil::Narrow(detail));
    std::atomic<bool> stop {false};
    const int64_t start = Clock::Now100ns();
    std::thread source([&] {
      std::vector<int16_t> block(480 * Channels, 0);
      for (uint64_t s = 0; !stop; s += 480) {
        const int64_t pts = static_cast<int64_t>(s) * 10'000'000 / SampleRate;
        while (!stop && Clock::Now100ns() - start < pts) {
          std::this_thread::sleep_for(1ms);
        }
        player.Push(pts, s, block.data(), 480);
      }
    });
    const auto mediaAt = [&](int64_t& pts) { return player.MediaTimeAt(Clock::Now100ns(), pts); };
    int64_t first = 0;
    for (int i = 0; i < 300 && !mediaAt(first); ++i) {
      std::this_thread::sleep_for(10ms);
    }
    Check(player.Playing(), "it starts once the buffer holds 200 ms");
    std::this_thread::sleep_for(1500ms);
    int64_t a = 0;
    const int64_t aWall = Clock::Now100ns();
    mediaAt(a);
    std::this_thread::sleep_for(1000ms);
    int64_t b = 0;
    const int64_t bWall = Clock::Now100ns();
    mediaAt(b);
    const double rate = static_cast<double>(b - a) / static_cast<double>(bWall - aWall);
    Check(rate > 0.95 && rate < 1.05, std::format("the media clock runs at real time ({:.3f})", rate));
    const double behind = HnsToMs((bWall - start) - b);
    Check(behind > 100 && behind < 500, std::format("about a buffer behind the source ({:.0f} ms)", behind));

    player.ReopenForTests();
    int64_t afterReopen = 0;
    bool resumed = false;
    for (int i = 0; i < 200; ++i) {
      std::this_thread::sleep_for(10ms);
      if (mediaAt(afterReopen) && afterReopen > b) {
        resumed = true;
        break;
      }
    }
    Check(resumed, "after the device change it plays on");
    std::this_thread::sleep_for(1000ms);
    int64_t c = 0;
    const int64_t cWall = Clock::Now100ns();
    mediaAt(c);
    const double lag = HnsToMs((cWall - start) - c);
    Check(lag > 0 && lag < 700, std::format("and the media clock didn't jump ({:.0f} ms behind the source)", lag));
    const auto stats = player.TakeStats();
    Check(stats.mDeviceChanges == 1, "the change was counted");
    PlayerSettings bigger = settings;
    bigger.mStartBufferMs = 600;
    player.SetSettings(bigger);
    Check(player.TakeStats().mTargetMs == 600, "a new buffer length takes effect");
    stop = true;
    source.join();
    player.Close();
  });

  Scenario("A new run from the sending side starts the sound's clock again (SM-17)", [] {
    // As after a reconnect: the sending side's samples and times count from
    // zero again. Before NewRun, all of them were "already played".
    AudioPlayer player;
    std::wstring detail;
    PlayerSettings settings;
    settings.mStartBufferMs = 200;
    if (!Check(player.Open(true, settings, detail), "the audio player opened: " + StringUtil::Narrow(detail))) {
      return;
    }
    std::vector<int16_t> block(480 * Channels, 0);
    const auto play = [&](uint64_t fromSample, std::chrono::milliseconds length, int64_t& runStart) {
      runStart = Clock::Now100ns();
      bool accepted = true;
      for (uint64_t s = fromSample; Clock::Now100ns() - runStart < length.count() * 10'000; s += 480) {
        const int64_t pts = static_cast<int64_t>(s - fromSample) * 10'000'000 / SampleRate;
        while (Clock::Now100ns() - runStart < pts) {
          std::this_thread::sleep_for(1ms);
        }
        accepted &= player.Push(pts, s, block.data(), 480);
      }
      return accepted;
    };
    int64_t firstStart = 0;
    play(0, 2000ms, firstStart);
    Check(player.Playing(), "the first run plays");
    Check(!player.Push(0, 0, block.data(), 480), "the next run's first packet, from zero, was refused as already played (the bug)");
    player.NewRun();
    int64_t secondStart = 0;
    std::atomic<bool> accepted {false};
    std::thread source([&] { accepted = play(0, 1500ms, secondStart); });
    int64_t pts = 0;
    bool timed = false;
    for (int i = 0; i < 150 && !timed; ++i) {
      std::this_thread::sleep_for(10ms);
      timed = player.Playing() && player.MediaTimeAt(Clock::Now100ns(), pts);
    }
    Check(timed, "after NewRun it plays again once the buffer fills");
    std::this_thread::sleep_for(500ms);
    const int64_t wall = Clock::Now100ns();
    const bool read = player.MediaTimeAt(wall, pts);
    source.join();
    Check(accepted, "every packet of the new run was taken");
    const double behind = HnsToMs((wall - secondStart) - pts);
    Check(read && behind > 50 && behind < 500,
      std::format("the media clock follows the new run, about a buffer behind it ({:.0f} ms)", behind));
    player.Close();
  });

  Scenario("A volume over 100% makes a quiet stream louder, and a loud one never goes past full scale (ADR-056, SM-20)", [] {
    // A 440 Hz tone in both channels, frame by frame, through a boost;
    // `worst` is the largest difference from `expected` (the tone times it),
    // and `peak` the loudest sample out
    struct Result {
      float mWorst {0};
      float mPeak {0};
    };
    uint32_t at = 0;
    const auto play = [&](SoundBoost& boost, float amplitude, float volume, float expected, double seconds) {
      Result result;
      const auto frames = static_cast<uint32_t>(seconds * SampleRate);
      for (uint32_t i = 0; i < frames; ++i, ++at) {
        const auto sample = static_cast<float>(amplitude * std::sin(2.0 * std::numbers::pi * 440.0 * at / SampleRate));
        float frame[Channels] {sample, -sample};
        boost.Frame(frame, Channels, volume);
        result.mWorst = std::max(result.mWorst, std::abs(frame[0] - sample * expected));
        result.mPeak = std::max({result.mPeak, std::abs(frame[0]), std::abs(frame[1])});
      }
      return result;
    };

    SoundBoost plain {SampleRate};
    auto result = play(plain, 32767.0f / 32768.0f, 1.0f, 1.0f, 1.0);
    Check(result.mWorst == 0 && plain.Limit() == 1.0f, "at 100%, even a sound at full scale is left exactly as it came");
    result = play(plain, 0.9f, 0.5f, 0.5f, 0.5);
    Check(result.mWorst == 0 && plain.Limit() == 1.0f, "at 50%, only scaled");

    SoundBoost boost {SampleRate};
    result = play(boost, 0.3f, 2.0f, 2.0f, 1.0);
    Check(result.mWorst < 1e-6f && boost.Limit() == 1.0f,
      std::format("at 200%, a quiet sound is twice as loud, nothing else (peak {:.3f})", result.mPeak));

    result = play(boost, 0.9f, 2.0f, 2.0f, 1.0);
    Check(result.mPeak <= SoundBoost::Ceiling + 1e-6f,
      std::format("at 200%, a loud sound never goes past full scale ({:.4f})", result.mPeak));
    Check(result.mPeak > 0.9f, "and it's still louder than it came");
    const float steady = SoundBoost::Ceiling / 1.8f;
    Check(std::abs(boost.Limit() - steady) < 0.01f,
      std::format("turned down steadily, not pumping with each wave ({:.3f}, {:.3f} needed)", boost.Limit(), steady));
    result = play(boost, 0.9f, 2.0f, 2.0f * steady, 0.5);
    Check(result.mWorst < 0.01f, std::format("a steady loud sound is scaled evenly, not reshaped ({:.4f})", result.mWorst));

    play(boost, 0.3f, 2.0f, 2.0f, 0.5);
    Check(boost.Limit() > 0.95f, std::format("half a second after the loud part, nearly back up ({:.3f})", boost.Limit()));
    play(boost, 0.3f, 2.0f, 2.0f, 2.0);
    result = play(boost, 0.3f, 2.0f, 2.0f, 0.5);
    Check(boost.Limit() == 1.0f && result.mWorst < 1e-6f, "and after a while, twice as loud again, exactly");

    SoundBoost odd {SampleRate};
    result = play(odd, 0.1f, 5.0f, 2.0f, 0.1);
    Check(result.mWorst < 1e-6f, "a volume over 200%: 200%");
    result = play(odd, 0.1f, std::numeric_limits<float>::quiet_NaN(), 1.0f, 0.1);
    Check(result.mWorst == 0, "a volume that isn't a number: 100%");
    result = play(odd, 0.1f, -1.0f, 0.0f, 0.1);
    Check(result.mPeak == 0, "under 0: silence");
  });

  Scenario("Sound capture keeps its timeline running through silence (SM-3)", [] {
    LoopbackCapture capture;
    std::mutex mutex;
    uint64_t frames = 0;
    int64_t firstStamp = 0;
    int64_t expected = 0;
    int64_t worstJump = 0;
    std::wstring error;
    // This test's own process plays nothing: the capture sees silence, or
    // nothing, and sends silence over the holes
    const bool started = capture.Start(GetCurrentProcessId(), [&](const int16_t*, uint32_t count, int64_t stamp) {
      std::scoped_lock lock(mutex);
      if (frames == 0) {
        firstStamp = stamp;
      } else {
        worstJump = std::max(worstJump, std::abs(stamp - expected));
      }
      frames += count;
      expected = stamp + static_cast<int64_t>(count) * 10'000'000 / SampleRate;
    }, error, 100);
    Check(started, "the capture started: " + StringUtil::Narrow(error));
    std::this_thread::sleep_for(2000ms);
    capture.Stop();
    std::scoped_lock lock(mutex);
    const double coveredMs = frames * 1000.0 / SampleRate;
    Check(coveredMs > 1700, std::format("2 s of timeline came through ({:.0f} ms)", coveredMs));
    Check(HnsToMs(worstJump) < 20, std::format("with no holes ({:.1f} ms at worst)", HnsToMs(worstJump)));
    Check(capture.CapturedFrom() == LoopbackCapture::Source::Program, "from the program itself (Windows 11)");
  });

  Scenario("Input lands where it should, and the guards hold (SM-7, log-only)", [] {
    WNDCLASSEXW windowClass {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = PlainWindowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"OdvrStreamInputTest";
    RegisterClassExW(&windowClass);
    // Hidden: never on the screen
    HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"stream input test", WS_POPUP, 0, 0, 800, 600, nullptr, nullptr,
      windowClass.hInstance, nullptr);
    InputInjector injector {window, true};
    auto event = [](uint8_t kind, float x, float y) {
      InputEvent input {};
      input.mKind = kind;
      input.mX = x;
      input.mY = y;
      input.mButton = 1;
      return input;
    };
    injector.Handle(event(InputMove, 0.5f, 0.5f));
    Check(injector.LastPointForTests().x == 400 && injector.LastPointForTests().y == 300, "the middle of the window is its middle");
    injector.Handle(event(InputButtonDown, 0.25f, 0.75f));
    Check(injector.LastPointForTests().x == 200 && injector.LastPointForTests().y == 450, "a press lands at its point");
    injector.Handle(event(InputButtonUp, 0.25f, 0.75f));
    injector.Handle(event(InputButtonDown, 1.5f, 0.5f));// beside the window
    auto wheel = event(InputWheel, 0.5f, 0.5f);
    wheel.mWheel = -120;
    injector.Handle(wheel);
    InputEvent key {};
    key.mKind = InputKeyDown;
    key.mVk = 'A';
    key.mScan = 0x1E;
    injector.Handle(key);
    key.mKind = InputKeyUp;
    injector.Handle(key);
    InputEvent altF4 {};
    altF4.mKind = InputKeyDown;
    altF4.mVk = VK_F4;
    altF4.mScan = 0x3E;
    altF4.mMods = ModAlt;
    injector.Handle(altF4);
    InputEvent windows {};
    windows.mKind = InputKeyDown;
    windows.mVk = VK_LWIN;
    windows.mScan = 0xE05B;
    injector.Handle(windows);
    const auto stats = injector.TakeStats();
    Check(stats.moves == 1 && stats.buttons == 1 && stats.wheels == 1 && stats.keys == 1,
      std::format("a move, a press (not the one beside it), a wheel turn and a key ({} {} {} {})", stats.moves, stats.buttons, stats.wheels,
        stats.keys));
    Check(stats.blocked == 2, "Alt+F4 and the Windows key were never sent");
    injector.SetReleaseAfter(1.0);
    injector.Handle(event(InputButtonDown, 0.5f, 0.5f));// held, then nothing more
    Check(injector.HeldForTests() == 1, "a press is held");
    injector.CheckIdle();
    Check(injector.HeldForTests() == 1, "and stays held while things come in");
    std::this_thread::sleep_for(1300ms);
    injector.CheckIdle();
    Check(injector.HeldForTests() == 0, "after the idle time with nothing from the receiving side, it's let go");
    injector.Handle(event(InputButtonDown, 0.5f, 0.5f));
    injector.ReleaseAll(L"the test");
    Check(injector.HeldForTests() == 0, "letting go of everything does");
    DestroyWindow(window);
  });

  return Finish();
}
