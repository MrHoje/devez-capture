#include "capture.h"
#include "geometry.h"
#include "resource.h"
#include "ui_graphics.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <objidl.h>
#include <gdiplus.h>

namespace {
bool passed = true;

void Check(bool condition, const char* description) {
    if (!condition) {
        std::fprintf(stderr, "Failed: %s\n", description);
        passed = false;
    }
}

bool Same(RECT a, RECT b) { return EqualRect(&a, &b); }

void CheckGeometry() {
    using namespace geometry;
    constexpr RECT primary{0, 0, 3840, 2160};
    constexpr RECT left{-1920, 180, 0, 1260};
    constexpr RECT above{540, -1440, 3100, 0};
    constexpr RECT desktop{-1920, -1440, 3840, 2160};
    constexpr RECT across{-200, -150, 1000, 900};
    Check(Same(DesktopSelection(desktop, {2920, 2340}, {1720, 1290}), across), "reverse drag across negative X/Y");
    Check(Same(DesktopSelection(desktop, {-30, -20}, {7000, 4500}), desktop), "overshoot clipped to virtual screen");
    const auto empty = DesktopSelection(desktop, {10, 10}, {10, 20});
    Check(IsRectEmpty(&empty), "zero-width selection");
    Check(Same(MonitorPixels(across, primary), {200, 150, 1200, 1050}), "4K segment offset in capture");
    Check(Same(MonitorPixels(across, left), {0, 330, 200, 1050}), "left 1080p segment offset in capture");
    Check(Same(MonitorPixels(across, above), {740, 0, 1200, 150}), "upper display segment offset in capture");
    Check(Same(MonitorPixels(desktop, {-1920, 0, -840, 1920}), {0, 1440, 1080, 3360}), "portrait display in virtual desktop");
    Check(Same(MonitorPixels({-1000, -1120, -700, -800}, left), {}), "gap does not supply pixels");

    constexpr SIZE fourK{3840, 2160};
    for (const auto dpi : {96u, 120u, 144u, 192u, 240u}) {
        const RECT viewport{0, UiPixels(32, dpi), 1641, 1003};
        const auto canvas = FitImage(fourK, viewport);
        Check(canvas.left >= viewport.left && canvas.top >= viewport.top && canvas.right <= viewport.right &&
              canvas.bottom <= viewport.bottom, "DPI-scaled title leaves a contained image canvas");
        Check(Same(ToCanvas({0, 0, fourK.cx, fourK.cy}, canvas, fourK), canvas), "image edges match canvas exactly");
        const auto first = ToImage({canvas.left - 10, canvas.top - 10}, canvas, fourK);
        const auto last = ToImage({canvas.right + 10, canvas.bottom + 10}, canvas, fourK);
        Check(first.x == 0 && first.y == 0 && last.x == fourK.cx && last.y == fourK.cy, "source-coordinate clamp");
        const auto screenNote = ToCanvas({1920, 1080, 2304, 1296}, canvas, fourK);
        const auto origin = ToImage({screenNote.left, screenNote.top}, canvas, fourK);
        Check(std::abs(origin.x - 1920) <= 2 && std::abs(origin.y - 1080) <= 2, "annotation round-trip at mixed DPI");
    }
    Check(UiPixels(40, 144) == 60 && UiPixels(16, 192) == 32, "caption and hover control scaling");
    const auto zoomedPixel = ImagePixelAt({799, 799}, {0, 0, 800, 800}, {2, 2});
    Check(zoomedPixel.x == 1 && zoomedPixel.y == 1, "hit testing at enlarged bottom-right pixel");
    Check(Same(FitImage({1080, 1920}, {-380, 40, 980, 1040}), {19, 40, 581, 1040}), "portrait image centered in wide viewport");
    Check(Same(FitImage(fourK, {0, 32, 120, 32}), {}), "minimized viewport has no canvas");

    constexpr RECT smallWork{-1920, 0, 0, 1040};
    constexpr RECT normal{-1850, 60, -700, 740};
    Check(Same(FitWorkArea(normal, smallWork), normal), "saved placement on left monitor stays exact");
    Check(Same(FitWorkArea({4400, 220, 5800, 980}, smallWork), {-1400, 220, 0, 980}), "detached monitor recovery");
    Check(Same(FitDpiChange({-1790, 15, 2500, 1615}, smallWork), smallWork), "large 4K preview entering smaller high-DPI monitor");
    Check(Same(FitDpiChange({-60, 15, 1100, 675}, primary), {-60, 15, 1100, 675}), "valid DPI proposal can straddle monitors");
}

void CheckPngAndIcon() {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    Check(FindResourceW(instance, MAKEINTRESOURCEW(IDI_CAPTURE), RT_GROUP_ICON) != nullptr, "application icon group embedded");
    for (const auto size : {16, 24, 32, 48, 256}) {
        auto icon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_CAPTURE), IMAGE_ICON, size, size, 0));
        Check(icon != nullptr, "Windows loads ICO size");
        if (icon) DestroyIcon(icon);
    }

    Image image({3840, 2160});
    if (!image.bitmap) { Check(false, "allocate 4K DIB"); return; }
    auto* pixels = static_cast<DWORD*>(image.pixels);
    std::fill_n(pixels, 3840 * 2160, 0x00233a58);
    pixels[0] = 0x000041a0;
    pixels[2159 * 3840 + 3839] = 0x00ee3705;
    HDC dc = CreateCompatibleDC(nullptr);
    const auto original = dc ? SelectObject(dc, image.bitmap) : nullptr;
    if (!original) { if (dc) DeleteDC(dc); Check(false, "select 4K DIB"); return; }
    DrawStamp(dc, {3400, 1880, 3550, 2030}, L"75");
    GdiFlush();
    SelectObject(dc, original);
    DeleteDC(dc);

    wchar_t folder[MAX_PATH]{};
    wchar_t reservation[MAX_PATH]{};
    const auto pathLength = GetTempPathW(MAX_PATH, folder);
    if (!pathLength || pathLength >= MAX_PATH || !GetTempFileNameW(folder, L"dvc", 0, reservation)) {
        Check(false, "create isolated output path");
        return;
    }
    const std::wstring path = std::wstring(reservation) + L"-검증.png";
    DeleteFileW(reservation);
    Check(WritePng(image, path.c_str()), "encode 4K PNG");

    const auto checkPixels = [&]() {
        Gdiplus::Bitmap decoded(path.c_str());
        Gdiplus::Color top, bottom, stamp;
        return decoded.GetLastStatus() == Gdiplus::Ok && decoded.GetWidth() == 3840 && decoded.GetHeight() == 2160 &&
               decoded.GetPixel(0, 0, &top) == Gdiplus::Ok && top.GetValue() == 0xff0041a0 &&
               decoded.GetPixel(3839, 2159, &bottom) == Gdiplus::Ok && bottom.GetValue() == 0xffee3705 &&
               decoded.GetPixel(3475, 1890, &stamp) == Gdiplus::Ok && stamp.GetValue() == 0xffff0000;
    };
    Check(checkPixels(), "PNG keeps top-down pixels, opaque colors, and a stamp at original coordinates");
    if (SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY)) {
        pixels[0] = 0x00550000;
        Check(!WritePng(image, path.c_str()) && checkPixels(), "failed overwrite preserves the original PNG");
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    } else Check(false, "prepare read-only destination");
    DeleteFileW(path.c_str());
    ReleaseAppFont();
}
}

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CheckGeometry();
    LoadAppFont(GetModuleHandleW(nullptr));
    CheckPngAndIcon();
    if (passed) std::puts("4K PNG, mixed-DPI geometry, display layouts and ICO checks passed");
    return passed ? 0 : 1;
}
