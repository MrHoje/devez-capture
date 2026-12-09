#include "integrity.h"

#include <bcrypt.h>
#include <array>
#include <winrt/base.h>

std::wstring Sha256Hex(std::string_view data) {
    std::array<unsigned char, 32> hash{};
    if (data.size() > MAXDWORD ||
        !BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                                   reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(data.size()),
                                   hash.data(), static_cast<ULONG>(hash.size())))) return {};
    std::wstring hex;
    for (const auto byte : hash) {
        hex += L"0123456789abcdef"[byte >> 4];
        hex += L"0123456789abcdef"[byte & 15];
    }
    return hex;
}

bool MatchesSha256(HANDLE file, std::wstring_view expected) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (expected.size() != 64 || !GetFileInformationByHandle(file, &info) || info.nFileSizeHigh || !info.nFileSizeLow ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) return false;
    const auto mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) return false;
    const auto bytes = static_cast<const char*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, info.nFileSizeLow));
    const auto digest = bytes ? Sha256Hex({bytes, info.nFileSizeLow}) : std::wstring{};
    if (bytes) UnmapViewOfFile(bytes);
    CloseHandle(mapping);
    return digest == expected;
}

bool MatchesSha256(const std::filesystem::path& path, std::wstring_view expected) {
    const winrt::file_handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                              OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    return file && MatchesSha256(file.get(), expected);
}
