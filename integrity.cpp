#include "integrity.h"

#include <windows.h>
#include <bcrypt.h>
#include <array>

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
