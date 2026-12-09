#pragma once

#include "mask.h"

#include <span>

struct OcrLine {
    RECT bounds;
    int first;
    int end;
};

std::vector<OcrLine> GroupOcrLines(std::span<const ReadWord> words);
void PaintOcrOverlay(HDC dc, RECT canvas, SIZE source, std::span<const ReadWord> words,
                     std::span<const OcrLine> lines, int anchor, int focus);
