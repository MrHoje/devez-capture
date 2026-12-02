#pragma once

#include <windows.h>
#include <memory>

struct Image {
    explicit Image(SIZE size);
    ~Image();
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    BITMAPINFO info{};
    HBITMAP bitmap{};
    void* pixels{};
};

std::unique_ptr<Image> CaptureDesktop(RECT bounds);
std::unique_ptr<Image> CaptureWindow(HWND target);
