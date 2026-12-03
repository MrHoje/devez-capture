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

bool UploadOutline(HWND window, POINT origin, SIZE size, DragGuide guide, COLORREF box) {
    Image surface(size);
    if (!surface.bitmap) return false;
    auto* pixels = static_cast<DWORD*>(surface.pixels);
    if (guide == DragGuide::Shade) {
        std::fill_n(pixels, static_cast<size_t>(size.cx) * size.cy, 0x54000000);  // premultiplied black, alpha 84 like the selector dim
    } else if (guide == DragGuide::Box || guide == DragGuide::Window) {
        const DWORD boxPixel = 0xff000000 | GetRValue(box) << 16 | GetGValue(box) << 8 | GetBValue(box);
        std::fill_n(pixels, static_cast<size_t>(size.cx) * size.cy, boxPixel);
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

bool DragOutline::Move(HWND owner, RECT bounds, LONG thickness, DragGuide guide, COLORREF box) {
    const bool shade = guide == DragGuide::Shade;
    if (IsRectEmpty(&bounds) && !shade) {
        if (window) ShowWindow(window, SW_HIDE);
        return true;
    }

    POINT position{};
    ClientToScreen(owner, &position);
    RECT client{};
    GetClientRect(owner, &client);
    if (!window) {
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
        if (!window || !UploadOutline(window, position, {client.right, client.bottom}, guide, box)) {
            Clear();
            return false;
        }
        origin = position;
        color = box;
    }
    if (color != box) {
        if (!UploadOutline(window, position, {client.right, client.bottom}, guide, box)) {
            Clear();
            return false;
        }
        color = box;
    }

    if (origin.x != position.x || origin.y != position.y) {
        if (!SetWindowPos(window, nullptr, position.x, position.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER)) {
            Clear();
            return false;
        }
        origin = position;
    }
    // Shade dims the whole owner and leaves bounds clear; other guides keep only a ring of thickness.
    if (!SetWindowCutout(window, shade ? client : bounds, shade ? bounds : InnerBounds(bounds, thickness))) {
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
