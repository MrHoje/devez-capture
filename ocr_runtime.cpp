#include "ocr_runtime.h"
#include "ocr_resources.h"
#include "integrity.h"
#include "ocr_hash.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <shlobj.h>
#include <winrt/base.h>

namespace {
namespace fs = std::filesystem;

winrt::file_handle OpenMatchingFile(const fs::path& path, std::string_view bytes) {
    winrt::file_handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file.get(), &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
        info.nFileSizeHigh || info.nFileSizeLow != bytes.size()) return {};
    std::array<char, 65536> buffer;
    for (size_t offset = 0; offset < bytes.size();) {
        const DWORD count = static_cast<DWORD>(std::min(buffer.size(), bytes.size() - offset));
        DWORD read{};
        if (!ReadFile(file.get(), buffer.data(), count, &read, nullptr) ||
            read != count || bytes.substr(offset, read) != std::string_view(buffer.data(), read)) return {};
        offset += read;
    }
    return file;
}

winrt::file_handle StageDll(const fs::path& path, std::string_view bytes) {
    if (auto file = OpenMatchingFile(path, bytes)) return file;
    GUID id{};
    wchar_t suffix[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, suffix, std::size(suffix))) return {};
    const fs::path staging = path.wstring() + suffix + L".tmp";
    winrt::file_handle file(CreateFileW(staging.c_str(), GENERIC_WRITE, 0, nullptr,
                                       CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return {};
    DWORD written{};
    const bool saved = WriteFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                       written == bytes.size() && FlushFileBuffers(file.get());
    file.close();
    if (!saved || !MoveFileExW(staging.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        DeleteFileW(staging.c_str());
    return OpenMatchingFile(path, bytes);
}

fs::path OcrCache() {
    PWSTR profile{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &profile))) return {};
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> local(profile, CoTaskMemFree);
    auto cache = fs::path(local.get()) / L"DevezCapture" / L"OCR" / ("ort-" DEVEZ_ORT_VERSION);
    fs::create_directories(cache);
    return cache;
}
}

std::string_view OcrResource(HMODULE bundle, WORD id) {
    if (!bundle) return {};
    const auto resource = FindResourceW(bundle, MAKEINTRESOURCEW(id), RT_RCDATA);
    const auto data = resource ? LoadResource(bundle, resource) : nullptr;
    const auto bytes = data ? static_cast<const char*>(LockResource(data)) : nullptr;
    return bytes ? std::string_view(bytes, SizeofResource(bundle, resource)) : std::string_view{};
}

AppOcrPackage LoadAppOcrPackage() {
    std::wstring executable(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) return {nullptr, false};
    executable.resize(length);
    const auto installed = fs::path(executable).parent_path() / ocrPackageFile;
    constexpr DWORD dataOnly = LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE;
    const winrt::file_handle package(CreateFileW(installed.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                                 OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    const auto error = package ? ERROR_SUCCESS : GetLastError();
    if (package && MatchesSha256(package.get(), DEVEZ_OCR_SHA256))
        return {LoadLibraryExW(installed.c_str(), nullptr, dataOnly), true};

    return {nullptr, error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND};
}

HMODULE LoadOcrRuntime(HMODULE bundle) {
    const auto cache = OcrCache();
    if (cache.empty()) return nullptr;

    constexpr std::pair<WORD, const wchar_t*> dlls[]{
        {OCR_VCRUNTIME, L"vcruntime140.dll"}, {OCR_VCRUNTIME_1, L"vcruntime140_1.dll"},
        {OCR_MSVCP, L"msvcp140.dll"}, {OCR_MSVCP_1, L"msvcp140_1.dll"},
        {OCR_ORT_SHARED, L"onnxruntime_providers_shared.dll"}, {OCR_RUNTIME, L"onnxruntime.dll"},
    };
    std::array<winrt::file_handle, std::size(dlls)> locked;
    for (size_t i = 0; i < std::size(dlls); ++i) {
        const auto bytes = OcrResource(bundle, dlls[i].first);
        if (bytes.empty()) return nullptr;
        locked[i] = StageDll(cache / dlls[i].second, bytes);
        if (!locked[i]) return nullptr;
    }

    // Load only verified app-local DLLs and system dependencies, without searching the cache directory.
    std::array<HMODULE, std::size(dlls)> modules{};
    for (size_t i = 0; i < modules.size(); ++i) {
        modules[i] = LoadLibraryExW((cache / dlls[i].second).c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!modules[i]) {
            while (i > 0) FreeLibrary(modules[--i]);
            return nullptr;
        }
    }
    return modules.back();  // The sessions and their DLLs live for the process lifetime.
}
