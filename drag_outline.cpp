#include "drag_outline.h"
#include "capture.h"

#include <algorithm>

namespace {
constexpr wchar_t outlineClass[] = L"DevezCapture.DragOutline";

constexpr RECT InnerBounds(RECT bounds, LONG thickness) {
    return {bounds.left + thickness, bounds.top + thickness,
            bounds.right - thickness, bounds.bottom - thickness};
}

static_assert(InnerBounds({10, 20, 100, 80}, 2).right == 98);

bool UploadOutline(HWND window, POINT origin, SIZE size, DragGuide guide) {
    Image surface(size);
    if (!surface.bitmap) return false;
    auto* pixels = static_cast<DWORD*>(surface.pixels);
    if (guide == DragGuide::Box || guide == DragGuide::Window) {
        std::fill_n(pixels, static_cast<size_t>(size.cx) * size.cy, guide == DragGuide::Box ? 0xffff0000 : 0xffff953f);
    } else {
        for (LONG y = 0; y < size.cy; ++y) {
            for (LONG x = 0; x < size.cx; ++x) {
                *pixels++ = (x + y) % 10 < 5 ? 0xffffffff : 0xff202020;
            }
        }
    }

    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    const auto original = SelectObject(dc, surface.bitmap);
    POINT start{};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    const bool uploaded = original && UpdateLayeredWindow(window, nullptr, &origin, &size, dc, &start,
                                                          0, &blend, ULW_ALPHA);
    DeleteDC(dc);
    return uploaded;
}
}

bool SetWindowCutout(HWND window, RECT bounds, RECT cutout) {
    HRGN region = CreateRectRgnIndirect(&bounds);
    if (!region) return false;
    if (!IsRectEmpty(&cutout)) {
        HRGN hole = CreateRectRgnIndirect(&cutout);
        const bool clipped = hole && CombineRgn(region, region, hole, RGN_DIFF) != ERROR;
        if (hole) DeleteObject(hole);
        if (!clipped) {
            DeleteObject(region);
            return false;
        }
    }
    if (SetWindowRgn(window, region, FALSE)) return true;
    DeleteObject(region);
    return false;
}

bool DragOutline::Move(HWND owner, RECT bounds, LONG thickness, DragGuide guide) {
    if (IsRectEmpty(&bounds)) {
        if (window) ShowWindow(window, SW_HIDE);
        return true;
    }

    POINT position{};
    ClientToScreen(owner, &position);
    if (!window) {
        RECT client{};
        GetClientRect(owner, &client);
        const auto module = GetModuleHandleW(nullptr);
        WNDCLASSW type{};
        type.hInstance = module;
        type.lpfnWndProc = DefWindowProcW;
        type.lpszClassName = outlineClass;
        if (!RegisterClassW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

        const DWORD topmost = GetWindowLongPtrW(owner, GWL_EXSTYLE) & WS_EX_TOPMOST ? WS_EX_TOPMOST : 0;
        window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | topmost,
                                 outlineClass, nullptr, WS_POPUP, position.x, position.y, client.right, client.bottom,
                                 owner, nullptr, module, nullptr);
        if (!window || !UploadOutline(window, position, {client.right, client.bottom}, guide)) {
            Clear();
            return false;
        }
        origin = position;
    }

    if (origin.x != position.x || origin.y != position.y) {
        if (!SetWindowPos(window, nullptr, position.x, position.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER)) {
            Clear();
            return false;
        }
        origin = position;
    }
    if (!SetWindowCutout(window, bounds, InnerBounds(bounds, thickness))) {
        Clear();
        return false;
    }
    if (!IsWindowVisible(window)) ShowWindow(window, SW_SHOWNOACTIVATE);
    return true;
}

void DragOutline::Clear() {
    if (window) DestroyWindow(window);
    window = nullptr;
}
