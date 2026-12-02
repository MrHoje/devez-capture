#pragma once

#include <windows.h>
#include <string_view>

enum class ControlIcon { Minimize, Maximize, Restore, Close, Delete, Move, Resize, Edit };
struct Image;

void LoadAppFont(HINSTANCE instance);
void ReleaseAppFont();
HFONT AppFont(int height);
void DrawStamp(HDC dc, RECT bounds, std::wstring_view number);
void DrawControlIcon(HDC dc, RECT bounds, ControlIcon icon, bool hot, bool pressed, UINT dpi);
bool WritePng(const Image& image, const wchar_t* path);
HRESULT SavePngAs(HWND owner, const Image& image);
