#pragma once

#include "capture.h"

extern HWND preview;
bool RegisterPreview(HINSTANCE instance);
bool PresentPreview(std::unique_ptr<Image> image, POINT anchor, HINSTANCE instance);
void NotifyPreviewCopied();
