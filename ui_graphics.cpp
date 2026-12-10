#include "ui_graphics.h"
#include "capture.h"
#include "resource.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#include <objidl.h>
#include <commctrl.h>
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

// Makes an embedded font file usable by GDI; bytes and size are the file, null when it is missing.
HANDLE AddEmbeddedFont(HINSTANCE instance, int id, const void*& bytes, DWORD& size) {
    const auto resource = FindResourceW(instance, MAKEINTRESOURCEW(id), RT_RCDATA);
    bytes = resource ? LockResource(LoadResource(instance, resource)) : nullptr;
    size = resource ? SizeofResource(instance, resource) : 0;
    DWORD count = 0;
    return bytes && size ? AddFontMemResourceEx(const_cast<void*>(bytes), size, nullptr, &count) : nullptr;
}
}

void LoadAppFont(HINSTANCE instance) {
    privateFont = AddEmbeddedFont(instance, IDR_PRETENDARD, fontBytes, fontSize);
}

void ReleaseAppFont() {
    family.reset();
    fonts.reset();
    if (graphicsToken) GdiplusShutdown(graphicsToken);
    if (privateFont) RemoveFontMemResourceEx(privateFont);
}

HFONT AppFont(int height, DWORD quality) {
    return CreateFontW(-height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, quality, DEFAULT_PITCH, L"Pretendard");
}

namespace {
struct MenuText {
    std::wstring label, keys;  // keys: what followed the tab, drawn on the right; an empty label is a separator
};
std::vector<MenuText> menuTexts;
HFONT menuFont;

LRESULT CALLBACK MenuOwnerProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    const UINT dpi = GetDpiForWindow(window);
    const auto px = [dpi](int value) { return MulDiv(value, dpi, 96); };
    if (message == WM_MEASUREITEM) {
        auto& item = *reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (item.CtlType != ODT_MENU || item.itemData >= menuTexts.size()) return DefSubclassProc(window, message, wParam, lParam);
        const auto& text = menuTexts[item.itemData];
        if (text.label.empty()) {
            item.itemWidth = 0;
            item.itemHeight = px(9);
            return TRUE;
        }
        SIZE label{}, keys{};
        if (HDC dc = GetDC(window)) {
            const auto old = SelectObject(dc, menuFont);
            GetTextExtentPoint32W(dc, text.label.c_str(), static_cast<int>(text.label.size()), &label);
            GetTextExtentPoint32W(dc, text.keys.c_str(), static_cast<int>(text.keys.size()), &keys);
            SelectObject(dc, old);
            ReleaseDC(window, dc);
        }
        item.itemWidth = px(16) + label.cx + (text.keys.empty() ? 0 : px(32) + keys.cx) + px(8);
        item.itemHeight = px(32);
        return TRUE;
    }
    if (message == WM_DRAWITEM) {
        const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (item.CtlType != ODT_MENU || item.itemData >= menuTexts.size()) return DefSubclassProc(window, message, wParam, lParam);
        const auto& text = menuTexts[item.itemData];
        RECT row = item.rcItem;
        SetDCBrushColor(item.hDC, RGB(255, 255, 255));
        FillRect(item.hDC, &row, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        if (text.label.empty()) {
            const int middle = (row.top + row.bottom) / 2;
            RECT line{row.left + px(8), middle, row.right - px(8), middle + 1};
            SetDCBrushColor(item.hDC, RGB(226, 232, 240));
            FillRect(item.hDC, &line, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
            return TRUE;
        }
        const bool disabled = item.itemState & (ODS_GRAYED | ODS_DISABLED);
        if ((item.itemState & ODS_SELECTED) && !disabled) {
            FillRounded(item.hDC, {row.left + px(4), row.top + px(1), row.right - px(4), row.bottom - px(1)}, px(6),
                        RGB(241, 245, 249), RGB(241, 245, 249));
        }
        const auto old = SelectObject(item.hDC, menuFont);
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, disabled ? RGB(148, 163, 184) : RGB(15, 23, 42));
        RECT label{row.left + px(16), row.top, row.right - px(16), row.bottom};
        DrawTextW(item.hDC, text.label.c_str(), -1, &label, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        if (!text.keys.empty()) {
            SetTextColor(item.hDC, disabled ? RGB(148, 163, 184) : RGB(100, 116, 139));
            DrawTextW(item.hDC, text.keys.c_str(), -1, &label, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
        SelectObject(item.hDC, old);
        return TRUE;
    }
    return DefSubclassProc(window, message, wParam, lParam);
}
}  // namespace

UINT TrackAppMenu(HMENU menu, UINT flags, POINT screen, HWND owner) {
    menuTexts.clear();
    for (int i = 0, count = GetMenuItemCount(menu); i < count; ++i) {
        wchar_t buffer[128]{};
        MENUITEMINFOW info{sizeof(info), MIIM_FTYPE | MIIM_STRING};
        info.dwTypeData = buffer;
        info.cch = static_cast<UINT>(std::size(buffer));
        if (!GetMenuItemInfoW(menu, i, TRUE, &info)) continue;
        std::wstring label = info.fType & MFT_SEPARATOR ? L"" : buffer, keys;
        if (const auto tab = label.find(L'\t'); tab != std::wstring::npos) {
            keys = label.substr(tab + 1);
            label.resize(tab);
        }
        menuTexts.push_back({std::move(label), std::move(keys)});
        MENUITEMINFOW owned{sizeof(owned), MIIM_FTYPE | MIIM_DATA};
        owned.fType = info.fType | MFT_OWNERDRAW;
        owned.dwItemData = menuTexts.size() - 1;
        SetMenuItemInfoW(menu, i, TRUE, &owned);
    }
    menuFont = AppFont(MulDiv(13, GetDpiForWindow(owner), 96), CLEARTYPE_QUALITY);
    const HBRUSH white = CreateSolidBrush(RGB(255, 255, 255));  // the margins around the items match them
    MENUINFO look{sizeof(look), MIM_BACKGROUND};
    look.hbrBack = white;
    SetMenuInfo(menu, &look);
    SetWindowSubclass(owner, MenuOwnerProc, 7, 0);
    // TPM_NONOTIFY would also stop the measure and draw messages the items need.
    const UINT command = TrackPopupMenu(menu, flags & ~TPM_NONOTIFY, screen.x, screen.y, 0, owner, nullptr);
    RemoveWindowSubclass(owner, MenuOwnerProc, 7);
    look.hbrBack = nullptr;
    SetMenuInfo(menu, &look);
    DeleteObject(white);
    DeleteObject(std::exchange(menuFont, nullptr));
    menuTexts.clear();
    return command;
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

bool PickFolder(HWND owner, std::wstring& folder) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return false;
    const bool picked = [&] {
        using Microsoft::WRL::ComPtr;
        ComPtr<IFileOpenDialog> dialog;
        FILEOPENDIALOGOPTIONS options{};
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.GetAddressOf()))) ||
            FAILED(dialog->GetOptions(&options)) ||
            FAILED(dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST))) return false;
        dialog->SetTitle(L"캡처 이미지를 바로 저장할 폴더");
        ComPtr<IShellItem> start;
        if (!folder.empty() && SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(start.GetAddressOf())))) {
            dialog->SetFolder(start.Get());
        }
        ComPtr<IShellItem> item;
        PWSTR path{};
        if (FAILED(dialog->Show(owner)) || FAILED(dialog->GetResult(&item)) ||
            FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return false;
        folder = path;
        CoTaskMemFree(path);
        return true;
    }();
    CoUninitialize();
    return picked;
}

void DrawStamp(HDC dc, RECT bounds, std::wstring_view number, COLORREF color) {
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
        const SolidBrush fill(Color(255, GetRValue(color), GetGValue(color), GetBValue(color)));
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
                // Keep the number readable when a light stamp color is chosen.
                const bool light = 299 * GetRValue(color) + 587 * GetGValue(color) + 114 * GetBValue(color) > 186000;
                const SolidBrush numberInk(light ? Color(255, 32, 32, 32) : Color(255, 255, 255, 255));
                graphics.FillPath(&numberInk, &glyph);
            }
        }
    }
    SetViewportOrgEx(dc, origin.x, origin.y, nullptr);
}

void FillRounded(HDC dc, RECT bounds, int radius, COLORREF color, COLORREF border) {
    if (!StartGraphics()) return;
    POINT origin{};
    SetViewportOrgEx(dc, 0, 0, &origin);
    OffsetRect(&bounds, origin.x, origin.y);
    {
        Graphics graphics(dc);
        graphics.SetSmoothingMode(SmoothingModeAntiAlias);
        // Inset half a pixel so the 1px border lands on whole pixels inside the bounds.
        const float left = bounds.left + 0.5f, top = bounds.top + 0.5f, d = float(radius * 2);
        const float right = bounds.right - 0.5f, bottom = bounds.bottom - 0.5f;
        GraphicsPath shape;
        shape.AddArc(left, top, d, d, 180, 90);
        shape.AddArc(right - d, top, d, d, 270, 90);
        shape.AddArc(right - d, bottom - d, d, d, 0, 90);
        shape.AddArc(left, bottom - d, d, d, 90, 90);
        shape.CloseFigure();
        const SolidBrush fill(Color(255, GetRValue(color), GetGValue(color), GetBValue(color)));
        graphics.FillPath(&fill, &shape);
        if (border != color) {
            const Pen edge(Color(255, GetRValue(border), GetGValue(border), GetBValue(border)), 1.0f);
            graphics.DrawPath(&edge, &shape);
        }
    }
    SetViewportOrgEx(dc, origin.x, origin.y, nullptr);
}

void DrawArrow(HDC dc, POINT tail, POINT tip, int width, int head, COLORREF color) {
    const float dx = float(tip.x - tail.x), dy = float(tip.y - tail.y);
    const float length = std::sqrt(dx * dx + dy * dy);
    if (length < 1 || !StartGraphics()) return;
    POINT origin{};
    SetViewportOrgEx(dc, 0, 0, &origin);
    {
        Graphics graphics(dc);
        graphics.SetSmoothingMode(SmoothingModeAntiAlias);
        graphics.TranslateTransform(float(origin.x), float(origin.y));
        const Color ink(255, GetRValue(color), GetGValue(color), GetBValue(color));
        const float h = std::clamp(float(head), 0.f, length), ux = dx / length, uy = dy / length;
        const PointF base(tip.x - ux * h, tip.y - uy * h);
        // The shaft stops inside the head so its square end never pokes past the sides.
        Pen shaft(ink, float(width));
        shaft.SetStartCap(LineCapRound);
        if (head <= 0) shaft.SetEndCap(LineCapRound);  // a plain line, with no head
        graphics.DrawLine(&shaft, PointF(float(tail.x), float(tail.y)), PointF(base.X + ux * h / 2, base.Y + uy * h / 2));
        if (head > 0) {
            const PointF wings[] = {PointF(float(tip.x), float(tip.y)), PointF(base.X - uy * h * 0.45f, base.Y + ux * h * 0.45f),
                                    PointF(base.X + uy * h * 0.45f, base.Y - ux * h * 0.45f)};
            const SolidBrush fill(ink);
            graphics.FillPolygon(&fill, wings, 3);
        }
    }
    SetViewportOrgEx(dc, origin.x, origin.y, nullptr);
}

// Windows 11 ships Segoe Fluent Icons; Windows 10 has the same glyph codes in Segoe MDL2 Assets.
const wchar_t* IconFace() {
    LOGFONTW query{};
    query.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(query.lfFaceName, L"Segoe Fluent Icons");
    bool found = false;
    HDC screen = GetDC(nullptr);
    EnumFontFamiliesExW(screen, &query, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM seen) {
        *reinterpret_cast<bool*>(seen) = true;
        return 0;
    }, reinterpret_cast<LPARAM>(&found), 0);
    ReleaseDC(nullptr, screen);
    return found ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
}

void DrawControlIcon(HDC dc, RECT bounds, ControlIcon icon, bool hot, bool pressed, UINT dpi) {
    if (icon == ControlIcon::Settings || icon == ControlIcon::Update) {
        SetDCBrushColor(dc, pressed ? RGB(218, 218, 218) : hot ? RGB(229, 229, 229) : RGB(243, 243, 243));
        FillRect(dc, &bounds, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        static const wchar_t* face = IconFace();
        if (HFONT font = CreateFontW(-MulDiv(15, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face)) {
            const auto original = SelectObject(dc, font);
            SetBkMode(dc, TRANSPARENT);
            // The update glyph takes the accent color so a waiting release stands out.
            SetTextColor(dc, icon == ControlIcon::Update ? RGB(0, 103, 192) : RGB(27, 27, 27));
            const wchar_t glyph = icon == ControlIcon::Update ? 0xE896 : 0xE713;  // Download, Settings
            if (icon == ControlIcon::Settings) {
                DrawTextW(dc, &glyph, 1, &bounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            } else if (HFONT text = AppFont(MulDiv(13, dpi, 96), CLEARTYPE_QUALITY)) {
                // Icon and label centered together as one group.
                constexpr std::wstring_view label = L"업데이트";
                const int gap = MulDiv(6, dpi, 96);
                SIZE mark{}, words{};
                GetTextExtentPoint32W(dc, &glyph, 1, &mark);
                SelectObject(dc, text);
                GetTextExtentPoint32W(dc, label.data(), static_cast<int>(label.size()), &words);
                RECT part = bounds;
                part.left += (bounds.right - bounds.left - mark.cx - gap - words.cx) / 2;
                SelectObject(dc, font);
                DrawTextW(dc, &glyph, 1, &part, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                part.left += mark.cx + gap;
                SelectObject(dc, text);
                DrawTextW(dc, label.data(), static_cast<int>(label.size()), &part, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                DeleteObject(text);
            }
            SelectObject(dc, original);
            DeleteObject(font);
        }
        return;
    }
    if (!StartGraphics()) return;
    Graphics graphics(dc);
    graphics.SetSmoothingMode(SmoothingModeAntiAlias);
    const float scale = float(dpi) / 96.0f;
    const float width = float(bounds.right - bounds.left);
    const float height = float(bounds.bottom - bounds.top);
    // Caption buttons follow the Windows 11 glyphs: flat fill, 10px pixel-aligned 1px strokes.
    graphics.SetSmoothingMode(SmoothingModeNone);
    const bool extracting = icon == ControlIcon::ExtractText && pressed;
    const SolidBrush fill(icon == ControlIcon::Close && (hot || pressed) ? Color(255, 196, 43, 28) :
                          extracting ? Color(255, 222, 237, 252) :
                          pressed ? Color(255, 218, 218, 218) : hot ? Color(255, 229, 229, 229) : Color(255, 243, 243, 243));
    graphics.FillRectangle(&fill, INT(bounds.left), INT(bounds.top), INT(width), INT(height));
    const INT stroke = std::max(1, INT(scale + 0.5f));
    const INT half = INT(5 * scale + 0.5f);
    const INT cx = bounds.left + INT(width) / 2, cy = bounds.top + INT(height) / 2;
    const SolidBrush ink(icon == ControlIcon::Close && (hot || pressed) ? Color(255, 255, 255, 255) :
                         extracting ? Color(255, 0, 103, 192) : Color(255, 27, 27, 27));
    const auto frame = [&](INT left, INT top, INT size) {
        graphics.FillRectangle(&ink, left, top, size, stroke);
        graphics.FillRectangle(&ink, left, top + size - stroke, size, stroke);
        graphics.FillRectangle(&ink, left, top, stroke, size);
        graphics.FillRectangle(&ink, left + size - stroke, top, stroke, size);
    };
    switch (icon) {
    case ControlIcon::ExtractText: {
        const INT radius = std::max(3, MulDiv(7, dpi, 96)), corner = std::max(1, MulDiv(4, dpi, 96));
        for (const INT x : {-1, 1}) {
            const INT side = cx + x * radius;
            for (const INT y : {-1, 1}) {
                const INT edge = cy + y * radius;
                graphics.FillRectangle(&ink, x < 0 ? side : side - corner, y < 0 ? edge : edge - stroke, corner, stroke);
                graphics.FillRectangle(&ink, x < 0 ? side : side - stroke, y < 0 ? edge : edge - corner, stroke, corner);
            }
        }
        const INT line = std::max(2, MulDiv(4, dpi, 96)), gap = std::max(stroke + 1, MulDiv(3, dpi, 96));
        graphics.FillRectangle(&ink, cx - line, cy - gap, 2 * line, stroke);
        graphics.FillRectangle(&ink, cx - line, cy, 2 * line, stroke);
        graphics.FillRectangle(&ink, cx - line, cy + gap, line + stroke, stroke);
        break;
    }
    case ControlIcon::Minimize: graphics.FillRectangle(&ink, cx - half, cy, 2 * half, stroke); break;
    case ControlIcon::Maximize: frame(cx - half, cy - half, 2 * half); break;
    case ControlIcon::Restore: {
        const INT gap = 2 * stroke;
        const INT size = 2 * half - gap;
        frame(cx - half, cy - half + gap, size);
        graphics.FillRectangle(&ink, cx - half + gap, cy - half, size, stroke);
        graphics.FillRectangle(&ink, cx + half - stroke, cy - half, stroke, size);
        break;
    }
    case ControlIcon::Close: {
        graphics.SetSmoothingMode(SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(PixelOffsetModeHalf);
        const Pen cross(&ink, float(stroke));
        const float l = float(cx - half), t = float(cy - half), r = float(cx + half), b = float(cy + half);
        graphics.DrawLine(&cross, l, t, r, b);
        graphics.DrawLine(&cross, r, t, l, b);
        break;
    }
    default: break;
    }
}
