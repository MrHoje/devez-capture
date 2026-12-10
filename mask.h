#pragma once

#include "capture.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// [first, last) ranges of an OCR line that look like personal identifiers.
std::vector<std::pair<size_t, size_t>> SensitiveRanges(std::wstring_view line);
// Image-pixel areas to cover, or nullopt when Windows OCR is unavailable. Call off the UI thread.
std::optional<std::vector<RECT>> FindSensitiveRects(const Image& image);
// A word Windows OCR read: its box in image pixels, as tall as its whole line, and the number of that line.
struct ReadWord {
    RECT bounds;
    std::wstring text;
    int line;
};
// The words Windows OCR reads in an image-pixel area, in reading order; nullopt when OCR is unavailable. Call off the UI thread.
std::optional<std::vector<ReadWord>> ReadText(const Image& image, RECT area);
// An OCR word with look-alike misreads that are safe to fix restored: v1.8 read as vl.8, a path's \ read as ₩.
std::wstring CorrectOcrWord(std::wstring word);
