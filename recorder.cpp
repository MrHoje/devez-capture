#include "recorder.h"
#include "capture.h"
#include "drag_outline.h"
#include "geometry.h"
#include "ui_graphics.h"

#include <algorithm>
#include <dwmapi.h>
#include <future>
#include <thread>
#include <utility>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT32 framesPerSecond = 30;
constexpr LONGLONG frameTicks = 10'000'000 / framesPerSecond;  // Media Foundation time is in 100 ns units
constexpr LONG frameStroke = 2;
constexpr wchar_t frameClass[] = L"DevezCapture.RecordFrame";
constexpr wchar_t stopClass[] = L"DevezCapture.RecordStop";
constexpr int clockWidth = 88, stopWidth = 96, stopHeight = 36;  // at 96 DPI
constexpr COLORREF stopRed = RGB(229, 41, 47);  // fixed, not the annotation color, so it always reads as stop

std::thread worker;
HANDLE stopEvent;
HWND frame;
HWND stopButton;
COLORREF recordColor;  // the annotation color when recording started
ULONGLONG startTick;
HWND notifyWindow;
UINT endedMessage;
std::wstring path;
bool written;  // set by the worker before it ends, read after join

HRESULT VideoType(const GUID& subtype, SIZE size, ComPtr<IMFMediaType>& type) {
    HRESULT hr = MFCreateMediaType(&type);
    if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_SUBTYPE, subtype);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, size.cx, size.cy);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, framesPerSecond, 1);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    return hr;
}

ComPtr<IMFSinkWriter> OpenWriter(SIZE size, DWORD& stream) {
    ComPtr<IMFAttributes> options;
    ComPtr<IMFSinkWriter> writer;
    ComPtr<IMFMediaType> output, input;
    HRESULT hr = MFCreateAttributes(&options, 1);
    if (SUCCEEDED(hr)) hr = options->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (SUCCEEDED(hr)) hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, options.Get(), &writer);
    if (SUCCEEDED(hr)) hr = VideoType(MFVideoFormat_H264, size, output);
    // About 4 bits per pixel each second keeps small text sharp: ~8 Mbps at 1080p.
    if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_AVG_BITRATE,
                                              static_cast<UINT32>(std::min<LONGLONG>(LONGLONG{size.cx} * size.cy * 4, 40'000'000)));
    if (SUCCEEDED(hr)) hr = writer->AddStream(output.Get(), &stream);
    if (SUCCEEDED(hr)) hr = VideoType(MFVideoFormat_RGB32, size, input);
    // Positive stride: the DIB is top-down, while RGB32 defaults to bottom-up.
    if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(size.cx * 4));
    if (SUCCEEDED(hr)) hr = writer->SetInputMediaType(stream, input.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = writer->BeginWriting();
    return SUCCEEDED(hr) ? writer : nullptr;
}

void DrawCursor(HDC dc, POINT origin) {
    CURSORINFO cursor{sizeof(cursor)};
    ICONINFO icon{};
    if (!GetCursorInfo(&cursor) || !(cursor.flags & CURSOR_SHOWING) || !GetIconInfo(cursor.hCursor, &icon)) return;
    DrawIconEx(dc, cursor.ptScreenPos.x - origin.x - static_cast<int>(icon.xHotspot),
               cursor.ptScreenPos.y - origin.y - static_cast<int>(icon.yHotspot), cursor.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    if (icon.hbmMask) DeleteObject(icon.hbmMask);
    if (icon.hbmColor) DeleteObject(icon.hbmColor);
}

// Feeds the screen at origin to writer every frame until stopEvent is set; false when encoding fails first.
bool Record(IMFSinkWriter* writer, DWORD stream, POINT origin, const Image& image, int& frames) {
    const SIZE size{image.info.bmiHeader.biWidth, -image.info.bmiHeader.biHeight};
    const DWORD bytes = static_cast<DWORD>(size.cx) * size.cy * 4;
    HDC screen = GetDC(nullptr);
    HDC dc = screen ? CreateCompatibleDC(screen) : nullptr;
    const auto original = dc ? SelectObject(dc, image.bitmap) : nullptr;
    LARGE_INTEGER frequency{}, start{}, now{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    bool ok = original != nullptr, stopped = false;
    while (ok && !stopped) {
        QueryPerformanceCounter(&now);
        const LONGLONG time = (now.QuadPart - start.QuadPart) * 10'000'000 / frequency.QuadPart;
        // A failed copy (lock screen, UAC prompt) repeats the last frame. CAPTUREBLT is left out: on a timer it makes the cursor flicker.
        BitBlt(dc, 0, 0, size.cx, size.cy, screen, origin.x, origin.y, SRCCOPY);
        DrawCursor(dc, origin);
        GdiFlush();
        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMFSample> sample;
        BYTE* target{};
        ok = SUCCEEDED(MFCreateMemoryBuffer(bytes, &buffer)) && SUCCEEDED(buffer->Lock(&target, nullptr, nullptr));
        if (ok) {
            memcpy(target, image.pixels, bytes);
            buffer->Unlock();
            ok = SUCCEEDED(buffer->SetCurrentLength(bytes)) && SUCCEEDED(MFCreateSample(&sample)) &&
                 SUCCEEDED(sample->AddBuffer(buffer.Get())) && SUCCEEDED(sample->SetSampleTime(time)) &&
                 SUCCEEDED(sample->SetSampleDuration(frameTicks)) && SUCCEEDED(writer->WriteSample(stream, sample.Get()));
        }
        if (ok) ++frames;
        QueryPerformanceCounter(&now);
        const LONGLONG elapsed = (now.QuadPart - start.QuadPart) * 10'000'000 / frequency.QuadPart;
        const LONGLONG wait = std::max<LONGLONG>(0, (time + frameTicks - elapsed) / 10'000);
        stopped = WaitForSingleObject(stopEvent, static_cast<DWORD>(wait)) == WAIT_OBJECT_0;
    }
    if (original) SelectObject(dc, original);
    if (dc) DeleteDC(dc);
    if (screen) ReleaseDC(nullptr, screen);
    return stopped;
}

void Run(POINT origin, SIZE size, std::promise<bool> ready, HWND notify, UINT ended) {
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    const bool media = com && SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    bool failed = false;
    {
        Image image(size);
        DWORD stream = 0;
        const auto writer = media && image.bitmap ? OpenWriter(size, stream) : nullptr;
        ready.set_value(writer != nullptr);
        if (writer) {
            int frames = 0;
            failed = !Record(writer.Get(), stream, origin, image, frames);
            written = frames > 0 && SUCCEEDED(writer->Finalize());
        }
    }
    if (media) MFShutdown();
    if (com) CoUninitialize();
    if (failed) PostMessageW(notify, ended, 0, 0);
}

// Dark bar: blinking red dot and elapsed time on the left, a red pill button on the right. Only the button part stops.
LRESULT CALLBACK StopProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    static bool hot;  // the pointer is over the button part
    const UINT dpi = GetDpiForWindow(window);
    const int clock = geometry::UiPixels(clockWidth, dpi);
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC screen = BeginPaint(window, &paint);
        RECT client{};
        GetClientRect(window, &client);
        // Drawn off screen first so the twice-a-second redraw does not flicker.
        HDC dc = CreateCompatibleDC(screen);
        HBITMAP bitmap = CreateCompatibleBitmap(screen, client.right, client.bottom);
        const auto oldBitmap = SelectObject(dc, bitmap);
        SetDCBrushColor(dc, RGB(32, 33, 36));
        FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        const int left = geometry::UiPixels(14, dpi), dot = geometry::UiPixels(8, dpi);
        const RECT dotBounds{left, (client.bottom - dot) / 2, left + dot, (client.bottom + dot) / 2};
        if (!startTick || (GetTickCount64() - startTick) / 500 % 2 == 0) FillRounded(dc, dotBounds, dot / 2, stopRed, stopRed);
        const int margin = geometry::UiPixels(4, dpi);
        const RECT button{clock, margin, client.right - margin, client.bottom - margin};
        const COLORREF fill = hot ? RGB(240, 68, 74) : stopRed;
        FillRounded(dc, button, (button.bottom - button.top) / 2, fill, fill);
        const int square = geometry::UiPixels(9, dpi), squareLeft = clock + geometry::UiPixels(12, dpi);
        const RECT icon{squareLeft, (client.bottom - square) / 2, squareLeft + square, (client.bottom - square) / 2 + square};
        SetDCBrushColor(dc, RGB(255, 255, 255));
        FillRect(dc, &icon, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        if (HFONT font = AppFont(geometry::UiPixels(13, dpi), CLEARTYPE_QUALITY)) {
            const auto old = SelectObject(dc, font);
            SetBkMode(dc, TRANSPARENT);
            const ULONGLONG seconds = (GetTickCount64() - startTick) / 1000;
            wchar_t time[24] = L"준비 중";
            if (startTick && seconds >= 3600) swprintf_s(time, L"%llu:%02llu:%02llu", seconds / 3600, seconds / 60 % 60, seconds % 60);
            else if (startTick) swprintf_s(time, L"%02llu:%02llu", seconds / 60, seconds % 60);
            RECT clockText{dotBounds.right + geometry::UiPixels(8, dpi), 0, clock, client.bottom};
            SetTextColor(dc, RGB(242, 243, 245));
            DrawTextW(dc, time, -1, &clockText, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            RECT label{icon.right + geometry::UiPixels(7, dpi), 0, button.right, client.bottom};
            SetTextColor(dc, RGB(255, 255, 255));
            DrawTextW(dc, L"녹화 중지", -1, &label, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            SelectObject(dc, old);
            DeleteObject(font);
        }
        BitBlt(screen, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldBitmap);
        DeleteObject(bitmap);
        DeleteDC(dc);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_TIMER:
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        const bool over = GET_X_LPARAM(lParam) >= clock;
        if (over != hot) {
            hot = over;
            InvalidateRect(window, nullptr, FALSE);
        }
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
        TrackMouseEvent(&track);
        return 0;
    }
    case WM_MOUSELEAVE:
        hot = false;
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case WM_SETCURSOR: {
        POINT point{};
        GetCursorPos(&point);
        ScreenToClient(window, &point);
        SetCursor(LoadCursorW(nullptr, point.x >= clock ? IDC_HAND : IDC_ARROW));
        return TRUE;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;  // the recorded app keeps focus
    case WM_LBUTTONUP:
        if (GET_X_LPARAM(lParam) >= clock) PostMessageW(notifyWindow, endedMessage, 0, 0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

HWND ShowStopButton(RECT box) {
    static const bool registered = [] {
        WNDCLASSW type{};
        type.lpfnWndProc = StopProc;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = stopClass;
        return RegisterClassW(&type) != 0;
    }();
    MONITORINFO monitor{sizeof(monitor)};
    if (!registered || !GetMonitorInfoW(MonitorFromRect(&box, MONITOR_DEFAULTTONEAREST), &monitor)) return nullptr;
    // Created on the box's monitor first so GetDpiForWindow sizes it for that monitor.
    HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, stopClass, L"녹화 중지", WS_POPUP,
                                  monitor.rcWork.left, monitor.rcWork.top, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return nullptr;
    const UINT dpi = GetDpiForWindow(window);
    const SIZE size{geometry::UiPixels(clockWidth + stopWidth, dpi), geometry::UiPixels(stopHeight, dpi)};
    const RECT bounds = geometry::StopButtonBounds(box, monitor.rcWork, size, frameStroke + geometry::UiPixels(6, dpi));
    // Left out of the video, even when a full-screen box leaves no room outside it.
    SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE);
    const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(window, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    SetWindowPos(window, HWND_TOPMOST, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetTimer(window, 1, 500, nullptr);  // redraws the elapsed time
    return window;
}

LRESULT CALLBACK FrameProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_ERASEBKGND) {
        RECT client{};
        GetClientRect(window, &client);
        const auto dc = reinterpret_cast<HDC>(wParam);
        SetDCBrushColor(dc, recordColor);
        FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        return 1;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

// Click-through ring in the annotation color just outside bounds, so it never shows in the video.
HWND ShowFrame(RECT bounds) {
    static const bool registered = [] {
        WNDCLASSW type{};
        type.lpfnWndProc = FrameProc;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = frameClass;
        return RegisterClassW(&type) != 0;
    }();
    if (!registered) return nullptr;
    InflateRect(&bounds, frameStroke, frameStroke);
    const RECT local{0, 0, bounds.right - bounds.left, bounds.bottom - bounds.top};
    HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                  frameClass, nullptr, WS_POPUP, bounds.left, bounds.top, local.right, local.bottom,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return nullptr;
    RECT hole = local;
    InflateRect(&hole, -frameStroke, -frameStroke);
    SetLayeredWindowAttributes(window, 0, 255, LWA_ALPHA);
    SetWindowCutout(window, local, hole);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    return window;
}

std::wstring VideoName() {
    SYSTEMTIME now{};
    wchar_t name[45]{};
    GetLocalTime(&now);
    swprintf_s(name, L"DevezCapture-%04d%02d%02d-%02d%02d%02d.mp4", now.wYear, now.wMonth, now.wDay,
               now.wHour, now.wMinute, now.wSecond);
    return name;
}
}

bool StartRecording(RECT bounds, COLORREF color, HWND notify, UINT ended) {
    if (Recording()) return false;
    const SIZE size{(bounds.right - bounds.left) & ~1L, (bounds.bottom - bounds.top) & ~1L};  // H.264 needs even sizes
    if (size.cx < 2 || size.cy < 2) return false;
    // Frame and button go up first and paint now: loading Media Foundation and the encoder below blocks this thread.
    const RECT box{bounds.left, bounds.top, bounds.left + size.cx, bounds.top + size.cy};
    recordColor = color;
    notifyWindow = notify;
    endedMessage = ended;
    startTick = 0;  // the button reads "준비 중" until the encoder is ready
    frame = ShowFrame(box);
    stopButton = ShowStopButton(box);
    if (frame) UpdateWindow(frame);
    if (stopButton) UpdateWindow(stopButton);
    const bool started = [&] {
        // Windows N editions lack Media Foundation, and a delay-loaded call into it would crash.
        if (!LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) return false;
        wchar_t folder[MAX_PATH]{}, file[MAX_PATH]{};
        if (!GetTempPathW(MAX_PATH, folder) || !GetTempFileNameW(folder, L"dvz", 0, file)) return false;
        DeleteFileW(file);
        path = std::wstring(file) + L".mp4";  // the sink writer picks the container from the extension
        written = false;
        stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stopEvent) return false;
        std::promise<bool> ready;
        auto opened = ready.get_future();
        worker = std::thread(Run, POINT{bounds.left, bounds.top}, size, std::move(ready), notify, ended);
        if (opened.get()) return true;
        worker.join();
        CloseHandle(std::exchange(stopEvent, nullptr));
        DeleteFileW(path.c_str());
        return false;
    }();
    if (!started) {
        if (frame) DestroyWindow(std::exchange(frame, nullptr));
        if (stopButton) DestroyWindow(std::exchange(stopButton, nullptr));
        return false;
    }
    startTick = GetTickCount64();
    if (stopButton) InvalidateRect(stopButton, nullptr, FALSE);    return true;
}

bool Recording() { return worker.joinable(); }

std::wstring StopRecording() {
    if (!worker.joinable()) return {};
    SetEvent(stopEvent);
    worker.join();
    CloseHandle(std::exchange(stopEvent, nullptr));
    if (frame) DestroyWindow(std::exchange(frame, nullptr));
    if (stopButton) DestroyWindow(std::exchange(stopButton, nullptr));
    if (written) return path;
    DeleteFileW(path.c_str());
    return {};
}

HRESULT SaveVideoAs(HWND owner, const std::wstring& recorded) {
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(apartment)) return apartment;
    const HRESULT result = [&]() -> HRESULT {
        ComPtr<IFileSaveDialog> dialog;
        HRESULT status = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.GetAddressOf()));
        if (FAILED(status)) return status;
        const COMDLG_FILTERSPEC mp4{L"MP4 동영상 (*.mp4)", L"*.mp4"};
        FILEOPENDIALOGOPTIONS options{};
        if (FAILED(status = dialog->GetOptions(&options)) ||
            FAILED(status = dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_STRICTFILETYPES | FOS_OVERWRITEPROMPT)) ||
            FAILED(status = dialog->SetFileTypes(1, &mp4)) ||
            FAILED(status = dialog->SetDefaultExtension(L"mp4"))) return status;
        if (FAILED(status = dialog->SetFileName(VideoName().c_str())) || FAILED(status = dialog->Show(owner))) return status;
        ComPtr<IShellItem> item;
        PWSTR target{};
        if (FAILED(status = dialog->GetResult(&item)) || FAILED(status = item->GetDisplayName(SIGDN_FILESYSPATH, &target))) return status;
        const bool moved = MoveFileExW(recorded.c_str(), target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH);
        CoTaskMemFree(target);
        return moved ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }();
    CoUninitialize();
    // A failed move keeps the temp file so the caller can point to it.
    if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED)) DeleteFileW(recorded.c_str());
    return result;
}

bool CopyVideoToClipboard(HWND owner, std::wstring& video) {
    wchar_t temp[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, temp)) return false;
    const std::wstring folder = std::wstring(temp) + L"DevezCapture\\";
    CreateDirectoryW(folder.c_str(), nullptr);
    // Only the newest clip is kept; the clipboard no longer points at the older ones.
    WIN32_FIND_DATAW found{};
    if (HANDLE find = FindFirstFileW((folder + L"*.mp4").c_str(), &found); find != INVALID_HANDLE_VALUE) {
        do DeleteFileW((folder + found.cFileName).c_str());
        while (FindNextFileW(find, &found));
        FindClose(find);
    }
    // Pasted files keep their name, so the clip gets the same dated name a saved one would.
    const std::wstring target = folder + VideoName();
    if (!MoveFileExW(video.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) return false;
    video = target;
    // DROPFILES, then the path, then the double null that ends the file list.
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + (target.size() + 2) * sizeof(wchar_t));
    auto* drop = memory ? static_cast<DROPFILES*>(GlobalLock(memory)) : nullptr;
    if (!drop) {
        if (memory) GlobalFree(memory);
        return false;
    }
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    memcpy(drop + 1, target.c_str(), target.size() * sizeof(wchar_t));
    GlobalUnlock(memory);
    bool copied = false;
    if (OpenClipboard(owner)) {
        copied = EmptyClipboard() && SetClipboardData(CF_HDROP, memory);
        CloseClipboard();
    }
    if (!copied) GlobalFree(memory);
    return copied;
}
