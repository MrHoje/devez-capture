#pragma once

#include <windows.h>
#include <string>
#include <string_view>

enum class ControlIcon { Minimize, Maximize, Restore, Close, Settings, Update };
struct Image;

void LoadAppFont(HINSTANCE instance);
void ReleaseAppFont();
// Annotations keep grayscale AA: ClearType fringes would be baked into saved PNGs.
HFONT AppFont(int height, DWORD quality = ANTIALIASED_QUALITY);
// Pretendard Medium in ClearType for text read in a window: Regular looks blurred under ClearType.
HFONT ReadingFont(int height);
// TrackPopupMenu with the items drawn in Pretendard; owner gets the menu's draw messages while it is open.
UINT TrackAppMenu(HMENU menu, UINT flags, POINT screen, HWND owner);
void DrawStamp(HDC dc, RECT bounds, std::wstring_view number, COLORREF color);
// Anti-aliased line from tail to tip ending in a filled head `head` pixels long.
void DrawArrow(HDC dc, POINT tail, POINT tip, int width, int head, COLORREF color);
// Anti-aliased rounded rect; a border equal to the fill draws none.
void FillRounded(HDC dc, RECT bounds, int radius, COLORREF color, COLORREF border);
void DrawControlIcon(HDC dc, RECT bounds, ControlIcon icon, bool hot, bool pressed, UINT dpi);
// Segoe Fluent Icons, or Segoe MDL2 Assets (same glyph codes) on Windows 10.
const wchar_t* IconFace();
bool WritePng(const Image& image, const wchar_t* path);
HRESULT SavePngAs(HWND owner, const Image& image);
// Folder picker; folder holds the start folder in and the chosen path out. False when cancelled or failed.
bool PickFolder(HWND owner, std::wstring& folder);
