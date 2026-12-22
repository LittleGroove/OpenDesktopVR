// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Written from Microsoft's documentation of DXGI flip-model swap chains and
// Direct2D's device contexts, following the panel renderer's drawing. The
// input handling is ported from the laptop streaming prototype's viewer
// (workspace, 2026-12-21, the author's own code).

#include <OpenDesktopVR/StreamWindow.hpp>

#include <OpenDesktopVR/GpuDevice.hpp>
#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/Product.hpp>
#include <OpenDesktopVR/StreamService.hpp>
#include <OpenDesktopVR/StreamSource.hpp>
#include <OpenDesktopVR/StringUtil.hpp>
#include <OpenDesktopVR/ThreadUtil.hpp>
#include <OpenDesktopVR/TimeUtil.hpp>

#include <dxgi1_3.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <set>
#include <thread>

namespace OpenDesktopVR::Streams {

namespace {

constexpr wchar_t WindowClass[] = L"OpenDesktopVR.StreamWindow";
constexpr UINT PictureMessage = WM_APP + 1;// a new picture (from the presenter thread)
constexpr UINT UpdateMessage = WM_APP + 2; // a new name or trims, or "come forward" (from the UI thread)
constexpr UINT_PTR MaintainTimer = 1;      // once a second: the card's text, the graphics card
constexpr UINT_PTR RetryTimer = 2;         // the picture was being written: try again shortly

uint8_t Modifiers() {
  return static_cast<uint8_t>((GetKeyState(VK_SHIFT) < 0 ? ModShift : 0) | (GetKeyState(VK_CONTROL) < 0 ? ModControl : 0)
    | (GetKeyState(VK_MENU) < 0 ? ModAlt : 0));
}

bool IsModifier(WPARAM vk) {
  return vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_LCONTROL
    || vk == VK_RCONTROL || vk == VK_LMENU || vk == VK_RMENU || vk == VK_PROCESSKEY;
}

}// namespace

FittedPicture FitPicture(uint32_t clientWidth, uint32_t clientHeight, uint32_t pictureWidth, uint32_t pictureHeight) noexcept {
  if (clientWidth == 0 || clientHeight == 0 || pictureWidth == 0 || pictureHeight == 0) {
    return {};
  }
  const double scale = std::min(static_cast<double>(clientWidth) / pictureWidth, static_cast<double>(clientHeight) / pictureHeight);
  const double width = std::max(1.0, std::round(pictureWidth * scale));
  const double height = std::max(1.0, std::round(pictureHeight * scale));
  return {static_cast<float>(std::floor((clientWidth - width) / 2)), static_cast<float>(std::floor((clientHeight - height) / 2)),
    static_cast<float>(width), static_cast<float>(height)};
}

std::pair<float, float> PicturePointClamped(const FittedPicture& picture, int x, int y) noexcept {
  if (picture.mWidth <= 0 || picture.mHeight <= 0) {
    return {0.5f, 0.5f};
  }
  // The pixel's middle
  const float u = (static_cast<float>(x) + 0.5f - picture.mLeft) / picture.mWidth;
  const float v = (static_cast<float>(y) + 0.5f - picture.mTop) / picture.mHeight;
  return {std::clamp(u, 0.0f, 1.0f), std::clamp(v, 0.0f, 1.0f)};
}

std::optional<std::pair<float, float>> PicturePoint(const FittedPicture& picture, int x, int y) noexcept {
  if (picture.mWidth <= 0 || picture.mHeight <= 0) {
    return std::nullopt;
  }
  const float u = (static_cast<float>(x) + 0.5f - picture.mLeft) / picture.mWidth;
  const float v = (static_cast<float>(y) + 0.5f - picture.mTop) / picture.mHeight;
  if (u < 0 || u > 1 || v < 0 || v > 1) {
    return std::nullopt;
  }
  return std::pair {u, v};
}

// ---- One window, on its own thread ----------------------------------------------

class StreamWindows::Window {
 public:
  Window(StreamWindows& owner, const Host::PanelDefinition& panel)
    : mOwner(owner), mPanel(panel.mID), mName(panel.mName), mCrop(panel.mCrop) {
    GetCursorPos(&mNear);
    mThread = std::thread([this] {
      ThreadUtil::SetCurrentThreadName(L"Stream window");
      ThreadUtil::CatchAll("stream window", [this] { Run(); });
      mDone = true;
      mOwner.Closed(mPanel);
    });
  }
  ~Window() {
    Close();
    if (mThread.joinable()) {
      mThread.join();
    }
  }

  bool Done() const noexcept {
    return mDone.load();
  }
  HWND Handle() const noexcept {
    return mWindow.load();
  }
  void Close() {
    mCloseAsked = true;
    if (const HWND window = mWindow.load()) {
      PostMessageW(window, WM_CLOSE, 0, 0);
    }
  }
  void Update(const Host::PanelDefinition& panel, bool forward) {
    {
      std::scoped_lock lock(mMutex);
      mPending = panel;
      mForward = mForward || forward;
    }
    if (const HWND window = mWindow.load()) {
      PostMessageW(window, UpdateMessage, 0, 0);
    }
  }

 private:
  // A new picture: one message waits at a time
  struct Poster {
    std::atomic<HWND> mWindow {nullptr};
    std::atomic<bool> mPosted {false};
    void Post() {
      if (const HWND window = mWindow.load(); window && !mPosted.exchange(true)) {
        PostMessageW(window, PictureMessage, 0, 0);
      }
    }
  };

  void Run();
  static LRESULT CALLBACK Procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
  LRESULT Handle(UINT message, WPARAM wParam, LPARAM lParam);
  bool MakeGraphics();
  void DropGraphics();
  bool MakeTarget();
  void Draw();
  void ApplyUpdate();
  void SetTitle();
  void FollowAdapter();
  void Send(InputEvent event);
  LRESULT Button(uint8_t button, bool down, LPARAM lParam);
  LRESULT Key(UINT message, WPARAM wParam, LPARAM lParam);
  void LetGoOfKeys();
  void LetGoOfEverything();

  StreamWindows& mOwner;
  const uint64_t mPanel;
  std::thread mThread;
  std::atomic<HWND> mWindow {nullptr};
  std::atomic<bool> mDone {false};
  std::atomic<bool> mCloseAsked {false};
  POINT mNear {};// where the mouse was: the window opens on that monitor

  std::mutex mMutex;
  std::optional<Host::PanelDefinition> mPending;
  bool mForward {false};

  // The window's thread only
  std::wstring mName;
  Render::Crop mCrop;
  std::shared_ptr<Poster> mPoster {std::make_shared<Poster>()};
  std::unique_ptr<Render::GpuDevice> mGpu;
  winrt::com_ptr<IDXGISwapChain1> mSwapchain;
  winrt::com_ptr<ID2D1Bitmap1> mTarget;
  std::unique_ptr<StreamSource> mSource;
  FittedPicture mFitted;
  bool mHavePicture {false};
  bool mFirstPictureLogged {false};
  std::set<uint8_t> mHeldButtons;
  std::set<uint32_t> mHeldKeys;
  bool mNoGraphics {false};
};

void StreamWindows::Window::Run() {
  static std::once_flag registered;
  const HINSTANCE instance = mOwner.mOptions.mInstance;
  std::call_once(registered, [instance] {
    WNDCLASSEXW windowClass {sizeof(windowClass)};
    // No CS_DBLCLKS: a double-click arrives as two clicks, which is what the
    // other computer is sent (it makes its own double-click from them)
    windowClass.lpfnWndProc = &Procedure;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    windowClass.lpszClassName = WindowClass;
    RegisterClassExW(&windowClass);
  });

  // The size of what it shows, within 80% of the monitor the mouse is on
  MONITORINFO monitor {sizeof(monitor)};
  GetMonitorInfoW(MonitorFromPoint(mNear, MONITOR_DEFAULTTONEAREST), &monitor);
  const auto& work = monitor.rcWork;
  uint32_t width = 1280;
  uint32_t height = 720;
  if (const auto receiver = mOwner.mService.ReceiverFor(mPanel)) {
    const auto [contentWidth, contentHeight] = receiver->ContentSize();
    if (contentWidth > 0 && contentHeight > 0) {
      const auto kept = mCrop.Apply({contentWidth, contentHeight});
      width = kept.mWidth;
      height = kept.mHeight;
    }
  }
  const double room = std::min(0.8 * (work.right - work.left) / width, 0.8 * (work.bottom - work.top) / height);
  const double scale = std::min(1.0, room);
  RECT frame {0, 0, static_cast<LONG>(width * scale), static_cast<LONG>(height * scale)};
  AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForSystem());
  const int frameWidth = frame.right - frame.left;
  const int frameHeight = frame.bottom - frame.top;
  const HWND window = CreateWindowExW(0, WindowClass, L"", WS_OVERLAPPEDWINDOW,
    work.left + ((work.right - work.left) - frameWidth) / 2, work.top + ((work.bottom - work.top) - frameHeight) / 2, frameWidth,
    frameHeight, nullptr, nullptr, instance, this);
  if (!window) {
    Log::Warning("Stream window: couldn't be made ({})", GetLastError());
    return;
  }
  mWindow = window;
  mPoster->mWindow = window;
  SetTitle();
  mNoGraphics = !MakeGraphics();
  ShowWindow(window, SW_SHOWNORMAL);
  SetForegroundWindow(window);
  SetTimer(window, MaintainTimer, 1000, nullptr);
  Log::Info("Stream window: '{}' opened", StringUtil::Narrow(mName));
  if (mCloseAsked) {
    PostMessageW(window, WM_CLOSE, 0, 0);// asked before it existed
  }

  MSG message {};
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  mPoster->mWindow = nullptr;
  mWindow = nullptr;
  DropGraphics();
  Log::Info("Stream window: '{}' closed", StringUtil::Narrow(mName));
}

LRESULT CALLBACK StreamWindows::Window::Procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
  if (message == WM_NCCREATE) {
    const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
  }
  auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(window, GWLP_USERDATA));
  if (!self || !self->mWindow.load()) {
    return DefWindowProcW(window, message, wParam, lParam);
  }
  LRESULT result = 0;
  bool handled = false;
  ThreadUtil::CatchAll("stream window message", [&] {
    result = self->Handle(message, wParam, lParam);
    handled = true;
  });
  return handled ? result : DefWindowProcW(window, message, wParam, lParam);
}

void StreamWindows::Window::SetTitle() {
  const auto name = mName.empty() ? std::wstring {L"Stream"} : mName;
  SetWindowTextW(mWindow.load(), std::format(L"{} - {}", name, Product::DisplayName).c_str());
}

bool StreamWindows::Window::MakeGraphics() {
  const auto receiver = mOwner.mService.ReceiverFor(mPanel);
  Render::GpuOptions options;
  options.mAdapter = receiver ? receiver->Adapter() : std::nullopt;
  options.mAllowWarp = mOwner.mOptions.mAllowWarp;
  mGpu = Render::GpuDevice::Create(options);
  if (!mGpu) {
    Log::Warning("Stream window: no graphics device, so it can't show the stream");
    return false;
  }
  winrt::com_ptr<IDXGIDevice> dxgiDevice;
  winrt::com_ptr<IDXGIAdapter> adapter;
  winrt::com_ptr<IDXGIFactory2> factory;
  if (FAILED(mGpu->Device()->QueryInterface(dxgiDevice.put())) || FAILED(dxgiDevice->GetAdapter(adapter.put()))
      || FAILED(adapter->GetParent(IID_PPV_ARGS(factory.put())))) {
    return false;
  }
  DXGI_SWAP_CHAIN_DESC1 desc {};
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.BufferCount = 2;
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  if (FAILED(factory->CreateSwapChainForHwnd(mGpu->Device(), mWindow.load(), &desc, nullptr, nullptr, mSwapchain.put()))) {
    Log::Warning("Stream window: no swap chain");
    return false;
  }
  factory->MakeWindowAssociation(mWindow.load(), DXGI_MWA_NO_ALT_ENTER);
  const auto poster = mPoster;
  const auto id = mPanel;
  auto& service = mOwner.mService;
  mSource = std::make_unique<StreamSource>(*mGpu, [&service, id] { return service.ReceiverFor(id); },
    [&service, id] { return service.Describe(id); }, [poster] { poster->Post(); }, false);
  mSource->SetCrop(mCrop);
  mHavePicture = false;
  return MakeTarget();
}

void StreamWindows::Window::DropGraphics() {
  mSource.reset();// stops listening first
  if (mGpu) {
    mGpu->D2D()->SetTarget(nullptr);
  }
  mTarget = nullptr;
  mSwapchain = nullptr;
  mGpu.reset();
}

bool StreamWindows::Window::MakeTarget() {
  mGpu->D2D()->SetTarget(nullptr);
  mTarget = nullptr;
  winrt::com_ptr<IDXGISurface> surface;
  if (FAILED(mSwapchain->GetBuffer(0, IID_PPV_ARGS(surface.put())))) {
    return false;
  }
  const D2D1_BITMAP_PROPERTIES1 properties {.pixelFormat = {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE},
    .dpiX = 96,
    .dpiY = 96,
    .bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW};
  return SUCCEEDED(mGpu->D2D()->CreateBitmapFromDxgiSurface(surface.get(), &properties, mTarget.put()));
}

void StreamWindows::Window::Draw() {
  const HWND window = mWindow.load();
  if (!mGpu || !mSource || !mTarget || IsIconic(window)) {
    return;
  }
  const auto readiness = mSource->Prepare();
  if (readiness == Render::Readiness::Pending) {
    SetTimer(window, RetryTimer, 4, nullptr);
  }
  RECT client {};
  GetClientRect(window, &client);
  const auto size = mSource->Size();
  mFitted = FitPicture(static_cast<uint32_t>(client.right), static_cast<uint32_t>(client.bottom), size.mWidth, size.mHeight);
  const bool picture = mSource->UntrimmedSize().mWidth > 0 && mOwner.mService.PanelPoint(mPanel, 0.5f, 0.5f).has_value();
  if (picture && !mFirstPictureLogged) {
    mFirstPictureLogged = true;
    Log::Info("Stream window: '{}' shows the stream ({}x{})", StringUtil::Narrow(mName), size.mWidth, size.mHeight);
  }
  mHavePicture = picture;
  auto* context = mGpu->D2D();
  context->SetTarget(mTarget.get());
  context->BeginDraw();
  context->SetTransform(D2D1::Matrix3x2F::Identity());
  context->Clear({0, 0, 0, 1});
  if (mFitted.mWidth > 0 && mFitted.mHeight > 0) {
    // Drawn at the size it's shown, not scaled afterwards: the source picks
    // its smoothing from that size
    context->SetTransform(D2D1::Matrix3x2F::Translation(mFitted.mLeft, mFitted.mTop));
    context->PushAxisAlignedClip({0, 0, mFitted.mWidth, mFitted.mHeight}, D2D1_ANTIALIAS_MODE_ALIASED);
    mSource->Render(context, {static_cast<uint32_t>(mFitted.mWidth), static_cast<uint32_t>(mFitted.mHeight)}, TimeUtil::Now());
    context->PopAxisAlignedClip();
    context->SetTransform(D2D1::Matrix3x2F::Identity());
  }
  const HRESULT drawn = context->EndDraw();
  context->SetTarget(nullptr);
  const HRESULT presented = SUCCEEDED(drawn) ? mSwapchain->Present(0, 0) : drawn;
  if (presented == DXGI_ERROR_DEVICE_REMOVED || presented == DXGI_ERROR_DEVICE_RESET || presented == D2DERR_RECREATE_TARGET) {
    Log::Warning("Stream window: the graphics device was lost; making it again");
    DropGraphics();
    mNoGraphics = !MakeGraphics();
  }
}

void StreamWindows::Window::ApplyUpdate() {
  std::optional<Host::PanelDefinition> panel;
  bool forward = false;
  {
    std::scoped_lock lock(mMutex);
    panel = std::exchange(mPending, std::nullopt);
    forward = std::exchange(mForward, false);
  }
  const HWND window = mWindow.load();
  if (panel) {
    if (panel->mName != mName) {
      mName = panel->mName;
      SetTitle();
    }
    if (!(panel->mCrop == mCrop)) {
      mCrop = panel->mCrop;
      if (mSource) {
        mSource->SetCrop(mCrop);
      }
      InvalidateRect(window, nullptr, FALSE);
    }
  }
  if (forward) {
    if (IsIconic(window)) {
      ShowWindow(window, SW_RESTORE);
    }
    SetForegroundWindow(window);
  }
}

// The renderer moved to another graphics card (a game's): the receiver
// decodes there now, and its pictures open only there
void StreamWindows::Window::FollowAdapter() {
  const auto receiver = mOwner.mService.ReceiverFor(mPanel);
  const auto adapter = receiver ? receiver->Adapter() : std::nullopt;
  if (!mGpu || !adapter || Render::SameLuid(*adapter, mGpu->AdapterLuid())) {
    return;
  }
  Log::Info("Stream window: the stream moved to another graphics card; following it");
  DropGraphics();
  mNoGraphics = !MakeGraphics();
}

// ---- Input to the other computer ----------------------------------------------

void StreamWindows::Window::Send(InputEvent event) {
  event.mMods = Modifiers();
  mOwner.mService.Input(mPanel, event);
}

LRESULT StreamWindows::Window::Button(uint8_t button, bool down, LPARAM lParam) {
  const int x = GET_X_LPARAM(lParam);
  const int y = GET_Y_LPARAM(lParam);
  std::optional<StreamService::WindowPoint> point;
  if (down) {
    const auto inside = mHavePicture ? PicturePoint(mFitted, x, y) : std::nullopt;
    if (!inside) {
      return 0;// on the bars, or no picture: nothing
    }
    point = mOwner.mService.PanelPoint(mPanel, inside->first, inside->second);
    if (!point) {
      return 0;
    }
    if (mHeldButtons.empty()) {
      SetCapture(mWindow.load());// a drag keeps going past the window's edge
    }
    mHeldButtons.insert(button);
  } else {
    if (!mHeldButtons.erase(button)) {
      return 0;// its press wasn't sent
    }
    const auto [u, v] = PicturePointClamped(mFitted, x, y);
    point = mOwner.mService.PanelPoint(mPanel, u, v);
    if (mHeldButtons.empty()) {
      ReleaseCapture();
    }
    if (!point) {
      InputEvent release {};
      release.mKind = InputReleaseAll;
      Send(release);
      return 0;
    }
  }
  InputEvent event {};
  event.mKind = down ? InputButtonDown : InputButtonUp;
  event.mButton = button;
  event.mX = point->mX;
  event.mY = point->mY;
  Send(event);
  return 0;
}

LRESULT StreamWindows::Window::Key(UINT message, WPARAM wParam, LPARAM lParam) {
  if (IsModifier(wParam)) {
    return 0;// modifiers go with each key and button instead
  }
  const auto vk = static_cast<uint8_t>(wParam);
  const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
  auto scan = static_cast<uint16_t>((lParam >> 16) & 0xFF);
  if (lParam & (1 << 24)) {
    scan |= 0xE000;
  }
  if ((scan & 0xFF) == 0) {
    scan = static_cast<uint16_t>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX));
  }
  const uint32_t id = (scan & 0xFF) ? scan : 0x10000u | vk;
  if (down) {
    mHeldKeys.insert(id);// repeats are sent as more presses, as Windows does
  } else if (!mHeldKeys.erase(id)) {
    return 0;
  }
  InputEvent event {};
  event.mKind = down ? InputKeyDown : InputKeyUp;
  event.mVk = vk;
  event.mScan = scan;
  Send(event);
  return 0;
}

void StreamWindows::Window::LetGoOfKeys() {
  for (const uint32_t id: mHeldKeys) {
    InputEvent event {};
    event.mKind = InputKeyUp;
    event.mScan = (id & 0x10000) ? 0 : static_cast<uint16_t>(id);
    event.mVk = (id & 0x10000) ? static_cast<uint8_t>(id) : 0;
    Send(event);
  }
  mHeldKeys.clear();
}

void StreamWindows::Window::LetGoOfEverything() {
  if (mHeldButtons.empty() && mHeldKeys.empty()) {
    return;
  }
  mHeldButtons.clear();
  mHeldKeys.clear();
  InputEvent release {};
  release.mKind = InputReleaseAll;
  Send(release);
}

LRESULT StreamWindows::Window::Handle(UINT message, WPARAM wParam, LPARAM lParam) {
  const HWND window = mWindow.load();
  switch (message) {
    case PictureMessage:
      mPoster->mPosted = false;
      Draw();
      return 0;
    case UpdateMessage:
      ApplyUpdate();
      return 0;
    case WM_TIMER:
      if (wParam == RetryTimer) {
        KillTimer(window, RetryTimer);
        Draw();
      } else if (wParam == MaintainTimer) {
        FollowAdapter();
        if (mSource) {
          mSource->Maintain(TimeUtil::Now());// the card's text; posts a draw if it changed
        }
      }
      return 0;
    case WM_SIZE:
      if (mSwapchain && wParam != SIZE_MINIMIZED) {
        mGpu->D2D()->SetTarget(nullptr);
        mTarget = nullptr;
        if (SUCCEEDED(mSwapchain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0)) && MakeTarget()) {
          Draw();
        }
      }
      return 0;
    case WM_PAINT: {
      PAINTSTRUCT paint {};
      const HDC dc = BeginPaint(window, &paint);
      if (mNoGraphics) {
        RECT client {};
        GetClientRect(window, &client);
        SetTextColor(dc, RGB(220, 220, 220));
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, L"No graphics device here, so the stream can't show. The log says more.", -1, &client,
          DT_CENTER | DT_VCENTER | DT_SINGLELINE);
      }
      EndPaint(window, &paint);
      Draw();
      return 0;
    }
    case WM_ERASEBKGND:
      return mNoGraphics ? DefWindowProcW(window, message, wParam, lParam) : 1;
    case WM_MOUSEMOVE: {
      if (!mHavePicture) {
        return 0;
      }
      const auto [u, v] = PicturePointClamped(mFitted, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
      if (!mHeldButtons.empty() || PicturePoint(mFitted, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam))) {
        if (const auto point = mOwner.mService.PanelPoint(mPanel, u, v)) {
          InputEvent event {};
          event.mKind = InputMove;
          event.mX = point->mX;
          event.mY = point->mY;
          Send(event);
        }
      }
      return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
      return Button(1, message == WM_LBUTTONDOWN, lParam);
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
      return Button(2, message == WM_RBUTTONDOWN, lParam);
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
      return Button(3, message == WM_MBUTTONDOWN, lParam);
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
      Button(GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? 4 : 5, message == WM_XBUTTONDOWN, lParam);
      return TRUE;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
      POINT screen {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};// wheels give the screen's
      ScreenToClient(window, &screen);
      const auto inside = mHavePicture ? PicturePoint(mFitted, screen.x, screen.y) : std::nullopt;
      if (inside) {
        if (const auto point = mOwner.mService.PanelPoint(mPanel, inside->first, inside->second)) {
          InputEvent event {};
          event.mKind = message == WM_MOUSEWHEEL ? InputWheel : InputHWheel;
          event.mWheel = static_cast<int16_t>(GET_WHEEL_DELTA_WPARAM(wParam));
          event.mX = point->mX;
          event.mY = point->mY;
          Send(event);
        }
      }
      return 0;
    }
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
      if (wParam == VK_F4 && GetKeyState(VK_MENU) < 0) {
        break;// Alt+F4 closes this window, as usual
      }
      return Key(message, wParam, lParam);
    case WM_SYSCHAR:
      return 0;// no window menu from Alt+letter: no beep
    case WM_KILLFOCUS:
      LetGoOfKeys();
      break;
    case WM_CAPTURECHANGED:
      if (!mHeldButtons.empty()) {
        mHeldButtons.clear();// taken away mid-press
        InputEvent release {};
        release.mKind = InputReleaseAll;
        Send(release);
      }
      break;
    case WM_CLOSE:
      LetGoOfEverything();
      DestroyWindow(window);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(window, message, wParam, lParam);
}

// ---- The windows ------------------------------------------------------------------

StreamWindows::StreamWindows(StreamService& service, Options options) : mService(service), mOptions(options) {
}

StreamWindows::~StreamWindows() {
  std::map<uint64_t, std::unique_ptr<Window>> windows;
  {
    std::scoped_lock lock(mMutex);
    windows.swap(mWindows);
  }
  windows.clear();// each closes and is waited for
}

void StreamWindows::Open(const Host::PanelDefinition& panel) {
  if (!Host::IsReceivingStream(panel)) {
    return;
  }
  std::unique_ptr<Window> finished;
  {
    std::scoped_lock lock(mMutex);
    auto& slot = mWindows[panel.mID];
    if (slot && !slot->Done()) {
      slot->Update(panel, true);// open already: forward
      return;
    }
    finished = std::move(slot);
    slot = std::make_unique<Window>(*this, panel);
  }
  ApplyShown(panel.mID);
}

void StreamWindows::Follow(const std::vector<Host::PanelDefinition>& panels, const std::function<bool(uint64_t)>& hidden) {
  std::vector<std::unique_ptr<Window>> closing;
  std::vector<uint64_t> receiving;
  {
    std::scoped_lock lock(mMutex);
    mHidden.clear();
    for (const auto& panel: panels) {
      if (Host::IsReceivingStream(panel) && panel.mEnabled) {
        mHidden[panel.mID] = hidden && hidden(panel.mID);
        receiving.push_back(panel.mID);
      }
    }
    for (auto it = mWindows.begin(); it != mWindows.end();) {
      const auto panel = std::ranges::find(panels, it->first, &Host::PanelDefinition::mID);
      const bool keep = panel != panels.end() && Host::IsReceivingStream(*panel) && panel->mEnabled;
      if (!keep || it->second->Done()) {
        closing.push_back(std::move(it->second));
        it = mWindows.erase(it);
        continue;
      }
      it->second->Update(*panel, false);
      ++it;
    }
  }
  closing.clear();// closed and waited for, outside the lock (they call Closed)
  for (const auto id: receiving) {
    ApplyShown(id);
  }
}

bool StreamWindows::IsOpen(uint64_t panel) const {
  std::scoped_lock lock(mMutex);
  const auto it = mWindows.find(panel);
  return it != mWindows.end() && it->second && !it->second->Done();
}

HWND StreamWindows::WindowOf(uint64_t panel) const {
  std::scoped_lock lock(mMutex);
  const auto it = mWindows.find(panel);
  return it != mWindows.end() && it->second ? it->second->Handle() : nullptr;
}

// A window's thread, as it ends
void StreamWindows::Closed(uint64_t panel) {
  ApplyShown(panel);
}

// The sound plays as shown while the panel shows in VR or its window is
// open (the panel's "while hidden" choice applies only when neither)
void StreamWindows::ApplyShown(uint64_t panel) {
  bool shown = true;
  {
    std::scoped_lock lock(mMutex);
    const auto hidden = mHidden.find(panel);
    if (hidden == mHidden.end()) {
      return;
    }
    const auto window = mWindows.find(panel);
    const bool open = window != mWindows.end() && window->second && !window->second->Done();
    shown = !hidden->second || open;
  }
  mService.SetShown(panel, shown);
}

}// namespace OpenDesktopVR::Streams
