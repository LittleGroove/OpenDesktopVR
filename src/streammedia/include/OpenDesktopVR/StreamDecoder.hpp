// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053) (viewer): H.264 to NV12 textures with Windows' own decoder
// on the viewer's Direct3D 11 device (the graphics card's video engine).

#pragma once

#include <OpenDesktopVR/StreamMedia.hpp>

#include <cstdint>
#include <functional>
#include <string>

namespace OpenDesktopVR::Streams {

class VideoDecoder {
public:
  // texture and its array slice hold the picture; pts as sent
  using Picture = std::function<void(ID3D11Texture2D* texture, UINT subresource, int64_t pts)>;

  bool Open(const VideoDevice& device, int width, int height, std::wstring& detail);
  // False if the decoder rejected the data (ask the sender for a keyframe)
  bool Decode(const uint8_t* data, size_t size, int64_t pts, const Picture& onPicture);
  void Close();

private:
  bool SetNv12Output();
  void Drain(const Picture& onPicture);

  winrt::com_ptr<IMFActivate> mActivate;
  winrt::com_ptr<IMFTransform> mMft;
  bool mProvidesSamples = false;
};

}// namespace OpenDesktopVR::Streams
