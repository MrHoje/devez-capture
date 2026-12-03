#include "mask.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <new>
#include <regex>
#include <string>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>

namespace {
using namespace winrt::Windows::Graphics::Imaging;
using namespace winrt::Windows::Media::Ocr;

bool Digit(wchar_t c) { return c >= L'0' && c <= L'9'; }
bool AsciiAlnum(wchar_t c) { return Digit(c) || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); }

// OCR reads digits as look-alike letters and hyphens as other dashes; every replacement keeps one character.
std::wstring Normalize(std::wstring_view line) {
    constexpr std::wstring_view dashes = L"‐‑‒–—―−－ー一•·∙ㆍ";
    std::wstring text(line);
    for (size_t i = 0; i < text.size(); ++i) {
        auto& c = text[i];
        const bool nearDigit = (i > 0 && Digit(text[i - 1])) || (i + 1 < text.size() && Digit(text[i + 1]));
        const bool betweenDigits = i > 0 && i + 1 < text.size() && Digit(text[i - 1]) && Digit(text[i + 1]);
        if (dashes.find(c) != std::wstring_view::npos || (c == L'.' && betweenDigits)) c = L'-';
        if (nearDigit && (c == L'O' || c == L'o')) c = L'0';
        else if (nearDigit && (c == L'I' || c == L'l' || c == L'|')) c = L'1';
    }
    return text;
}

bool Luhn(std::wstring_view number) {
    int sum = 0;
    bool doubled = false;
    for (auto it = number.rbegin(); it != number.rend(); ++it) {
        if (!Digit(*it)) continue;
        int digit = *it - L'0';
        if (doubled && (digit *= 2) > 9) digit -= 9;
        sum += digit;
        doubled = !doubled;
    }
    return sum % 10 == 0;
}

enum class Kind { Number, Resident, Card, Passport, Email };

void ReadTile(const OcrEngine& engine, HDC source, HDC target, RECT tile, LONG scale, std::vector<RECT>& found) {
    const SIZE size{(tile.right - tile.left) * scale, (tile.bottom - tile.top) * scale};
    Image scaled(size);
    const auto original = scaled.bitmap ? SelectObject(target, scaled.bitmap) : nullptr;
    if (!original) throw std::bad_alloc();
    SetStretchBltMode(target, HALFTONE);
    SetBrushOrgEx(target, 0, 0, nullptr);
    const bool drawn = StretchBlt(target, 0, 0, size.cx, size.cy, source, tile.left, tile.top,
                                  tile.right - tile.left, tile.bottom - tile.top, SRCCOPY) != FALSE;
    GdiFlush();
    SelectObject(target, original);
    if (!drawn) throw std::bad_alloc();

    const size_t count = static_cast<size_t>(size.cx) * size.cy;
    auto* pixels = static_cast<DWORD*>(scaled.pixels);
    // Captured pixels carry zero alpha, which OCR would read as fully transparent.
    for (size_t i = 0; i < count; ++i) pixels[i] |= 0xff000000;
    winrt::Windows::Storage::Streams::Buffer buffer(static_cast<uint32_t>(count * 4));
    std::memcpy(buffer.data(), pixels, count * 4);
    buffer.Length(static_cast<uint32_t>(count * 4));
    const auto bitmap = SoftwareBitmap::CreateCopyFromBuffer(buffer, BitmapPixelFormat::Bgra8, size.cx, size.cy,
                                                             BitmapAlphaMode::Premultiplied);

    for (const auto& line : engine.RecognizeAsync(bitmap).get().Lines()) {
        std::wstring text;
        std::vector<std::pair<size_t, winrt::Windows::Foundation::Rect>> words;
        for (const auto& word : line.Words()) {
            if (!text.empty()) text += L' ';
            words.emplace_back(text.size(), word.BoundingRect());
            text += word.Text();
        }
        for (const auto& [first, last] : SensitiveRanges(text)) {
            RECT area{LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN};
            for (size_t i = 0; i < words.size(); ++i) {
                const size_t end = i + 1 < words.size() ? words[i + 1].first : text.size();
                if (words[i].first >= last || end <= first) continue;
                const auto& box = words[i].second;
                area.left = std::min(area.left, tile.left + static_cast<LONG>(std::floor(box.X / scale)));
                area.top = std::min(area.top, tile.top + static_cast<LONG>(std::floor(box.Y / scale)));
                area.right = std::max(area.right, tile.left + static_cast<LONG>(std::ceil((box.X + box.Width) / scale)));
                area.bottom = std::max(area.bottom, tile.top + static_cast<LONG>(std::ceil((box.Y + box.Height) / scale)));
            }
            if (area.left > area.right) continue;
            InflateRect(&area, 2, 2);
            if (!IntersectRect(&area, &area, &tile)) continue;
            const POINT center{(area.left + area.right) / 2, (area.top + area.bottom) / 2};
            // Overlapping tiles read the same text twice.
            if (std::none_of(found.begin(), found.end(), [&](const RECT& known) { return PtInRect(&known, center); })) {
                found.push_back(area);
            }
        }
    }
}

std::optional<std::vector<RECT>> Recognize(const Image& image) {
    auto engine = OcrEngine::TryCreateFromLanguage(winrt::Windows::Globalization::Language(L"ko"));
    if (!engine) engine = OcrEngine::TryCreateFromUserProfileLanguages();
    if (!engine) return std::nullopt;

    // At 1x, 9-10px Malgun Gothic numbers went unread; 2x read them all. Overlap keeps a line whole in one tile.
    constexpr LONG scale = 2, overlap = 64;
    const SIZE size{image.info.bmiHeader.biWidth, -image.info.bmiHeader.biHeight};
    const LONG limit = static_cast<LONG>(OcrEngine::MaxImageDimension()) / scale;
    if (limit <= overlap || size.cx <= 0 || size.cy <= 0) return std::nullopt;

    HDC source = CreateCompatibleDC(nullptr);
    HDC target = source ? CreateCompatibleDC(nullptr) : nullptr;
    const auto original = target ? SelectObject(source, image.bitmap) : nullptr;
    std::optional<std::vector<RECT>> found;
    if (original) {
        try {
            std::vector<RECT> areas;
            for (LONG top = 0;; top += limit - overlap) {
                for (LONG left = 0;; left += limit - overlap) {
                    const RECT tile{left, top, std::min(left + limit, size.cx), std::min(top + limit, size.cy)};
                    ReadTile(engine, source, target, tile, scale, areas);
                    if (tile.right == size.cx) break;
                }
                if (top + limit >= size.cy) break;
            }
            found = std::move(areas);
        } catch (...) {
        }
        SelectObject(source, original);
    }
    if (target) DeleteDC(target);
    if (source) DeleteDC(source);
    return found;
}
}

std::vector<std::pair<size_t, size_t>> SensitiveRanges(std::wstring_view line) {
    struct Pattern {
        std::wregex expression;
        Kind kind;
    };
    static const std::array<Pattern, 7> patterns{{
        {std::wregex(LR"((\d{2})(\d{2})(\d{2}) ?-? ?[1-8]\d{6})"), Kind::Resident},
        {std::wregex(LR"(01[016789] ?-? ?\d{3,4} ?-? ?\d{4})"), Kind::Number},
        {std::wregex(LR"(0(?:2|[3-6][1-5]|70) ?- ?\d{3,4} ?- ?\d{4})"), Kind::Number},
        {std::wregex(LR"(\d{2} ?- ?\d{2} ?- ?\d{6} ?- ?\d{2})"), Kind::Number},
        {std::wregex(LR"(\d{4}(?: ?-? ?\d{4}){3})"), Kind::Card},
        {std::wregex(LR"([A-Z]\d{8}|[A-Z]\d{3}[A-Z]\d{4})"), Kind::Passport},
        {std::wregex(LR"([A-Za-z0-9._%+-]+@[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)+)"), Kind::Email},
    }};
    const auto text = Normalize(line);
    std::vector<std::pair<size_t, size_t>> ranges;
    for (const auto& [expression, kind] : patterns) {
        for (std::wcregex_iterator it(text.data(), text.data() + text.size(), expression), end; it != end; ++it) {
            const auto& match = *it;
            const auto first = static_cast<size_t>(match.position());
            const auto last = first + static_cast<size_t>(match.length());
            const auto joined = [&](wchar_t c) { return kind == Kind::Passport ? AsciiAlnum(c) : Digit(c); };
            if (kind != Kind::Email && ((first > 0 && joined(text[first - 1])) || (last < text.size() && joined(text[last])))) continue;
            if (kind == Kind::Resident) {
                const int month = std::stoi(match[2].str()), day = std::stoi(match[3].str());
                if (month < 1 || month > 12 || day < 1 || day > 31) continue;
            }
            if (kind == Kind::Card && !Luhn(match.str())) continue;
            ranges.emplace_back(first, last);
        }
    }
    return ranges;
}

std::optional<std::vector<RECT>> FindSensitiveRects(const Image& image) {
    try {
        winrt::init_apartment();
    } catch (...) {
        return std::nullopt;
    }
    std::optional<std::vector<RECT>> found;
    try {
        found = Recognize(image);
    } catch (...) {
    }
    winrt::uninit_apartment();
    return found;
}
