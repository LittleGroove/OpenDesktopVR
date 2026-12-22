// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053; sending side): written from Microsoft's documentation of
// Windows.Graphics.Capture (GraphicsCaptureItem, Direct3D11CaptureFramePool,
// GraphicsCaptureSession and its IsCursorCaptureEnabled, IsBorderRequired
// and IncludeSecondaryWindows). Ported from the laptop streaming prototype.

#include <OpenDesktopVR/StreamWindowCapture.hpp>

#include <OpenDesktopVR/StreamClock.hpp>
#include <OpenDesktopVR/WindowUtil.hpp>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>

#include <algorithm>

namespace OpenDesktopVR::Streams {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
using winrt::Windows::Foundation::Metadata::ApiInformation;

struct WindowFrames::State {
  std::mutex mMutex;
  Frame mOnFrame;
  HWND mWindow {nullptr};
  wgdx::Direct3D11::IDirect3DDevice mDevice {nullptr};
  wgc::GraphicsCaptureItem mItem {nullptr};
  wgc::Direct3D11CaptureFramePool mPool {nullptr};
  wgc::GraphicsCaptureSession mSession {nullptr};
  wgc::Direct3D11CaptureFramePool::FrameArrived_revoker mFrameRevoker;
  wgc::GraphicsCaptureItem::Closed_revoker mClosedRevoker;
  winrt::Windows::Graphics::SizeInt32 mPoolSize {};
  bool mStopped {false};
  std::atomic<bool> mEnded {false};
  std::atomic<uint64_t> mFrames {0};
};

WindowFrames::WindowFrames() = default;

WindowFrames::~WindowFrames() {
  Stop();
}

bool WindowFrames::Start(const VideoDevice& device, HWND window, Frame onFrame, std::wstring& detail) {
  Stop();
  auto state = std::make_shared<State>();
  state->mOnFrame = std::move(onFrame);
  state->mWindow = window;
  try {
    winrt::com_ptr<::IInspectable> inspectable;
    winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device.device.as<IDXGIDevice>().get(), inspectable.put()));
    state->mDevice = inspectable.as<wgdx::Direct3D11::IDirect3DDevice>();
    auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    winrt::check_hresult(interop->CreateForWindow(window, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(state->mItem)));
    state->mPoolSize = state->mItem.Size();
    state->mPool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(state->mDevice,
      wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, state->mPoolSize);
    state->mSession = state->mPool.CreateCaptureSession(state->mItem);
    const wchar_t* sessionClass = L"Windows.Graphics.Capture.GraphicsCaptureSession";
    if (ApiInformation::IsPropertyPresent(sessionClass, L"IsCursorCaptureEnabled")) {
      state->mSession.IsCursorCaptureEnabled(false);// the receiving side draws its own pointer
    }
    if (ApiInformation::IsPropertyPresent(sessionClass, L"IsBorderRequired")) {
      try {
        state->mSession.IsBorderRequired(false);
      } catch (...) {
      }
    }
    mMenusIncluded = false;
    if (ApiInformation::IsPropertyPresent(sessionClass, L"IncludeSecondaryWindows")) {
      try {
        state->mSession.IncludeSecondaryWindows(true);
        mMenusIncluded = true;
      } catch (...) {
      }
    }
    std::weak_ptr<State> weak = state;
    state->mFrameRevoker = state->mPool.FrameArrived(winrt::auto_revoke, [weak](const wgc::Direct3D11CaptureFramePool& pool, auto&&) {
      const auto locked = weak.lock();
      if (!locked) {
        return;
      }
      try {
        std::scoped_lock lock(locked->mMutex);
        if (locked->mStopped) {
          return;
        }
        wgc::Direct3D11CaptureFrame newest {nullptr};
        while (auto frame = pool.TryGetNextFrame()) {
          if (newest) {
            newest.Close();
          }
          newest = frame;
        }
        if (!newest) {
          return;
        }
        ++locked->mFrames;
        const auto size = newest.ContentSize();
        auto access = newest.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        winrt::com_ptr<ID3D11Texture2D> texture;
        if (SUCCEEDED(access->GetInterface(__uuidof(ID3D11Texture2D), texture.put_void()))) {
          D3D11_TEXTURE2D_DESC desc {};
          texture->GetDesc(&desc);
          const auto width = static_cast<uint32_t>(std::min<int>(size.Width, static_cast<int>(desc.Width)));
          const auto height = static_cast<uint32_t>(std::min<int>(size.Height, static_cast<int>(desc.Height)));
          // The window's inside: the frame covers its extended frame bounds
          RECT inside {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
          if (const auto crop = WindowUtil::ClientCropInFrame(locked->mWindow, width, height)) {
            inside = *crop;
          }
          if (inside.right - inside.left >= 2 && inside.bottom - inside.top >= 2) {
            locked->mOnFrame(texture.get(), inside, newest.SystemRelativeTime().count());
          }
        }
        newest.Close();
        if ((size.Width != locked->mPoolSize.Width || size.Height != locked->mPoolSize.Height) && size.Width > 0 && size.Height > 0) {
          locked->mPoolSize = size;
          pool.Recreate(locked->mDevice, wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size);
        }
      } catch (...) {
        // A frame lost; the next one tries again (TH-8)
      }
    });
    state->mClosedRevoker = state->mItem.Closed(winrt::auto_revoke, [weak](auto&&, auto&&) {
      if (const auto locked = weak.lock()) {
        locked->mEnded = true;
      }
    });
    state->mSession.StartCapture();
  } catch (const winrt::hresult_error& error) {
    detail = L"the window can't be captured: " + HrText(error.code());
    return false;
  }
  mState = std::move(state);
  return true;
}

bool WindowFrames::Ended() const noexcept {
  return mState && mState->mEnded.load();
}

uint64_t WindowFrames::TakeFrames() noexcept {
  return mState ? mState->mFrames.exchange(0) : 0;
}

void WindowFrames::Stop() {
  if (!mState) {
    return;
  }
  auto state = std::move(mState);
  {
    std::scoped_lock lock(state->mMutex);
    state->mStopped = true;
  }
  try {
    state->mFrameRevoker.revoke();
    state->mClosedRevoker.revoke();
    if (state->mSession) {
      state->mSession.Close();
    }
    if (state->mPool) {
      state->mPool.Close();
    }
  } catch (...) {
  }
}

}// namespace OpenDesktopVR::Streams
