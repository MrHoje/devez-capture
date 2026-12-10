#include "preview.h"
#include "hotkeys.h"
#include "recorder.h"
#include "drag_outline.h"
#include "geometry.h"
#include "ui_graphics.h"
#include "resource.h"
#include "toast.h"
#include "update.h"
#include "version.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <commctrl.h>
#include <dwmapi.h>
#include <future>
#include <shellapi.h>
#include <thread>
#include <vector>
#include <windowsx.h>

void PromptUpdate(HWND owner);

namespace {
using geometry::DragBounds;
constexpr wchar_t appName[] = L"Devez Capture";
constexpr wchar_t hostClass[] = L"DevezCapture.Host";
constexpr wchar_t selectorClass[] = L"DevezCapture.Selector";
constexpr UINT trayMessage = WM_APP + 1;
constexpr wchar_t frozenClass[] = L"DevezCapture.Frozen";
constexpr int escapeHotkey = VK_ESCAPE;  // capture chords carry a modifier or are the Menu key, so their ids never equal this
constexpr UINT quitCommand = 4;
constexpr UINT settingsCommand = 5;
constexpr UINT helpCommand = 6;
constexpr UINT previewCommand = 8;
constexpr UINT updateCommand = 14;
constexpr UINT stopRecordCommand = 17;
constexpr wchar_t runKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t runValue[] = L"Devez Capture";
constexpr UINT updateChecked = WM_APP + 6;
constexpr UINT updateInstalled = WM_APP + 7;
constexpr UINT recordingEnded = WM_APP + 8;
constexpr UINT updateRequested = WM_APP + 9;
constexpr UINT_PTR updateTimer = 1;
constexpr COLORREF selectionClear = RGB(255, 0, 255);
constexpr LONG selectionStroke = 2;
constexpr LONG highlightStroke = 3;
constexpr wchar_t startupKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t startupName[] = L"DevezCapture";
constexpr wchar_t installKey[] = L"Software\\Devez Capture";
constexpr wchar_t startupRegistered[] = L"StartupRegistered";
constexpr wchar_t recordClipboard[] = L"RecordToClipboard";  // 1: a finished recording goes to the clipboard, not a save dialog

enum class Mode { Screen = 1, Area, Window, Record };  // Record selects an area like Area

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
HWND updateOwner;  // window waiting for a fresh check before it asks to install
bool checkingUpdate;
bool installing;

void CheckAppUpdate(UINT result = updateChecked) {
    if (checkingUpdate) return;
    checkingUpdate = true;
    CheckForUpdate(host, result);
}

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

void Notify(const wchar_t* message, bool failed = true) {
    ShowToast(message, failed);
}

// The frozen screen lacks the preview, so fading it out would show the old screen over the new preview.
void DisableFade(HWND window) {
    const BOOL disabled = TRUE;
    DwmSetWindowAttribute(window, DWMWA_TRANSITIONS_FORCEDISABLED, &disabled, sizeof(disabled));
}

void RestorePreview() {
    SetPreviewCaptureExcluded(false);
    CloakPreview(FALSE);
    if (preview && previewWasVisible) ShowWindow(preview, SW_SHOWNOACTIVATE);
}

void ShowResult(std::unique_ptr<Image> image, POINT anchor) {
    if (!image) {
        RestorePreview();
        Notify(L"캡처하지 못했습니다");
        return;
    }

    if (!PresentPreview(std::move(image), anchor, instance)) {
        RestorePreview();
        Notify(L"미리보기를 열지 못했습니다");
    }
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
    // Missing from the frozen screen (toasts), so picking one would cut out whatever lies under it.
    DWORD affinity = 0;
    if (GetWindowDisplayAffinity(window, &affinity) && affinity == WDA_EXCLUDEFROMCAPTURE) return TRUE;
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
    const bool area = selectionMode != Mode::Window;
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
            const bool area = selectionMode != Mode::Window;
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
        if (selectionMode != Mode::Window) {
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
            if (selectionMode == Mode::Record) {
                dragging = false;
                ReleaseCapture();
                CloseSelector();
                RestorePreview();
                DwmFlush();  // the frozen screen is gone before the first frame
                if (!IsRectEmpty(&bounds) && !StartRecording(bounds, AnnotationColor(), host, recordingEnded)) Notify(L"녹화를 시작하지 못했습니다");
                return 0;
            }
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
            // Undone while still shown under the frozen screen: hiding it cloaked and excluded left its shadow on screen.
            SetPreviewCaptureExcluded(false);
            CloakPreview(FALSE);
            if (preview) ShowWindow(preview, SW_HIDE);
            CloseSelector();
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
    SetPreviewCaptureExcluded(true);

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
        Notify(L"캡처를 시작하지 못했습니다");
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
    // Gone with the dim, as on the frozen screen, instead of waiting out the desktop copy.
    if (previewWasVisible) CloakPreview(TRUE);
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
        Notify(L"캡처하지 못했습니다");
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

bool RecordToClipboard() {
    DWORD value = 0, bytes = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, installKey, recordClipboard, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS &&
           value == 1;
}

void FinishRecording() {
    if (!Recording()) return;
    auto recorded = StopRecording();
    if (recorded.empty()) {
        Notify(L"동영상을 만들지 못했습니다");
        return;
    }
    if (RecordToClipboard()) {
        if (CopyVideoToClipboard(host, recorded)) Notify(L"동영상을 클립보드에 복사했습니다", false);
        else Notify((L"동영상을 복사하지 못했습니다. 파일: " + recorded).c_str());
        return;
    }
    SetForegroundWindow(host);  // the save dialog would otherwise open behind the app being recorded
    const HRESULT result = SaveVideoAs(host, recorded);
    if (FAILED(result) && result != HRESULT_FROM_WIN32(ERROR_CANCELLED))
        Notify((L"동영상을 저장하지 못했습니다. 파일: " + recorded).c_str());
}

INT_PTR CALLBACK HelpProc(HWND dialog, UINT message, WPARAM wParam, LPARAM) {
    if (message == WM_INITDIALOG) {
        std::wstring textKey = L"Alt", plainKey = L"Ctrl", arrowKey = L"Shift", mosaicKey = L"M", lineKey = L"L", ocrKey = L"T";
        for (const auto& [key, name] : textKeys) {
            if (key == TextKey()) textKey = name;
            if (key == PlainBoxKey()) plainKey = name;
            if (key == ArrowKey()) arrowKey = name;
            if (key == MosaicKey()) mosaicKey = name;
            if (key == LineKey()) lineKey = name;
            if (key == OcrKey()) ocrKey = name;
        }
        std::wstring help = L"★★ 클립보드는 항상 최신 결과로 바로 바뀝니다 ★★\r\n"
                            L"  • 캡처하는 즉시 이미지가 클립보드에 들어갑니다. 바로 붙여넣으세요.\r\n"
                            L"  • 개인정보 자동 가림이 끝나면 가린 이미지로 다시 교체됩니다.\r\n"
                            L"  • 주석을 그리고·옮기고·지우고·되돌릴 때마다 클립보드가 결과 이미지로 바로 교체됩니다.\r\n"
                            L"  • 탭을 바꾸면 그 탭의 이미지로 교체됩니다.\r\n"
                            L"\r\n■ 캡처\r\n";
        for (int mode = 1; mode <= static_cast<int>(Mode::Record); ++mode) {
            auto label = CaptureMenuLabel(mode);
            if (const auto tab = label.find(L'\t'); tab != std::wstring::npos) label.replace(tab, 1, L": ");
            help += L"  • " + label + L"\r\n";
        }
        help += L"  • 영역: 드래그해서 범위를 고릅니다.\r\n"
                L"  • 창: 강조된 창을 클릭합니다.\r\n"
                L"  • 녹화: 영역을 드래그하면 시작하고, 녹화 중지 버튼이나 같은 단축키로 멈춥니다.\r\n"
                L"     멈춘 뒤 MP4 파일로 저장할지 클립보드에 복사할지는 환경설정에서 고릅니다.\r\n"
                L"  • Esc: 취소\r\n"
                L"\r\n■ 주석\r\n"
                L"  • 왼쪽 드래그: 사각형    오른쪽 클릭·드래그: 텍스트\r\n"
                L"  • " + textKey + L" + 왼쪽 클릭: 번호 스탬프\r\n"
                L"  • " + plainKey + L" + 왼쪽 드래그: 번호 없는 사각형\r\n"
                L"  • " + arrowKey + L" + 왼쪽 드래그: 화살표\r\n"
                L"  • " + lineKey + L" + 왼쪽 드래그: 밑줄 (화살촉 없는 줄)\r\n"
                L"  • " + mosaicKey + L" + 왼쪽 드래그: 모자이크\r\n"
                L"  • " + ocrKey + L": 현재 캡처 전체의 글자를 읽고 원본 글자 위치를 표시\r\n"
                L"     그 위를 드래그해 고르고 Ctrl+C로 복사(고르지 않으면 전부), Ctrl+A 전부 선택, 글자 추출 키를 다시 누르거나 Esc로 닫기\r\n"
                L"  • 환경설정 > 주석에서 키를 바꿀 수 있습니다. 글자 추출은 Space, 영문자, 숫자를 사용합니다.\r\n"
                L"  • 클릭: 선택    끌기: 이동    핸들 끌기: 크기    Delete: 삭제\r\n"
                L"  • 더블클릭: 텍스트 수정, 사각형 안 채우기 켜기/끄기\r\n"
                L"  • 휠: 두께·글자·스탬프 크기    Ctrl+Z: 되돌리기\r\n"
                L"  • 선택 후 Ctrl+C/X/V: 주석 복사·잘라내기·붙여넣기\r\n"
                L"  • 텍스트 입력: Enter 적용, Shift+Enter 줄바꿈, Esc 취소\r\n"
                L"\r\n■ 보기·저장\r\n"
                L"  • Ctrl+휠: 확대·축소    확대 중 휠 버튼 끌기: 이동\r\n"
                L"  • Ctrl+C: 이미지 복사 (Win+V 기록에 남음)    Ctrl+S: PNG 저장\r\n"
                L"  • Ctrl+V: Ctrl+C로 복사한 캡처나 다른 프로그램에서 복사한 이미지를 지금 보는 캡처 위에 붙이기 (끌어서 이동, 핸들로 크기, Delete로 삭제)\r\n"
                L"  • 탭 오른쪽 클릭: 저장·복사·닫기\r\n"
                L"\r\n■ 개인정보 자동 가림\r\n"
                L"  • 주민·외국인등록번호, 전화번호, 이메일, 카드·여권·운전면허번호를 검게 가립니다.\r\n"
                L"  • 잘못 가린 곳은 Ctrl+Z나 Delete로 지웁니다. 환경설정에서 끌 수 있습니다.";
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

void CheckUpdateNow() {
    StartUpdate(host);
}

// Settings dialog in the Windows 11 Settings layout (side menu, pages of cards) with eghisON's colors and rounded fields.
constexpr COLORREF pageColor = RGB(248, 250, 252), cardColor = RGB(255, 255, 255), cardEdge = RGB(226, 232, 240);
constexpr COLORREF inkColor = RGB(15, 23, 42), noteColor = RGB(71, 85, 105), accentColor = RGB(37, 99, 235);
constexpr COLORREF softColor = RGB(241, 245, 249), accentSoft = RGB(219, 234, 254), fieldEdge = RGB(203, 213, 225);
constexpr COLORREF focusRing = RGB(128, 166, 244);
constexpr std::array palette{RGB(255, 0, 0), RGB(255, 122, 0), RGB(245, 196, 0), RGB(33, 163, 91),
                             RGB(30, 136, 229), RGB(123, 77, 255), RGB(233, 30, 140), RGB(17, 17, 17)};
constexpr std::array paletteNames{L"빨강", L"주황", L"노랑", L"초록", L"파랑", L"보라", L"분홍", L"검정"};
constexpr std::array pageNames{L"일반", L"주석", L"녹화", L"단축키", L"정보"};
constexpr std::array pageIcons{L'\xE713', L'\xE70F', L'\xE714', L'\xE765', L'\xE946'};  // Segoe MDL2 Assets glyphs
constexpr wchar_t hotkeyHint[] = L"키를 클릭한 뒤 새 키 조합을 누르면 바로 적용되고, Backspace를 누르면 지워집니다.";
struct SettingRow {
    int page;
    wchar_t icon;
    const wchar_t* title;
    const wchar_t* note;
    int control;
    int width, height;  // the control's, at 96 DPI; a combo box's height includes its list
};
constexpr SettingRow settingRows[] = {
    {0, L'\xE7E8', L"Windows 시작 시 자동 실행", L"로그인하면 알림 영역에서 대기합니다.", IDC_SET_AUTOSTART, 88, 28},
    {0, L'\xE8B7', L"이미지 바로 저장", L"캡처마다 PNG로 폴더에 저장합니다.", IDC_SET_AUTOSAVE, 88, 28},
    {0, L'\xE70F', L"글자 추출 배경 가림", L"0%로 설정하면 배경을 원래 밝기로 표시합니다.", IDC_SET_OCR_BACKDROP, 176, 30},
    {1, L'\xE790', L"주석 색상", L"사각형, 화살표, 스탬프, 녹화 테두리 색", IDC_SET_COLOR, 110, 32},
    {1, L'\xEA18', L"개인정보 자동 가림", L"주민등록번호, 전화번호 등을 검게 가립니다.", IDC_SET_MASK, 88, 28},
    {1, L'\xE70F', L"스탬프 키", L"누른 채 클릭하면 번호 스탬프", IDC_STAMP_KEY, 120, 260},
    {1, L'\xE70F', L"번호 빼기 키", L"누른 채 드래그하면 번호 없는 사각형", IDC_PLAIN_BOX_KEY, 120, 260},
    {1, L'\xE70F', L"화살표 키", L"누른 채 드래그하면 화살표", IDC_ARROW_KEY, 120, 260},
    {1, L'\xE70F', L"모자이크 키", L"누른 채 드래그하면 모자이크", IDC_MOSAIC_KEY, 120, 260},
    {1, L'\xE70F', L"밑줄 키", L"누른 채 드래그하면 화살촉 없는 줄", IDC_LINE_KEY, 120, 260},
    {1, L'\xE70F', L"글자 추출 키", L"한 번 누르면 현재 캡처 전체에서 글자를 추출", IDC_OCR_KEY, 120, 260},
    {2, L'\xE714', L"녹화 후", L"멈춘 녹화를 넘기는 방법", IDC_SET_RECORD, 150, 160},
    {3, L'\xE740', L"전체 화면", L"화면 전체를 캡처합니다.", IDC_HOTKEY_FIRST, 190, 32},
    {3, L'\xE7A8', L"드래그 영역", L"드래그한 영역을 캡처합니다.", IDC_HOTKEY_FIRST + 1, 190, 32},
    {3, L'\xE8A7', L"클릭한 창", L"클릭한 창을 캡처합니다.", IDC_HOTKEY_FIRST + 2, 190, 32},
    {3, L'\xE714', L"영역 녹화", L"같은 키를 다시 누르면 멈춥니다.", IDC_HOTKEY_FIRST + 3, 190, 32},
    {4, L'\xE946', L"Devez Capture v" APP_VERSION, L"새 버전이 있는지 확인합니다.", IDC_SET_UPDATE, 120, 32},
};
struct ModifierField {
    int id;
    UINT (*get)();
    void (*set)(UINT);
};
constexpr ModifierField modifierFields[] = {{IDC_STAMP_KEY, TextKey, SetTextKey},
                                            {IDC_PLAIN_BOX_KEY, PlainBoxKey, SetPlainBoxKey},
                                            {IDC_ARROW_KEY, ArrowKey, SetArrowKey},
                                            {IDC_MOSAIC_KEY, MosaicKey, SetMosaicKey},
                                            {IDC_LINE_KEY, LineKey, SetLineKey},
                                            {IDC_OCR_KEY, OcrKey, SetOcrKey}};
int settingsPage;  // reopens on the page last shown
std::vector<std::pair<RECT, wchar_t>> settingCards;  // the shown page's cards and their icons
HFONT textFont, noteFont, titleFont, iconFont, chevronFont;
bool hotkeyError;
HWND hotField;  // the combo box or hotkey field under the pointer

bool IsSwitch(int id) { return id == IDC_SET_AUTOSTART || id == IDC_SET_AUTOSAVE || id == IDC_SET_MASK; }
bool IsCombo(int id) { return id == IDC_SET_RECORD || id == IDC_MOSAIC_KEY || id == IDC_LINE_KEY || id == IDC_OCR_KEY || (id >= IDC_STAMP_KEY && id <= IDC_ARROW_KEY); }
bool IsHotkeyField(int id) { return id >= IDC_HOTKEY_FIRST && id < IDC_HOTKEY_FIRST + captureHotkeyCount; }
constexpr int secondHotkey = captureHotkeyCount / 2;  // a row's second hotkey field is its control + this
constexpr int hotkeyIconWidth = 30;  // the X or pencil at a hotkey field's right edge, at 96 DPI

constexpr int TextKeyOffset(int id) { return id == IDC_OCR_KEY ? 3 : 0; }
static_assert(!IsOcrKey(textKeys[2].first) && IsOcrKey(textKeys[3].first));

int TextKeyIndex(int id, UINT key) {
    const int offset = TextKeyOffset(id);
    for (int i = offset; i < static_cast<int>(textKeys.size()); ++i) if (textKeys[i].first == key) return i - offset;
    return -1;
}

void SyncPalette(HWND dialog) {
    for (size_t i = 0; i < palette.size(); ++i) CheckDlgButton(dialog, IDC_SET_PALETTE + static_cast<int>(i), palette[i] == AnnotationColor());
}

void SyncOcrBackdropSetting(HWND dialog) {
    const int percent = OcrBackdropPercent();
    SendDlgItemMessageW(dialog, IDC_SET_OCR_BACKDROP, TBM_SETPOS, TRUE, percent);
    SetDlgItemTextW(dialog, IDC_SET_OCR_BACKDROP_VALUE, (std::to_wstring(percent) + L"%").c_str());
}

// (Re)creates the fonts for the dialog's DPI and hands them to every control.
void ApplySettingsFonts(HWND dialog) {
    const UINT dpi = GetDpiForWindow(dialog);
    for (HFONT font : {textFont, noteFont, titleFont, iconFont, chevronFont}) if (font) DeleteObject(font);
    textFont = AppFont(geometry::UiPixels(14, dpi), CLEARTYPE_QUALITY);
    noteFont = AppFont(geometry::UiPixels(13, dpi), CLEARTYPE_QUALITY);
    titleFont = AppFont(geometry::UiPixels(26, dpi), CLEARTYPE_QUALITY);
    const auto glyphs = [dpi](int size) {
        return CreateFontW(-geometry::UiPixels(size, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
    };
    iconFont = glyphs(16);
    chevronFont = glyphs(10);
    for (HWND child = GetWindow(dialog, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        const int id = GetDlgCtrlID(child);
        const HFONT font = id == IDC_SET_TITLE ? titleFont : id >= IDC_SET_LABEL && (id - IDC_SET_LABEL) % 2 ? noteFont : textFont;
        SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
        if (IsCombo(id)) {  // after WM_SETFONT, which resets them: a 32 px field and roomier list rows
            SendMessageW(child, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), geometry::UiPixels(26, dpi));
            SendMessageW(child, CB_SETITEMHEIGHT, 0, geometry::UiPixels(28, dpi));
        }
    }
}

// Places the side menu and the shown page's cards, hiding the other pages' controls.
void LayoutSettings(HWND dialog) {
    const UINT dpi = GetDpiForWindow(dialog);
    const auto px = [dpi](int value) { return geometry::UiPixels(value, dpi); };
    RECT client{};
    GetClientRect(dialog, &client);
    SendMessageW(dialog, WM_SETREDRAW, FALSE, 0);  // one repaint at the end instead of one per moved control
    const auto place = [dialog](int id, int x, int y, int width, int height, bool show) {
        SetWindowPos(GetDlgItem(dialog, id), nullptr, x, y, width, height,
                     SWP_NOZORDER | SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    };
    for (int i = 0; i < static_cast<int>(pageNames.size()); ++i) place(IDC_SET_PAGE + i, px(8), px(12) + i * px(38), px(172), px(36), true);
    const int left = px(196), right = client.right - px(24);
    place(IDC_SET_TITLE, left, px(10), right - left, px(40), true);
    settingCards.clear();
    int top = px(62);
    for (int n = 0; n < static_cast<int>(std::size(settingRows)); ++n) {
        const auto& row = settingRows[n];
        const bool show = row.page == settingsPage;
        const bool twoRows = row.control == IDC_SET_COLOR || IsHotkeyField(row.control);
        const RECT card{left, top, right, top + px(68) + (twoRows ? px(40) : 0)};
        const bool combo = row.height > 100;
        const int width = px(row.width), height = px(row.height), controlTop = top + (px(68) - (combo ? px(32) : height)) / 2;
        const int textLeft = left + px(56), textRight = card.right - px(32) - width;
        place(IDC_SET_LABEL + 2 * n, textLeft, top + px(13), textRight - textLeft, px(22), show);
        place(IDC_SET_LABEL + 2 * n + 1, textLeft, top + px(36), textRight - textLeft, px(20), show);
        const int controlLeft = card.right - px(16) - width;
        const int valueWidth = row.control == IDC_SET_OCR_BACKDROP ? px(44) : 0;
        place(row.control, controlLeft, controlTop, width - valueWidth, height, show);
        if (valueWidth) {
            place(IDC_SET_OCR_BACKDROP_VALUE, controlLeft + width - valueWidth, top + px(23), valueWidth, px(22), show);
        }
        if (IsHotkeyField(row.control)) place(row.control + secondHotkey, card.right - px(16) - width, controlTop + px(40), width, height, show);
        if (row.control == IDC_SET_COLOR) {
            for (int i = 0; i < static_cast<int>(palette.size()); ++i) place(IDC_SET_PALETTE + i, textLeft + i * px(36), top + px(66), px(30), px(30), show);
        }
        if (!show) continue;
        settingCards.emplace_back(card, row.icon);
        top = card.bottom + px(4);
    }
    place(IDC_HOTKEY_ERROR, left + px(4), top + px(8), right - left, px(40), settingsPage == 3);
    SendMessageW(dialog, WM_SETREDRAW, TRUE, 0);
    // Painted now, not on the next idle moment, so the old page's labels never show over the new cards.
    RedrawWindow(dialog, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void ShowSettingsPage(HWND dialog, int page) {
    settingsPage = page;
    CheckRadioButton(dialog, IDC_SET_PAGE, IDC_SET_PAGE + static_cast<int>(pageNames.size()) - 1, IDC_SET_PAGE + page);
    SetDlgItemTextW(dialog, IDC_SET_TITLE, pageNames[page]);
    LayoutSettings(dialog);
}

void PaintSettings(HWND dialog, HDC dc) {
    const UINT dpi = GetDpiForWindow(dialog);
    RECT client{};
    GetClientRect(dialog, &client);
    SetDCBrushColor(dc, pageColor);
    FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    const auto old = SelectObject(dc, iconFont);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, inkColor);
    for (auto [card, icon] : settingCards) {
        FillRounded(dc, card, geometry::UiPixels(6, dpi), cardColor, cardEdge);
        RECT glyph{card.left + geometry::UiPixels(16, dpi), card.top, card.left + geometry::UiPixels(40, dpi), card.top + geometry::UiPixels(68, dpi)};
        DrawTextW(dc, &icon, 1, &glyph, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    SelectObject(dc, old);
}

// Menu items, color swatches, switches and push buttons stay real buttons underneath, so the keyboard and screen
// readers still see their state; only their look is drawn here. Keyboard focus shows as a blue edge, not dots.
void DrawSettingsButton(HWND dialog, const NMCUSTOMDRAW& draw) {
    const UINT dpi = GetDpiForWindow(dialog);
    const auto px = [dpi](int value) { return geometry::UiPixels(value, dpi); };
    const HDC dc = draw.hdc;
    RECT box = draw.rc;
    const int id = static_cast<int>(draw.hdr.idFrom);
    const bool checked = Button_GetCheck(draw.hdr.hwndFrom) == BST_CHECKED, hot = draw.uItemState & CDIS_HOT;
    const bool focus = (draw.uItemState & CDIS_FOCUS) && !(SendMessageW(draw.hdr.hwndFrom, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS);
    const bool menu = id >= IDC_SET_PAGE && id < IDC_SET_PAGE + static_cast<int>(pageNames.size());
    SetDCBrushColor(dc, menu ? pageColor : cardColor);
    FillRect(dc, &box, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, inkColor);
    const auto old = SelectObject(dc, textFont);
    if (id == IDC_SET_COLOR || id == IDC_SET_UPDATE) {
        const COLORREF fill = (draw.uItemState & CDIS_SELECTED) ? cardEdge : hot ? softColor : cardColor;
        FillRounded(dc, box, px(8), fill, focus ? accentColor : fieldEdge);
        wchar_t text[32]{};
        GetWindowTextW(draw.hdr.hwndFrom, text, 32);
        DrawTextW(dc, text, -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else if (menu) {
        if (checked || hot || focus) {
            const COLORREF fill = checked ? accentSoft : hot ? softColor : pageColor;
            FillRounded(dc, box, px(6), fill, focus && !checked ? accentColor : fill);  // the chosen page shows itself
        }
        if (checked) FillRounded(dc, {box.left, box.top + px(10), box.left + px(3), box.bottom - px(10)}, px(1), accentColor, accentColor);
        RECT glyph{box.left + px(12), box.top, box.left + px(36), box.bottom};
        SelectObject(dc, iconFont);
        DrawTextW(dc, &pageIcons[id - IDC_SET_PAGE], 1, &glyph, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        RECT label{box.left + px(46), box.top, box.right, box.bottom};
        SelectObject(dc, textFont);
        DrawTextW(dc, pageNames[id - IDC_SET_PAGE], -1, &label, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    } else if (id >= IDC_SET_PALETTE) {
        // The chosen color gets a ring of its own color and a check; every dot keeps the same size.
        const COLORREF color = palette[id - IDC_SET_PALETTE];
        if (checked || focus) {
            const COLORREF ring = checked ? color : focusRing;
            FillRounded(dc, box, (box.right - box.left) / 2, ring, ring);
            InflateRect(&box, -px(2), -px(2));
            FillRounded(dc, box, (box.right - box.left) / 2, cardColor, cardColor);
            InflateRect(&box, -px(2), -px(2));
        } else {
            InflateRect(&box, -px(4), -px(4));
        }
        FillRounded(dc, box, (box.right - box.left) / 2, color, color);
        if (checked) {
            const bool light = GetRValue(color) * 299 + GetGValue(color) * 587 + GetBValue(color) * 114 > 180000;
            const wchar_t check = L'\xE73E';
            SelectObject(dc, chevronFont);
            SetTextColor(dc, light ? inkColor : cardColor);
            DrawTextW(dc, &check, 1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    } else {
        // eghisON's switch: a 36 x 20 track with a 14 px white thumb, blue when on.
        const int width = px(36), height = px(20), middle = (box.top + box.bottom) / 2;
        RECT track{box.right - width - px(3), middle - height / 2, box.right - px(3), middle + height / 2};
        if (focus) {
            RECT ring = track;
            InflateRect(&ring, px(3), px(3));
            FillRounded(dc, ring, (ring.bottom - ring.top) / 2, focusRing, focusRing);
        }
        const COLORREF fill = checked ? (hot ? RGB(29, 78, 216) : accentColor) : (hot ? RGB(148, 163, 184) : fieldEdge);
        FillRounded(dc, track, height / 2, fill, fill);
        const int knob = px(14), knobLeft = checked ? track.right - px(3) - knob : track.left + px(3);
        FillRounded(dc, {knobLeft, middle - knob / 2, knobLeft + knob, middle - knob / 2 + knob}, knob / 2, cardColor, cardColor);
        RECT label{box.left, box.top, track.left - px(10), box.bottom};
        SetTextColor(dc, noteColor);
        DrawTextW(dc, checked ? L"켬" : L"끔", -1, &label, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }
    SelectObject(dc, old);
}

// Combo boxes and hotkey fields keep their own behavior; only their face is repainted as a rounded field, and a
// hotkey shows as key caps.
void PaintField(HWND field, HDC dc, RECT box) {
    const UINT dpi = GetDpiForWindow(field);
    const auto px = [dpi](int value) { return geometry::UiPixels(value, dpi); };
    const bool focus = GetFocus() == field, hot = hotField == field && !focus, hotkey = IsHotkeyField(GetDlgCtrlID(field));
    SetDCBrushColor(dc, cardColor);
    FillRect(dc, &box, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    if (!hotkey) FillRounded(dc, box, px(8), hot ? pageColor : cardColor, focus ? accentColor : fieldEdge);
    else if (focus) FillRounded(dc, box, px(8), cardColor, accentColor);  // recording: a field waiting for keys
    else if (hot) FillRounded(dc, box, px(8), softColor, softColor);
    const auto old = SelectObject(dc, textFont);
    SetBkMode(dc, TRANSPARENT);
    if (!hotkey) {
        wchar_t text[64]{};
        GetWindowTextW(field, text, 64);
        RECT label{box.left + px(12), box.top, box.right - px(30), box.bottom};
        SetTextColor(dc, inkColor);
        DrawTextW(dc, text, -1, &label, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        const wchar_t chevron = SendMessageW(field, CB_GETDROPPEDSTATE, 0, 0) ? L'\xE70E' : L'\xE70D';
        RECT glyph{box.right - px(30), box.top, box.right - px(10), box.bottom};
        SelectObject(dc, chevronFont);
        SetTextColor(dc, noteColor);
        DrawTextW(dc, &chevron, 1, &glyph, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        // PowerToys' shortcut look: the keys as caps on the right, then an X that clears them (FieldProc), or a
        // pencil while there is nothing to clear.
        const auto parts = ChordParts(static_cast<WORD>(SendMessageW(field, HKM_GETHOTKEY, 0, 0)));
        const wchar_t icon = !parts.empty() ? L'\xE711' : focus ? L'\xE765' : L'\xE70F';
        RECT glyph{box.right - px(hotkeyIconWidth), box.top, box.right - px(6), box.bottom};
        SelectObject(dc, chevronFont);
        SetTextColor(dc, focus ? accentColor : noteColor);
        DrawTextW(dc, &icon, 1, &glyph, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, textFont);
        const int right = glyph.left - px(2);
        if (parts.empty()) {
            RECT label{box.left + px(12), box.top, right, box.bottom};
            SetTextColor(dc, focus ? accentColor : noteColor);
            DrawTextW(dc, focus ? L"키를 누르세요" : L"없음", -1, &label, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        } else {
            std::vector<SIZE> sizes(parts.size());
            int width = 0;
            for (size_t i = 0; i < parts.size(); ++i) {
                GetTextExtentPoint32W(dc, parts[i].c_str(), static_cast<int>(parts[i].size()), &sizes[i]);
                width += std::max<int>(sizes[i].cx + px(16), px(28)) + (i ? px(4) : 0);
            }
            // A raised key: a white top over a darker bottom edge.
            const int middle = (box.top + box.bottom) / 2;
            int left = std::max<int>(box.left + px(6), right - width);
            SetTextColor(dc, inkColor);
            for (size_t i = 0; i < parts.size(); ++i) {
                RECT cap{left, middle - px(12), left + std::max<int>(sizes[i].cx + px(16), px(28)), middle + px(12)};
                FillRounded(dc, cap, px(6), fieldEdge, fieldEdge);
                RECT face{cap.left + 1, cap.top + 1, cap.right - 1, cap.bottom - px(2)};
                FillRounded(dc, face, px(5), cardColor, cardColor);
                DrawTextW(dc, parts[i].c_str(), -1, &face, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                left = cap.right + px(4);
            }
        }
    }
    SelectObject(dc, old);
}

LRESULT CALLBACK FieldProc(HWND field, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        const HDC screen = BeginPaint(field, &paint);
        RECT box{};
        GetClientRect(field, &box);
        const HDC dc = CreateCompatibleDC(screen);
        const HBITMAP bitmap = CreateCompatibleBitmap(screen, box.right, box.bottom);
        const auto oldBitmap = SelectObject(dc, bitmap);
        PaintField(field, dc, box);
        BitBlt(screen, 0, 0, box.right, box.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldBitmap);
        DeleteObject(bitmap);
        DeleteDC(dc);
        EndPaint(field, &paint);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_SETFOCUS:
    case WM_KILLFOCUS: {
        const LRESULT result = DefSubclassProc(field, message, wParam, lParam);
        // The key caps show the chord; the control's caret would blink where its own text used to end.
        if (message == WM_SETFOCUS && IsHotkeyField(GetDlgCtrlID(field))) DestroyCaret();
        InvalidateRect(field, nullptr, FALSE);
        return result;
    }
    case WM_MOUSEMOVE:
        if (hotField != field) {
            hotField = field;
            InvalidateRect(field, nullptr, FALSE);
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, field, 0};
            TrackMouseEvent(&track);
        }
        break;
    case WM_MOUSELEAVE:
        if (hotField == field) hotField = nullptr;
        InvalidateRect(field, nullptr, FALSE);
        break;
    case WM_LBUTTONDOWN:
        // The X beside a hotkey clears it without starting to record a new one.
        if (IsHotkeyField(GetDlgCtrlID(field)) && SendMessageW(field, HKM_GETHOTKEY, 0, 0)) {
            RECT box{};
            GetClientRect(field, &box);
            if (GET_X_LPARAM(lParam) >= box.right - geometry::UiPixels(hotkeyIconWidth, GetDpiForWindow(field))) {
                SetHotkeyField(field, 0);
                return 0;
            }
        }
        break;
    }
    return DefSubclassProc(field, message, wParam, lParam);
}

void CreateSettingsControls(HWND dialog) {
    const auto make = [dialog](const wchar_t* type, const wchar_t* text, DWORD style, int id) {
        return CreateWindowExW(0, type, text, WS_CHILD | style, 0, 0, 0, 0, dialog,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
    };
    for (int i = 0; i < static_cast<int>(pageNames.size()); ++i) {
        make(L"BUTTON", pageNames[i], BS_AUTORADIOBUTTON | (i ? 0 : WS_GROUP | WS_TABSTOP), IDC_SET_PAGE + i);
    }
    make(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, IDC_SET_TITLE);
    constexpr DWORD field = WS_TABSTOP | WS_GROUP;
    for (int n = 0; n < static_cast<int>(std::size(settingRows)); ++n) {
        const auto& row = settingRows[n];
        // Labels come right before their control so screen readers name the control after them.
        make(L"STATIC", row.title, SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS | SS_NOPREFIX, IDC_SET_LABEL + 2 * n);
        make(L"STATIC", row.note, SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS | SS_NOPREFIX, IDC_SET_LABEL + 2 * n + 1);
        if (IsSwitch(row.control)) make(L"BUTTON", row.title, BS_AUTOCHECKBOX | field, row.control);
        else if (row.control == IDC_SET_COLOR) make(L"BUTTON", L"직접 선택…", BS_PUSHBUTTON | field, row.control);
        else if (row.control == IDC_SET_UPDATE) make(L"BUTTON", L"업데이트 확인", BS_PUSHBUTTON | field, row.control);
        else if (row.control == IDC_SET_OCR_BACKDROP) {
            const HWND slider = make(TRACKBAR_CLASSW, row.title, TBS_NOTICKS | field, row.control);
            SendMessageW(slider, TBM_SETRANGE, FALSE, MAKELPARAM(0, 100));
            SendMessageW(slider, TBM_SETPAGESIZE, 0, 10);
            make(L"STATIC", L"", SS_RIGHT | SS_NOPREFIX, IDC_SET_OCR_BACKDROP_VALUE);
        }
        else if (IsHotkeyField(row.control)) {
            for (const int id : {row.control, row.control + secondHotkey}) {
                const HWND hotkey = make(HOTKEY_CLASSW, L"", field, id);
                // The class adds a sunken edge outside the client area that FieldProc's face cannot cover.
                SetWindowLongPtrW(hotkey, GWL_EXSTYLE, GetWindowLongPtrW(hotkey, GWL_EXSTYLE) & ~(WS_EX_CLIENTEDGE | WS_EX_STATICEDGE));
                SetWindowLongPtrW(hotkey, GWL_STYLE, GetWindowLongPtrW(hotkey, GWL_STYLE) & ~WS_BORDER);
                SetWindowPos(hotkey, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
                SetWindowSubclass(hotkey, FieldProc, 2, 0);
            }
        }
        else {
            const HWND combo = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | field, row.control);
            if (row.control == IDC_SET_RECORD) {
                for (const auto text : {L"파일로 저장", L"클립보드에 복사"}) SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
            } else {
                for (int i = TextKeyOffset(row.control); i < static_cast<int>(textKeys.size()); ++i)
                    SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(textKeys[i].second));
            }
            SetWindowSubclass(combo, FieldProc, 2, 0);
            // The list pops up as a small rounded panel with a soft edge instead of a black box. Set while it is
            // still hidden: changing its frame as it opens left it blank.
            COMBOBOXINFO info{sizeof(info)};
            if (GetComboBoxInfo(combo, &info) && info.hwndList) {
                SetWindowLongPtrW(info.hwndList, GWL_STYLE, GetWindowLongPtrW(info.hwndList, GWL_STYLE) & ~WS_BORDER);
                SetWindowPos(info.hwndList, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
                const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUNDSMALL;
                DwmSetWindowAttribute(info.hwndList, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
                DwmSetWindowAttribute(info.hwndList, DWMWA_BORDER_COLOR, &cardEdge, sizeof(cardEdge));
            }
        }
        if (row.control == IDC_SET_COLOR) {
            for (int i = 0; i < static_cast<int>(palette.size()); ++i) {
                make(L"BUTTON", paletteNames[i], BS_AUTORADIOBUTTON | (i ? 0 : WS_GROUP | WS_TABSTOP), IDC_SET_PALETTE + i);
            }
        }
    }
    make(L"STATIC", hotkeyHint, SS_LEFT | SS_NOPREFIX, IDC_HOTKEY_ERROR);
}

// Every change applies at once, like the Windows Settings app.
INT_PTR CALLBACK SettingsProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_INITDIALOG: {
        // Moved onto the cursor's monitor before sizing, so the DPI read below is that monitor's.
        POINT cursor{};
        GetCursorPos(&cursor);
        MONITORINFO monitor{sizeof(monitor)};
        GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &monitor);
        SetWindowPos(dialog, nullptr, monitor.rcWork.left, monitor.rcWork.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        const UINT dpi = GetDpiForWindow(dialog);
        RECT frame{0, 0, geometry::UiPixels(780, dpi), geometry::UiPixels(704, dpi)};  // fits the 주석 page's eight cards
        AdjustWindowRectExForDpi(&frame, static_cast<DWORD>(GetWindowLongPtrW(dialog, GWL_STYLE)), FALSE,
                                 static_cast<DWORD>(GetWindowLongPtrW(dialog, GWL_EXSTYLE)), dpi);
        const int width = frame.right - frame.left, height = frame.bottom - frame.top;
        SetWindowPos(dialog, nullptr, (monitor.rcWork.left + monitor.rcWork.right - width) / 2,
                     (monitor.rcWork.top + monitor.rcWork.bottom - height) / 2, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
        DwmSetWindowAttribute(dialog, DWMWA_CAPTION_COLOR, &pageColor, sizeof(pageColor));  // Windows 11 only
        CreateSettingsControls(dialog);
        ApplySettingsFonts(dialog);
        CheckDlgButton(dialog, IDC_SET_AUTOSTART, AutoStartEnabled());
        CheckDlgButton(dialog, IDC_SET_AUTOSAVE, AutoSaveEnabled());
        CheckDlgButton(dialog, IDC_SET_MASK, AutoMaskEnabled());
        SyncPalette(dialog);
        SyncOcrBackdropSetting(dialog);
        for (const auto& field : modifierFields) SendDlgItemMessageW(dialog, field.id, CB_SETCURSEL, TextKeyIndex(field.id, field.get()), 0);
        SendDlgItemMessageW(dialog, IDC_SET_RECORD, CB_SETCURSEL, RecordToClipboard(), 0);
        UseHotkeyFields(dialog);
        hotkeyError = false;
        ShowSettingsPage(dialog, settingsPage);
        SetFocus(GetDlgItem(dialog, IDC_SET_PAGE + settingsPage));
        return FALSE;
    }
    case WM_DPICHANGED: {
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(dialog, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                     suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        ApplySettingsFonts(dialog);
        LayoutSettings(dialog);
        return TRUE;
    }
    case WM_ERASEBKGND:
        PaintSettings(dialog, reinterpret_cast<HDC>(wParam));
        SetWindowLongPtrW(dialog, DWLP_MSGRESULT, TRUE);
        return TRUE;
    case WM_PRINTCLIENT:  // themed buttons and combo boxes ask for what is behind their corners
        PaintSettings(dialog, reinterpret_cast<HDC>(wParam));
        return TRUE;
    case WM_CTLCOLORSTATIC: {
        const auto dc = reinterpret_cast<HDC>(wParam);
        const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lParam));
        const bool label = id >= IDC_SET_LABEL;
        const bool onCard = label || id == IDC_SET_OCR_BACKDROP || id == IDC_SET_OCR_BACKDROP_VALUE;
        const bool note = id == IDC_HOTKEY_ERROR || (label && (id - IDC_SET_LABEL) % 2);
        SetTextColor(dc, id == IDC_HOTKEY_ERROR && hotkeyError ? RGB(196, 43, 28) : note ? noteColor : inkColor);
        SetBkColor(dc, onCard ? cardColor : pageColor);
        SetDCBrushColor(dc, onCard ? cardColor : pageColor);
        return reinterpret_cast<INT_PTR>(GetStockObject(DC_BRUSH));
    }
    case WM_CTLCOLORLISTBOX:  // the combo boxes' drop-down lists
        SetDCBrushColor(reinterpret_cast<HDC>(wParam), cardColor);
        return reinterpret_cast<INT_PTR>(GetStockObject(DC_BRUSH));
    case WM_HSCROLL: {
        const auto slider = reinterpret_cast<HWND>(lParam);
        if (!slider || slider != GetDlgItem(dialog, IDC_SET_OCR_BACKDROP)) return FALSE;
        const int percent = static_cast<int>(SendMessageW(slider, TBM_GETPOS, 0, 0));
        if (!SetOcrBackdropPercent(percent)) Notify(L"설정을 저장하지 못했습니다");
        SyncOcrBackdropSetting(dialog);
        return TRUE;
    }
    case WM_MEASUREITEM: {  // sent once on creation, before the fonts; ApplySettingsFonts sets the real heights
        auto& item = *reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        item.itemHeight = geometry::UiPixels(item.itemID == static_cast<UINT>(-1) ? 26 : 28, GetDpiForWindow(dialog));
        SetWindowLongPtrW(dialog, DWLP_MSGRESULT, TRUE);
        return TRUE;
    }
    case WM_DRAWITEM: {
        const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (item.CtlType != ODT_COMBOBOX) return FALSE;
        // The face is FieldProc's; a draw of it from outside WM_PAINT (keyboard selection) just asks for that paint.
        if ((item.itemState & ODS_COMBOBOXEDIT) || item.itemID == static_cast<UINT>(-1)) {
            InvalidateRect(item.hwndItem, nullptr, FALSE);
            return TRUE;
        }
        const UINT dpi = GetDpiForWindow(dialog);
        const auto px = [dpi](int value) { return geometry::UiPixels(value, dpi); };
        RECT row = item.rcItem;
        SetDCBrushColor(item.hDC, cardColor);
        FillRect(item.hDC, &row, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        const bool chosen = static_cast<int>(item.itemID) == SendMessageW(item.hwndItem, CB_GETCURSEL, 0, 0);
        RECT pill{row.left + px(4), row.top + px(2), row.right - px(4), row.bottom - px(2)};
        if (item.itemState & ODS_SELECTED) FillRounded(item.hDC, pill, px(6), chosen ? accentSoft : softColor, chosen ? accentSoft : softColor);
        else if (chosen) FillRounded(item.hDC, pill, px(6), accentSoft, accentSoft);
        if (chosen) FillRounded(item.hDC, {pill.left, pill.top + px(6), pill.left + px(3), pill.bottom - px(6)}, px(1), accentColor, accentColor);
        wchar_t text[64]{};
        SendMessageW(item.hwndItem, CB_GETLBTEXT, item.itemID, reinterpret_cast<LPARAM>(text));
        const auto old = SelectObject(item.hDC, textFont);
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, inkColor);
        RECT label{pill.left + px(10), pill.top, pill.right - px(8), pill.bottom};
        DrawTextW(item.hDC, text, -1, &label, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        SelectObject(item.hDC, old);
        return TRUE;
    }
    case WM_NOTIFY: {
        const auto& draw = *reinterpret_cast<const NMCUSTOMDRAW*>(lParam);
        const int id = static_cast<int>(draw.hdr.idFrom);
        if (draw.hdr.code != NM_CUSTOMDRAW || draw.dwDrawStage != CDDS_PREPAINT ||
            !(IsSwitch(id) || id == IDC_SET_COLOR || id == IDC_SET_UPDATE ||
              (id >= IDC_SET_PAGE && id < IDC_SET_PALETTE + static_cast<int>(palette.size())))) return FALSE;
        DrawSettingsButton(dialog, draw);
        SetWindowLongPtrW(dialog, DWLP_MSGRESULT, CDRF_SKIPDEFAULT);
        return TRUE;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wParam), code = HIWORD(wParam);
        // The repainted combo face shows the selection and the chevron's direction.
        if (IsCombo(id) && (code == CBN_DROPDOWN || code == CBN_CLOSEUP || code == CBN_SELCHANGE)) {
            InvalidateRect(reinterpret_cast<HWND>(lParam), nullptr, FALSE);
        }
        if (id >= IDC_SET_PAGE && id < IDC_SET_PAGE + static_cast<int>(pageNames.size())) {
            if (code == BN_CLICKED && id - IDC_SET_PAGE != settingsPage) ShowSettingsPage(dialog, id - IDC_SET_PAGE);
            return TRUE;
        }
        if (id >= IDC_SET_PALETTE && id < IDC_SET_PALETTE + static_cast<int>(palette.size())) {
            if (code == BN_CLICKED) SetAnnotationColor(palette[id - IDC_SET_PALETTE]);
            return TRUE;
        }
        if (IsHotkeyField(id)) {
            const auto chord = static_cast<WORD>(SendDlgItemMessageW(dialog, id, HKM_GETHOTKEY, 0, 0));
            if (code != EN_CHANGE || (!LOBYTE(chord) && HIBYTE(chord))) return TRUE;  // only modifiers held so far
            const wchar_t* error = SetCaptureHotkey(id - IDC_HOTKEY_FIRST, chord);
            hotkeyError = error != nullptr;
            SetDlgItemTextW(dialog, IDC_HOTKEY_ERROR, error ? error : hotkeyHint);
            return TRUE;
        }
        for (const auto& field : modifierFields) {
            if (id != field.id) continue;
            if (code != CBN_SELCHANGE) return TRUE;
            const auto selected = SendDlgItemMessageW(dialog, id, CB_GETCURSEL, 0, 0);
            if (selected < 0) return TRUE;
            const UINT key = textKeys[selected + TextKeyOffset(id)].first, previous = field.get();
            field.set(key);
            // Free the previous key before giving it to the conflicting tool.
            for (const auto& other : modifierFields) {
                if (other.id == id || other.get() != key) continue;
                other.set(previous);
                SendDlgItemMessageW(dialog, other.id, CB_SETCURSEL, TextKeyIndex(other.id, other.get()), 0);
            }
            return TRUE;
        }
        switch (id) {
        case IDC_SET_RECORD: {
            if (code != CBN_SELCHANGE) return TRUE;
            const DWORD value = SendDlgItemMessageW(dialog, IDC_SET_RECORD, CB_GETCURSEL, 0, 0) == 1;
            if (RegSetKeyValueW(HKEY_CURRENT_USER, installKey, recordClipboard, REG_DWORD, &value, sizeof(value)) != ERROR_SUCCESS) {
                Notify(L"설정을 저장하지 못했습니다");
                SendDlgItemMessageW(dialog, IDC_SET_RECORD, CB_SETCURSEL, RecordToClipboard(), 0);
            }
            return TRUE;
        }
        case IDC_SET_COLOR:
            ChooseAnnotationColor(dialog);
            SyncPalette(dialog);
            return TRUE;
        case IDC_SET_MASK:
            SetAutoMask(IsDlgButtonChecked(dialog, IDC_SET_MASK) == BST_CHECKED);
            return TRUE;
        case IDC_SET_AUTOSAVE:
            SetAutoSave(dialog, IsDlgButtonChecked(dialog, IDC_SET_AUTOSAVE) == BST_CHECKED);
            CheckDlgButton(dialog, IDC_SET_AUTOSAVE, AutoSaveEnabled());  // cancelling the folder picker leaves it off
            return TRUE;
        case IDC_SET_AUTOSTART:
            if (!SetAutoStart(IsDlgButtonChecked(dialog, IDC_SET_AUTOSTART) == BST_CHECKED)) Notify(L"설정을 저장하지 못했습니다");
            CheckDlgButton(dialog, IDC_SET_AUTOSTART, AutoStartEnabled());
            return TRUE;
        case IDC_SET_UPDATE:
            CheckUpdateNow();
            return TRUE;
        case IDOK:
        case IDCANCEL:
            EndDialog(dialog, 0);
            return TRUE;
        }
        return FALSE;
    }
    case WM_DESTROY:
        UseHotkeyFields(nullptr);
        for (HFONT* font : {&textFont, &noteFont, &titleFont, &iconFont, &chevronFont}) if (*font) DeleteObject(std::exchange(*font, nullptr));
        hotField = nullptr;
        settingCards.clear();
        return FALSE;
    }
    return FALSE;
}

void TrayMenu(POINT point) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    if (Recording()) {
        AppendMenuW(menu, MF_STRING, stopRecordCommand, L"녹화 중지");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    if (preview) {
        AppendMenuW(menu, MF_STRING, previewCommand, L"미리보기 열기");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(menu, MF_STRING, settingsCommand, L"환경설정…");
    AppendMenuW(menu, MF_STRING, helpCommand, L"도움말");
    const std::wstring update = pendingUpdate ? L"v" + pendingUpdate->version + L" 업데이트 설치"
                                              : L"업데이트 확인 (현재 v" APP_VERSION L")";
    AppendMenuW(menu, MF_STRING | (installing ? MF_GRAYED : 0), updateCommand, update.c_str());
    AppendMenuW(menu, MF_STRING, quitCommand, L"종료");
    SetForegroundWindow(host);
    const UINT command = TrackAppMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point, host);
    DestroyMenu(menu);
    PostMessageW(host, WM_NULL, 0, 0);
    if (command == quitCommand) {
        FinishRecording();
        DestroyWindow(host);
    } else if (command == stopRecordCommand) {
        FinishRecording();
    } else if (command == previewCommand) {
        if (preview) {
            ShowWindow(preview, IsIconic(preview) ? SW_RESTORE : SW_SHOW);
            SetForegroundWindow(preview);
        }
    } else if (command == settingsCommand) {
        DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_SETTINGS), host, SettingsProc, 0);
    } else if (command == helpCommand) {
        ShowHelp(host);
    } else if (command == updateCommand) {
        CheckUpdateNow();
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
            if (static_cast<Mode>(mode) == Mode::Record && Recording()) FinishRecording();
            else if (HIWORD(lParam) == 'S' && (LOWORD(lParam) & modifiers) == MOD_CONTROL && preview &&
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
        // Keep checking after a find: a later release replaces it, so an app several versions behind installs the latest.
        if (wParam == updateTimer) CheckAppUpdate();
        return 0;
    case updateChecked:
    case updateRequested: {
        std::unique_ptr<UpdateInfo> found(reinterpret_cast<UpdateInfo*>(lParam));
        checkingUpdate = false;
        if (message == updateChecked && updateOwner) {
            CheckAppUpdate(updateRequested);
            return 0;
        }
        const HWND owner = std::exchange(updateOwner, nullptr);
        if (found) {
            pendingUpdate = std::move(found);
            SetUpdateAvailable(true);
            if (owner) PromptUpdate(IsWindow(owner) ? owner : window);
        } else {
            if (wParam == 1) {
                pendingUpdate.reset();
                SetUpdateAvailable(false);
            }
            if (owner) Notify(wParam ? L"최신 버전입니다 (v" APP_VERSION L")" : L"업데이트를 확인하지 못했습니다", !wParam);
        }
        return 0;
    }
    case updateInstalled:
        if (wParam) DestroyWindow(window);  // the swap script waits for this exe to unlock
        else {
            installing = false;
            Notify(L"업데이트를 내려받지 못했습니다");
        }
        return 0;
    case recordingEnded:
        FinishRecording();
        return 0;
    case WM_DESTROY: {
        CloseSelector();
        if (Recording()) DeleteFileW(StopRecording().c_str());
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

// Re-reads version.json first: a release found earlier may already be superseded.
void StartUpdate(HWND owner) {
    if (installing || updateOwner) return;
    updateOwner = owner;
    CheckAppUpdate(updateRequested);
}

void PromptUpdate(HWND owner) {
    if (!pendingUpdate || installing) return;
    const auto update = *pendingUpdate;
    std::wstring prompt = L"v" + update.version + L" 업데이트가 있습니다. (현재 v" APP_VERSION L")\n\n";
    if (!update.notes.empty()) prompt += update.notes + L"\n\n";
    prompt += L"지금 설치하고 다시 시작할까요? 열린 캡처는 닫힙니다.";
    if (MessageBoxW(owner, prompt.c_str(), appName, MB_YESNO | MB_ICONINFORMATION | MB_TOPMOST) != IDYES) return;
    installing = true;
    Notify(L"업데이트를 내려받습니다", false);
    InstallUpdate(update, host, updateInstalled);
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
    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_HOTKEY_CLASS | ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);
    LoadAppFont(module);
    taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (RegisterAppClass(hostClass, HostProc, IDC_ARROW) &&
        RegisterAppClass(selectorClass, SelectorProc, IDC_CROSS) &&
        RegisterAppClass(frozenClass, FrozenProc, IDC_CROSS) &&
        RegisterPreview(instance) && RegisterToast(instance)) {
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

    if (!RegisterCaptureHotkeys(host)) Notify(L"일부 단축키가 사용 중입니다. 환경설정에서 바꾸세요");
    if (!RegisterStartup()) Notify(L"자동 시작을 등록하지 못했습니다");
    if (wcsstr(GetCommandLineW(), L"--updated")) Notify(L"v" APP_VERSION L"로 업데이트했습니다", false);
    if (wcsstr(GetCommandLineW(), L"--update-failed")) Notify(L"업데이트를 설치하지 못했습니다");
    CheckAppUpdate();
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
