// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): written from Microsoft's documentation of
// ID3D11Device1::OpenSharedResource1, IDXGIKeyedMutex and Direct2D's
// CreateBitmapFromDxgiSurface, following the window capture source's
// drawing (capture/WindowCaptureSource.cpp).

#include <OpenDesktopVR/StreamSource.hpp>

#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <dxgi1_2.h>

namespace OpenDesktopVR::Streams {

namespace {

constexpr Render::PixelSize CardSize {1280, 720};

}// namespace

StreamSource::StreamSource(Render::GpuDevice& gpu, ReceiverGetter receiver, std::function<std::wstring()> describe,
  Render::MarkDirty markDirty, bool followAdapter)
  : mGpu(gpu), mGetReceiver(std::move(receiver)), mDescribe(std::move(describe)), mMarkDirty(std::move(markDirty)),
    mFollowAdapter(followAdapter) {
  if (mGetReceiver) {
    mReceiver = mGetReceiver();
  }
  Listen();
  if (const auto dwrite = mGpu.DWrite()) {
    dwrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 44.0f,
      L"", mFormat.put());
    if (mFormat) {
      mFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
      mFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  }
  if (mDescribe) {
    mCardText = mDescribe();
  }
}

StreamSource::~StreamSource() {
  StopListening();
}

void StreamSource::Listen() {
  if (!mReceiver) {
    return;
  }
  if (mFollowAdapter) {
    mReceiver->SetAdapter(mGpu.AdapterLuid());
  }
  if (mMarkDirty) {
    mListener = mReceiver->AddPictureListener(mMarkDirty);
  }
}

void StreamSource::StopListening() {
  if (mReceiver && mListener != 0) {
    mReceiver->RemovePictureListener(mListener);
  }
  mListener = 0;
}

void StreamSource::FollowReceiver() {
  auto receiver = mGetReceiver ? mGetReceiver() : nullptr;
  if (receiver == mReceiver) {
    return;
  }
  StopListening();
  mReceiver = std::move(receiver);
  // What the old one showed goes; the card until the new one has a picture
  mShared = nullptr;
  mSharedMutex = nullptr;
  mCopy = nullptr;
  mBitmap = nullptr;
  mGeneration = 0;
  mPicture = 0;
  mHavePicture = false;
  Listen();
  if (mMarkDirty) {
    mMarkDirty();
  }
}

Render::PixelSize StreamSource::Size() const {
  if (!mHavePicture) {
    return CardSize;
  }
  const auto kept = mCrop.Apply(mContent);
  return {kept.mWidth, kept.mHeight};
}

Render::PixelSize StreamSource::UntrimmedSize() const {
  if (!mReceiver) {
    return {};
  }
  const auto [width, height] = mReceiver->ContentSize();
  return {width, height};
}

void StreamSource::SetCrop(const Render::Crop& crop) {
  mCrop = crop;
}

Render::Readiness StreamSource::Prepare() {
  if (!mReceiver) {
    return Render::Readiness::Ready;
  }
  const auto latest = mReceiver->Latest();
  if (latest.mGeneration == 0) {
    return Render::Readiness::Ready;// the card
  }
  if (latest.mGeneration != mGeneration) {
    mShared = nullptr;
    mSharedMutex = nullptr;
    mCopy = nullptr;
    mBitmap = nullptr;
    winrt::com_ptr<ID3D11Device1> device;
    if (FAILED(mGpu.Device()->QueryInterface(__uuidof(ID3D11Device1), device.put_void()))
        || FAILED(device->OpenSharedResource1(latest.mHandle, __uuidof(ID3D11Texture2D), mShared.put_void()))) {
      Log::Warning("Streams: the renderer couldn't open the stream's picture");
      return Render::Readiness::Unchanged;
    }
    mSharedMutex = mShared.as<IDXGIKeyedMutex>();
    D3D11_TEXTURE2D_DESC desc {};
    mShared->GetDesc(&desc);
    desc.MiscFlags = 0;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (FAILED(mGpu.Device()->CreateTexture2D(&desc, nullptr, mCopy.put()))) {
      return Render::Readiness::Unchanged;
    }
    mGeneration = latest.mGeneration;
    mPicture = 0;
  }
  if (latest.mPicture == mPicture) {
    return Render::Readiness::Unchanged;
  }
  if (mSharedMutex->AcquireSync(0, 5) != S_OK) {
    return Render::Readiness::Pending;// the presenter is writing it: in a moment
  }
  mGpu.Context()->CopyResource(mCopy.get(), mShared.get());
  mSharedMutex->ReleaseSync(0);
  mPicture = latest.mPicture;
  mContent = {latest.mWidth, latest.mHeight};
  mHavePicture = true;
  return Render::Readiness::Ready;
}

void StreamSource::Render(ID2D1DeviceContext2* context, Render::PixelSize size, TimeUtil::TimePoint) {
  if (!mHavePicture || !mCopy) {
    std::wstring text;
    {
      std::scoped_lock lock(mCardMutex);
      text = mCardText;
    }
    DrawCard(context, size, text);
    return;
  }
  if (!mBitmap || mBitmapContext != context) {
    winrt::com_ptr<IDXGISurface> surface;
    mCopy->QueryInterface(surface.put());
    const D2D1_BITMAP_PROPERTIES1 properties {
      .pixelFormat = {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE}, .dpiX = 96, .dpiY = 96};
    mBitmap = nullptr;
    context->CreateBitmapFromDxgiSurface(surface.get(), &properties, mBitmap.put());
    mBitmapContext = context;
  }
  if (!mBitmap) {
    return;
  }
  const auto kept = mCrop.Apply(mContent);
  const D2D1_RECT_F destination {0, 0, static_cast<float>(size.mWidth), static_cast<float>(size.mHeight)};
  const D2D1_RECT_F source {static_cast<float>(kept.mLeft), static_cast<float>(kept.mTop), static_cast<float>(kept.mLeft + kept.mWidth),
    static_cast<float>(kept.mTop + kept.mHeight)};
  const bool exact = kept.mWidth == size.mWidth && kept.mHeight == size.mHeight;
  context->DrawBitmap(mBitmap.get(), &destination, 1.0f,
    exact ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &source);
}

void StreamSource::DrawCard(ID2D1DeviceContext2* context, Render::PixelSize size, const std::wstring& text) {
  context->Clear({0.118f, 0.141f, 0.188f, 1});
  if (!mFormat || text.empty()) {
    return;
  }
  winrt::com_ptr<ID2D1SolidColorBrush> brush;
  context->CreateSolidColorBrush({0.85f, 0.88f, 0.93f, 1}, brush.put());
  const float margin = static_cast<float>(size.mWidth) * 0.06f;
  const D2D1_RECT_F box {margin, 0, static_cast<float>(size.mWidth) - margin, static_cast<float>(size.mHeight)};
  context->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), mFormat.get(), box, brush.get());
}

void StreamSource::Maintain(TimeUtil::TimePoint) {
  FollowReceiver();
  // The card's text (once a second): redrawn if it changed
  if (!mDescribe || mHavePicture) {
    return;
  }
  const auto text = mDescribe();
  bool changed = false;
  {
    std::scoped_lock lock(mCardMutex);
    changed = text != mCardText;
    mCardText = text;
  }
  if (changed && mMarkDirty) {
    mMarkDirty();
  }
}

std::wstring StreamSource::Describe() const {
  return mDescribe ? mDescribe() : std::wstring {};
}

std::string StreamSource::StatsText() const {
  return mReceiver ? mReceiver->StatsText() : std::string {};
}

}// namespace OpenDesktopVR::Streams
