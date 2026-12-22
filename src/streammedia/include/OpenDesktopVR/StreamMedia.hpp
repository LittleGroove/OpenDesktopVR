// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053): Direct3D 11 and Media Foundation helpers shared by the
// sending and receiving sides. Media work runs on its own device, never the
// renderer's: a stalled decoder can't hold up the panels (doc 16).
#pragma once

#include <unknwn.h>

#include <Windows.h>

#include <d3d11_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <winrt/base.h>

#include <optional>
#include <string>

namespace OpenDesktopVR::Streams {

// A hardware device that can also do video work, safe to use from several
// threads (the capture callback, the encoder or decoder, the presenter)
struct VideoDevice {
  winrt::com_ptr<ID3D11Device> device;
  winrt::com_ptr<ID3D11DeviceContext> context;
  winrt::com_ptr<IMFDXGIDeviceManager> manager;// for Media Foundation
  std::wstring adapterName;
  LUID adapterLuid {};
};
// On the adapter with `adapter` (the renderer's, so textures can be shared
// with it), or Windows' default. Throws winrt::hresult_error on failure.
VideoDevice CreateVideoDevice(std::optional<LUID> adapter = std::nullopt);

// Media Foundation, for as long as one is alive (reference counted by
// Windows)
struct MediaFoundation {
  MediaFoundation();
  ~MediaFoundation();
  MediaFoundation(const MediaFoundation&) = delete;
  MediaFoundation& operator=(const MediaFoundation&) = delete;
  bool Ok() const noexcept {
    return mOk;
  }

 private:
  bool mOk {false};
};

}// namespace OpenDesktopVR::Streams
