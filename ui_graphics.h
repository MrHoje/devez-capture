#pragma once

#include <windows.h>
#include <string_view>

enum class ControlIcon { Minimize, Maximize, Restore, Close };
struct Image;

void LoadAppFont(HINSTANCE instance);
void ReleaseAppFont();
// Annotations keep grayscale AA: ClearType fringes would be baked into saved PNGs.
HFONT AppFont(int height, DWORD quality = ANTIALIASED_QUALITY);
void DrawStamp(HDC dc, RECT bounds, std::wstring_view number, COLORREF color);
void DrawControlIcon(HDC dc, RECT bounds, ControlIcon icon, bool hot, bool pressed, UINT dpi);
bool WritePng(const Image& image, const wchar_t* path);
HRESULT SavePngAs(HWND owner, const Image& image);
