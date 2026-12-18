#pragma once

#include <windows.h>
#include <algorithm>

namespace geometry {
constexpr RECT DragBounds(POINT a, POINT b) {
    return {std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)};
}

inline RECT DesktopSelection(RECT desktop, POINT start, POINT end) {
    RECT bounds = DragBounds(start, end);
    OffsetRect(&bounds, desktop.left, desktop.top);
    IntersectRect(&bounds, &bounds, &desktop);
    return bounds;
}

inline RECT MonitorPixels(RECT capture, RECT monitor) {
    RECT overlap{};
    if (IntersectRect(&overlap, &capture, &monitor)) OffsetRect(&overlap, -capture.left, -capture.top);
    return overlap;
}

constexpr RECT FitImage(SIZE image, RECT viewport) {
    const LONG availableWidth = viewport.right - viewport.left;
    const LONG availableHeight = viewport.bottom - viewport.top;
    if (availableWidth <= 0 || availableHeight <= 0 || image.cx <= 0 || image.cy <= 0) return {};
    const bool fitWidth = static_cast<long long>(availableWidth) * image.cy <= static_cast<long long>(availableHeight) * image.cx;
    // Shrink to fit but never enlarge: stretching captured pixels blurs them.
    const LONG width = std::min(image.cx, fitWidth ? availableWidth : std::max(1L, static_cast<LONG>(static_cast<long long>(image.cx) * availableHeight / image.cy)));
    const LONG height = std::min(image.cy, fitWidth ? std::max(1L, static_cast<LONG>(static_cast<long long>(image.cy) * availableWidth / image.cx)) : availableHeight);
    const LONG left = viewport.left + (availableWidth - width) / 2;
    const LONG top = viewport.top + (availableHeight - height) / 2;
    return {left, top, left + width, top + height};
}

inline RECT ToCanvas(RECT bounds, RECT canvas, SIZE source) {
    const auto width = canvas.right - canvas.left;
    const auto height = canvas.bottom - canvas.top;
    return {canvas.left + MulDiv(bounds.left, width, source.cx), canvas.top + MulDiv(bounds.top, height, source.cy),
            canvas.left + MulDiv(bounds.right, width, source.cx), canvas.top + MulDiv(bounds.bottom, height, source.cy)};
}

inline POINT ToImage(POINT point, RECT canvas, SIZE source) {
    return {MulDiv(std::clamp(point.x, canvas.left, canvas.right) - canvas.left, source.cx, canvas.right - canvas.left),
            MulDiv(std::clamp(point.y, canvas.top, canvas.bottom) - canvas.top, source.cy, canvas.bottom - canvas.top)};
}

inline POINT ImagePixelAt(POINT point, RECT canvas, SIZE source) {
    const auto edge = ToImage(point, canvas, source);
    return {std::min(edge.x, source.cx - 1), std::min(edge.y, source.cy - 1)};
}

inline int UiPixels(int pixels, UINT dpi) {
    return MulDiv(pixels, dpi ? dpi : USER_DEFAULT_SCREEN_DPI, USER_DEFAULT_SCREEN_DPI);
}

constexpr RECT FitWorkArea(RECT bounds, RECT work) {
    if (work.left >= work.right || work.top >= work.bottom) return bounds;
    const LONG width = static_cast<LONG>(std::clamp(static_cast<long long>(bounds.right) - bounds.left,
                                                   1LL, static_cast<long long>(work.right) - work.left));
    const LONG height = static_cast<LONG>(std::clamp(static_cast<long long>(bounds.bottom) - bounds.top,
                                                    1LL, static_cast<long long>(work.bottom) - work.top));
    const LONG left = std::clamp(bounds.left, work.left, work.right - width);
    const LONG top = std::clamp(bounds.top, work.top, work.bottom - height);
    return {left, top, left + width, top + height};
}

// Centered under box, else over it, else inside its bottom edge when box fills work top to bottom.
constexpr RECT StopButtonBounds(RECT box, RECT work, SIZE size, LONG gap) {
    const LONG left = std::clamp((box.left + box.right - size.cx) / 2, work.left, work.right - size.cx);
    if (box.bottom + gap + size.cy <= work.bottom) return {left, box.bottom + gap, left + size.cx, box.bottom + gap + size.cy};
    if (box.top - gap - size.cy >= work.top) return {left, box.top - gap - size.cy, left + size.cx, box.top - gap};
    const LONG bottom = std::min(box.bottom, work.bottom) - gap;
    return {left, bottom - size.cy, left + size.cx, bottom};
}

constexpr RECT FitDpiChange(RECT suggested, RECT work) {
    if (suggested.right - suggested.left > work.right - work.left ||
        suggested.bottom - suggested.top > work.bottom - work.top) return FitWorkArea(suggested, work);
    return suggested;
}

// Opacity 0~255 of a notice `age` ms old: opaque for `hold` ms, then fading out over `fade` ms.
constexpr int FadeAlpha(unsigned long long age, unsigned long long hold, unsigned long long fade) {
    if (age < hold) return 255;
    if (age >= hold + fade) return 0;
    return static_cast<int>(255 * (hold + fade - age) / fade);
}
}
