#include "preview.h"
#include "hotkeys.h"
#include "drag_outline.h"
#include "geometry.h"
#include "ui_graphics.h"
#include "resource.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <dwmapi.h>
#include <future>
#include <shellapi.h>
#include <windowsx.h>

namespace {
using geometry::DragBounds;
constexpr wchar_t appName[] = L"Devez Capture";
constexpr wchar_t hostClass[] = L"DevezCapture.Host";
constexpr wchar_t selectorClass[] = L"DevezCapture.Selector";
constexpr UINT trayMessage = WM_APP + 1;
constexpr UINT windowReady = WM_APP + 2;
constexpr UINT quitCommand = 4;
constexpr UINT settingsCommand = 5;
constexpr UINT helpCommand = 6;
constexpr UINT colorCommand = 7;
constexpr UINT previewCommand = 8;
constexpr UINT maskCommand = 10;
constexpr UINT textCommand = 11;  // 11, 12, 13: textKeys order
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
POINT windowAnchor;
bool dragging;
bool paintSelection;
bool previewWasVisible;
std::future<std::unique_ptr<Image>> windowImage;
std::unique_ptr<Image> backdrop;  // screen before the window selector, for a contrasting highlight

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

void CloakPreview(BOOL cloak) {
    if (preview) DwmSetWindowAttribute(preview, DWMWA_CLOAK, &cloak, sizeof(cloak));
}

void RestorePreview() {
    CloakPreview(FALSE);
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
    } else CloakPreview(FALSE);
}

void CloseSelector() {
    HWND window = selector;
    selector = nullptr;
    dragging = false;
    paintSelection = false;
    outline = {};
    backdrop.reset();
    selectionGuide.Clear();
    selectionShade.Clear();
    if (window) DestroyWindow(window);
}

struct WindowJob {
    HWND target;
    HWND receiver;
    std::promise<std::unique_ptr<Image>> result;
};

DWORD WINAPI CaptureWindowTask(void* parameter) {
    std::unique_ptr<WindowJob> job(static_cast<WindowJob*>(parameter));
    job->result.set_value(CaptureWindow(job->target));
    PostMessageW(job->receiver, windowReady, 0, 0);
    return 0;
}

struct WindowTarget {
    POINT point;
    HWND window{};
    RECT bounds{};
    bool part{};  // bounds is a control inside window, captured from the screen
};

BOOL CALLBACK FindTarget(HWND window, LPARAM parameter) {
    auto& target = *reinterpret_cast<WindowTarget*>(parameter);
    if (window == selector || window == GetShellWindow() || window == GetDesktopWindow() ||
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

void CaptureAt(HWND target, POINT point) {
    if (!target) {
        ShowResult({}, point);
        return;
    }

    auto* job = new WindowJob{target, host, {}};
    windowAnchor = point;
    windowImage = job->result.get_future();
    if (!QueueUserWorkItem(CaptureWindowTask, job, WT_EXECUTELONGFUNCTION)) {
        windowImage = {};
        delete job;
        ShowResult({}, point);
    }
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
        if (selectionMode == Mode::Window) {
            const auto target = TargetAt(screen);
            CloseSelector();
            if (target.part) {
                DwmFlush();
                ShowResult(CaptureDesktop(target.bounds), screen);
            } else {
                CaptureAt(target.window, screen);
            }
        } else if (dragging) {
            const auto bounds = geometry::DesktopSelection(selectionDesktop, dragStart, local);
            CloseSelector();
            if (!IsRectEmpty(&bounds)) {
                DwmFlush();
                ShowResult(CaptureDesktop(bounds), screen);
            } else {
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
            CloseSelector();
            RestorePreview();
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
    windowImage = {};
    const bool hadVisibleWindow = selector || (preview && IsWindowVisible(preview));
    // A preview hidden with X must stay hidden when this capture is cancelled.
    if (!selector) previewWasVisible = preview && IsWindowVisible(preview);
    CloseSelector();
    // Cloak instead of hiding: hiding the active preview hands activation to the window below and raises it.
    CloakPreview(TRUE);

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
    if (mode == Mode::Window) {
        if (hadVisibleWindow) DwmFlush();
        backdrop = CaptureDesktop(desktop);
    }
    selector = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED,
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
    ShowWindow(selector, SW_SHOW);
    SetForegroundWindow(selector);
    if (mode == Mode::Window) {
        POINT cursor{};
        if (GetCursorPos(&cursor)) HighlightWindow(cursor);
    }
}

INT_PTR CALLBACK HelpProc(HWND dialog, UINT message, WPARAM wParam, LPARAM) {
    if (message == WM_INITDIALOG) {
        std::wstring textKey = L"Alt";
        for (const auto& [key, name] : textKeys) if (key == TextKey()) textKey = name;
        std::wstring help = L"■ 캡처\r\n";
        for (int mode = 1; mode <= static_cast<int>(Mode::Window); ++mode) {
            auto label = CaptureMenuLabel(mode);
            if (const auto tab = label.find(L'\t'); tab != std::wstring::npos) label.replace(tab, 1, L": ");
            help += L"  • " + label + L"\r\n";
        }
        help += L"  • 영역: 드래그해서 범위를 고릅니다.\r\n"
                L"  • 창: 강조된 창을 클릭합니다.\r\n"
                L"  • Esc: 선택을 취소합니다.\r\n"
                L"\r\n■ 주석 그리기\r\n"
                L"  • 왼쪽 드래그: 사각형\r\n"
                L"  • 오른쪽 클릭 또는 드래그: 텍스트\r\n"
                L"  • " + textKey + L" + 왼쪽 클릭: 번호 스탬프 (캡처마다 1부터, 다른 주석 위에도 찍힘)\r\n"
                L"  • 주석 색은 사각형·스탬프·글자에 함께 적용됩니다.\r\n"
                L"\r\n■ 텍스트 입력\r\n"
                L"  • Enter: 적용    Shift+Enter: 줄바꿈    Esc: 취소\r\n"
                L"  • 상자는 입력에 맞게 커지고, 적용하면 글자에 맞게 줄어듭니다.\r\n"
                L"  • 입력 중 Ctrl+Z/A/C/X/V는 글자에 적용됩니다.\r\n"
                L"\r\n■ 주석 선택과 수정\r\n"
                L"  • 클릭: 선택 (사각형은 안쪽 어디든)\r\n"
                L"  • 테두리 끌기: 이동    Delete: 삭제    Enter: 선택한 텍스트 수정\r\n"
                L"  • 흰 핸들 8개 끌기: 크기 변경    텍스트 더블클릭: 수정\r\n"
                L"  • 휠: 테두리 두께·글자 크기·스탬프 크기 (그리는 중에도 가능)\r\n"
                L"  • Esc: 선택 해제, 선택이 없으면 창 닫기\r\n"
                L"  • Ctrl+Z: 되돌리기 (연속한 휠 조절은 한 번에)\r\n"
                L"\r\n■ 화면 보기\r\n"
                L"  • Ctrl+휠: 마우스 위치 기준 확대(최대 8배)·축소(최대 1/8)\r\n"
                L"  • 창에 맞는 크기를 지나면 그 크기에서 한 번 멈춥니다.\r\n"
                L"  • 확대 중 휠 버튼을 누른 채 끌기: 화면 이동\r\n"
                L"\r\n■ 복사와 저장\r\n"
                L"  • Ctrl+C: 주석을 포함한 원본 크기 이미지 복사 (창은 열린 채로)\r\n"
                L"  • 주석이 바뀔 때마다 자동으로 복사됩니다. 자동 복사는 Win+V 기록에 남지 않습니다.\r\n"
                L"  • Ctrl+S: 입력 중인 글자까지 포함해 원본 크기 PNG로 저장\r\n"
                L"\r\n■ 개인정보 자동 가림\r\n"
                L"  • 캡처 후 OCR로 주민·외국인등록번호, 전화번호, 이메일, 카드·여권·운전면허번호를 찾아 검게 가립니다.\r\n"
                L"  • 가림이 끝나기 전 Ctrl+C·Ctrl+S는 가린 뒤에 실행됩니다.\r\n"
                L"  • 잘못 가린 곳은 Ctrl+Z나 삭제로 되돌립니다.\r\n"
                L"  • 작은 글자(약 9px 미만)는 놓칠 수 있고, Windows OCR 언어가 없으면 제목줄에 실패를 알립니다.\r\n"
                L"  • 트레이에서 켜고 끄며(기본 켜짐), 다음 캡처부터 적용됩니다.\r\n"
                L"\r\n■ 설정 바꾸기\r\n"
                L"  • 트레이: 주석 색상, 스탬프 키, 개인정보 자동 가림, 단축키 설정, 도움말, 종료\r\n"
                L"  • 창 위치·크기, 도구 크기, 색, 스탬프 키는 다음 실행에도 유지됩니다.\r\n"
                L"  • Windows 로그인 때 자동으로 시작하며, Windows 시작 앱 설정에서 끌 수 있습니다.";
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

void TrayMenu(WPARAM point) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    if (preview) {
        AppendMenuW(menu, MF_STRING, previewCommand, L"미리보기 열기");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(menu, MF_STRING, colorCommand, L"주석 색상…");
    if (HMENU keyMenu = CreatePopupMenu()) {
        for (UINT i = 0; i < textKeys.size(); ++i) {
            AppendMenuW(keyMenu, MF_STRING | (TextKey() == textKeys[i].first ? MF_CHECKED : MF_UNCHECKED),
                        textCommand + i, textKeys[i].second);
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(keyMenu), L"스탬프 키");
    }
    AppendMenuW(menu, MF_STRING | (AutoMaskEnabled() ? MF_CHECKED : MF_UNCHECKED), maskCommand, L"개인정보 자동 가림");
    AppendMenuW(menu, MF_STRING, settingsCommand, L"단축키 설정…");
    AppendMenuW(menu, MF_STRING, helpCommand, L"도움말");
    AppendMenuW(menu, MF_STRING, quitCommand, L"종료");
    SetForegroundWindow(host);
    const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                        GET_X_LPARAM(point), GET_Y_LPARAM(point), 0, host, nullptr);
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
    } else if (command >= textCommand && command < textCommand + textKeys.size()) {
        SetTextKey(textKeys[command - textCommand].first);
    } else if (command == colorCommand) {
        ChooseAnnotationColor(host);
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
        if (selector) return 0;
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
            LOWORD(lParam) == NIN_KEYSELECT) TrayMenu(wParam);
        return 0;
    case windowReady:
        if (windowImage.valid() && windowImage.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            ShowResult(windowImage.get(), windowAnchor);
        }
        return 0;
    case WM_DISPLAYCHANGE:
        if (selector) {
            CloseSelector();
            RestorePreview();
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

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    ReleaseAppFont();
    CloseHandle(singleton);
    return static_cast<int>(message.wParam);
}
