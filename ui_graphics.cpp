#include "ui_graphics.h"
#include "capture.h"
#include "resource.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <string>
#include <objidl.h>
#include <gdiplus.h>
#include <shobjidl.h>
#include <wrl/client.h>

namespace {
using namespace Gdiplus;
const void* fontBytes;
DWORD fontSize;
HANDLE privateFont;
ULONG_PTR graphicsToken;
std::unique_ptr<PrivateFontCollection> fonts;
std::unique_ptr<FontFamily> family;

bool StartGraphics() {
    if (graphicsToken) return true;
    GdiplusStartupInput options;
    if (GdiplusStartup(&graphicsToken, &options, nullptr) != Ok) return false;
    if (fontBytes) {
        fonts = std::make_unique<PrivateFontCollection>();
        if (fonts->AddMemoryFont(fontBytes, static_cast<int>(fontSize)) == Ok) {
            family = std::make_unique<FontFamily>(L"Pretendard", fonts.get());
        }
    }
    return true;
}
}

void LoadAppFont(HINSTANCE instance) {
    const auto resource = FindResourceW(instance, MAKEINTRESOURCEW(IDR_PRETENDARD), RT_RCDATA);
    if (!resource) return;
    fontBytes = LockResource(LoadResource(instance, resource));
    fontSize = SizeofResource(instance, resource);
    if (fontBytes && fontSize) {
        DWORD count = 0;
        privateFont = AddFontMemResourceEx(const_cast<void*>(fontBytes), fontSize, nullptr, &count);
    }
}

void ReleaseAppFont() {
    family.reset();
    fonts.reset();
    if (graphicsToken) GdiplusShutdown(graphicsToken);
    if (privateFont) RemoveFontMemResourceEx(privateFont);
}

HFONT AppFont(int height) {
    return CreateFontW(-height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Pretendard");
}

bool WritePng(const ::Image& image, const wchar_t* path) {
    const auto& header = image.info.bmiHeader;
    if (!image.pixels || header.biWidth <= 0 || header.biWidth > std::numeric_limits<int>::max() / 4 ||
        header.biHeight >= 0 || !StartGraphics()) return false;
    constexpr CLSID pngEncoder{0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0, 0, 0xf8, 0x1e, 0xf3, 0x2e}};

    const DWORD attributes = GetFileAttributesW(path);
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    GUID id{};
    wchar_t suffix[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, suffix, static_cast<int>(std::size(suffix)))) return false;
    const std::wstring_view destination(path);
    const auto slash = destination.find_last_of(L"\\/");
    std::wstring temporary(destination.substr(0, slash == std::wstring_view::npos ? 0 : slash + 1));
    temporary += L".DevezCapture-";
    temporary += suffix;
    temporary += L".tmp";

    const HANDLE reservation = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (reservation == INVALID_HANDLE_VALUE) return false;
    CloseHandle(reservation);
    Bitmap bitmap(header.biWidth, -header.biHeight, header.biWidth * 4, PixelFormat32bppRGB, static_cast<BYTE*>(image.pixels));
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (attributes != INVALID_FILE_ATTRIBUTES ? MOVEFILE_REPLACE_EXISTING : 0);
    const bool saved = bitmap.Save(temporary.c_str(), &pngEncoder, nullptr) == Ok && MoveFileExW(temporary.c_str(), path, flags);
    if (!saved) DeleteFileW(temporary.c_str());
    return saved;
}

HRESULT SavePngAs(HWND owner, const ::Image& image) {
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(apartment)) return apartment;
    const HRESULT result = [&]() -> HRESULT {
        using Microsoft::WRL::ComPtr;
        ComPtr<IFileSaveDialog> dialog;
        HRESULT status = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.GetAddressOf()));
        if (FAILED(status)) return status;
        const COMDLG_FILTERSPEC png{L"PNG 이미지 (*.png)", L"*.png"};
        FILEOPENDIALOGOPTIONS options{};
        if (FAILED(status = dialog->GetOptions(&options)) ||
            FAILED(status = dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_STRICTFILETYPES | FOS_OVERWRITEPROMPT)) ||
            FAILED(status = dialog->SetFileTypes(1, &png)) ||
            FAILED(status = dialog->SetDefaultExtension(L"png"))) return status;
        SYSTEMTIME now{};
        wchar_t filename[45]{};
        GetLocalTime(&now);
        swprintf_s(filename, L"DevezCapture-%04d%02d%02d-%02d%02d%02d.png", now.wYear, now.wMonth, now.wDay,
                   now.wHour, now.wMinute, now.wSecond);
        if (FAILED(status = dialog->SetFileName(filename)) || FAILED(status = dialog->Show(owner))) return status;
        ComPtr<IShellItem> item;
        if (FAILED(status = dialog->GetResult(&item))) return status;
        PWSTR path{};
        if (FAILED(status = item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return status;
        const bool saved = WritePng(image, path);
        CoTaskMemFree(path);
        return saved ? S_OK : E_FAIL;
    }();
    CoUninitialize();
    return result;
}

void DrawStamp(HDC dc, RECT bounds, std::wstring_view number) {
    if (!StartGraphics()) return;
    POINT origin{};
    SetViewportOrgEx(dc, 0, 0, &origin);
    OffsetRect(&bounds, origin.x, origin.y);
    {
        Graphics graphics(dc);
        graphics.SetSmoothingMode(SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(PixelOffsetModeHalf);
        const float width = float(bounds.right - bounds.left);
        const float height = float(bounds.bottom - bounds.top);
        const SolidBrush fill(Color(255, 255, 0, 0));
        graphics.FillEllipse(&fill, float(bounds.left), float(bounds.top), width, height);

        if (family && width > 1 && height > 1) {
            GraphicsPath glyph;
            const float em = 0.59f * std::min(width, height) / std::max(1.0f, float(number.size()) / 2.5f);
            if (glyph.AddString(number.data(), static_cast<int>(number.size()), family.get(), FontStyleRegular,
                                em, PointF(), StringFormat::GenericTypographic()) == Ok) {
                RectF ink;
                glyph.GetBounds(&ink);
                Matrix transform;
                transform.Translate(float(bounds.left) + width / 2 - (ink.X + ink.Width / 2),
                                    float(bounds.top) + height / 2 - (ink.Y + ink.Height / 2));
                glyph.Transform(&transform);
                const SolidBrush white(Color(255, 255, 255, 255));
                graphics.FillPath(&white, &glyph);
            }
        }
    }
    SetViewportOrgEx(dc, origin.x, origin.y, nullptr);
}

void DrawControlIcon(HDC dc, RECT bounds, ControlIcon icon, bool hot, bool pressed, UINT dpi) {
    if (!StartGraphics()) return;
    Graphics graphics(dc);
    graphics.SetSmoothingMode(SmoothingModeAntiAlias);
    const float scale = float(dpi) / 96.0f;
    const float width = float(bounds.right - bounds.left);
    const float height = float(bounds.bottom - bounds.top);
    const float x = float(bounds.left) + width / 2;
    const float y = float(bounds.top) + height / 2;
    const bool handle = icon >= ControlIcon::Delete;
    if (handle) {
        const SolidBrush fill(hot || pressed ? Color(255, 86, 88, 94) : Color(255, 56, 58, 64));
        graphics.FillEllipse(&fill, float(bounds.left), float(bounds.top), width, height);
    } else {
        const SolidBrush fill(icon == ControlIcon::Close && (hot || pressed) ? Color(255, 220, 52, 52) :
                              pressed ? Color(255, 65, 65, 65) : hot ? Color(255, 51, 51, 51) : Color(255, 31, 31, 31));
        graphics.FillRectangle(&fill, float(bounds.left), float(bounds.top), width, height);
    }
    Pen pen(hot || handle ? Color(255, 245, 245, 245) : Color(255, 180, 180, 180), 1.15f * scale);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    const auto line = [&](float x1, float y1, float x2, float y2) {
        graphics.DrawLine(&pen, x + x1 * scale, y + y1 * scale, x + x2 * scale, y + y2 * scale);
    };
    switch (icon) {
    case ControlIcon::Minimize: line(-4, 0, 4, 0); break;
    case ControlIcon::Maximize:
        pen.SetWidth(1.4f * scale);
        graphics.DrawRectangle(&pen, x - 4 * scale, y - 4 * scale, 8 * scale, 8 * scale);
        break;
    case ControlIcon::Restore: {
        const float unit = 11 * scale / 20;
        const auto px = [&](float value) { return x + (value - 12) * unit; };
        const auto py = [&](float value) { return y + (value - 12) * unit; };
        const float arc = 4 * unit;
        GraphicsPath front;
        front.AddArc(px(9), py(9), arc, arc, 180, 90);
        front.AddArc(px(18), py(9), arc, arc, 270, 90);
        front.AddArc(px(18), py(18), arc, arc, 0, 90);
        front.AddArc(px(9), py(18), arc, arc, 90, 90);
        front.CloseFigure();
        GraphicsPath back;
        back.AddLine(px(5), py(15), px(4), py(15));
        back.AddArc(px(2), py(11), arc, arc, 90, 90);
        back.AddArc(px(2), py(2), arc, arc, 180, 90);
        back.AddArc(px(11), py(2), arc, arc, 270, 90);
        back.AddLine(px(15), py(4), px(15), py(5));
        pen.SetWidth(1.4f * scale);
        graphics.DrawPath(&pen, &back);
        graphics.DrawPath(&pen, &front);
        break;
    }
    case ControlIcon::Close:
    case ControlIcon::Delete:
        line(-3.4f, -3.4f, 3.4f, 3.4f);
        line(3.4f, -3.4f, -3.4f, 3.4f);
        break;
    case ControlIcon::Move:
        line(-4, 0, 4, 0); line(0, -4, 0, 4);
        line(-4, 0, -2, -2); line(-4, 0, -2, 2);
        line(4, 0, 2, -2); line(4, 0, 2, 2);
        break;
    case ControlIcon::Resize:
        line(-3.4f, -3.4f, 3.4f, 3.4f);
        line(3.4f, 0, 3.4f, 3.4f); line(0, 3.4f, 3.4f, 3.4f);
        line(-3.4f, 0, -3.4f, -3.4f); line(0, -3.4f, -3.4f, -3.4f);
        break;
    case ControlIcon::Edit:
        line(-3.5f, 3.5f, 2.5f, -2.5f); line(-3.5f, 3.5f, -0.6f, 3.5f);
        line(0.2f, -0.2f, 3.5f, 3.1f);
        break;
    }
}
