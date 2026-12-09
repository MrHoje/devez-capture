#include "update.h"
#include "version.h"
#include "integrity.h"

#include <objbase.h>
#include <winhttp.h>

#include <array>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <memory>
#include <optional>
#include <thread>

namespace {
// Must match the R2 object keys in 배포.md.
constexpr wchar_t versionUrl[] = L"https://pub-37da98a9e72d4514aed3533375fb7368.r2.dev/devezcapture/version.json";

struct InternetClose {
    void operator()(HINTERNET handle) const { WinHttpCloseHandle(handle); }
};
using Internet = std::unique_ptr<void, InternetClose>;

std::optional<std::string> Download(const std::wstring& url) {
    URL_COMPONENTS parts{sizeof(parts)};
    parts.dwHostNameLength = parts.dwUrlPathLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) return {};
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    const Internet session(WinHttpOpen(L"DevezCapture", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
    if (!session) return {};
    WinHttpSetTimeouts(session.get(), 10000, 10000, 10000, 60000);
    const Internet connection(WinHttpConnect(session.get(), host.c_str(), parts.nPort, 0));
    // The path pointer runs to the end of the URL, so it keeps the query string.
    const Internet request(connection ? WinHttpOpenRequest(connection.get(), L"GET", parts.lpszUrlPath, nullptr,
                                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                           parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                                      : nullptr);
    if (!request || !WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr)) return {};
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) || status != 200) return {};
    std::string body;
    for (;;) {
        std::array<char, 65536> buffer;
        DWORD read = 0;
        if (!WinHttpReadData(request.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read)) return {};
        if (!read) return body;
        body.append(buffer.data(), read);
    }
}

std::wstring Widen(std::string_view text) {
    std::wstring wide(text.size(), L'\0');
    wide.resize(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), static_cast<int>(wide.size())));
    return wide;
}

std::string Utf8(std::wstring_view text) {
    std::string narrow(text.size() * 3, '\0');
    narrow.resize(WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), narrow.data(),
                                      static_cast<int>(narrow.size()), nullptr, nullptr));
    return narrow;
}

// PowerShell single-quoted literal.
std::wstring Quoted(std::wstring text) {
    for (size_t at = 0; (at = text.find(L'\'', at)) != std::wstring::npos; at += 2) text.insert(at, 1, L'\'');
    return L"'" + text + L"'";
}

bool SaveFile(const std::wstring& path, std::string_view data) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    return file.write(data.data(), static_cast<std::streamsize>(data.size())) && file.flush();
}

std::wstring NormalizedSha(std::wstring sha) {
    for (auto& c : sha) if (c >= L'A' && c <= L'F') c += L'a' - L'A';
    if (sha.size() != 64 || sha.find_first_not_of(L"0123456789abcdef") != std::wstring::npos) return {};
    return sha;
}

bool DownloadVerified(const std::wstring& url, const std::wstring& sha, const std::wstring& path) {
    if (url.empty() || sha.empty()) return false;
    const auto data = Download(url);
    return data && !data->empty() && Sha256Hex(*data) == sha && SaveFile(path, *data);
}

}

std::wstring JsonString(std::wstring_view json, std::wstring_view key) {
    const std::wstring name = L"\"" + std::wstring(key) + L"\"";
    size_t at = json.find(name);
    if (at == std::wstring_view::npos) return {};
    at = json.find_first_not_of(L" \t\r\n", at + name.size());
    if (at == std::wstring_view::npos || json[at] != L':') return {};
    at = json.find_first_not_of(L" \t\r\n", at + 1);
    if (at == std::wstring_view::npos || json[at] != L'"') return {};
    std::wstring value;
    for (++at; at < json.size() && json[at] != L'"'; ++at) {
        if (json[at] != L'\\' || ++at >= json.size()) {
            value += json[at];
            continue;
        }
        switch (json[at]) {
        case L'n': value += L'\n'; break;
        case L't': value += L'\t'; break;
        case L'u':
            if (at + 4 >= json.size()) return {};
            value += static_cast<wchar_t>(std::wcstol(std::wstring(json.substr(at + 1, 4)).c_str(), nullptr, 16));
            at += 4;
            break;
        default: value += json[at]; break;  // \" \\ \/
        }
    }
    return value;
}

bool NewerVersion(std::wstring_view candidate, std::wstring_view current) {
    const auto parse = [](std::wstring_view text) {
        std::array<int, 3> parts{};
        size_t part = 0;
        for (const wchar_t c : text) {
            if (c == L'.' && ++part == parts.size()) break;
            if (std::iswdigit(c)) parts[part] = parts[part] * 10 + (c - L'0');
        }
        return parts;
    };
    return parse(candidate) > parse(current);
}

void CheckForUpdate(HWND receiver, UINT message) {
    std::thread([receiver, message] {
        auto info = std::make_unique<UpdateInfo>();
        // r2.dev edges may serve a stale version.json, so every check busts the cache.
        if (const auto body = Download(std::wstring(versionUrl) + L"?t=" + std::to_wstring(GetTickCount64()))) {
            const auto json = Widen(*body);
            info->version = JsonString(json, L"version");
            info->url = JsonString(json, L"url");
            info->sha256 = JsonString(json, L"sha256");
            info->notes = JsonString(json, L"notes");
        }
        if (info->version.empty() || info->url.empty()) PostMessageW(receiver, message, 0, 0);
        else if (!NewerVersion(info->version, APP_VERSION)) PostMessageW(receiver, message, 1, 0);
        else if (PostMessageW(receiver, message, 2, reinterpret_cast<LPARAM>(info.get()))) info.release();
    }).detach();
}

void InstallUpdate(const UpdateInfo& info, HWND receiver, UINT message) {
    std::thread([info, receiver, message] {
        wchar_t temp[MAX_PATH]{}, current[MAX_PATH * 2]{};
        GUID id{};
        wchar_t suffix[40]{};
        const auto tempLength = GetTempPathW(MAX_PATH, temp);
        const auto nameLength = GetModuleFileNameW(nullptr, current, MAX_PATH * 2);
        if (!tempLength || tempLength >= MAX_PATH || !nameLength || nameLength >= MAX_PATH * 2 ||
            FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, suffix, std::size(suffix))) {
            PostMessageW(receiver, message, FALSE, 0);
            return;
        }
        const std::wstring base = std::wstring(temp) + L"DevezCapture-update-" + suffix;
        const auto fresh = base + L".exe";
        const auto script = base + L".ps1";
        const auto appSha = NormalizedSha(info.sha256);
        bool ready = DownloadVerified(info.url, appSha, fresh);
        if (ready) {
            // Stage on the install volume so a failed copy leaves the running version intact.
            const std::wstring body =
                L"$src = " + Quoted(fresh) + L"\r\n$dst = " + Quoted(current) + L"\r\n"
                L"$appSha = " + Quoted(appSha) + L"\r\n"
                L"$stage = $dst + '.' + [guid]::NewGuid().ToString('N') + '.tmp'\r\n"
                L"$backup = $stage + '.bak'\r\n"
                L"$ok = $false\r\n"
                L"try {\r\n"
                L"    [IO.File]::Copy($src, $stage)\r\n"
                L"    if ((Get-FileHash -LiteralPath $stage -Algorithm SHA256 -ErrorAction Stop).Hash -ne $appSha) { throw 'App hash mismatch' }\r\n"
                L"    Wait-Process -Id " + std::to_wstring(GetCurrentProcessId()) + L" -Timeout 15 -ErrorAction SilentlyContinue\r\n"
                L"    for ($i = 0; $i -lt 30; $i++) {\r\n"
                L"        try {\r\n"
                L"            [IO.File]::Replace($stage, $dst, $backup, $true); $ok = $true; break\r\n"
                L"        } catch {\r\n"
                L"            if (![IO.File]::Exists($dst) -and [IO.File]::Exists($backup)) { [IO.File]::Move($backup, $dst) }\r\n"
                L"            Start-Sleep -Milliseconds 500\r\n"
                L"        }\r\n"
                L"    }\r\n"
                L"} catch { } finally {\r\n"
                L"    Remove-Item -LiteralPath $src, $stage, $PSCommandPath -ErrorAction SilentlyContinue\r\n"
                L"    if ($ok) { Remove-Item -LiteralPath $backup -ErrorAction SilentlyContinue }\r\n"
                L"}\r\n"
                L"if ($ok) { Start-Process -FilePath $dst -ArgumentList '--updated' -WindowStyle Hidden }\r\n"
                L"else { Start-Process -FilePath $dst -ArgumentList '--update-failed' -WindowStyle Hidden }\r\n";
            // Windows PowerShell 5.1 reads a script without a BOM as ANSI and would mangle a Korean path.
            ready = SaveFile(script, "\xEF\xBB\xBF" + Utf8(body));
        }
        if (ready) {
            std::wstring command = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" +
                                   script + L"\"";
            STARTUPINFOW startup{sizeof(startup)};
            PROCESS_INFORMATION process{};
            ready = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                                   &startup, &process) != FALSE;
            if (ready) {
                CloseHandle(process.hThread);
                CloseHandle(process.hProcess);
            }
        }
        if (!ready) {
            DeleteFileW(fresh.c_str());
            DeleteFileW(script.c_str());
        }
        PostMessageW(receiver, message, ready, 0);
    }).detach();
}
