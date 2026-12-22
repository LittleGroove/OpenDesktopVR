// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053) (viewer): H.264 decoding. Written from Microsoft's
// documentation "Supporting Direct3D 11 Video Decoding in Media Foundation",
// the H.264 video decoder page, and IMFDXGIBuffer.

#include <OpenDesktopVR/StreamDecoder.hpp>

#include <OpenDesktopVR/StreamClock.hpp>

#include <mferror.h>

#include <codecapi.h>

namespace OpenDesktopVR::Streams {

bool VideoDecoder::Open(const VideoDevice& device, int width, int height, std::wstring& detail) {
  MFT_REGISTER_TYPE_INFO in {MFMediaType_Video, MFVideoFormat_H264};
  MFT_REGISTER_TYPE_INFO out {MFMediaType_Video, MFVideoFormat_NV12};
  IMFActivate** activates = nullptr;
  UINT32 count = 0;
  // Synchronous decoders only (Windows' own H.264 decoder is one)
  if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                       &in, &out, &activates, &count))
      || count == 0) {
    detail = L"no H.264 decoder installed";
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
    detail = name;
    CoTaskMemFree(name);
  }
  winrt::check_hresult(mActivate->ActivateObject(__uuidof(IMFTransform), mMft.put_void()));
  winrt::com_ptr<IMFAttributes> attributes;
  bool d3dAware = false;
  if (SUCCEEDED(mMft->GetAttributes(attributes.put())) && attributes) {
    d3dAware = MFGetAttributeUINT32(attributes.get(), MF_SA_D3D11_AWARE, 0) != 0;
    attributes->SetUINT32(CODECAPI_AVDecVideoAcceleration_H264, TRUE);
    attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
  }
  const HRESULT managed = d3dAware ? mMft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(device.manager.get()))
                                   : E_NOINTERFACE;
  if (FAILED(managed)) {
    detail += L": can't decode on the graphics card (" + HrText(managed) + L")";
    return false;
  }
  winrt::com_ptr<IMFMediaType> input;
  winrt::check_hresult(MFCreateMediaType(input.put()));
  input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
  MFSetAttributeSize(input.get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(width), static_cast<UINT32>(height));
  MFSetAttributeRatio(input.get(), MF_MT_FRAME_RATE, 30, 1);
  input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  winrt::check_hresult(mMft->SetInputType(0, input.get(), 0));
  if (!SetNv12Output()) {
    detail += L": no NV12 output";
    return false;
  }
  MFT_OUTPUT_STREAM_INFO info {};
  mMft->GetOutputStreamInfo(0, &info);
  mProvidesSamples = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
  if (!mProvidesSamples) {
    detail += L": it doesn't hand out textures";
    return false;
  }
  mMft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
  mMft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  detail += L", on the graphics card";
  return true;
}

bool VideoDecoder::SetNv12Output() {
  for (DWORD i = 0;; ++i) {
    winrt::com_ptr<IMFMediaType> type;
    if (FAILED(mMft->GetOutputAvailableType(0, i, type.put()))) {
      return false;
    }
    GUID subtype {};
    type->GetGUID(MF_MT_SUBTYPE, &subtype);
    if (subtype == MFVideoFormat_NV12) {
      return SUCCEEDED(mMft->SetOutputType(0, type.get(), 0));
    }
  }
}

bool VideoDecoder::Decode(const uint8_t* data, size_t size, int64_t pts, const Picture& onPicture) {
  winrt::com_ptr<IMFMediaBuffer> buffer;
  winrt::check_hresult(MFCreateMemoryBuffer(static_cast<DWORD>(size), buffer.put()));
  BYTE* bytes = nullptr;
  winrt::check_hresult(buffer->Lock(&bytes, nullptr, nullptr));
  memcpy(bytes, data, size);
  buffer->Unlock();
  buffer->SetCurrentLength(static_cast<DWORD>(size));
  winrt::com_ptr<IMFSample> sample;
  winrt::check_hresult(MFCreateSample(sample.put()));
  sample->AddBuffer(buffer.get());
  sample->SetSampleTime(pts);
  HRESULT hr = mMft->ProcessInput(0, sample.get(), 0);
  if (hr == MF_E_NOTACCEPTING) {
    Drain(onPicture);
    hr = mMft->ProcessInput(0, sample.get(), 0);
  }
  Drain(onPicture);
  return SUCCEEDED(hr);
}

void VideoDecoder::Drain(const Picture& onPicture) {
  for (int guard = 0; guard < 16; ++guard) {
    MFT_OUTPUT_DATA_BUFFER out {};
    out.dwStreamID = 0;
    DWORD status = 0;
    const HRESULT hr = mMft->ProcessOutput(0, 1, &out, &status);
    if (out.pEvents) {
      out.pEvents->Release();
    }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
      SetNv12Output();
      continue;
    }
    if (FAILED(hr) || !out.pSample) {
      return;// MF_E_TRANSFORM_NEED_MORE_INPUT: done for now
    }
    winrt::com_ptr<IMFSample> sample;
    sample.attach(out.pSample);
    LONGLONG time = 0;
    sample->GetSampleTime(&time);
    winrt::com_ptr<IMFMediaBuffer> buffer;
    if (FAILED(sample->GetBufferByIndex(0, buffer.put()))) {
      continue;
    }
    auto dxgi = buffer.try_as<IMFDXGIBuffer>();
    if (!dxgi) {
      continue;
    }
    winrt::com_ptr<ID3D11Texture2D> texture;
    UINT subresource = 0;
    if (SUCCEEDED(dxgi->GetResource(__uuidof(ID3D11Texture2D), texture.put_void()))
        && SUCCEEDED(dxgi->GetSubresourceIndex(&subresource))) {
      onPicture(texture.get(), subresource, time);
    }
  }
}

void VideoDecoder::Close() {
  if (mMft) {
    mMft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    mMft = nullptr;
  }
  if (mActivate) {
    mActivate->ShutdownObject();
    mActivate = nullptr;
  }
}

}// namespace OpenDesktopVR::Streams
