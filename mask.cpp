#include "mask.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <new>
#include <regex>
#include <string>
#include <wincodec.h>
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

// The tile of the image enlarged scale times, as OCR takes it. Cubic scaling read over 1/3 fewer characters wrong than
// GDI HALFTONE across Malgun, Gulim, Dotum, Pretendard and D2Coding samples, and masked more numbers.
SoftwareBitmap ScaledBitmap(const Image& image, RECT tile, LONG scale, bool softenStrikes = false) {
    const UINT width = tile.right - tile.left, height = tile.bottom - tile.top;
    auto cleaned = softenStrikes ? WithSoftenedStrikethroughs(image, tile) : nullptr;
    if (!cleaned) {
        cleaned = std::make_unique<Image>(SIZE{static_cast<LONG>(width), static_cast<LONG>(height)});
        if (!cleaned->pixels) throw std::bad_alloc();
        const auto stride = static_cast<size_t>(image.info.bmiHeader.biWidth);
        const auto* from = static_cast<const DWORD*>(image.pixels) + tile.top * stride + tile.left;
        for (size_t row = 0; row < height; ++row) {
            std::copy_n(from + row * stride, width, static_cast<DWORD*>(cleaned->pixels) + row * width);
        }
    }
    const auto factory = winrt::create_instance<IWICImagingFactory>(CLSID_WICImagingFactory);
    winrt::com_ptr<IWICBitmap> bitmap;
    winrt::com_ptr<IWICBitmapScaler> scaler;
    // BGR ignores the captured pixels' zero alpha.
    winrt::check_hresult(factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGR, width * 4, width * height * 4,
                                                         static_cast<BYTE*>(cleaned->pixels), bitmap.put()));
    winrt::check_hresult(factory->CreateBitmapScaler(scaler.put()));
    const UINT outWidth = width * scale, outHeight = height * scale, bytes = outWidth * outHeight * 4;
    winrt::check_hresult(scaler->Initialize(bitmap.get(), outWidth, outHeight, WICBitmapInterpolationModeCubic));
    winrt::Windows::Storage::Streams::Buffer buffer(bytes);
    winrt::check_hresult(scaler->CopyPixels(nullptr, outWidth * 4, bytes, buffer.data()));
    buffer.Length(bytes);
    // OCR would read the undefined alpha as transparency.
    auto* pixels = reinterpret_cast<DWORD*>(buffer.data());
    for (UINT i = 0; i < outWidth * outHeight; ++i) pixels[i] |= 0xff000000;
    return SoftwareBitmap::CreateCopyFromBuffer(buffer, BitmapPixelFormat::Bgra8, outWidth, outHeight, BitmapAlphaMode::Premultiplied);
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

void ReadTile(const OcrEngine& engine, const Image& image, RECT tile, LONG scale, std::vector<RECT>& found) {
    for (const auto& line : engine.RecognizeAsync(ScaledBitmap(image, tile, scale)).get().Lines()) {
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
    for (LONG top = 0;; top += limit - overlap) {
        for (LONG left = 0;; left += limit - overlap) {
            const RECT tile{left, top, std::min(left + limit, size.cx), std::min(top + limit, size.cy)};
            ReadTile(engine, image, tile, scale, areas);
            if (tile.right == size.cx) break;
        }
        if (top + limit >= size.cy) break;
    }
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
    int number = 0;
    for (LONG y = area.top; y < area.bottom; y += stepY) {
        for (LONG x = area.left; x < area.right; x += stepX) {
            const RECT core{x, y, std::min(x + stepX, area.right), std::min(y + stepY, area.bottom)};
            auto tile = core;
            InflateRect(&tile, overlap, overlap);
            IntersectRect(&tile, &tile, &area);
            // 3x read fewer characters wrong than 2x; larger tiles fall back to what fits the engine.
            const LONG longest = std::max(tile.right - tile.left, tile.bottom - tile.top);
            const LONG scale = longest * 3 <= limit ? 3 : longest * 2 <= limit ? 2 : 1;
            for (const auto& line : engine.RecognizeAsync(ScaledBitmap(image, tile, scale, true)).get().Lines()) {
                const size_t first = words.size();
                LONG top = LONG_MAX, bottom = LONG_MIN;
                for (const auto& word : line.Words()) {
                    const auto box = ImageBox(word.BoundingRect(), tile, scale);
                    const POINT center{(box.left + box.right) / 2, (box.top + box.bottom) / 2};
                    // Each overlapped word belongs to the tile containing its center.
                    if (!PtInRect(&core, center)) continue;
                    words.push_back({box, CorrectOcrWord(std::wstring(word.Text())), number});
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

std::wstring CorrectOcrWord(std::wstring word) {
    const auto letter = [](wchar_t c) { return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); };
    for (size_t i = 0; i < word.size(); ++i) {
        const bool versionNext = i + 2 < word.size() && word[i + 1] == L'.' && Digit(word[i + 2]);
        // Windows OCR reads the 1 of v1.8 as l, I or the roman numeral six.
        if ((word[i] == L'ⅵ' || word[i] == L'Ⅵ') && versionNext && (i == 0 || !letter(word[i - 1]))) {
            word.replace(i, 1, word[i] == L'ⅵ' ? L"v1" : L"V1");
        } else if ((word[i] == L'l' || word[i] == L'I' || word[i] == L'|') && versionNext && i > 0 &&
                   (word[i - 1] == L'v' || word[i - 1] == L'V') && (i == 1 || !letter(word[i - 2]))) {
            word[i] = L'1';
        } else if ((word[i] == L'₩' || word[i] == L'￦') && i + 1 < word.size() && letter(word[i + 1])) {
            word[i] = L'\\';  // a backslash in a path; money keeps its digits after the sign
        }
    }
    return word;
}

std::optional<std::vector<RECT>> FindSensitiveRects(const Image& image) {
    return InApartment([&] { return Recognize(image); });
}

std::optional<std::vector<ReadWord>> ReadText(const Image& image, RECT area) {
    return InApartment([&] { return RecognizeText(image, area); });
}
