#include "ocr_overlay.h"
#include "geometry.h"

std::vector<OcrLine> GroupOcrLines(std::span<const ReadWord> words) {
    std::vector<OcrLine> lines;
    for (int i = 0; i < static_cast<int>(words.size()); ++i) {
        const auto& word = words[i];
        if (i == 0 || word.line != words[i - 1].line) lines.push_back({word.bounds, i, i + 1});
        else {
            auto& line = lines.back();
            UnionRect(&line.bounds, &line.bounds, &word.bounds);
            line.end = i + 1;
        }
    }
    return lines;
}

void PaintOcrOverlay(HDC dc, RECT canvas, SIZE source, std::span<const ReadWord> words,
                     std::span<const OcrLine> lines, int anchor, int focus, int backdropPercent) {
    if (lines.empty()) return;
    const int state = SaveDC(dc);
    if (!state) return;
    IntersectClipRect(dc, canvas.left, canvas.top, canvas.right, canvas.bottom);
    const HDC tint = CreateCompatibleDC(dc);
    const HBITMAP pixel = tint ? CreateCompatibleBitmap(dc, 1, 1) : nullptr;
    if (pixel && SelectObject(tint, pixel)) {
        const auto blend = [&](RECT box, BYTE opacity) {
            if (!IsRectEmpty(&box))
                GdiAlphaBlend(dc, box.left, box.top, box.right - box.left, box.bottom - box.top,
                              tint, 0, 0, 1, 1, {AC_SRC_OVER, 0, opacity, 0});
        };
        // Tint around the detected lines and leave their captured pixels at full contrast.
        if (const int backdrop = backdropPercent > 0 ? SaveDC(dc) : 0) {
            for (const auto& line : lines) {
                auto band = geometry::ToCanvas(line.bounds, canvas, source);
                InflateRect(&band, 2, 1);
                ExcludeClipRect(dc, band.left, band.top, band.right, band.bottom);
            }
            SetPixelV(tint, 0, 0, RGB(96, 96, 96));
            blend(canvas, static_cast<BYTE>(MulDiv(backdropPercent, 255, 100)));
            RestoreDC(dc, backdrop);
        }
        if (anchor >= 0 && focus >= 0) {
            SetPixelV(tint, 0, 0, RGB(0, 120, 215));
            const int first = std::min(anchor, focus), end = std::max(anchor, focus) + 1;
            for (const auto& line : lines) {
                const int from = std::max(first, line.first), to = std::min(end, line.end);
                if (from >= to) continue;
                RECT band = line.bounds;
                band.left = words[from].bounds.left;
                band.right = words[to - 1].bounds.right;
                blend(geometry::ToCanvas(band, canvas, source), 98);
            }
        }
    }
    if (tint) DeleteDC(tint);
    if (pixel) DeleteObject(pixel);
    RestoreDC(dc, state);
}
