// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053) (sender): process loopback capture. Written from
// Microsoft's documentation of ActivateAudioInterfaceAsync
// (AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK) and IAudioCaptureClient.

#include <unknwn.h>

#include <OpenDesktopVR/StreamAudioCapture.hpp>

#include <OpenDesktopVR/StreamClock.hpp>
#include <OpenDesktopVR/StreamProtocol.hpp>

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <mmreg.h>

#include <ksmedia.h>
#include <winrt/base.h>

#include <algorithm>
#include <vector>

namespace OpenDesktopVR::Streams {

namespace {

constexpr int64_t SilenceLead = 500'000;// 100 ns: silence is sent up to 50 ms ago, so late packets still fit
constexpr uint32_t SilenceFrames = SampleRate / 100;// 10 ms
constexpr int64_t SilenceSpan = 100'000;// 10 ms in 100 ns

struct ActivationDone : winrt::implements<ActivationDone, IActivateAudioInterfaceCompletionHandler> {
  winrt::handle event {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) noexcept override {
    SetEvent(event.get());
    return S_OK;
  }
};

winrt::com_ptr<IAudioClient> ActivateLoopback(DWORD processId) {
  AUDIOCLIENT_ACTIVATION_PARAMS params {};
  params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
  params.ProcessLoopbackParams.TargetProcessId = processId;
  params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
  PROPVARIANT activation {};// points at the stack: never PropVariantClear it
  activation.vt = VT_BLOB;
  activation.blob.cbSize = sizeof(params);
  activation.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
  auto done = winrt::make_self<ActivationDone>();
  winrt::com_ptr<IActivateAudioInterfaceAsyncOperation> operation;
  winrt::check_hresult(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &activation,
                                                   done.get(), operation.put()));
  if (WaitForSingleObject(done->event.get(), 10000) != WAIT_OBJECT_0) {
    throw winrt::hresult_error(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
  }
  HRESULT result = E_FAIL;
  winrt::com_ptr<::IUnknown> activated;
  winrt::check_hresult(operation->GetActivateResult(&result, activated.put()));
  winrt::check_hresult(result);
  return activated.as<IAudioClient>();
}

}// namespace

LoopbackCapture::~LoopbackCapture() {
  Stop();
}

bool LoopbackCapture::Start(DWORD processId, Packet onPacket, std::wstring& error, int silenceAfterMs) {
  mOnPacket = std::move(onPacket);
  mHoleAfter = static_cast<int64_t>(std::clamp(silenceAfterMs, 30, 2000)) * 10'000;
  mStop = false;
  mStarted = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  mThread = std::thread([this, processId] { Run(processId); });
  if (WaitForSingleObject(mStarted, 12000) != WAIT_OBJECT_0 || !mError.empty()) {
    error = mError.empty() ? L"the sound capture didn't start" : mError;
    Stop();
    return false;
  }
  return true;
}

void LoopbackCapture::Run(DWORD processId) {
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  try {
    winrt::com_ptr<IAudioClient> client;
    const DWORD streamFlags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
      | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    try {
      if (processId == 0) {
        throw winrt::hresult_error(E_NOTIMPL);
      }
      client = ActivateLoopback(processId);
      mSource = Source::Program;
    } catch (const winrt::hresult_error& error) {
      // Windows 10 has no process loopback: the whole computer's sound,
      // from the default output (doc 16)
      ReportLine(L"Sound: the program's own sound can't be captured here (" + HrText(error.code())
        + L"); sending everything this computer plays instead");
      auto enumerator = winrt::create_instance<IMMDeviceEnumerator>(__uuidof(MMDeviceEnumerator));
      winrt::com_ptr<IMMDevice> device;
      winrt::check_hresult(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put()));
      winrt::check_hresult(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void()));
      mSource = Source::WholeComputer;
    }
    WAVEFORMATEX format {};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = Channels;
    format.nSamplesPerSec = SampleRate;
    format.wBitsPerSample = 16;
    format.nBlockAlign = 4;
    format.nAvgBytesPerSec = SampleRate * 4;
    winrt::check_hresult(client->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, 200000, 0, &format, nullptr));
    winrt::handle ready {CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    winrt::check_hresult(client->SetEventHandle(ready.get()));
    winrt::com_ptr<IAudioCaptureClient> capture;
    winrt::check_hresult(client->GetService(__uuidof(IAudioCaptureClient), capture.put_void()));
    winrt::check_hresult(client->Start());
    SetEvent(mStarted);
    std::vector<int16_t> zeros;
    const std::vector<int16_t> silence(static_cast<size_t>(SilenceFrames) * Channels, 0);
    // The program's sound can stop for a while (between items, or while it
    // reopens its sound): the timeline keeps running with silence, so the
    // viewer never runs dry waiting for sound that isn't coming
    int64_t nextExpected = Clock::QpcTo100ns(Clock::QpcNow());
    bool filling = false;// silence was sent since the last real packet
    while (!mStop) {
      WaitForSingleObject(ready.get(), 10);
      UINT32 pending = 0;
      while (SUCCEEDED(capture->GetNextPacketSize(&pending)) && pending > 0) {
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 position = 0;
        UINT64 timestamp = 0;
        if (FAILED(capture->GetBuffer(&data, &frames, &flags, &position, &timestamp))) {
          break;
        }
        int64_t stamp = static_cast<int64_t>(timestamp);
        if (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) {
          stamp = nextExpected;
        }
        if (mSimulateHoles && stamp % 50'000'000 < 2'500'000) {
          capture->ReleaseBuffer(frames);
          continue;
        }
        const int16_t* samples = reinterpret_cast<const int16_t*>(data);
        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
          zeros.assign(static_cast<size_t>(frames) * Channels, 0);
          samples = zeros.data();
        }
        // After silence: drop what the silence already covered
        uint32_t skip = 0;
        if (filling && stamp < nextExpected) {
          skip = static_cast<uint32_t>(std::min<int64_t>(frames, (nextExpected - stamp) * SampleRate / 10'000'000));
        }
        if (mOnPacket && frames > skip) {
          mOnPacket(samples + static_cast<size_t>(skip) * Channels, frames - skip,
                    stamp + static_cast<int64_t>(skip) * 10'000'000 / SampleRate);
          nextExpected = stamp + static_cast<int64_t>(frames) * 10'000'000 / SampleRate;
          filling = false;
        }
        capture->ReleaseBuffer(frames);
      }
      const int64_t now = Clock::QpcTo100ns(Clock::QpcNow());
      if (now - nextExpected > mHoleAfter) {
        filling = true;
      }
      while (filling && now - nextExpected > SilenceLead + SilenceSpan) {
        if (mOnPacket) {
          mOnPacket(silence.data(), SilenceFrames, nextExpected);
        }
        nextExpected += SilenceSpan;
        mSilenceFrames += SilenceFrames;
      }
    }
    client->Stop();
  } catch (const winrt::hresult_error& error) {
    mError = L"couldn't capture the window's sound: " + HrText(error.code());
    SetEvent(mStarted);
  }
  winrt::uninit_apartment();
}

void LoopbackCapture::Stop() {
  mStop = true;
  if (mThread.joinable()) {
    mThread.join();
  }
  if (mStarted) {
    CloseHandle(mStarted);
    mStarted = nullptr;
  }
}

}// namespace OpenDesktopVR::Streams
