#pragma once

#include <windows.h>

enum class DragGuide { Box, Text, Selection, Window, Shade };

bool SetWindowCutout(HWND window, RECT bounds, RECT cutout);

class DragOutline {
public:
    bool Move(HWND owner, RECT bounds, LONG thickness, DragGuide guide, COLORREF box = RGB(255, 0, 0));
    void Clear();

private:
    HWND window{};
    POINT origin{};
    COLORREF color{};
};
