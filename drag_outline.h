#pragma once

#include <windows.h>

enum class DragGuide { Box, Text, Selection, Window };

bool SetWindowCutout(HWND window, RECT bounds, RECT cutout);

class DragOutline {
public:
    bool Move(HWND owner, RECT bounds, LONG thickness, DragGuide guide);
    void Clear();

private:
    HWND window{};
    POINT origin{};
};
