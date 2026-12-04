#include "toast.h"
#include "ui_graphics.h"

#include <algorithm>
#include <dwmapi.h>
#include <string>
#include <vector>

namespace {
constexpr wchar_t toastClass[] = L"DevezCapture.Toast";
constexpr UINT_PTR closeTimer = 1;
constexpr UINT showMilliseconds = 3000;
// Logical pixels.
constexpr int cardWidth = 320, padX = 16, padY = 13, iconSize = 16, iconGap = 12, edgeGap = 12;
constexpr COLORREF panel = RGB(255, 255, 255), line = RGB(226, 232, 240), ink = RGB(15, 23, 42);

struct Toast {
    HWND window;
    std::wstring message;
    bool failed;
};

HINSTANCE module;
std::vector<Toast> toasts;  // oldest first, nearest the corner

Toast* Find(HWND window) {
    const auto found = std::find_if(toasts.begin(), toasts.end(), [&](const Toast& toast) { return toast.window == window; });
    return found == toasts.end() ? nullptr : &*found;
}

int Scale(HWND window, int value) { return MulDiv(value, GetDpiForWindow(window), 96); }

RECT MessageBounds(HWND window) {
    const int y = Scale(window, padY);
    return {Scale(window, padX + iconSize + iconGap), y, Scale(window, cardWidth - padX), y};
}

constexpr UINT messageFormat = DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX;  // EDITCONTROL also breaks a long file path

HFONT Font(HWND window, int size, const wchar_t* face) {
    return CreateFontW(-Scale(window, size), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
}

SIZE Measure(const Toast& toast) {
    RECT body = MessageBounds(toast.window);
    if (HDC dc = GetDC(toast.window)) {
        if (HFONT font = Font(toast.window, 13, L"Pretendard")) {
            const auto old = SelectObject(dc, font);
            DrawTextW(dc, toast.message.c_str(), -1, &body, messageFormat | DT_CALCRECT);
            SelectObject(dc, old);
            DeleteObject(font);
        }
        ReleaseDC(toast.window, dc);
    }
    return {Scale(toast.window, cardWidth), body.bottom + Scale(toast.window, padY)};
}

void Restack() {
    MONITORINFO monitor{sizeof(monitor)};
    if (!GetMonitorInfoW(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY), &monitor)) return;
    LONG bottom = monitor.rcWork.bottom;
    for (const auto& toast : toasts) {
        const int gap = Scale(toast.window, edgeGap);
        const SIZE size = Measure(toast);
        bottom -= gap + size.cy;
        SetWindowPos(toast.window, HWND_TOPMOST, monitor.rcWork.right - gap - size.cx, bottom, size.cx, size.cy,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

void Paint(HDC dc, const Toast& toast) {
    const HWND window = toast.window;
    RECT client{};
    GetClientRect(window, &client);
    SetDCBrushColor(dc, panel);
    FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    SetBkMode(dc, TRANSPARENT);
    HFONT text = Font(window, 13, L"Pretendard");
    if (!text) return;
    const auto old = SelectObject(dc, text);
    TEXTMETRICW metrics{};
    GetTextMetricsW(dc, &metrics);
    RECT body = MessageBounds(window);
    body.bottom = client.bottom;
    SetTextColor(dc, ink);
    DrawTextW(dc, toast.message.c_str(), -1, &body, messageFormat);
    // Centered on the first line, so it stays at the top of a wrapped message.
    const int x = Scale(window, padX);
    RECT icon{x, body.top, x + Scale(window, iconSize), body.top + metrics.tmHeight};
    if (HFONT glyphs = Font(window, iconSize, IconFace())) {
        SelectObject(dc, glyphs);
        SetTextColor(dc, toast.failed ? RGB(220, 38, 38) : RGB(21, 128, 61));
        const wchar_t glyph = toast.failed ? 0xE7BA : 0xE930;  // Warning, Completed
        DrawTextW(dc, &glyph, 1, &icon, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, old);
        DeleteObject(glyphs);
    }
    SelectObject(dc, old);
    DeleteObject(text);
}

LRESULT CALLBACK ToastProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        if (const Toast* toast = Find(window)) Paint(dc, *toast);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_LBUTTONUP:  // nothing to open, so a click anywhere dismisses
        DestroyWindow(window);
        return 0;
    case WM_TIMER:
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        std::erase_if(toasts, [&](const Toast& toast) { return toast.window == window; });
        Restack();
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}
}

bool RegisterToast(HINSTANCE instance) {
    module = instance;
    WNDCLASSW type{};
    type.style = CS_DROPSHADOW;
    type.hInstance = instance;
    type.lpfnWndProc = ToastProc;
    type.lpszClassName = toastClass;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    return RegisterClassW(&type) != 0;
}

void ShowToast(const wchar_t* message, bool failed) {
    MONITORINFO monitor{sizeof(monitor)};
    if (!GetMonitorInfoW(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY), &monitor)) return;
    // Created on the primary monitor so GetDpiForWindow sizes it for the screen it shows on. The name is the
    // message so screen readers announce it with the alert below.
    HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, toastClass, message, WS_POPUP,
                                  monitor.rcWork.left, monitor.rcWork.top, 0, 0, nullptr, nullptr, module, nullptr);
    if (!window) return;
    toasts.push_back({window, message, failed});
    const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(window, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    DwmSetWindowAttribute(window, DWMWA_BORDER_COLOR, &line, sizeof(line));
    SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE);  // never baked into a capture or recording
    SetTimer(window, closeTimer, showMilliseconds, nullptr);
    Restack();
    NotifyWinEvent(EVENT_SYSTEM_ALERT, window, OBJID_CLIENT, CHILDID_SELF);
}
