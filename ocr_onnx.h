#pragma once

#include "mask.h"

enum class OcrModelState { Missing, Failed, Ready };

struct CaptureText {
    OcrModelState model;
    std::optional<std::vector<ReadWord>> words;
};

// Reads the visible selection with the bundled model, or falls back to Windows OCR.
CaptureText ReadCaptureText(const Image& image, RECT area, HMODULE bundle = nullptr);
