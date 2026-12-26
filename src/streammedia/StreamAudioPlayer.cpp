// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16; receiving side): sound playback and the media
// clock. Written from Microsoft's documentation of IAudioClient
// (AUDCLNT_STREAMFLAGS_RATEADJUST, AUTOCONVERTPCM), IAudioClock,
// IAudioClockAdjustment and IMMNotificationClient. Ported from the laptop
// streaming prototype (workspace, rounds 2 and 3).

#include <unknwn.h>

#include <OpenDesktopVR/StreamAudioPlayer.hpp>

#include <OpenDesktopVR/StreamClock.hpp>
#include <OpenDesktopVR/StreamProtocol.hpp>
#include <OpenDesktopVR/ThreadUtil.hpp>

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
// after mmdeviceapi.h, which defines property keys
#include <functiondiscoverykeys_devpkey.h>

#include <ksmedia.h>
#include <winrt/base.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <future>
#include <memory>

namespace OpenDesktopVR::Streams {

namespace {

constexpr double Kp = 20000.0;// ppm per second of buffer error: 20 ms off steers 400 ppm
constexpr double Ki = 300.0;// ppm per second, per second of error: learns the clocks' real drift slowly
constexpr double MaxIntegral = 300.0;// real drift between two PCs is well under this
constexpr double ClockGain = 0.3;// of the media clock's measured error, corrected each half second
constexpr double SafetyTrimOverMs = 100.0;

std::wstring DeviceName(IMMDevice* device) {
  winrt::com_ptr<IPropertyStore> store;
  if (FAILED(device->OpenPropertyStore(STGM_READ, store.put()))) {
    return L"(unnamed)";
  }
  PROPVARIANT value;
  PropVariantInit(&value);
  std::wstring name = L"(unnamed)";
  if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
    name = value.pwszVal;
  }
  PropVariantClear(&value);
  return name;
}

// Windows tells it when the default output changes
struct DeviceWatcher : winrt::implements<DeviceWatcher, IMMNotificationClient> {
  DeviceWatcher(std::atomic<bool>& reopen, HANDLE wake) : mReopen(reopen), mWake(wake) {
  }
  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) noexcept override {
    if (flow == eRender && role == eConsole) {
      mReopen = true;
      SetEvent(mWake);
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) noexcept override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) noexcept override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) noexcept override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) noexcept override {
    return S_OK;
  }
  std::atomic<bool>& mReopen;
  HANDLE mWake;
};

template <class T>
void ReleaseInto(T*& pointer) noexcept {
  if (pointer) {
    pointer->Release();
    pointer = nullptr;
  }
}

}// namespace

AudioPlayer::AudioPlayer() = default;

AudioPlayer::~AudioPlayer() {
  Close();
}

bool AudioPlayer::Open(bool silent, const PlayerSettings& settings, std::wstring& detail) {
  mSilent = silent;
  mSettings = settings;
  mTargetMs = settings.mStartBufferMs;
  mReady = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  mWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  // Everything with the device happens on the sound thread; it says how
  // opening went through this (a broken promise if it died first)
  std::promise<bool> opened;
  auto result = opened.get_future();
  auto openDetail = std::make_shared<std::wstring>();
  mThread = std::thread([this, opened = std::move(opened), openDetail]() mutable {
    ThreadUtil::SetCurrentThreadName(L"Stream sound");
    bool ok = false;
    bool told = false;
    ThreadUtil::CatchAll("stream sound", [&] {
      winrt::init_apartment(winrt::apartment_type::multi_threaded);
      try {
        auto enumerator = winrt::create_instance<IMMDeviceEnumerator>(__uuidof(MMDeviceEnumerator));
        mEnumerator = enumerator.detach();
        auto watcher = winrt::make<DeviceWatcher>(mReopen, mWake);
        mNotifications = watcher.as<IMMNotificationClient>().detach();
        mEnumerator->RegisterEndpointNotificationCallback(mNotifications);
        ok = OpenDevice(*openDetail);
      } catch (const winrt::hresult_error& error) {
        *openDetail = L"couldn't reach the sound devices: " + HrText(error.code());
      }
      opened.set_value(ok);
      told = true;
      if (ok) {
        Run();
      }
    });
    if (!told) {
      opened.set_value(false);
    }
    CloseDevice();
    if (mEnumerator && mNotifications) {
      mEnumerator->UnregisterEndpointNotificationCallback(mNotifications);
    }
    ReleaseInto(mNotifications);
    ReleaseInto(mEnumerator);
    winrt::uninit_apartment();
  });
  bool ok = false;
  if (result.wait_for(std::chrono::seconds(15)) == std::future_status::ready) {
    try {
      ok = result.get();
    } catch (...) {
      ok = false;
    }
    detail = *openDetail;// written before the promise was kept
  } else {
    detail = L"the sound device didn't answer";
  }
  if (!ok) {
    mStop = true;
    SetEvent(mWake);
    if (mThread.joinable()) {
      mThread.join();
    }
  }
  return ok;
}

bool AudioPlayer::OpenDevice(std::wstring& detail) {
  try {
    winrt::com_ptr<IMMDevice> device;
    winrt::check_hresult(mEnumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put()));
    winrt::com_ptr<IAudioClient> client;
    winrt::check_hresult(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void()));

    // First choice: our own format, Windows converting it and adjusting its rate
    WAVEFORMATEX ours {};
    ours.wFormatTag = WAVE_FORMAT_PCM;
    ours.nChannels = Channels;
    ours.nSamplesPerSec = SampleRate;
    ours.wBitsPerSample = 16;
    ours.nBlockAlign = 4;
    ours.nAvgBytesPerSec = SampleRate * 4;
    const DWORD base = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
      base | AUDCLNT_STREAMFLAGS_RATEADJUST | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
      1'000'000, 0, &ours, nullptr);
    bool rateAdjust = SUCCEEDED(hr);
    mFloat = false;
    mDeviceChannels = Channels;
    if (FAILED(hr)) {
      // Second: the device's own format (it must be 48 kHz), converted here
      client = nullptr;
      winrt::check_hresult(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void()));
      WAVEFORMATEX* mix = nullptr;
      winrt::check_hresult(client->GetMixFormat(&mix));
      std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> owner(mix, CoTaskMemFree);
      mFloat = mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT
        || (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE
            && reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
      mDeviceChannels = mix->nChannels;
      if (mix->nSamplesPerSec != SampleRate || (!mFloat && mix->wBitsPerSample != 16)) {
        detail = std::format(L"the sound device runs at {} Hz, {}-bit; only 48 kHz works without Windows' conversion",
          mix->nSamplesPerSec, mix->wBitsPerSample);
        return false;
      }
      hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, base | AUDCLNT_STREAMFLAGS_RATEADJUST, 1'000'000, 0, mix, nullptr);
      rateAdjust = SUCCEEDED(hr);
      if (FAILED(hr)) {
        client = nullptr;
        winrt::check_hresult(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void()));
        winrt::check_hresult(client->Initialize(AUDCLNT_SHAREMODE_SHARED, base, 1'000'000, 0, mix, nullptr));
      }
    }
    winrt::check_hresult(client->SetEventHandle(mReady));
    UINT32 bufferFrames = 0;
    winrt::check_hresult(client->GetBufferSize(&bufferFrames));
    IAudioRenderClient* render = nullptr;
    IAudioClock* clock = nullptr;
    IAudioClockAdjustment* adjust = nullptr;
    winrt::check_hresult(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render)));
    if (FAILED(client->GetService(__uuidof(IAudioClock), reinterpret_cast<void**>(&clock)))) {
      ReleaseInto(render);
      winrt::throw_hresult(E_NOINTERFACE);
    }
    UINT64 frequency = 0;
    clock->GetFrequency(&frequency);
    if (rateAdjust && FAILED(client->GetService(__uuidof(IAudioClockAdjustment), reinterpret_cast<void**>(&adjust)))) {
      rateAdjust = false;
    }
    {
      std::scoped_lock lock(mMutex);
      mClient = client.detach();
      mRender = render;
      mClock = clock;
      mAdjust = adjust;
      mBufferFrames = bufferFrames;
      mClockFrequency = frequency;
      mStats.mMode = DeviceName(device.get()) + L"; "
        + (rateAdjust ? L"Windows adjusts the rate" : L"drops or repeats single samples")
        + (mFloat ? L", device format" : L", converted by Windows") + (mSilent ? L", SILENT (test)" : L"");
      detail = mStats.mMode;
    }
    return true;
  } catch (const winrt::hresult_error& error) {
    detail = L"couldn't open the sound device: " + HrText(error.code());
    return false;
  }
}

void AudioPlayer::CloseDevice() noexcept {
  std::scoped_lock lock(mMutex);
  if (mClient) {
    mClient->Stop();
  }
  ReleaseInto(mAdjust);
  ReleaseInto(mClock);
  ReleaseInto(mRender);
  ReleaseInto(mClient);
  mClockFrequency = 0;
  mStarted = false;
}

// A new default output, or the old one gone: carry on there, the media clock
// continuing from where it was
bool AudioPlayer::Reopen() {
  CloseDevice();
  std::wstring detail;
  if (!OpenDevice(detail)) {
    ReportWarning(L"Sound: " + detail + L"; trying again");
    return false;
  }
  {
    std::scoped_lock lock(mMutex);
    // The new device's clock starts at 0 with the next frame written
    mHeardOffset = static_cast<double>(mWritten);
    mHaveBaseline = false;
    mBaselineSum = 0;
    mBaselineCount = 0;
    mCheckSum = 0;
    mCheckCount = 0;
    ++mStats.mDeviceChanges;
  }
  UINT32 padding = 0;
  mClient->GetCurrentPadding(&padding);
  if (mBufferFrames > padding) {
    Fill(mBufferFrames - padding);
  }
  if (FAILED(mClient->Start())) {
    return false;
  }
  mStartedAt = Clock::QpcNow();
  mLastControl = mStartedAt;
  mStarted = true;
  ReportLine(L"Sound: now playing on " + mStats.mMode);
  return true;
}

void AudioPlayer::SetSettings(const PlayerSettings& settings) {
  std::scoped_lock lock(mMutex);
  if (settings == mSettings) {
    return;
  }
  mSettings = settings;
  mTargetMs = settings.mStartBufferMs;
}

void AudioPlayer::SetVolume(float volume, bool muted) noexcept {
  mGain = std::isfinite(volume) ? std::clamp(volume, 0.0f, SoundBoost::MaxVolume) : 1.0f;
  mMuted = muted;
}

bool AudioPlayer::Push(int64_t pts, uint64_t firstSample, const int16_t* pcm, uint32_t frames) {
  std::scoped_lock lock(mMutex);
  if (mHaveNext && firstSample + frames <= mNextSample) {
    return false;// already past it
  }
  Packet packet;
  packet.mFirst = firstSample;
  packet.mPts = pts;
  packet.mPcm.assign(pcm, pcm + static_cast<size_t>(frames) * Channels);
  mQueuedFrames += frames;
  mPackets.push_back(std::move(packet));
  if (!mHaveNext) {
    mNextSample = firstSample;
    mHaveNext = true;
  }
  // Bounded (SM-4): never more than 5 s waiting
  while (mQueuedFrames > SampleRate * 5 && !mPackets.empty()) {
    const auto& front = mPackets.front();
    mQueuedFrames -= front.mPcm.size() / Channels - front.mOffset;
    mNextSample = front.mFirst + front.mPcm.size() / Channels;
    mPackets.pop_front();
  }
  return true;
}

void AudioPlayer::NewRun() {
  {
    std::scoped_lock lock(mMutex);
    mPackets.clear();
    mQueuedFrames = 0;
    mHaveNext = false;
    mNextSample = 0;
    mHistory.clear();
    mRestartPending = true;
    mStarted = false;// no media time until the new run plays
  }
  if (mWake) {
    SetEvent(mWake);
  }
}

// On the sound thread: Windows' buffer still holds the old run, so the
// stream stops and is flushed (its clock back to 0), and the clock's
// corrections start again with the new run
void AudioPlayer::RestartRun() {
  mClient->Stop();
  mClient->Reset();
  std::scoped_lock lock(mMutex);
  mRestartPending = false;
  // The clock counts from 0 with the next frame written
  mHeardOffset = static_cast<double>(mWritten);
  mHaveBaseline = false;
  mBaselineSum = 0;
  mBaselineCount = 0;
  mCheckSum = 0;
  mCheckCount = 0;
  mTargetMs = mSettings.mStartBufferMs;
  mFillEma = -1;
  mTrimmed = false;
  mDropDebt = 0;
  mStarted = false;
}

void AudioPlayer::Fill(uint32_t frames) {
  BYTE* data = nullptr;
  if (!mRender || FAILED(mRender->GetBuffer(frames, &data))) {
    return;
  }
  const float gain = (mSilent || mMuted) ? 0.0f : mGain.load();
  std::scoped_lock lock(mMutex);
  uint32_t done = 0;
  const bool restarting = mRestartPending;// the old run's device: silence until it's flushed
  auto write = [&](const int16_t* source, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
      float frame[Channels] {};// full scale is 1
      if (source) {
        for (uint32_t c = 0; c < Channels; ++c) {
          frame[c] = source[i * Channels + c] / 32768.0f;
        }
      }
      mBoost.Frame(frame, Channels, gain);// the volume, and the limiter above 100% (ADR-056)
      for (uint32_t c = 0; c < mDeviceChannels; ++c) {
        const float value = frame[std::min<uint32_t>(c, Channels - 1)];
        if (mFloat) {
          reinterpret_cast<float*>(data)[(done + i) * mDeviceChannels + c] = value;
        } else {
          reinterpret_cast<int16_t*>(data)[(done + i) * mDeviceChannels + c] =
            static_cast<int16_t>(std::clamp(value * 32768.0f, -32768.0f, 32767.0f));
        }
      }
    }
  };
  auto record = [&](uint32_t count, bool real, int64_t pts) {
    if (!mHistory.empty() && !mHistory.back().mReal && !real) {
      mHistory.back().mFrames += count;
    } else {
      mHistory.push_back({mWritten + done, count, real, pts});
    }
  };
  if (restarting) {
    write(nullptr, frames);
    done = frames;
  }
  while (done < frames) {
    const uint32_t wanted = frames - done;
    if (mPackets.empty()) {
      write(nullptr, wanted);
      record(wanted, false, 0);
      if (mStarted) {
        ++mStats.mUnderruns;
        mTargetMs = std::min(mTargetMs + mSettings.mUnderrunStepMs, std::max(mSettings.mMaxBufferMs, mSettings.mStartBufferMs));
      }
      done += wanted;
      break;
    }
    auto& packet = mPackets.front();
    const uint64_t position = packet.mFirst + packet.mOffset;
    if (position < mNextSample) {// already played (as silence): skip it
      const auto skip = static_cast<uint32_t>(std::min<uint64_t>(mNextSample - position, packet.mPcm.size() / Channels - packet.mOffset));
      packet.mOffset += skip;
      mQueuedFrames -= skip;
      if (packet.mOffset >= packet.mPcm.size() / Channels) {
        mPackets.pop_front();
      }
      continue;
    }
    if (position > mNextSample) {// a gap the sending side reported: fill it with silence
      const auto gap = static_cast<uint32_t>(std::min<uint64_t>(position - mNextSample, wanted));
      write(nullptr, gap);
      record(gap, false, 0);
      mStats.mGapsFilledMs += gap * 1000.0 / SampleRate;
      mNextSample += gap;
      done += gap;
      continue;
    }
    // Without Windows' rate adjustment: drop or repeat one sample now and then
    if (!mAdjust && mDropDebt >= 1.0 && packet.mOffset + 1 < packet.mPcm.size() / Channels) {
      ++packet.mOffset;
      --mQueuedFrames;
      ++mNextSample;
      mDropDebt -= 1.0;
    }
    const auto available = static_cast<uint32_t>(packet.mPcm.size() / Channels - packet.mOffset);
    uint32_t count = std::min(available, wanted);
    const int64_t pts = packet.mPts + static_cast<int64_t>(packet.mOffset) * 10'000'000 / SampleRate;
    if (!mAdjust && mDropDebt <= -1.0 && count > 0) {
      write(packet.mPcm.data() + static_cast<size_t>(packet.mOffset) * Channels, 1);// repeated
      record(1, true, pts);
      ++done;
      mDropDebt += 1.0;
      count = std::min(count, frames - done);
      if (count == 0) {
        break;
      }
    }
    write(packet.mPcm.data() + static_cast<size_t>(packet.mOffset) * Channels, count);
    record(count, true, pts);
    packet.mOffset += count;
    mQueuedFrames -= count;
    mNextSample += count;
    done += count;
    if (packet.mOffset >= packet.mPcm.size() / Channels) {
      mPackets.pop_front();
    }
  }
  mRender->ReleaseBuffer(frames, 0);
  mWritten += frames;
  while (mHistory.size() > 2 && mHistory.front().mWritten + mHistory.front().mFrames + SampleRate * 5 < mWritten) {
    mHistory.pop_front();
  }
}

void AudioPlayer::Trim(double excessMs) {
  std::scoped_lock lock(mMutex);
  auto drop = static_cast<uint64_t>(excessMs * SampleRate / 1000.0);
  while (drop > 0 && !mPackets.empty()) {
    auto& packet = mPackets.front();
    const uint64_t left = packet.mPcm.size() / Channels - packet.mOffset;
    const uint64_t take = std::min(left, drop);
    packet.mOffset += static_cast<uint32_t>(take);
    mQueuedFrames -= take;
    mNextSample += take;
    drop -= take;
    if (packet.mOffset >= packet.mPcm.size() / Channels) {
      mPackets.pop_front();
    }
  }
  mStats.mTrimmedMs += excessMs;
}

void AudioPlayer::Control() {
  UINT32 padding = 0;
  mClient->GetCurrentPadding(&padding);
  double fillMs = 0;
  double targetMs = 0;
  double maxPpm = 0;
  {
    std::scoped_lock lock(mMutex);
    fillMs = (static_cast<double>(mQueuedFrames) + padding) * 1000.0 / SampleRate;
    targetMs = mTargetMs;
    maxPpm = std::clamp(mSettings.mMaxRatePpm, 0.0, 5000.0);
  }
  mFillEma = mFillEma < 0 ? fillMs : mFillEma + (fillMs - mFillEma) * 0.1;
  const int64_t now = Clock::QpcNow();
  const double dt = mLastControl ? Clock::QpcToMs(now - mLastControl) / 1000.0 : 0.5;
  mLastControl = now;
  const double sinceStart = Clock::QpcToMs(now - mStartedAt);
  CorrectClock(sinceStart);
  // 1 s in: drop any excess the start queued, straight away (a skip there
  // goes unnoticed; the controller is for slow drift)
  if (!mTrimmed && sinceStart >= 1000) {
    mTrimmed = true;
    if (fillMs - targetMs > 15.0) {
      Trim(fillMs - targetMs);
    }
    mFillEma = targetMs;
    return;
  }
  if (sinceStart < 3000) {
    return;
  }
  // Safety: far over the target (a clock the controller can't follow, or a
  // smaller buffer just chosen)
  if (mFillEma - targetMs > SafetyTrimOverMs && Clock::QpcToMs(now - mLastTrim) > 60000) {
    Trim(mFillEma - targetMs);
    mLastTrim = now;
    mFillEma = targetMs;
    return;
  }
  const double error = (mFillEma - targetMs) / 1000.0;// seconds
  mIntegral = std::clamp(mIntegral + Ki * error * dt, -MaxIntegral, MaxIntegral);
  mPpm = std::clamp(Kp * error + mIntegral, -maxPpm, maxPpm);
  if (mAdjust) {
    mAdjust->SetSampleRate(static_cast<float>(SampleRate * (1.0 + mPpm * 1e-6)));
  } else {
    std::scoped_lock lock(mMutex);
    mDropDebt += mPpm * 1e-6 * SampleRate * dt;
  }
}

void AudioPlayer::CorrectClock(double sinceStartMs) {
  if (mCheckCount == 0) {
    return;
  }
  const double check = mCheckSum / mCheckCount;// frames taken by Windows but not yet heard, by its clock
  mCheckSum = 0;
  mCheckCount = 0;
  std::scoped_lock lock(mMutex);
  mStats.mClockCheckMs = check * 1000.0 / SampleRate;
  if (sinceStartMs < 3000) {// the rate isn't adjusted before 3 s: this is the device's own delay
    if (sinceStartMs >= 500) {
      mBaselineSum += check;
      ++mBaselineCount;
    }
    return;
  }
  if (!mHaveBaseline) {
    if (mBaselineCount == 0) {
      return;
    }
    mBaseline = mBaselineSum / mBaselineCount;
    mHaveBaseline = true;
  }
  // More taken than heard: the clock reads behind what's really heard
  const double correction = (check - mBaseline) * ClockGain;
  mHeardOffset += correction;
  mStats.mClockCorrectedMs += correction * 1000.0 / SampleRate;
}

void AudioPlayer::Run() {
  DWORD taskIndex = 0;
  HANDLE task = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);
  int64_t retryAt = 0;
  while (!mStop) {
    const HANDLE handles[2] = {mReady, mWake};
    const bool woken = WaitForMultipleObjects(2, handles, FALSE, 20) == WAIT_OBJECT_0;
    if (mStop) {
      break;
    }
    if (mReopen.exchange(false)) {
      ReportLine(L"Sound: Windows' default output changed");
      if (!Reopen()) {
        retryAt = Clock::QpcNow() + Clock::QpcFrequency();
      }
      continue;
    }
    bool restart = false;
    {
      std::scoped_lock lock(mMutex);
      restart = mRestartPending && mClient;
    }
    if (restart) {
      RestartRun();
      continue;
    }
    if (!mClient) {
      if (Clock::QpcNow() >= retryAt && !Reopen()) {
        retryAt = Clock::QpcNow() + Clock::QpcFrequency();
      }
      continue;
    }
    if (!mStarted) {
      bool ready = false;
      {
        std::scoped_lock lock(mMutex);
        ready = mQueuedFrames >= static_cast<uint64_t>(mTargetMs * SampleRate / 1000.0);
      }
      if (ready) {
        UINT32 padding = 0;
        mClient->GetCurrentPadding(&padding);
        Fill(mBufferFrames - padding);
        if (SUCCEEDED(mClient->Start())) {
          mStartedAt = Clock::QpcNow();
          mStarted = true;
        }
      }
      continue;
    }
    UINT32 padding = 0;
    const HRESULT paddingResult = mClient->GetCurrentPadding(&padding);
    if (FAILED(paddingResult)) {
      // The device went away (unplugged, disabled): a new one at once
      ReportLine(L"Sound: the output stopped (" + HrText(paddingResult) + L"); reopening");
      CloseDevice();
      retryAt = 0;
      continue;
    }
    // Right after Windows takes a period: what it has taken from us (exact)
    // against what its clock says is heard. Same moment each time, so the
    // period's step doesn't add noise.
    double clock = 0;
    if (woken && ClockFrames(clock)) {
      std::scoped_lock lock(mMutex);
      mCheckSum += static_cast<double>(mWritten - padding) - HeardSamples(clock);
      ++mCheckCount;
    }
    if (mBufferFrames > padding) {
      Fill(mBufferFrames - padding);
    }
    if (Clock::QpcToMs(Clock::QpcNow() - mLastControl) >= 500.0) {
      Control();
    }
  }
  if (task) {
    AvRevertMmThreadCharacteristics(task);
  }
}

bool AudioPlayer::ClockFrames(double& frames) {
  UINT64 position = 0;
  UINT64 qpc = 0;
  if (!mClock || mClockFrequency == 0 || FAILED(mClock->GetPosition(&position, &qpc))) {
    return false;
  }
  frames = static_cast<double>(position) * SampleRate / static_cast<double>(mClockFrequency);
  return true;
}

double AudioPlayer::HeardSamples(double clockFrames) const {
  return clockFrames + mHeardOffset;
}

bool AudioPlayer::MediaTimeAt(int64_t qpc100ns, int64_t& pts) {
  std::scoped_lock lock(mMutex);
  if (!mStarted || !mClock || mClockFrequency == 0) {
    return false;
  }
  UINT64 position = 0;
  UINT64 qpc = 0;
  if (FAILED(mClock->GetPosition(&position, &qpc))) {
    return false;
  }
  const double clock = static_cast<double>(position) * SampleRate / static_cast<double>(mClockFrequency)
    + static_cast<double>(qpc100ns - static_cast<int64_t>(qpc)) * SampleRate / 1e7;
  const double heard = HeardSamples(clock);
  // The last real chunk starting at or before what's heard (during a silence
  // the clock runs on from it); before any, the first real chunk
  const Chunk* reference = nullptr;
  for (const auto& chunk: mHistory) {
    if (chunk.mReal && (static_cast<double>(chunk.mWritten) <= heard || !reference)) {
      reference = &chunk;
    }
  }
  if (!reference) {
    return false;
  }
  pts = reference->mPts + static_cast<int64_t>((heard - static_cast<double>(reference->mWritten)) * 1e7 / SampleRate);
  return true;
}

AudioPlayer::Stats AudioPlayer::TakeStats() {
  Stats stats;
  {
    std::scoped_lock lock(mMutex);
    stats = mStats;
    stats.mTargetMs = mTargetMs;
    mStats.mUnderruns = 0;
    mStats.mGapsFilledMs = 0;
    mStats.mClockCorrectedMs = 0;
    mStats.mTrimmedMs = 0;
    mStats.mDeviceChanges = 0;
  }
  stats.mFillMs = mFillEma;
  stats.mPpm = mPpm;
  return stats;
}

void AudioPlayer::Close() {
  mStop = true;
  if (mWake) {
    SetEvent(mWake);
  }
  if (mThread.joinable()) {
    mThread.join();
  }
  if (mReady) {
    CloseHandle(mReady);
    mReady = nullptr;
  }
  if (mWake) {
    CloseHandle(mWake);
    mWake = nullptr;
  }
}

}// namespace OpenDesktopVR::Streams
