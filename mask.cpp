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

OcrEngine CreateEngine() {
    auto engine = OcrEngine::TryCreateFromLanguage(winrt::Windows::Globalization::Language(L"ko"));
    return engine ? engine : OcrEngine::TryCreateFromUserProfileLanguages();
}

std::unique_ptr<Image> WithSoftenedStrikethroughs(const Image& source, RECT tile) {
    // shortcut: single-pixel strokes only, add thickness detection if double strokes need OCR.
    constexpr LONG minimumLength = 48, seedLength = 8, maxGap = 2;
    constexpr int tolerance = 3, contrast = 20;
    const LONG width = tile.right - tile.left;
    const LONG stride = source.info.bmiHeader.biWidth;
    const auto* pixels = static_cast<const DWORD*>(source.pixels);
    const auto* start = pixels + static_cast<size_t>(tile.top) * stride + tile.left;
    const auto green = [](DWORD pixel) { return static_cast<int>((pixel >> 8) & 0xff); };
    std::unique_ptr<Image> cleaned;
    for (LONG y = tile.top + 1; y < tile.bottom - 1; ++y) {
        const auto* row = pixels + static_cast<size_t>(y) * stride + tile.left;
        for (LONG left = 0; left <= width - minimumLength;) {
            const int ink = green(row[left]);
            const auto sameInk = [&](LONG x) { return std::abs(green(row[x]) - ink) <= tolerance; };
            LONG right = left + 1;
            while (right < width && sameInk(right)) ++right;
            if (right - left >= seedLength) {
                for (LONG x = right; x < width && x - right <= maxGap; ++x) {
                    if (sameInk(x)) right = x + 1;
                }
                const LONG length = right - left;
                if (length >= minimumLength) {
                    for (int polarity : {1, -1}) {
                        LONG above = 0, below = 0;
                        for (LONG x = left; x < right; ++x) {
                            above += polarity * (ink - green(row[x - stride])) >= contrast;
                            below += polarity * (ink - green(row[x + stride])) >= contrast;
                        }
                        // A text strike has both background gaps and glyph strokes above and below it.
                        if (std::min(above, below) * 100 < length * 35 ||
                            std::max(above, below) * 100 > length * 94) continue;
                        if (!cleaned) {
                            const LONG height = tile.bottom - tile.top;
                            cleaned = std::make_unique<Image>(SIZE{width, height});
                            if (!cleaned->pixels) return {};
                            auto* output = static_cast<DWORD*>(cleaned->pixels);
                            for (LONG i = 0; i < height; ++i) {
                                std::copy_n(start + static_cast<size_t>(i) * stride, width, output + static_cast<size_t>(i) * width);
                            }
                        }
                        auto* output = static_cast<DWORD*>(cleaned->pixels) + static_cast<size_t>(y - tile.top) * width;
                        for (LONG x = left; x < right; ++x) {
                            if (!sameInk(x)) continue;
                            const DWORD upper = row[x - stride], lower = row[x + stride];
                            output[x] = polarity * (green(upper) - green(lower)) >= 0 ? upper : lower;
                        }
                        break;
                    }
                }
            }
            left = right;
        }
    }
    return cleaned;
}

// The tile of the image in source enlarged scale times, as OCR takes it.
SoftwareBitmap ScaledBitmap(HDC source, HDC target, RECT tile, LONG scale, const Image* textSource = nullptr) {
    const auto cleaned = textSource ? WithSoftenedStrikethroughs(*textSource, tile) : nullptr;
    const SIZE size{(tile.right - tile.left) * scale, (tile.bottom - tile.top) * scale};
    Image scaled(size);
    const auto original = scaled.bitmap ? SelectObject(target, scaled.bitmap) : nullptr;
    if (!original) throw std::bad_alloc();
    SetStretchBltMode(target, HALFTONE);
    SetBrushOrgEx(target, 0, 0, nullptr);
    const auto previousSource = cleaned ? SelectObject(source, cleaned->bitmap) : nullptr;
    const bool drawn = StretchBlt(target, 0, 0, size.cx, size.cy, source,
                                  previousSource ? 0 : tile.left, previousSource ? 0 : tile.top,
                                  tile.right - tile.left, tile.bottom - tile.top, SRCCOPY) != FALSE;
    GdiFlush();
    if (previousSource) SelectObject(source, previousSource);
    SelectObject(target, original);
    if (!drawn) throw std::bad_alloc();

    const size_t count = static_cast<size_t>(size.cx) * size.cy;
    auto* pixels = static_cast<DWORD*>(scaled.pixels);
    // Captured pixels carry zero alpha, which OCR would read as fully transparent.
    for (size_t i = 0; i < count; ++i) pixels[i] |= 0xff000000;
    winrt::Windows::Storage::Streams::Buffer buffer(static_cast<uint32_t>(count * 4));
    std::memcpy(buffer.data(), pixels, count * 4);
    buffer.Length(static_cast<uint32_t>(count * 4));
    return SoftwareBitmap::CreateCopyFromBuffer(buffer, BitmapPixelFormat::Bgra8, size.cx, size.cy, BitmapAlphaMode::Premultiplied);
}

// Runs read(source, target) with the image selected into source and target free for scaling; false when GDI or read fails.
template <class Read> bool WithImageDC(const Image& image, Read read) {
    HDC source = CreateCompatibleDC(nullptr);
    HDC target = source ? CreateCompatibleDC(nullptr) : nullptr;
    const auto original = target ? SelectObject(source, image.bitmap) : nullptr;
    bool done = false;
    if (original) {
        try {
            read(source, target);
            done = true;
        } catch (...) {
        }
        SelectObject(source, original);
    }
    if (target) DeleteDC(target);
    if (source) DeleteDC(source);
    return done;
}

// Runs recognize in a WinRT apartment on this thread; nullopt when that or OCR fails.
template <class Recognize> auto InApartment(Recognize recognize) -> decltype(recognize()) {
    try {
        winrt::init_apartment();
    } catch (...) {
        return std::nullopt;
    }
    decltype(recognize()) found;
    try {
        found = recognize();
    } catch (...) {
    }
    winrt::uninit_apartment();
    return found;
}

// An OCR box in the scaled tile, back in image pixels.
RECT ImageBox(const winrt::Windows::Foundation::Rect& box, RECT tile, LONG scale) {
    return {tile.left + static_cast<LONG>(std::floor(box.X / scale)), tile.top + static_cast<LONG>(std::floor(box.Y / scale)),
            tile.left + static_cast<LONG>(std::ceil((box.X + box.Width) / scale)),
            tile.top + static_cast<LONG>(std::ceil((box.Y + box.Height) / scale))};
}

void ReadTile(const OcrEngine& engine, HDC source, HDC target, RECT tile, LONG scale, std::vector<RECT>& found) {
    for (const auto& line : engine.RecognizeAsync(ScaledBitmap(source, target, tile, scale)).get().Lines()) {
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
                const auto box = ImageBox(words[i].second, tile, scale);
                area.left = std::min(area.left, box.left);
                area.top = std::min(area.top, box.top);
                area.right = std::max(area.right, box.right);
                area.bottom = std::max(area.bottom, box.bottom);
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
    const auto engine = CreateEngine();
    if (!engine) return std::nullopt;

    // At 1x, 9-10px Malgun Gothic numbers went unread; 2x read them all. Overlap keeps a line whole in one tile.
    constexpr LONG scale = 2, overlap = 64;
    const SIZE size{image.info.bmiHeader.biWidth, -image.info.bmiHeader.biHeight};
    const LONG limit = static_cast<LONG>(OcrEngine::MaxImageDimension()) / scale;
    if (limit <= overlap || size.cx <= 0 || size.cy <= 0) return std::nullopt;

    std::vector<RECT> areas;
    const bool read = WithImageDC(image, [&](HDC source, HDC target) {
        for (LONG top = 0;; top += limit - overlap) {
            for (LONG left = 0;; left += limit - overlap) {
                const RECT tile{left, top, std::min(left + limit, size.cx), std::min(top + limit, size.cy)};
                ReadTile(engine, source, target, tile, scale, areas);
                if (tile.right == size.cx) break;
            }
            if (top + limit >= size.cy) break;
        }
    });
    if (!read) return std::nullopt;
    return areas;
}

std::optional<std::vector<ReadWord>> RecognizeText(const Image& image, RECT area) {
    const auto engine = CreateEngine();
    if (!engine) return std::nullopt;
    const RECT bounds{0, 0, image.info.bmiHeader.biWidth, -image.info.bmiHeader.biHeight};
    if (!IntersectRect(&area, &area, &bounds)) return std::vector<ReadWord>{};
    const LONG limit = static_cast<LONG>(OcrEngine::MaxImageDimension());
    constexpr LONG overlap = 32;
    if (limit <= overlap * 2) return std::nullopt;
    const auto step = [limit](LONG size) { return size <= limit ? size : limit - overlap * 2; };
    const LONG stepX = step(area.right - area.left), stepY = step(area.bottom - area.top);
    std::vector<ReadWord> words;
    const bool read = WithImageDC(image, [&](HDC source, HDC target) {
        int number = 0;
        for (LONG y = area.top; y < area.bottom; y += stepY) {
            for (LONG x = area.left; x < area.right; x += stepX) {
                const RECT core{x, y, std::min(x + stepX, area.right), std::min(y + stepY, area.bottom)};
                auto tile = core;
                InflateRect(&tile, overlap, overlap);
                IntersectRect(&tile, &tile, &area);
                const LONG scale = std::max(tile.right - tile.left, tile.bottom - tile.top) * 2 <= limit ? 2 : 1;
                for (const auto& line : engine.RecognizeAsync(ScaledBitmap(source, target, tile, scale, &image)).get().Lines()) {
                    const size_t first = words.size();
                    LONG top = LONG_MAX, bottom = LONG_MIN;
                    for (const auto& word : line.Words()) {
                        const auto box = ImageBox(word.BoundingRect(), tile, scale);
                        const POINT center{(box.left + box.right) / 2, (box.top + box.bottom) / 2};
                        // Each overlapped word belongs to the tile containing its center.
                        if (!PtInRect(&core, center)) continue;
                        words.push_back({box, std::wstring(word.Text()), number});
                        top = std::min(top, box.top);
                        bottom = std::max(bottom, box.bottom);
                    }
                    for (size_t i = first; i < words.size(); ++i) {
                        words[i].bounds.top = top;
                        words[i].bounds.bottom = bottom;
                    }
                    ++number;
                }
            }
        }
    });
    if (!read) return std::nullopt;
    return words;
}
}

std::vector<std::pair<size_t, size_t>> SensitiveRanges(std::wstring_view line) {
    struct Pattern {
        std::wregex expression;
        Kind kind;
    };
    static const std::array<Pattern, 7> patterns{{
        {std::wregex(LR"((\d{2})(\d{2})(\d{2}) ?-? ?\d{7})"), Kind::Resident},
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
    return InApartment([&] { return Recognize(image); });
}

std::optional<std::vector<ReadWord>> ReadText(const Image& image, RECT area) {
    return InApartment([&] { return RecognizeText(image, area); });
}
