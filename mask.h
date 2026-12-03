#pragma once

#include "capture.h"

#include <optional>
#include <string_view>
#include <utility>
#include <vector>

// [first, last) ranges of an OCR line that look like personal identifiers.
std::vector<std::pair<size_t, size_t>> SensitiveRanges(std::wstring_view line);
// Image-pixel areas to cover, or nullopt when Windows OCR is unavailable. Call off the UI thread.
std::optional<std::vector<RECT>> FindSensitiveRects(const Image& image);
