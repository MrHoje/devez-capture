#include "preview.h"
#include "hotkeys.h"
#include "drag_outline.h"
#include "geometry.h"
#include "ui_graphics.h"
#include "resource.h"

#include <algorithm>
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
POINT dragStart;
POINT windowAnchor;
bool dragging;
bool paintSelection;
std::future<std::unique_ptr<Image>> windowImage;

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

void RestorePreview() {
    if (preview) ShowWindow(preview, SW_SHOWNOACTIVATE);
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
    }
}

void CloseSelector() {
    HWND window = selector;
    selector = nullptr;
    dragging = false;
    paintSelection = false;
    outline = {};
    selectionGuide.Clear();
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

WindowTarget TargetAt(POINT point) {
    WindowTarget target{point};
    EnumWindows(FindTarget, reinterpret_cast<LPARAM>(&target));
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

void ShowSelection(HWND window, RECT next) {
    RECT client{};
    GetClientRect(window, &client);
    IntersectRect(&next, &next, &client);
    if (EqualRect(&outline, &next)) return;
    const bool area = selectionMode == Mode::Area;
    if (!paintSelection && ((area && !SetWindowCutout(window, client, next)) ||
        !selectionGuide.Move(window, next, area ? selectionStroke : highlightStroke,
                             area ? DragGuide::Selection : DragGuide::Window))) {
        selectionGuide.Clear();
        paintSelection = true;
        if (area) SetWindowRgn(window, nullptr, TRUE);
    }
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
            const auto target = TargetAt(screen).window;
            CloseSelector();
            CaptureAt(target, screen);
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
    CloseSelector();
    if (preview) ShowWindow(preview, SW_HIDE);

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
    ShowWindow(selector, SW_SHOW);
    SetForegroundWindow(selector);
    if (mode == Mode::Window) {
        POINT cursor{};
        if (GetCursorPos(&cursor)) HighlightWindow(cursor);
    }
}

INT_PTR CALLBACK HelpProc(HWND dialog, UINT message, WPARAM wParam, LPARAM) {
    if (message == WM_INITDIALOG) {
        std::wstring help = L"캡처 단축키\r\n";
        for (int mode = 1; mode <= static_cast<int>(Mode::Window); ++mode) {
            help += CaptureMenuLabel(mode) + L"\r\n";
        }
        help += L"\r\n영역 캡처는 드래그하고, 창 캡처는 강조된 창을 클릭합니다. Esc로 선택을 취소합니다.\r\n"
                L"\r\n미리보기 편집\r\n"
                L"왼쪽 클릭은 번호 스탬프, 왼쪽 드래그는 사각형입니다. 오른쪽 클릭이나 드래그는 텍스트입니다.\r\n"
                L"주석에 마우스를 올리면 오른쪽 위는 삭제, 오른쪽 아래는 크기 변경, 왼쪽 아래는 이동입니다. "
                L"텍스트의 왼쪽 위 버튼으로 내용을 수정합니다.\r\n"
                L"휠은 가리키는 주석의 테두리 두께, 글자 크기 또는 스탬프 크기를 바꿉니다.\r\n"
                L"텍스트는 Enter로 적용, Shift+Enter로 줄바꿈, Esc로 취소합니다.\r\n"
                L"텍스트 상자는 입력에 맞게 늘어나고 적용하면 글자에 맞게 줄어듭니다.\r\n"
                L"Ctrl+Z로 주석 변경을 되돌립니다. 텍스트 입력 중에는 Ctrl+Z/A/C/X/V가 텍스트에 적용됩니다.\r\n"
                L"Ctrl+C는 주석이 포함된 이미지를 복사하고 창을 닫은 뒤 Windows 알림을 띄웁니다.\r\n"
                L"Ctrl+S는 편집 내용을 포함한 원본 크기의 PNG를 저장합니다.\r\n"
                L"미리보기 위치와 크기, 도구 크기는 다음 실행에도 기억합니다.\r\n"
                L"\r\n트레이의 단축키 설정에서 캡처 단축키를 변경하고, 종료 메뉴에서 앱을 닫습니다.";
        SetDlgItemTextW(dialog, IDC_HELP_TEXT, help.c_str());
        SendDlgItemMessageW(dialog, IDC_HELP_TEXT, EM_SETSEL, 0, 0);
        return TRUE;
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
    for (int mode = static_cast<int>(Mode::Screen); mode <= static_cast<int>(Mode::Window); ++mode) {
        AppendMenuW(menu, MF_STRING, mode, CaptureMenuLabel(mode).c_str());
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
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
    } else if (command == settingsCommand) {
        ShowHotkeySettings(host, instance);
    } else if (command == helpCommand) {
        DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_HELP), host, HelpProc, 0);
    } else if (command) {
        if (command == static_cast<UINT>(Mode::Screen)) DwmFlush();
        BeginCapture(static_cast<Mode>(command));
    }
}

LRESULT CALLBACK HostProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (taskbarCreated && message == taskbarCreated) {
        AddTrayIcon();
        return 0;
    }
    switch (message) {
    case WM_HOTKEY:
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

void NotifyPreviewCopied() {
    Notify(L"편집된 미리보기 복사됨", NIIF_INFO | NIIF_NOSOUND);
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
