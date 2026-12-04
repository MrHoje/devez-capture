#include "preview.h"
#include "hotkeys.h"
#include "drag_outline.h"
#include "geometry.h"
#include "ui_graphics.h"
#include "resource.h"
#include "update.h"
#include "version.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <dwmapi.h>
#include <future>
#include <shellapi.h>
#include <thread>
#include <windowsx.h>

namespace {
using geometry::DragBounds;
constexpr wchar_t appName[] = L"Devez Capture";
constexpr wchar_t hostClass[] = L"DevezCapture.Host";
constexpr wchar_t selectorClass[] = L"DevezCapture.Selector";
constexpr UINT trayMessage = WM_APP + 1;
constexpr wchar_t frozenClass[] = L"DevezCapture.Frozen";
constexpr int escapeHotkey = VK_ESCAPE;  // capture chords always carry a modifier, so their ids never equal this
constexpr UINT quitCommand = 4;
constexpr UINT settingsCommand = 5;
constexpr UINT helpCommand = 6;
constexpr UINT colorCommand = 7;
constexpr UINT previewCommand = 8;
constexpr UINT maskCommand = 10;
constexpr UINT updateCommand = 14;
constexpr UINT autoSaveCommand = 15;
constexpr UINT autoStartCommand = 16;
constexpr wchar_t runKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t runValue[] = L"Devez Capture";
constexpr UINT updateChecked = WM_APP + 6;
constexpr UINT updateInstalled = WM_APP + 7;
constexpr UINT_PTR updateTimer = 1;
constexpr COLORREF selectionClear = RGB(255, 0, 255);
constexpr LONG selectionStroke = 2;
constexpr LONG highlightStroke = 3;
constexpr wchar_t startupKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t startupName[] = L"DevezCapture";
constexpr wchar_t installKey[] = L"Software\\Devez Capture";
constexpr wchar_t startupRegistered[] = L"StartupRegistered";

enum class Mode { Screen = 1, Area, Window };

HINSTANCE instance;
HWND host;
HWND selector;
UINT taskbarCreated;
Mode selectionMode;
RECT selectionDesktop;
RECT outline;
DragOutline selectionGuide;
DragOutline selectionShade;
POINT dragStart;
bool dragging;
bool paintSelection;
bool previewWasVisible;
std::unique_ptr<Image> backdrop;  // screen frozen when capture mode starts; selections are cut from it
HWND frozenView;                  // shows the backdrop under the selector so the screen stops changing
// Left-button press kept from the app below while the selector is still click-through; replayed once it takes input.
struct HeldClick {
    POINT down{}, up{};
    bool pressed{}, released{};
} held;
HANDLE holdStop;  // set to end holdThread, whose low-level hook runs while the UI thread copies the screen
std::thread holdThread;
bool cursorsSwapped;  // system cursors replaced by the selector's while it is still click-through
std::unique_ptr<UpdateInfo> pendingUpdate;  // newer release found by the last check
bool manualCheck;
bool installing;

RECT VirtualDesktop() {
    const LONG x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const LONG y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    return {x, y, x + GetSystemMetrics(SM_CXVIRTUALSCREEN), y + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
}

NOTIFYICONDATAW TrayIcon() {
    NOTIFYICONDATAW icon{};
    icon.cbSize = sizeof(icon);
    icon.hWnd = host;
    icon.uID = 1;
    return icon;
}

bool AddTrayIcon() {
    auto icon = TrayIcon();
    icon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    icon.uCallbackMessage = trayMessage;
    icon.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_CAPTURE), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wcscpy_s(icon.szTip, appName);
    if (!Shell_NotifyIconW(NIM_ADD, &icon)) return false;
    icon.uVersion = NOTIFYICON_VERSION_4;
    return Shell_NotifyIconW(NIM_SETVERSION, &icon) != FALSE;
}

bool RegisterStartup() {
    std::wstring path(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return false;
    path.resize(length);
    const std::wstring command = L"\"" + path + L"\"";
    std::wstring current(command.size() + 1, L'\0');
    DWORD bytes = static_cast<DWORD>(current.size() * sizeof(wchar_t));
    const LONG status = RegGetValueW(HKEY_CURRENT_USER, startupKey, startupName, RRF_RT_REG_SZ, nullptr, current.data(), &bytes);
    if (status == ERROR_SUCCESS && command == current.c_str()) return true;
    if (status == ERROR_FILE_NOT_FOUND) {
        DWORD prior = 0;
        bytes = sizeof(prior);
        if (RegGetValueW(HKEY_CURRENT_USER, installKey, startupRegistered, RRF_RT_REG_DWORD,
                         nullptr, &prior, &bytes) == ERROR_SUCCESS && prior == 1) return true;
    }
    if (RegSetKeyValueW(HKEY_CURRENT_USER, startupKey, startupName, REG_SZ, command.c_str(),
                       static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))) != ERROR_SUCCESS) return false;
    constexpr DWORD registered = 1;
    RegSetKeyValueW(HKEY_CURRENT_USER, installKey, startupRegistered, REG_DWORD, &registered, sizeof(registered));
    return true;
}

void Notify(const wchar_t* message, DWORD flags = NIIF_WARNING) {
    auto icon = TrayIcon();
    icon.uFlags = NIF_INFO;
    icon.dwInfoFlags = flags;
    wcscpy_s(icon.szInfoTitle, appName);
    wcscpy_s(icon.szInfo, message);
    Shell_NotifyIconW(NIM_MODIFY, &icon);
}

// The preview stays on screen but out of screen copies; cloaking it showed the window behind it (a browser) for a moment.
void HidePreviewFromCapture(bool hide) {
    if (preview) SetWindowDisplayAffinity(preview, hide ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
}

// The frozen screen lacks the preview, so fading it out would show the old screen over the new preview.
void DisableFade(HWND window) {
    const BOOL disabled = TRUE;
    DwmSetWindowAttribute(window, DWMWA_TRANSITIONS_FORCEDISABLED, &disabled, sizeof(disabled));
}

void RestorePreview() {
    HidePreviewFromCapture(false);
    if (preview && previewWasVisible) ShowWindow(preview, SW_SHOWNOACTIVATE);
}

void ShowResult(std::unique_ptr<Image> image, POINT anchor) {
    if (!image) {
        RestorePreview();
        Notify(L"선택한 화면을 캡처할 수 없습니다.");
        return;
    }

    if (!PresentPreview(std::move(image), anchor, instance)) {
        RestorePreview();
        Notify(L"미리보기 창을 열 수 없습니다.");
    } else HidePreviewFromCapture(false);
}

LRESULT CALLBACK HoldClick(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION) {
        const POINT point = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam)->pt;
        if (wParam == WM_LBUTTONDOWN) {
            if (!held.pressed) held = {point, {}, true, false};
            return 1;
        }
        // An up whose down was let through (button already held at the hotkey) goes on to that app.
        if (wParam == WM_LBUTTONUP && held.pressed) {
            if (!held.released) {
                held.up = point;
                held.released = true;
            }
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

void HoldClicks() {
    held = {};
    holdStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!holdStop) return;
    try {
        holdThread = std::thread([stop = holdStop] {
            HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, HoldClick, instance, 0);
            while (hook && MsgWaitForMultipleObjects(1, &stop, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
                for (MSG message{}; PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE);) {}
            }
            if (hook) UnhookWindowsHookEx(hook);
        });
    } catch (...) {
        CloseHandle(std::exchange(holdStop, nullptr));
    }
}

void StopHoldingClicks() {
    if (!holdStop) return;
    SetEvent(holdStop);
    if (holdThread.joinable()) holdThread.join();
    CloseHandle(std::exchange(holdStop, nullptr));
}

// The selector takes the mouse only once the screen is copied, so until then every system cursor shows its shape.
// Undone by reloading the user's cursor scheme; a crash in between leaves it until the next sign-in.
void ShowCursorEverywhere(LPCWSTR shape) {
    const LPCWSTR shapes[] = {IDC_ARROW,   IDC_IBEAM,    IDC_WAIT,    IDC_CROSS,  IDC_UPARROW,
                              IDC_SIZENWSE, IDC_SIZENESW, IDC_SIZEWE,  IDC_SIZENS, IDC_SIZEALL,
                              IDC_NO,      IDC_HAND,     IDC_APPSTARTING, IDC_HELP};
    const HCURSOR source = LoadCursorW(nullptr, shape);
    if (!source) return;
    for (const auto id : shapes) {
        if (id == shape) continue;
        const HCURSOR copy = CopyCursor(source);  // SetSystemCursor destroys the handle it is given
        if (!copy) continue;
        if (SetSystemCursor(copy, static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(id)))) cursorsSwapped = true;
        else DestroyCursor(copy);
    }
}

void RestoreSystemCursors() {
    if (std::exchange(cursorsSwapped, false)) SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
}

void CloseSelector() {
    StopHoldingClicks();  // every failed start ends here, and a hook left on would swallow all clicks
    RestoreSystemCursors();
    HWND window = selector;
    selector = nullptr;
    dragging = false;
    paintSelection = false;
    outline = {};
    backdrop.reset();
    selectionGuide.Clear();
    selectionShade.Clear();
    // Frozen screen first: a frame between the two shows the preview dimmed instead of the old screen undimmed.
    if (frozenView) DestroyWindow(std::exchange(frozenView, nullptr));
    if (window) DestroyWindow(window);
    UnregisterHotKey(host, escapeHotkey);
}

// Copies bounds (screen coordinates) out of the frozen screen.
std::unique_ptr<Image> CropBackdrop(RECT bounds) {
    IntersectRect(&bounds, &bounds, &selectionDesktop);
    if (!backdrop || IsRectEmpty(&bounds)) return {};
    const SIZE size{bounds.right - bounds.left, bounds.bottom - bounds.top};
    auto image = std::make_unique<Image>(size);
    if (!image->bitmap) return {};
    bool copied = false;
    HDC from = CreateCompatibleDC(nullptr);
    HDC to = CreateCompatibleDC(nullptr);
    if (from && to) {
        const auto oldFrom = SelectObject(from, backdrop->bitmap);
        const auto oldTo = SelectObject(to, image->bitmap);
        copied = oldFrom && oldTo && BitBlt(to, 0, 0, size.cx, size.cy, from, bounds.left - selectionDesktop.left,
                                            bounds.top - selectionDesktop.top, SRCCOPY);
        GdiFlush();
        if (oldFrom) SelectObject(from, oldFrom);
        if (oldTo) SelectObject(to, oldTo);
    }
    if (from) DeleteDC(from);
    if (to) DeleteDC(to);
    if (!copied) return {};
    return image;
}

LRESULT CALLBACK FrozenProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_PAINT) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        if (HDC source = backdrop ? CreateCompatibleDC(dc) : nullptr) {
            const auto old = SelectObject(source, backdrop->bitmap);
            const RECT& r = paint.rcPaint;
            BitBlt(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, source, r.left, r.top, SRCCOPY);
            SelectObject(source, old);
            DeleteDC(source);
        }
        EndPaint(window, &paint);
        return 0;
    }
    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(window, message, wParam, lParam);
}

struct WindowTarget {
    POINT point;
    HWND window{};
    RECT bounds{};
    bool part{};  // bounds is a control inside window, captured from the screen
};

BOOL CALLBACK FindTarget(HWND window, LPARAM parameter) {
    auto& target = *reinterpret_cast<WindowTarget*>(parameter);
    // The preview is left out of the frozen screen, so the window under it there is the one to pick.
    if (window == selector || window == frozenView || window == preview || window == GetShellWindow() || window == GetDesktopWindow() ||
        !IsWindowVisible(window) || IsIconic(window)) return TRUE;
    RECT bounds{};
    if (!GetWindowRect(window, &bounds) || !PtInRect(&bounds, target.point)) return TRUE;
    constexpr LONG_PTR transparentLayer = WS_EX_LAYERED | WS_EX_TRANSPARENT;
    if ((GetWindowLongPtrW(window, GWL_EXSTYLE) & transparentLayer) == transparentLayer) return TRUE;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
    RECT frame{};
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) &&
        !IsRectEmpty(&frame)) bounds = frame;
    // Maximized custom-frame apps (Electron etc.) still hang their resize border past the monitor edge.
    MONITORINFO monitor{sizeof(monitor)};
    if (IsZoomed(window) && GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
        IntersectRect(&bounds, &bounds, &monitor.rcWork);
    if (!PtInRect(&bounds, target.point)) return TRUE;
    target.window = window;
    target.bounds = bounds;
    return FALSE;
}

// Deepest visible child window under point, like a WebView or control host inside the window.
RECT PartAt(HWND window, POINT point) {
    for (;;) {
        POINT local = point;
        ScreenToClient(window, &local);
        HWND child = ChildWindowFromPointEx(window, local, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
        if (!child || child == window) break;
        window = child;
    }
    RECT bounds{};
    GetWindowRect(window, &bounds);
    return bounds;
}

constexpr int windowMargin = 3;  // 창 둘레 여백(px)도 함께 캡처

WindowTarget TargetAt(POINT point) {
    WindowTarget target{point};
    EnumWindows(FindTarget, reinterpret_cast<LPARAM>(&target));
    if (!target.window) return target;
    RECT part = PartAt(target.window, point);
    IntersectRect(&part, &part, &target.bounds);
    if (!IsRectEmpty(&part) && !EqualRect(&part, &target.bounds)) {
        target.bounds = part;
        target.part = true;
    }
    return target;
}

// One color for the whole ring: red over a light backdrop, cyan over a dark one.
COLORREF RingColor(RECT ring) {
    if (!backdrop) return RGB(255, 149, 63);
    const LONG width = backdrop->info.bmiHeader.biWidth, height = -backdrop->info.bmiHeader.biHeight;
    const RECT image{0, 0, width, height};
    IntersectRect(&ring, &ring, &image);
    const auto* pixels = static_cast<const DWORD*>(backdrop->pixels);
    ULONGLONG total = 0, count = 0;
    for (LONG y = ring.top; y < ring.bottom; ++y) {
        const bool edgeRow = y - ring.top < highlightStroke || ring.bottom - y <= highlightStroke;
        for (LONG x = ring.left; x < ring.right; ++x) {
            if (!edgeRow && x - ring.left >= highlightStroke && ring.right - x > highlightStroke) {
                x = ring.right - highlightStroke - 1;  // skip the inside of the ring
                continue;
            }
            const DWORD p = pixels[static_cast<size_t>(y) * width + x];
            total += ((p >> 16 & 0xff) * 299 + (p >> 8 & 0xff) * 587 + (p & 0xff) * 114) / 1000;
            ++count;
        }
    }
    return count && total / count < 128 ? RGB(0, 255, 255) : RGB(255, 0, 0);
}

void ShowSelection(HWND window, RECT next) {
    RECT client{};
    GetClientRect(window, &client);
    IntersectRect(&next, &next, &client);
    if (EqualRect(&outline, &next)) return;
    const bool area = selectionMode == Mode::Area;
    // Window mode cannot cut a hole in the selector (holes pass clicks through), so a click-through shade dims instead.
    if (!paintSelection && ((area && !SetWindowCutout(window, client, next)) ||
        (!area && !selectionShade.Move(window, next, 0, DragGuide::Shade)) ||
        !selectionGuide.Move(window, next, area ? selectionStroke : highlightStroke,
                             area ? DragGuide::Selection : DragGuide::Window, area ? RGB(255, 0, 0) : RingColor(next)))) {
        selectionGuide.Clear();
        selectionShade.Clear();
        paintSelection = true;
        if (area) SetWindowRgn(window, nullptr, TRUE);
    }
    if (!area) SetLayeredWindowAttributes(window, selectionClear, paintSelection ? 84 : 1, LWA_ALPHA | LWA_COLORKEY);
    if (paintSelection) {
        RECT dirty{};
        UnionRect(&dirty, &outline, &next);
        InflateRect(&dirty, highlightStroke, highlightStroke);
        InvalidateRect(window, &dirty, FALSE);
    }
    outline = next;
}

void HighlightWindow(POINT screen) {
    auto target = TargetAt(screen);
    OffsetRect(&target.bounds, -selectionDesktop.left, -selectionDesktop.top);
    ShowSelection(selector, target.bounds);
}

LRESULT CALLBACK SelectorProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        FillRect(dc, &paint.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        if (paintSelection && !IsRectEmpty(&outline)) {
            const bool area = selectionMode == Mode::Area;
            if (area) {
                SetDCBrushColor(dc, selectionClear);
                FillRect(dc, &outline, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
            }
            const LOGBRUSH ink{BS_SOLID, area ? RGB(255, 255, 255) : RGB(255, 149, 63), 0};
            if (HPEN pen = ExtCreatePen(PS_GEOMETRIC | (area ? PS_DOT : PS_SOLID) | PS_ENDCAP_FLAT | PS_JOIN_MITER,
                                       area ? selectionStroke : highlightStroke, &ink, 0, nullptr)) {
                const auto oldPen = SelectObject(dc, pen);
                const auto oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
                SetBkMode(dc, TRANSPARENT);
                Rectangle(dc, outline.left, outline.top, outline.right, outline.bottom);
                SelectObject(dc, oldBrush);
                SelectObject(dc, oldPen);
                DeleteObject(pen);
            }
        }
        EndPaint(window, &paint);
        return 0;
    }
    case WM_SETCURSOR:
        if (selectionMode == Mode::Window && LOWORD(lParam) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN:
        if (selectionMode == Mode::Area) {
            dragStart = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            dragging = true;
            SetCapture(window);
        }
        return 0;
    case WM_MOUSEMOVE:
        if (selectionMode == Mode::Window) {
            POINT screen{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(window, &screen);
            HighlightWindow(screen);
        } else if (dragging) {
            ShowSelection(window, DragBounds(dragStart, {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}));
        }
        return 0;
    case WM_LBUTTONUP: {
        POINT local{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        POINT screen = local;
        ClientToScreen(window, &screen);
        // 선택 창이 포그라운드일 때 미리보기를 띄워야 활성화가 다른 앱으로 넘어가 미리보기가 뒤에 깔리지 않는다.
        if (selectionMode == Mode::Window) {
            auto bounds = TargetAt(screen).bounds;
            if (!IsRectEmpty(&bounds)) InflateRect(&bounds, windowMargin, windowMargin);
            auto image = CropBackdrop(bounds);
            ReleaseCapture();
            ShowResult(std::move(image), screen);
            CloseSelector();
        } else if (dragging) {
            const auto bounds = geometry::DesktopSelection(selectionDesktop, dragStart, local);
            auto image = IsRectEmpty(&bounds) ? nullptr : CropBackdrop(bounds);
            dragging = false;
            ReleaseCapture();
            if (!IsRectEmpty(&bounds)) {
                ShowResult(std::move(image), screen);
                CloseSelector();
            } else {
                CloseSelector();
                RestorePreview();
            }
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (wParam != VK_ESCAPE) break;
        [[fallthrough]];
    case WM_RBUTTONUP:
    case WM_CLOSE:
    case WM_CANCELMODE:
        if (window == selector) {
            // A capture cancelled with Esc or right-click leaves the preview closed instead of bringing it back.
            // Hidden before the frozen screen goes, which would otherwise uncover it for a moment.
            if (preview) ShowWindow(preview, SW_HIDE);
            CloseSelector();
            HidePreviewFromCapture(false);
        }
        return 0;
    case WM_CAPTURECHANGED:
        if (dragging && window == selector) {
            CloseSelector();
            RestorePreview();
        }
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void BeginCapture(Mode mode) {
    const bool hadVisibleWindow = selector || (preview && IsWindowVisible(preview));
    // A preview hidden with X must stay hidden when this capture is cancelled.
    if (!selector) previewWasVisible = preview && IsWindowVisible(preview);
    CloseSelector();
    // Not hidden: hiding the active preview hands activation to the window below and raises it.
    HidePreviewFromCapture(true);

    const auto desktop = VirtualDesktop();
    if (mode == Mode::Screen) {
        POINT cursor{};
        GetCursorPos(&cursor);
        if (hadVisibleWindow) DwmFlush();
        ShowResult(CaptureDesktop(desktop), cursor);
        return;
    }

    selectionMode = mode;
    selectionDesktop = desktop;
    const LPCWSTR shape = mode == Mode::Window ? IDC_HAND : IDC_CROSS;
    // Click-through and inactive until the screen is copied, so the app below keeps its hover style and open menus.
    // A quick drag started meanwhile would land on that app, so its clicks are held for the selector.
    ShowCursorEverywhere(shape);
    HoldClicks();
    selector = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
                               selectorClass, nullptr, WS_POPUP,
                               desktop.left, desktop.top, desktop.right - desktop.left,
                               desktop.bottom - desktop.top, nullptr, nullptr, instance, nullptr);
    if (!selector || !SetLayeredWindowAttributes(selector, selectionClear, 84, LWA_ALPHA | LWA_COLORKEY)) {
        CloseSelector();
        RestorePreview();
        Notify(L"캡처 선택 창을 열 수 없습니다.");
        return;
    }
    // Without this the shell takes the monitor-covering selector for a fullscreen app and drops the taskbars
    // below other windows, so whatever sat behind them pops up.
    SetPropW(selector, L"NonRudeHWND", reinterpret_cast<HANDLE>(TRUE));
    DisableFade(selector);
    // Left out of screen copies, so the dim shows at once and the slow full-desktop copy (~120ms on 4 monitors) runs under it.
    SetWindowDisplayAffinity(selector, WDA_EXCLUDEFROMCAPTURE);
    ShowWindow(selector, SW_SHOWNA);
    UpdateWindow(selector);
    DwmFlush();
    backdrop = CaptureDesktop(desktop);
    if (backdrop) {
        frozenView = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, frozenClass, nullptr, WS_POPUP,
                                     desktop.left, desktop.top, desktop.right - desktop.left,
                                     desktop.bottom - desktop.top, nullptr, nullptr, instance, nullptr);
    }
    if (!frozenView) {
        CloseSelector();
        RestorePreview();
        Notify(L"화면을 캡처할 수 없습니다.");
        return;
    }
    SetPropW(frozenView, L"NonRudeHWND", reinterpret_cast<HANDLE>(TRUE));
    DisableFade(frozenView);
    SetWindowPos(frozenView, selector, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    UpdateWindow(frozenView);
    SetWindowLongPtrW(selector, GWL_EXSTYLE,
                      GetWindowLongPtrW(selector, GWL_EXSTYLE) & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE));
    SetForegroundWindow(selector);
    // The selector may not get keyboard focus (foreground rules), so Esc is caught system-wide while it is open.
    RegisterHotKey(host, escapeHotkey, MOD_NOREPEAT, VK_ESCAPE);
    if (mode == Mode::Window) {
        POINT cursor{};
        if (GetCursorPos(&cursor)) HighlightWindow(cursor);
    }
    StopHoldingClicks();
    // Last, since a finished click captures and closes the selector. A held button's later up comes in as usual.
    if (held.pressed) {
        POINT down = held.down;
        ScreenToClient(selector, &down);
        SendMessageW(selector, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(down.x, down.y));
    }
    // A selector holding the mouse is never asked for its cursor, and otherwise only on the next move.
    SetCursor(LoadCursorW(nullptr, shape));
    RestoreSystemCursors();  // after SetCursor, so the cursor never shows the app's arrow in between
    if (held.released) {
        POINT up = held.up;
        ScreenToClient(selector, &up);
        SendMessageW(selector, WM_LBUTTONUP, 0, MAKELPARAM(up.x, up.y));
    }
}

INT_PTR CALLBACK HelpProc(HWND dialog, UINT message, WPARAM wParam, LPARAM) {
    if (message == WM_INITDIALOG) {
        std::wstring textKey = L"Alt", plainKey = L"Ctrl", arrowKey = L"Shift";
        for (const auto& [key, name] : textKeys) {
            if (key == TextKey()) textKey = name;
            if (key == PlainBoxKey()) plainKey = name;
            if (key == ArrowKey()) arrowKey = name;
        }
        std::wstring help = L"★★ 클립보드는 항상 최신 결과로 바로 바뀝니다 ★★\r\n"
                            L"  • 캡처하는 즉시 이미지가 클립보드에 들어갑니다. 바로 붙여넣으세요.\r\n"
                            L"  • 개인정보 자동 가림이 끝나면 가린 이미지로 다시 교체됩니다.\r\n"
                            L"  • 주석을 그리고·옮기고·지우고·되돌릴 때마다 클립보드가 결과 이미지로 바로 교체됩니다.\r\n"
                            L"  • 탭을 바꾸면 그 탭의 이미지로 교체됩니다.\r\n"
                            L"\r\n■ 캡처\r\n";
        for (int mode = 1; mode <= static_cast<int>(Mode::Window); ++mode) {
            auto label = CaptureMenuLabel(mode);
            if (const auto tab = label.find(L'\t'); tab != std::wstring::npos) label.replace(tab, 1, L": ");
            help += L"  • " + label + L"\r\n";
        }
        help += L"  • 영역: 드래그해서 범위를 고릅니다.\r\n"
                L"  • 창: 강조된 창을 클릭합니다.\r\n"
                L"  • Esc: 취소\r\n"
                L"\r\n■ 주석\r\n"
                L"  • 왼쪽 드래그: 사각형    오른쪽 클릭·드래그: 텍스트\r\n"
                L"  • " + textKey + L" + 왼쪽 클릭: 번호 스탬프\r\n"
                L"  • " + plainKey + L" + 왼쪽 드래그: 번호 없는 사각형\r\n"
                L"  • " + arrowKey + L" + 왼쪽 드래그: 화살표\r\n"
                L"  • 클릭: 선택    끌기: 이동    핸들 끌기: 크기    Delete: 삭제\r\n"
                L"  • 더블클릭: 텍스트 수정, 사각형 안 채우기 켜기/끄기\r\n"
                L"  • 휠: 두께·글자·스탬프 크기    Ctrl+Z: 되돌리기\r\n"
                L"  • 선택 후 Ctrl+C/X/V: 주석 복사·잘라내기·붙여넣기\r\n"
                L"  • 텍스트 입력: Enter 적용, Shift+Enter 줄바꿈, Esc 취소\r\n"
                L"\r\n■ 보기·저장\r\n"
                L"  • Ctrl+휠: 확대·축소    확대 중 휠 버튼 끌기: 이동\r\n"
                L"  • Ctrl+C: 이미지 복사 (Win+V 기록에 남음)    Ctrl+S: PNG 저장\r\n"
                L"  • 탭 오른쪽 클릭: 저장·복사·닫기\r\n"
                L"\r\n■ 개인정보 자동 가림\r\n"
                L"  • 주민·외국인등록번호, 전화번호, 이메일, 카드·여권·운전면허번호를 검게 가립니다.\r\n"
                L"  • 잘못 가린 곳은 Ctrl+Z나 Delete로 지웁니다. 트레이에서 끌 수 있습니다.";
        SetDlgItemTextW(dialog, IDC_HELP_TEXT, help.c_str());
        SetFocus(GetDlgItem(dialog, IDOK));  // default focus on the edit selects all its text
        return FALSE;
    }
    if (message == WM_COMMAND && (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL)) {
        EndDialog(dialog, LOWORD(wParam));
        return TRUE;
    }
    return FALSE;
}

bool AutoStartEnabled() {
    return RegGetValueW(HKEY_CURRENT_USER, runKey, runValue, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

bool SetAutoStart(bool enable) {
    if (!enable) {
        const auto result = RegDeleteKeyValueW(HKEY_CURRENT_USER, runKey, runValue);
        return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
    }
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!length || length == MAX_PATH) return false;
    const std::wstring command = L"\"" + std::wstring(path, length) + L"\"";
    return RegSetKeyValueW(HKEY_CURRENT_USER, runKey, runValue, REG_SZ, command.c_str(),
                           static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

void TrayMenu(POINT point) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    if (preview) {
        AppendMenuW(menu, MF_STRING, previewCommand, L"미리보기 열기");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(menu, MF_STRING, colorCommand, L"주석 색상…");
    AppendMenuW(menu, MF_STRING | (AutoMaskEnabled() ? MF_CHECKED : MF_UNCHECKED), maskCommand, L"개인정보 자동 가림");
    AppendMenuW(menu, MF_STRING | (AutoSaveEnabled() ? MF_CHECKED : MF_UNCHECKED), autoSaveCommand, L"이미지 바로 저장…");
    AppendMenuW(menu, MF_STRING, settingsCommand, L"단축키 설정…");
    AppendMenuW(menu, MF_STRING | (AutoStartEnabled() ? MF_CHECKED : MF_UNCHECKED), autoStartCommand, L"Windows 시작 시 자동 실행");
    AppendMenuW(menu, MF_STRING, helpCommand, L"도움말");
    const std::wstring update = pendingUpdate ? L"v" + pendingUpdate->version + L" 업데이트 설치"
                                              : L"업데이트 확인 (현재 v" APP_VERSION L")";
    AppendMenuW(menu, MF_STRING | (installing ? MF_GRAYED : 0), updateCommand, update.c_str());
    AppendMenuW(menu, MF_STRING, quitCommand, L"종료");
    SetForegroundWindow(host);
    const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                        point.x, point.y, 0, host, nullptr);
    DestroyMenu(menu);
    PostMessageW(host, WM_NULL, 0, 0);
    if (command == quitCommand) {
        DestroyWindow(host);
    } else if (command == previewCommand) {
        if (preview) {
            ShowWindow(preview, IsIconic(preview) ? SW_RESTORE : SW_SHOW);
            SetForegroundWindow(preview);
        }
    } else if (command == settingsCommand) {
        ShowHotkeySettings(host, instance);
    } else if (command == helpCommand) {
        ShowHelp(host);
    } else if (command == maskCommand) {
        SetAutoMask(!AutoMaskEnabled());
    } else if (command == autoSaveCommand) {
        SetAutoSave(host, !AutoSaveEnabled());
    } else if (command == autoStartCommand) {
        if (!SetAutoStart(!AutoStartEnabled())) Notify(L"자동 실행 설정을 저장하지 못했습니다.");
    } else if (command == colorCommand) {
        ChooseAnnotationColor(host);
    } else if (command == updateCommand) {
        if (pendingUpdate) StartUpdate(host);
        else {
            manualCheck = true;
            CheckForUpdate(host, updateChecked);
        }
    }
}

LRESULT CALLBACK HostProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (taskbarCreated && message == taskbarCreated) {
        AddTrayIcon();
        return 0;
    }
    switch (message) {
    case WM_HOTKEY:
        // A selection already on screen owns the input until it finishes or is cancelled.
        if (selector) {
            if (wParam == escapeHotkey) PostMessageW(selector, WM_CLOSE, 0, 0);
            return 0;
        }
        if (const int mode = CaptureModeForHotkey(wParam)) {
            constexpr WORD modifiers = MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN;
            if (HIWORD(lParam) == 'S' && (LOWORD(lParam) & modifiers) == MOD_CONTROL && preview &&
                GetAncestor(GetForegroundWindow(), GA_ROOTOWNER) == preview) {
                if (IsWindowEnabled(preview)) PostMessageW(preview, previewSaveMessage, 0, 0);
            } else BeginCapture(static_cast<Mode>(mode));
        }
        return 0;
    case trayMessage:
        if (LOWORD(lParam) == WM_CONTEXTMENU || LOWORD(lParam) == NIN_SELECT ||
            LOWORD(lParam) == NIN_KEYSELECT) TrayMenu({GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)});
        return 0;
    case WM_DISPLAYCHANGE:
        if (selector) {
            CloseSelector();
            RestorePreview();
        }
        return 0;
    case WM_TIMER:
        if (wParam == updateTimer && !pendingUpdate) CheckForUpdate(window, updateChecked);
        return 0;
    case updateChecked: {
        std::unique_ptr<UpdateInfo> found(reinterpret_cast<UpdateInfo*>(lParam));
        const bool manual = std::exchange(manualCheck, false);
        if (found) {
            pendingUpdate = std::move(found);
            SetUpdateAvailable(true);
            if (manual) StartUpdate(window);
        } else if (manual) {
            Notify(wParam ? L"최신 버전(v" APP_VERSION L")을 사용 중입니다." : L"업데이트를 확인하지 못했습니다. 네트워크 연결 후 다시 시도하세요.",
                   wParam ? NIIF_INFO : NIIF_WARNING);
        }
        return 0;
    }
    case updateInstalled:
        if (wParam) DestroyWindow(window);  // the swap script waits for this exe to unlock
        else {
            installing = false;
            Notify(L"업데이트를 내려받지 못했습니다. 잠시 후 다시 시도하세요.");
        }
        return 0;
    case WM_DESTROY: {
        CloseSelector();
        if (preview) DestroyWindow(preview);
        auto icon = TrayIcon();
        Shell_NotifyIconW(NIM_DELETE, &icon);
        UnregisterCaptureHotkeys(window);
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

bool RegisterAppClass(const wchar_t* name, WNDPROC proc, const wchar_t* cursor) {
    WNDCLASSW type{};
    type.hInstance = instance;
    type.lpfnWndProc = proc;
    type.lpszClassName = name;
    type.hCursor = LoadCursorW(nullptr, cursor);
    return RegisterClassW(&type) != 0;
}
}

void ShowAppMenu(POINT screen) {
    TrayMenu(screen);
}

void StartUpdate(HWND owner) {
    if (!pendingUpdate || installing) return;
    std::wstring prompt = L"v" + pendingUpdate->version + L" 업데이트가 있습니다. (현재 v" APP_VERSION L")\n\n";
    if (!pendingUpdate->notes.empty()) prompt += pendingUpdate->notes + L"\n\n";
    prompt += L"지금 설치하고 다시 시작할까요? 열린 캡처는 닫힙니다.";
    if (MessageBoxW(owner, prompt.c_str(), appName, MB_YESNO | MB_ICONINFORMATION | MB_TOPMOST) != IDYES) return;
    installing = true;
    Notify(L"업데이트를 내려받는 중입니다…", NIIF_INFO);
    InstallUpdate(*pendingUpdate, host, updateInstalled);
}

void ShowHelp(HWND owner) {
    DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_HELP), owner, HelpProc, 0);
}

int WINAPI wWinMain(HINSTANCE module, HINSTANCE, PWSTR, int) {
    HANDLE singleton = CreateMutexW(nullptr, FALSE, L"Local\\DevezCapture");
    if (!singleton) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(singleton);
        return 0;
    }

    instance = module;
    LoadAppFont(module);
    taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (RegisterAppClass(hostClass, HostProc, IDC_ARROW) &&
        RegisterAppClass(selectorClass, SelectorProc, IDC_CROSS) &&
        RegisterAppClass(frozenClass, FrozenProc, IDC_CROSS) &&
        RegisterPreview(instance)) {
        host = CreateWindowExW(WS_EX_TOOLWINDOW, hostClass, appName, WS_POPUP,
                               0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    }
    if (!host || !AddTrayIcon()) {
        if (host) DestroyWindow(host);
        MessageBoxW(nullptr, L"알림 영역에서 Devez Capture를 시작할 수 없습니다.", appName, MB_OK | MB_ICONERROR);
        ReleaseAppFont();
        CloseHandle(singleton);
        return 1;
    }

    if (!RegisterCaptureHotkeys(host)) Notify(L"일부 단축키가 이미 사용 중입니다. 알림 영역 메뉴에서 변경할 수 있습니다.");
    if (!RegisterStartup()) Notify(L"Windows 로그인 자동 시작을 등록할 수 없습니다.");
    if (wcsstr(GetCommandLineW(), L"--updated")) Notify(L"v" APP_VERSION L"로 업데이트했습니다.", NIIF_INFO);
    if (wcsstr(GetCommandLineW(), L"--update-failed")) Notify(L"업데이트를 설치하지 못했습니다. 다시 시도하세요.");
    CheckForUpdate(host, updateChecked);
    SetTimer(host, updateTimer, 30 * 60 * 1000, nullptr);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    ReleaseAppFont();
    CloseHandle(singleton);
    return static_cast<int>(message.wParam);
}
