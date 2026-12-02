#include "capture.h"
#include "geometry.h"

#include <algorithm>
#include <cstring>
#include <d3d11.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

Image::Image(SIZE size) {
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = size.cx;
    info.bmiHeader.biHeight = -size.cy;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    if (size.cx > 0 && size.cy > 0) {
        bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    }
}

Image::~Image() {
    if (bitmap) DeleteObject(bitmap);
}

namespace {
void ClearMonitorGaps(HDC buffer, RECT capture) {
    struct Mask {
        RECT capture;
        HRGN gaps;
        HRGN monitor;
    } mask{capture, CreateRectRgn(0, 0, capture.right - capture.left, capture.bottom - capture.top), CreateRectRgn(0, 0, 0, 0)};
    if (mask.gaps && mask.monitor) {
        const auto subtractMonitor = [](HMONITOR, HDC, LPRECT bounds, LPARAM data) -> BOOL {
            const auto& current = *reinterpret_cast<const Mask*>(data);
            const auto pixels = geometry::MonitorPixels(current.capture, *bounds);
            if (IsRectEmpty(&pixels)) return TRUE;
            return SetRectRgn(current.monitor, pixels.left, pixels.top, pixels.right, pixels.bottom) &&
                   CombineRgn(current.gaps, current.gaps, current.monitor, RGN_DIFF) != ERROR;
        };
        if (EnumDisplayMonitors(nullptr, &capture, subtractMonitor, reinterpret_cast<LPARAM>(&mask))) {
            FillRgn(buffer, mask.gaps, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
    }
    if (mask.monitor) DeleteObject(mask.monitor);
    if (mask.gaps) DeleteObject(mask.gaps);
}
}

std::unique_ptr<Image> CaptureDesktop(RECT bounds) {
    const SIZE size{bounds.right - bounds.left, bounds.bottom - bounds.top};
    auto image = std::make_unique<Image>(size);
    if (!image->bitmap) return {};

    HDC screen = GetDC(nullptr);
    if (!screen) return {};
    HDC buffer = CreateCompatibleDC(screen);
    bool copied = false;
    if (buffer) {
        HGDIOBJ original = SelectObject(buffer, image->bitmap);
        if (original) {
            copied = BitBlt(buffer, 0, 0, size.cx, size.cy, screen,
                            bounds.left, bounds.top, SRCCOPY | CAPTUREBLT) != FALSE;
            if (copied && GetSystemMetrics(SM_CMONITORS) > 1) ClearMonitorGaps(buffer, bounds);
            GdiFlush();
            SelectObject(buffer, original);
        }
        DeleteDC(buffer);
    }
    ReleaseDC(nullptr, screen);
    if (!copied) return {};
    return image;
}

namespace {
using namespace winrt::Windows::Graphics::Capture;
using winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;
using winrt::Windows::Graphics::DirectX::DirectXPixelFormat;
using Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;

std::unique_ptr<Image> ReadFrame(ID3D11Device* device, ID3D11DeviceContext* context,
                                 const Direct3D11CaptureFrame& frame) {
    auto access = frame.Surface().as<IDirect3DDxgiInterfaceAccess>();
    winrt::com_ptr<ID3D11Texture2D> texture;
    winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(texture.put())));

    const auto content = frame.ContentSize();
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    const SIZE size{content.Width, content.Height};
    if (size.cx <= 0 || size.cy <= 0 || static_cast<UINT>(size.cx) > desc.Width ||
        static_cast<UINT>(size.cy) > desc.Height) return {};
    auto image = std::make_unique<Image>(size);
    if (!image->bitmap) return {};

    desc.Width = size.cx;
    desc.Height = size.cy;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    winrt::com_ptr<ID3D11Texture2D> staging;
    winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, staging.put()));
    const D3D11_BOX bounds{0, 0, 0, desc.Width, desc.Height, 1};
    context->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, texture.get(), 0, &bounds);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    winrt::check_hresult(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
    const size_t stride = static_cast<size_t>(size.cx) * 4;
    for (LONG row = 0; row < size.cy; ++row) {
        std::memcpy(static_cast<char*>(image->pixels) + row * stride,
                    static_cast<const char*>(mapped.pData) + static_cast<size_t>(row) * mapped.RowPitch,
                    stride);
    }
    context->Unmap(staging.get(), 0);
    return image;
}

std::unique_ptr<Image> GrabWindow(HWND target) {
    if (!GraphicsCaptureSession::IsSupported()) return {};
    auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    GraphicsCaptureItem item{nullptr};
    winrt::check_hresult(factory->CreateForWindow(target, winrt::guid_of<GraphicsCaptureItem>(),
                                                 winrt::put_abi(item)));
    auto poolSize = item.Size();
    if (poolSize.Width <= 0 || poolSize.Height <= 0) return {};

    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    HRESULT status = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                       device.put(), nullptr, context.put());
    if (FAILED(status)) {
        device = nullptr;
        context = nullptr;
        winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                              D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                              device.put(), nullptr, context.put()));
    }

    winrt::com_ptr<IInspectable> interop;
    winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device.as<IDXGIDevice>().get(), interop.put()));
    auto ready = std::make_shared<winrt::handle>(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!*ready) return {};

    const auto captureDevice = interop.as<IDirect3DDevice>();
    constexpr auto format = DirectXPixelFormat::B8G8R8A8UIntNormalized;
    auto pool = Direct3D11CaptureFramePool::CreateFreeThreaded(captureDevice, format, 1, poolSize);
    auto session = pool.CreateCaptureSession(item);
    std::unique_ptr<Image> image;
    try {
        auto arrival = pool.FrameArrived(winrt::auto_revoke,
            [ready](const auto&, const auto&) { SetEvent(ready->get()); });
        session.IsCursorCaptureEnabled(false);
        session.StartCapture();
        const ULONGLONG deadline = GetTickCount64() + 700;
        for (;;) {
            const auto now = GetTickCount64();
            if (now >= deadline || WaitForSingleObject(ready->get(), static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0) break;
            auto frame = pool.TryGetNextFrame();
            if (!frame) continue;
            const auto content = frame.ContentSize();
            if (content.Width > 0 && content.Height > 0 &&
                (content.Width > poolSize.Width || content.Height > poolSize.Height)) {
                frame.Close();
                poolSize = content;
                pool.Recreate(captureDevice, format, 1, poolSize);
                continue;
            }
            image = ReadFrame(device.get(), context.get(), frame);
            frame.Close();
            break;
        }
    } catch (...) {
        // 창이 닫히거나 그래픽 장치가 바뀌어도 캡처 세션을 정리한다.
    }
    session.Close();
    pool.Close();
    return image;
}
}

std::unique_ptr<Image> CaptureWindow(HWND target) {
    try {
        winrt::init_apartment();
    } catch (...) {
        return {};
    }

    std::unique_ptr<Image> image;
    try {
        image = GrabWindow(target);
    } catch (...) {
    }
    winrt::uninit_apartment();
    return image;
}
