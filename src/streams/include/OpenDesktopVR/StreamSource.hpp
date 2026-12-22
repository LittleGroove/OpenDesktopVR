// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): what a receiving stream panel shows. The
// receiver puts each picture, at its moment, in a texture shared with the
// renderer; this copies it onto the renderer's device (holding the shared
// texture's keyed mutex only for the copy) and draws it like a captured
// window, trims included. Until a picture comes, a card says what's
// happening ("Waiting for Laptop", the pairing code).
#pragma once

#include <OpenDesktopVR/ContentSource.hpp>
#include <OpenDesktopVR/GpuDevice.hpp>
#include <OpenDesktopVR/StreamReceiver.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <dwrite.h>
#include <winrt/base.h>

namespace OpenDesktopVR::Streams {

class StreamSource final : public Render::ContentSource {
 public:
  // `describe`: the panel's state for the card, from the stream service (any thread)
  StreamSource(Render::GpuDevice& gpu, std::shared_ptr<StreamReceiver> receiver, std::function<std::wstring()> describe,
    Render::MarkDirty markDirty);
  ~StreamSource() override;

  Render::PixelSize Size() const override;
  Render::Readiness Prepare() override;
  void Render(ID2D1DeviceContext2* context, Render::PixelSize size, TimeUtil::TimePoint now) override;
  void Maintain(TimeUtil::TimePoint now) override;
  void SetCrop(const Render::Crop& crop) override;
  Render::PixelSize UntrimmedSize() const override;
  std::wstring Describe() const override;
  std::string StatsText() const override;

 private:
  void DrawCard(ID2D1DeviceContext2* context, Render::PixelSize size, const std::wstring& text);

  Render::GpuDevice& mGpu;
  std::shared_ptr<StreamReceiver> mReceiver;
  std::function<std::wstring()> mDescribe;
  Render::MarkDirty mMarkDirty;
  Render::Crop mCrop;
  // The renderer's side of the shared texture, and its own copy
  uint64_t mGeneration {0};
  uint64_t mPicture {0};
  winrt::com_ptr<ID3D11Texture2D> mShared;
  winrt::com_ptr<IDXGIKeyedMutex> mSharedMutex;
  winrt::com_ptr<ID3D11Texture2D> mCopy;
  winrt::com_ptr<ID2D1Bitmap1> mBitmap;
  ID2D1DeviceContext2* mBitmapContext {nullptr};
  Render::PixelSize mContent {};
  bool mHavePicture {false};
  // The card
  winrt::com_ptr<IDWriteTextFormat> mFormat;
  mutable std::mutex mCardMutex;
  std::wstring mCardText;
};

}// namespace OpenDesktopVR::Streams
