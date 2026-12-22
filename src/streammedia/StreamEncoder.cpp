// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053) (sender): the picture to H.264. Written from Microsoft's
// documentation of the D3D11 video processor (ID3D11VideoContext1 colour
// spaces), asynchronous MFTs (METransformNeedInput / METransformHaveOutput,
// MF_TRANSFORM_ASYNC_UNLOCK), MFT_MESSAGE_SET_D3D_MANAGER, and the H.264
// encoder's ICodecAPI properties.

#include <OpenDesktopVR/StreamEncoder.hpp>

#include <OpenDesktopVR/StreamClock.hpp>

#include <mferror.h>
#include <strmif.h>

#include <codecapi.h>

#include <algorithm>
#include <cmath>

namespace OpenDesktopVR::Streams {

namespace {

constexpr int SlotCount = 8;
constexpr UINT FrameRate = 30;// nominal; real frames come when the window changes

void SetUInt(ICodecAPI* api, const GUID& id, ULONG value, std::wstring& failures, const wchar_t* name) {
  VARIANT v;
  VariantInit(&v);
  v.vt = VT_UI4;
  v.ulVal = value;
  if (FAILED(api->SetValue(&id, &v))) {
    failures += std::wstring(failures.empty() ? L"" : L", ") + name;
  }
}

void SetBool(ICodecAPI* api, const GUID& id, bool value, std::wstring& failures, const wchar_t* name) {
  VARIANT v;
  VariantInit(&v);
  v.vt = VT_BOOL;
  v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
  if (FAILED(api->SetValue(&id, &v))) {
    failures += std::wstring(failures.empty() ? L"" : L", ") + name;
  }
}

// True if the access unit carries a sequence parameter set before its first slice
bool HasSps(const std::vector<uint8_t>& data) {
  for (size_t i = 0; i + 3 < data.size() && i < 4096; ++i) {
    if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
      const int type = data[i + 3] & 0x1f;
      if (type == 7) {
        return true;
      }
      if (type == 1 || type == 5) {
        return false;
      }
      i += 2;
    }
  }
  return false;
}

}// namespace

VideoEncoder::~VideoEncoder() {
  Close();
}

bool VideoEncoder::Open(const VideoDevice& device, int contentWidth, int contentHeight, const EncoderSettings& requested,
                        Output output) {
  EncoderSettings settings = requested;
  settings.mMeanMbps = std::clamp(settings.mMeanMbps, 2, 60);
  settings.mPeakMbps = std::clamp(std::max(settings.mPeakMbps, settings.mMeanMbps), settings.mMeanMbps, 80);
  settings.mKeyframeSeconds = std::clamp(settings.mKeyframeSeconds, 0.5, 10.0);
  const int meanMbps = settings.mMeanMbps;
  mDevice = device;
  mOutput = std::move(output);

  MFT_REGISTER_TYPE_INFO in {MFMediaType_Video, MFVideoFormat_NV12};
  MFT_REGISTER_TYPE_INFO out {MFMediaType_Video, MFVideoFormat_H264};
  IMFActivate** activates = nullptr;
  UINT32 count = 0;
  if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &in, &out,
                       &activates, &count))
      || count == 0) {
    ReportLine(L"No hardware H.264 encoder found.");
    return false;
  }
  mActivate.attach(activates[0]);
  for (UINT32 i = 1; i < count; ++i) {
    activates[i]->Release();
  }
  CoTaskMemFree(activates);
  wchar_t* name = nullptr;
  UINT32 length = 0;
  if (SUCCEEDED(mActivate->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &length))) {
    mName = name;
    CoTaskMemFree(name);
  }
  winrt::check_hresult(mActivate->ActivateObject(__uuidof(IMFTransform), mMft.put_void()));
  winrt::com_ptr<IMFAttributes> attributes;
  if (SUCCEEDED(mMft->GetAttributes(attributes.put())) && attributes) {
    attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
  }
  const HRESULT manager = mMft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(mDevice.manager.get()));
  if (FAILED(manager)) {
    ReportLine(L"The encoder refused the Direct3D device: " + HrText(manager));
    return false;
  }
  mCodec = mMft.try_as<ICodecAPI>();
  Configure(settings);

  // Sizes to try: the content itself, then smaller with the same shape
  std::vector<std::pair<int, int>> sizes;
  auto add = [&](double width) {
    const double scale = std::min(1.0, width / contentWidth);
    const int w = static_cast<int>(contentWidth * scale) & ~1;
    const int h = static_cast<int>(std::lround(contentHeight * scale)) & ~1;
    if (w >= 320 && h >= 180 && std::ranges::find(sizes, std::pair {w, h}) == sizes.end()) {
      sizes.emplace_back(w, h);
    }
  };
  const int widest = settings.mMaxWidth > 0 ? std::min(settings.mMaxWidth, contentWidth) : contentWidth;
  add(widest);
  for (double width : {2560.0, 1920.0, 1600.0, 1280.0}) {
    if (width <= widest) {
      add(width);
    }
  }
  for (const auto& [w, h] : sizes) {
    if (TrySize(w, h, meanMbps)) {
      mWidth = w;
      mHeight = h;
      break;
    }
    ReportLine(std::format(L"The encoder refused {}x{}.", w, h));
  }
  if (mWidth == 0) {
    return false;
  }
  Configure(settings);// again: some encoders only take settings once their types are set

  winrt::com_ptr<IMFMediaType> current;
  if (SUCCEEDED(mMft->GetOutputCurrentType(0, current.put()))) {
    UINT32 size = 0;
    if (SUCCEEDED(current->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) && size > 0) {
      mSequenceHeader.resize(size);
      current->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, mSequenceHeader.data(), size, nullptr);
    }
  }

  mVideoDevice = mDevice.device.as<ID3D11VideoDevice>();
  mVideoContext = mDevice.context.as<ID3D11VideoContext1>();
  mSlots.resize(SlotCount);
  for (auto& slot : mSlots) {
    D3D11_TEXTURE2D_DESC desc {};
    desc.Width = static_cast<UINT>(mWidth);
    desc.Height = static_cast<UINT>(mHeight);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    if (FAILED(mDevice.device->CreateTexture2D(&desc, nullptr, slot.texture.put()))) {
      desc.BindFlags = D3D11_BIND_RENDER_TARGET;
      winrt::check_hresult(mDevice.device->CreateTexture2D(&desc, nullptr, slot.texture.put()));
    }
  }

  mEvents = mMft.as<IMFMediaEventGenerator>();
  mMft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
  mMft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  mEventThreadDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  mEventThread = std::thread([this] {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    try {
      EventLoop();
    } catch (...) {
      ReportLine(L"The encoder's event loop failed.");
    }
    SetEvent(mEventThreadDone);
    winrt::uninit_apartment();
  });
  return true;
}

void VideoEncoder::Configure(const EncoderSettings& settings) {
  const int meanMbps = settings.mMeanMbps;
  const int peakMbps = settings.mPeakMbps;
  const auto gop = static_cast<ULONG>(std::lround(FrameRate * settings.mKeyframeSeconds));
  if (!mCodec) {
    mSettings = L"no settings interface";
    return;
  }
  std::wstring failed;
  SetUInt(mCodec.get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR, failed,
          L"rate control");
  SetUInt(mCodec.get(), CODECAPI_AVEncCommonMeanBitRate, static_cast<ULONG>(meanMbps) * 1'000'000, failed, L"mean bitrate");
  SetUInt(mCodec.get(), CODECAPI_AVEncCommonMaxBitRate, static_cast<ULONG>(peakMbps) * 1'000'000, failed, L"peak bitrate");
  SetUInt(mCodec.get(), CODECAPI_AVEncMPVGOPSize, gop, failed, L"GOP");
  SetUInt(mCodec.get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0, failed, L"B-frames");
  SetBool(mCodec.get(), CODECAPI_AVLowLatencyMode, true, failed, L"low latency");
  SetUInt(mCodec.get(), CODECAPI_AVEncCommonQualityVsSpeed, 75, failed, L"quality vs speed");
  SetBool(mCodec.get(), CODECAPI_AVEncH264CABACEnable, true, failed, L"CABAC");
  mSettings = std::format(L"peak-limited VBR {} Mbps average, {} Mbps peak, keyframe every {:g} s, no B-frames, low latency, "
                          L"quality vs speed 75, CABAC{}",
                          meanMbps, peakMbps, settings.mKeyframeSeconds, failed.empty() ? L"" : L" (not accepted: " + failed + L")");
}

bool VideoEncoder::TrySize(int width, int height, int meanMbps) {
  mMft->SetInputType(0, nullptr, 0);
  winrt::com_ptr<IMFMediaType> output;
  winrt::check_hresult(MFCreateMediaType(output.put()));
  output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
  output->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(meanMbps) * 1'000'000);
  MFSetAttributeSize(output.get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(width), static_cast<UINT32>(height));
  MFSetAttributeRatio(output.get(), MF_MT_FRAME_RATE, FrameRate, 1);
  MFSetAttributeRatio(output.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  output->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  output->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
  if (FAILED(mMft->SetOutputType(0, output.get(), 0))) {
    return false;
  }
  winrt::com_ptr<IMFMediaType> input;
  winrt::check_hresult(MFCreateMediaType(input.put()));
  input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
  MFSetAttributeSize(input.get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(width), static_cast<UINT32>(height));
  MFSetAttributeRatio(input.get(), MF_MT_FRAME_RATE, FrameRate, 1);
  MFSetAttributeRatio(input.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  return SUCCEEDED(mMft->SetInputType(0, input.get(), 0));
}

bool VideoEncoder::EnsureProcessor(int contentWidth, int contentHeight) {
  if (mProcessor && contentWidth == mInputWidth && contentHeight == mInputHeight) {
    return true;
  }
  mProcessor = nullptr;
  mEnumerator = nullptr;
  mInputView = nullptr;
  mInput = nullptr;

  D3D11_TEXTURE2D_DESC desc {};
  desc.Width = static_cast<UINT>(contentWidth);
  desc.Height = static_cast<UINT>(contentHeight);
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  winrt::check_hresult(mDevice.device->CreateTexture2D(&desc, nullptr, mInput.put()));

  D3D11_VIDEO_PROCESSOR_CONTENT_DESC content {};
  content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  content.InputFrameRate = {FrameRate, 1};
  content.InputWidth = static_cast<UINT>(contentWidth);
  content.InputHeight = static_cast<UINT>(contentHeight);
  content.OutputFrameRate = {FrameRate, 1};
  content.OutputWidth = static_cast<UINT>(mWidth);
  content.OutputHeight = static_cast<UINT>(mHeight);
  content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
  winrt::check_hresult(mVideoDevice->CreateVideoProcessorEnumerator(&content, mEnumerator.put()));
  winrt::check_hresult(mVideoDevice->CreateVideoProcessor(mEnumerator.get(), 0, mProcessor.put()));

  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputView {};
  inputView.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
  winrt::check_hresult(mVideoDevice->CreateVideoProcessorInputView(mInput.get(), mEnumerator.get(), &inputView, mInputView.put()));
  D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputView {};
  outputView.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
  for (auto& slot : mSlots) {
    slot.view = nullptr;
    winrt::check_hresult(mVideoDevice->CreateVideoProcessorOutputView(slot.texture.get(), mEnumerator.get(), &outputView,
                                                                     slot.view.put()));
  }

  // Keep the shape: fit the content inside the encoded picture, black around it
  const double scale = std::min(static_cast<double>(mWidth) / contentWidth, static_cast<double>(mHeight) / contentHeight);
  const LONG w = static_cast<LONG>(contentWidth * scale) & ~1;
  const LONG h = static_cast<LONG>(contentHeight * scale) & ~1;
  const LONG x = ((mWidth - w) / 2) & ~1;
  const LONG y = ((mHeight - h) / 2) & ~1;
  const RECT source {0, 0, contentWidth, contentHeight};
  const RECT target {x, y, x + w, y + h};
  const RECT whole {0, 0, mWidth, mHeight};
  mVideoContext->VideoProcessorSetStreamFrameFormat(mProcessor.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  mVideoContext->VideoProcessorSetStreamSourceRect(mProcessor.get(), 0, TRUE, &source);
  mVideoContext->VideoProcessorSetStreamDestRect(mProcessor.get(), 0, TRUE, &target);
  mVideoContext->VideoProcessorSetOutputTargetRect(mProcessor.get(), TRUE, &whole);
  mVideoContext->VideoProcessorSetStreamAutoProcessingMode(mProcessor.get(), 0, FALSE);
  D3D11_VIDEO_COLOR black {};
  black.YCbCr = {16.0f / 255.0f, 0.5f, 0.5f, 1.0f};
  mVideoContext->VideoProcessorSetOutputBackgroundColor(mProcessor.get(), TRUE, &black);
  // BT.709: the video processor otherwise assumes BT.601, which washes the picture out
  mVideoContext->VideoProcessorSetStreamColorSpace1(mProcessor.get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
  mVideoContext->VideoProcessorSetOutputColorSpace1(mProcessor.get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);

  mInputWidth = contentWidth;
  mInputHeight = contentHeight;
  mTarget = target;
  return true;
}

void VideoEncoder::Submit(ID3D11Texture2D* source, const RECT& content, int64_t pts) {
  const int contentWidth = content.right - content.left;
  const int contentHeight = content.bottom - content.top;
  if (mClosing || mWidth == 0 || contentWidth < 2 || contentHeight < 2 || content.left < 0 || content.top < 0) {
    return;
  }
  int index = -1;
  {
    std::scoped_lock lock(mMutex);
    ++mStats.submitted;
    for (int i = 0; i < SlotCount; ++i) {
      if (mSlots[static_cast<size_t>(i)].state == Slot::State::Free) {
        index = i;
        break;
      }
    }
    if (index < 0) {
      ++mStats.skippedBusy;
      return;
    }
    mSlots[static_cast<size_t>(index)].state = Slot::State::Pending;// reserved while converting
    if (!EnsureProcessor(contentWidth & ~1, contentHeight & ~1)) {
      mSlots[static_cast<size_t>(index)].state = Slot::State::Free;
      return;
    }
  }
  auto& slot = mSlots[static_cast<size_t>(index)];
  const D3D11_BOX box {static_cast<UINT>(content.left), static_cast<UINT>(content.top), 0,
    static_cast<UINT>(content.left + mInputWidth), static_cast<UINT>(content.top + mInputHeight), 1};
  slot.content = mTarget;
  mDevice.context->CopySubresourceRegion(mInput.get(), 0, 0, 0, 0, source, 0, &box);
  D3D11_VIDEO_PROCESSOR_STREAM stream {};
  stream.Enable = TRUE;
  stream.pInputSurface = mInputView.get();
  const HRESULT blt = mVideoContext->VideoProcessorBlt(mProcessor.get(), slot.view.get(), 0, 1, &stream);

  winrt::com_ptr<IMFMediaBuffer> buffer;
  winrt::com_ptr<IMFSample> sample;
  if (SUCCEEDED(blt) && SUCCEEDED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), slot.texture.get(), 0, FALSE, buffer.put()))) {
    if (auto twoD = buffer.try_as<IMF2DBuffer>()) {
      DWORD length = 0;
      if (SUCCEEDED(twoD->GetContiguousLength(&length))) {
        buffer->SetCurrentLength(length);
      }
    }
    if (SUCCEEDED(MFCreateSample(sample.put()))) {
      sample->AddBuffer(buffer.get());
      sample->SetSampleTime(pts);
      sample->SetSampleDuration(10'000'000 / FrameRate);
    }
  }
  if (mKeyRequested.exchange(false) && mCodec) {
    std::wstring ignored;
    SetUInt(mCodec.get(), CODECAPI_AVEncVideoForceKeyFrame, 1, ignored, L"keyframe");
  }
  std::scoped_lock lock(mMutex);
  if (!sample) {
    slot.state = Slot::State::Free;
    return;
  }
  if (mPending >= 0) {
    auto& older = mSlots[static_cast<size_t>(mPending)];
    older.sample = nullptr;
    older.state = Slot::State::Free;
    ++mStats.replaced;
  }
  slot.sample = sample;
  slot.pts = pts;
  slot.submitQpc = Clock::QpcNow();
  mPending = index;
  FeedLocked();
}

void VideoEncoder::FeedLocked() {
  if (mNeedInput <= 0 || mPending < 0) {
    return;
  }
  auto& slot = mSlots[static_cast<size_t>(mPending)];
  const HRESULT hr = mMft->ProcessInput(0, slot.sample.get(), 0);
  if (hr == MF_E_NOTACCEPTING) {
    return;
  }
  slot.sample = nullptr;
  mPending = -1;
  --mNeedInput;
  if (SUCCEEDED(hr)) {
    slot.state = Slot::State::Fed;
    ++mStats.fed;
  } else {
    slot.state = Slot::State::Free;
  }
}

void VideoEncoder::EventLoop() {
  for (;;) {
    winrt::com_ptr<IMFMediaEvent> event;
    if (FAILED(mEvents->GetEvent(0, event.put()))) {
      return;
    }
    MediaEventType type = MEUnknown;
    event->GetType(&type);
    if (type == METransformNeedInput) {
      std::scoped_lock lock(mMutex);
      ++mNeedInput;
      FeedLocked();
    } else if (type == METransformHaveOutput) {
      TakeOutput();
    } else if (type == METransformDrainComplete) {
      return;
    }
  }
}

void VideoEncoder::TakeOutput() {
  MFT_OUTPUT_STREAM_INFO info {};
  mMft->GetOutputStreamInfo(0, &info);
  winrt::com_ptr<IMFSample> own;
  if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
    winrt::com_ptr<IMFMediaBuffer> buffer;
    winrt::check_hresult(MFCreateSample(own.put()));
    winrt::check_hresult(MFCreateMemoryBuffer(std::max<DWORD>(info.cbSize, 4 * 1024 * 1024), buffer.put()));
    own->AddBuffer(buffer.get());
  }
  MFT_OUTPUT_DATA_BUFFER out {};
  out.dwStreamID = 0;
  out.pSample = own.get();
  DWORD status = 0;
  const HRESULT hr = mMft->ProcessOutput(0, 1, &out, &status);
  if (out.pEvents) {
    out.pEvents->Release();
  }
  if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
    winrt::com_ptr<IMFMediaType> type;
    if (SUCCEEDED(mMft->GetOutputAvailableType(0, 0, type.put()))) {
      mMft->SetOutputType(0, type.get(), 0);
    }
    return;
  }
  if (FAILED(hr) || !out.pSample) {
    return;
  }
  winrt::com_ptr<IMFSample> sample;
  if (own) {
    sample = own;
  } else {
    sample.attach(out.pSample);
  }
  LONGLONG time = 0;
  sample->GetSampleTime(&time);
  EncodedFrame frame;
  frame.pts = time;
  frame.content = {0, 0, mWidth, mHeight};
  frame.key = MFGetAttributeUINT32(sample.get(), MFSampleExtension_CleanPoint, 0) != 0;
  winrt::com_ptr<IMFMediaBuffer> buffer;
  if (FAILED(sample->ConvertToContiguousBuffer(buffer.put()))) {
    return;
  }
  BYTE* bytes = nullptr;
  DWORD length = 0;
  if (FAILED(buffer->Lock(&bytes, nullptr, &length))) {
    return;
  }
  frame.data.assign(bytes, bytes + length);
  buffer->Unlock();
  if (frame.key && !mSequenceHeader.empty() && !HasSps(frame.data)) {
    frame.data.insert(frame.data.begin(), mSequenceHeader.begin(), mSequenceHeader.end());
  }
  {
    std::scoped_lock lock(mMutex);
    ++mStats.output;
    mStats.bytes += frame.data.size();
    if (frame.key) {
      ++mStats.keyframes;
    }
    for (auto& slot : mSlots) {
      if (slot.state == Slot::State::Fed && slot.pts <= time) {
        if (slot.pts == time) {
          frame.content = slot.content;
          const double ms = Clock::QpcToMs(Clock::QpcNow() - slot.submitQpc);
          mStats.latencySumMs += ms;
          mStats.latencyMaxMs = std::max(mStats.latencyMaxMs, ms);
        }
        slot.state = Slot::State::Free;
      }
    }
  }
  if (mOutput) {
    mOutput(std::move(frame));
  }
}

void VideoEncoder::RequestKeyframe() {
  mKeyRequested = true;
}

EncoderStats VideoEncoder::TakeStats() {
  std::scoped_lock lock(mMutex);
  auto stats = mStats;
  mStats = {};
  return stats;
}

void VideoEncoder::Close() {
  if (!mMft || mClosing.exchange(true)) {
    return;
  }
  mMft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
  mMft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
  if (mEventThread.joinable()) {
    if (WaitForSingleObject(mEventThreadDone, 3000) == WAIT_TIMEOUT) {
      if (auto shutdown = mMft.try_as<IMFShutdown>()) {
        shutdown->Shutdown();// wakes GetEvent with MF_E_SHUTDOWN
      }
    }
    mEventThread.join();
  }
  CloseHandle(mEventThreadDone);
  mEventThreadDone = nullptr;
  if (mActivate) {
    mActivate->ShutdownObject();
  }
  mSlots.clear();
  mEvents = nullptr;
  mCodec = nullptr;
  mMft = nullptr;
  mActivate = nullptr;
}

}// namespace OpenDesktopVR::Streams
