#pragma once

#include <windows.h>
#include <filesystem>
#include <string>
#include <string_view>

std::wstring Sha256Hex(std::string_view data);
bool MatchesSha256(HANDLE file, std::wstring_view expected);
bool MatchesSha256(const std::filesystem::path& path, std::wstring_view expected);
