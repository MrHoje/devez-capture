#pragma once

#include "capture.h"

extern HWND preview;
inline constexpr UINT previewSaveMessage = WM_APP + 3;
bool RegisterPreview(HINSTANCE instance);
bool PresentPreview(std::unique_ptr<Image> image, POINT anchor, HINSTANCE instance);
void NotifyPreviewCopied();
