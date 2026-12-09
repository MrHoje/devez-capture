#pragma once

#include <windows.h>
#include <filesystem>
#include <string_view>

inline constexpr wchar_t ocrPackageFile[] = L"DevezCapture.Ocr.dll";
struct AppOcrPackage {
    HMODULE module;
    bool present;
};
std::string_view OcrResource(HMODULE bundle, WORD id);
AppOcrPackage LoadAppOcrPackage();
HMODULE LoadOcrRuntime(HMODULE bundle);
