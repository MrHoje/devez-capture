#pragma once

#include <windows.h>
#include <string>
#include <string_view>

struct UpdateInfo {
    std::wstring version, url, sha256, notes;
    std::wstring appUrl, appSha256, ocrUrl, ocrSha256;
};

// Background check of version.json. Posts message to receiver with wParam 0 (failed), 1 (up to date) or
// 2 (newer; lParam is a new UpdateInfo the receiver owns).
void CheckForUpdate(HWND receiver, UINT message);
// Verifies and stages the app and, when needed, the OCR package for replacement after this process exits.
// Posts message with wParam TRUE when the receiver should quit now, FALSE on failure.
void InstallUpdate(const UpdateInfo& info, HWND receiver, UINT message);

std::wstring JsonString(std::wstring_view json, std::wstring_view key);
bool NewerVersion(std::wstring_view candidate, std::wstring_view current);
