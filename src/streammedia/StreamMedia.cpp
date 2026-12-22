// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053): Direct3D 11 and Media Foundation helpers. Written from
// Microsoft's documentation of D3D11CreateDevice, IDXGIFactory4::EnumAdapterByLuid
// and MFCreateDXGIDeviceManager.

#include <OpenDesktopVR/StreamMedia.hpp>

#include <dxgi1_4.h>

#include <iterator>

namespace OpenDesktopVR::Streams {

VideoDevice CreateVideoDevice(std::optional<LUID> adapterLuid) {
  VideoDevice result;
  winrt::com_ptr<IDXGIAdapter> adapter;
  if (adapterLuid) {
    winrt::com_ptr<IDXGIFactory4> factory;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), factory.put_void()))) {
      factory->EnumAdapterByLuid(*adapterLuid, __uuidof(IDXGIAdapter), adapter.put_void());
    }
  }
  const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  winrt::check_hresult(D3D11CreateDevice(adapter.get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
    flags, levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, result.device.put(), nullptr, result.context.put()));
  result.context.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
  winrt::com_ptr<IDXGIAdapter> used;
  if (SUCCEEDED(result.device.as<IDXGIDevice>()->GetAdapter(used.put()))) {
    DXGI_ADAPTER_DESC desc {};
    used->GetDesc(&desc);
    result.adapterName = desc.Description;
    result.adapterLuid = desc.AdapterLuid;
  }
  UINT token = 0;
  winrt::check_hresult(MFCreateDXGIDeviceManager(&token, result.manager.put()));
  winrt::check_hresult(result.manager->ResetDevice(result.device.get(), token));
  return result;
}

MediaFoundation::MediaFoundation() {
  mOk = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_FULL));
}

MediaFoundation::~MediaFoundation() {
  if (mOk) {
    MFShutdown();
  }
}

}// namespace OpenDesktopVR::Streams
