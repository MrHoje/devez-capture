#include "capture.h"
#include "geometry.h"
#include "mask.h"
#include "ocr_overlay.h"
#include "integrity.h"
#include "recorder.h"
#include "resource.h"
#include "ui_graphics.h"
#include "update.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <chrono>
#include <thread>
#include <objidl.h>
#include <gdiplus.h>

namespace {
bool passed = true;

void Check(bool condition, const char* description) {
    if (!condition) {
        std::fprintf(stderr, "Failed: %s\n", description);
        passed = false;
    }
}

bool Same(RECT a, RECT b) { return EqualRect(&a, &b); }

void CheckGeometry() {
    using namespace geometry;
    constexpr RECT primary{0, 0, 3840, 2160};
    constexpr RECT left{-1920, 180, 0, 1260};
    constexpr RECT above{540, -1440, 3100, 0};
    constexpr RECT desktop{-1920, -1440, 3840, 2160};
    constexpr RECT across{-200, -150, 1000, 900};
    Check(Same(DesktopSelection(desktop, {2920, 2340}, {1720, 1290}), across), "reverse drag across negative X/Y");
    Check(Same(DesktopSelection(desktop, {-30, -20}, {7000, 4500}), desktop), "overshoot clipped to virtual screen");
    const auto empty = DesktopSelection(desktop, {10, 10}, {10, 20});
    Check(IsRectEmpty(&empty), "zero-width selection");
    constexpr RECT work{0, 0, 1920, 1040};
    Check(Same(StopButtonBounds({100, 100, 500, 400}, work, {90, 30}, 8), {255, 408, 345, 438}), "stop button centered under the box");
    Check(Same(StopButtonBounds({100, 600, 1920, 1040}, work, {90, 30}, 8), {965, 562, 1055, 592}), "stop button over a box at the bottom");
    Check(Same(StopButtonBounds({0, 0, 1920, 1040}, work, {90, 30}, 8), {915, 1002, 1005, 1032}), "stop button inside a full-screen box");
    Check(Same(StopButtonBounds({1880, 100, 1920, 400}, work, {90, 30}, 8), {1830, 408, 1920, 438}), "stop button kept on screen");
    Check(Same(MonitorPixels(across, primary), {200, 150, 1200, 1050}), "4K segment offset in capture");
    Check(Same(MonitorPixels(across, left), {0, 330, 200, 1050}), "left 1080p segment offset in capture");
    Check(Same(MonitorPixels(across, above), {740, 0, 1200, 150}), "upper display segment offset in capture");
    Check(Same(MonitorPixels(desktop, {-1920, 0, -840, 1920}), {0, 1440, 1080, 3360}), "portrait display in virtual desktop");
    Check(Same(MonitorPixels({-1000, -1120, -700, -800}, left), {}), "gap does not supply pixels");

    constexpr SIZE fourK{3840, 2160};
    for (const auto dpi : {96u, 120u, 144u, 192u, 240u}) {
        const RECT viewport{0, UiPixels(32, dpi), 1641, 1003};
        const auto canvas = FitImage(fourK, viewport);
        Check(canvas.left >= viewport.left && canvas.top >= viewport.top && canvas.right <= viewport.right &&
              canvas.bottom <= viewport.bottom, "DPI-scaled title leaves a contained image canvas");
        Check(Same(ToCanvas({0, 0, fourK.cx, fourK.cy}, canvas, fourK), canvas), "image edges match canvas exactly");
        const auto first = ToImage({canvas.left - 10, canvas.top - 10}, canvas, fourK);
        const auto last = ToImage({canvas.right + 10, canvas.bottom + 10}, canvas, fourK);
        Check(first.x == 0 && first.y == 0 && last.x == fourK.cx && last.y == fourK.cy, "source-coordinate clamp");
        const auto screenNote = ToCanvas({1920, 1080, 2304, 1296}, canvas, fourK);
        const auto origin = ToImage({screenNote.left, screenNote.top}, canvas, fourK);
        Check(std::abs(origin.x - 1920) <= 2 && std::abs(origin.y - 1080) <= 2, "annotation round-trip at mixed DPI");
    }
    Check(UiPixels(40, 144) == 60 && UiPixels(16, 192) == 32, "caption and hover control scaling");
    Check(FadeAlpha(0, 1400, 400) == 255 && FadeAlpha(1399, 1400, 400) == 255 && FadeAlpha(1600, 1400, 400) == 127 &&
              FadeAlpha(1800, 1400, 400) == 0 && FadeAlpha(5000, 1400, 400) == 0, "copy notice fade");
    const auto zoomedPixel = ImagePixelAt({799, 799}, {0, 0, 800, 800}, {2, 2});
    Check(zoomedPixel.x == 1 && zoomedPixel.y == 1, "hit testing at enlarged bottom-right pixel");
    Check(Same(FitImage({1080, 1920}, {-380, 40, 980, 1040}), {19, 40, 581, 1040}), "portrait image centered in wide viewport");
    Check(Same(FitImage(fourK, {0, 32, 120, 32}), {}), "minimized viewport has no canvas");
    Check(Same(FitImage({330, 70}, {0, 32, 1536, 864}), {603, 413, 933, 483}), "small capture shown at actual pixel size");

    constexpr RECT smallWork{-1920, 0, 0, 1040};
    constexpr RECT normal{-1850, 60, -700, 740};
    Check(Same(FitWorkArea(normal, smallWork), normal), "saved placement on left monitor stays exact");
    Check(Same(FitWorkArea({4400, 220, 5800, 980}, smallWork), {-1400, 220, 0, 980}), "detached monitor recovery");
    Check(Same(FitDpiChange({-1790, 15, 2500, 1615}, smallWork), smallWork), "large 4K preview entering smaller high-DPI monitor");
    Check(Same(FitDpiChange({-60, 15, 1100, 675}, primary), {-60, 15, 1100, 675}), "valid DPI proposal can straddle monitors");
}

void CheckPngAndIcon() {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    Check(FindResourceW(instance, MAKEINTRESOURCEW(IDI_CAPTURE), RT_GROUP_ICON) != nullptr, "application icon group embedded");
    for (const auto size : {16, 24, 32, 48, 256}) {
        auto icon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_CAPTURE), IMAGE_ICON, size, size, 0));
        Check(icon != nullptr, "Windows loads ICO size");
        if (icon) DestroyIcon(icon);
    }

    Image image({3840, 2160});
    if (!image.bitmap) { Check(false, "allocate 4K DIB"); return; }
    auto* pixels = static_cast<DWORD*>(image.pixels);
    std::fill_n(pixels, 3840 * 2160, 0x00233a58);
    pixels[0] = 0x000041a0;
    pixels[2159 * 3840 + 3839] = 0x00ee3705;
    HDC dc = CreateCompatibleDC(nullptr);
    const auto original = dc ? SelectObject(dc, image.bitmap) : nullptr;
    if (!original) { if (dc) DeleteDC(dc); Check(false, "select 4K DIB"); return; }
    DrawStamp(dc, {3400, 1880, 3550, 2030}, L"75", RGB(255, 0, 0));
    GdiFlush();
    SelectObject(dc, original);
    DeleteDC(dc);

    wchar_t folder[MAX_PATH]{};
    wchar_t reservation[MAX_PATH]{};
    const auto pathLength = GetTempPathW(MAX_PATH, folder);
    if (!pathLength || pathLength >= MAX_PATH || !GetTempFileNameW(folder, L"dvc", 0, reservation)) {
        Check(false, "create isolated output path");
        return;
    }
    const std::wstring path = std::wstring(reservation) + L"-검증.png";
    DeleteFileW(reservation);
    Check(WritePng(image, path.c_str()), "encode 4K PNG");

    const auto checkPixels = [&]() {
        Gdiplus::Bitmap decoded(path.c_str());
        Gdiplus::Color top, bottom, stamp;
        return decoded.GetLastStatus() == Gdiplus::Ok && decoded.GetWidth() == 3840 && decoded.GetHeight() == 2160 &&
               decoded.GetPixel(0, 0, &top) == Gdiplus::Ok && top.GetValue() == 0xff0041a0 &&
               decoded.GetPixel(3839, 2159, &bottom) == Gdiplus::Ok && bottom.GetValue() == 0xffee3705 &&
               decoded.GetPixel(3475, 1890, &stamp) == Gdiplus::Ok && stamp.GetValue() == 0xffff0000;
    };
    Check(checkPixels(), "PNG keeps top-down pixels, opaque colors, and a stamp at original coordinates");
    if (SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY)) {
        pixels[0] = 0x00550000;
        Check(!WritePng(image, path.c_str()) && checkPixels(), "failed overwrite preserves the original PNG");
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    } else Check(false, "prepare read-only destination");
    DeleteFileW(path.c_str());
}

void CheckStampInk() {
    Image image({100, 100});
    HDC dc = CreateCompatibleDC(nullptr);
    const auto original = dc && image.bitmap ? SelectObject(dc, image.bitmap) : nullptr;
    if (!original) { if (dc) DeleteDC(dc); Check(false, "select stamp DIB"); return; }
    auto* pixels = static_cast<DWORD*>(image.pixels);
    std::fill_n(pixels, 100 * 100, 0x00808080);
    DrawStamp(dc, {0, 0, 100, 100}, L"8", RGB(255, 255, 255));
    GdiFlush();
    const bool dark = std::any_of(pixels, pixels + 100 * 100, [](DWORD pixel) { return (pixel & 0xff) < 80; });
    Check((pixels[50 * 100 + 8] & 0xffffff) == 0xffffff && dark, "white stamp keeps a dark, readable number");
    SelectObject(dc, original);
    DeleteDC(dc);
}

void CheckMasking() {
    // Dummy values only: sequential digits, formats from the guidelines, and a standard test card.
    const auto hit = [](std::wstring_view text) { return !SensitiveRanges(text).empty(); };
    Check(hit(L"주민 900101-1234567") && hit(L"9001011234567"), "resident number with and without hyphen");
    Check(!hit(L"991301-1234567") && hit(L"900101-0111111"), "impossible month rejected, any gender digit masked");
    Check(!hit(L"주문 12900101123456789"), "longer order number is not a resident number");
    Check(hit(L"연락처: O1O-1234-5678") && hit(L"010 1234 5678") && hit(L"010–1234–5678") &&
          hit(L"010•1234•5678") && hit(L"010.1234.5678") && hit(L"a.b@example.com"), "mobile number with OCR look-alikes");
    Check(hit(L"02-123-4567") && !hit(L"2024-01-15 12:30") && !hit(L"Windows 11 Pro 10.0.26200"), "landline vs dates and versions");
    Check(hit(L"4111-1111-1111-1111") && !hit(L"4111-1111-1111-1112"), "card number needs a Luhn checksum");
    Check(hit(L"여권 M12345678") && hit(L"M123A4567") && !hit(L"SKU12345678"), "passport numbers");
    Check(hit(L"00-00-000000-00") && hit(L"user@example.com"), "driver licence and email");
    const auto range = SensitiveRanges(L"전화 010-1234-5678 끝");
    Check(range.size() == 1 && range[0].first == 3 && range[0].second == 16, "match range covers only the number");
    Check(CorrectOcrWord(L"vl.8.4") == L"v1.8.4" && CorrectOcrWord(L"(VI.9.0)") == L"(V1.9.0)" &&
          CorrectOcrWord(L"ⅵ.9.0으로") == L"v1.9.0으로" && CorrectOcrWord(L"build₩bin₩Release") == L"build\\bin\\Release",
          "OCR version and path look-alikes restored");
    Check(CorrectOcrWord(L"level.5") == L"level.5" && CorrectOcrWord(L"vl") == L"vl" && CorrectOcrWord(L"₩12,500") == L"₩12,500" &&
          CorrectOcrWord(L"devl.2") == L"devl.2", "ordinary words and won amounts kept");

    Image image({520, 80});
    if (!image.bitmap) { Check(false, "allocate OCR sample"); return; }
    std::fill_n(static_cast<DWORD*>(image.pixels), 520 * 80, 0x00ffffff);
    HDC dc = CreateCompatibleDC(nullptr);
    const auto original = dc ? SelectObject(dc, image.bitmap) : nullptr;
    HFONT font = AppFont(18);
    if (!original || !font) { if (dc) DeleteDC(dc); Check(false, "draw OCR sample"); return; }
    const auto oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(0, 0, 0));
    TextOutW(dc, 10, 30, L"연락처", 3);
    TextOutW(dc, 200, 30, L"010-1234-5678", 13);
    GdiFlush();
    SelectObject(dc, oldFont);
    SelectObject(dc, original);
    DeleteObject(font);
    DeleteDC(dc);

    std::optional<std::vector<RECT>> found;
    const auto started = GetTickCount64();
    std::thread([&] { found = FindSensitiveRects(image); }).join();
    if (!found) {
        std::puts("Windows OCR unavailable: OCR masking check skipped");
        return;
    }
    std::printf("OCR on 520x80 took %llu ms\n", GetTickCount64() - started);
    Check(found->size() == 1 && (*found)[0].left >= 180 && (*found)[0].left <= 210 && (*found)[0].right >= 320,
          "OCR covers the rendered phone number and not its label");
    const auto blank = ReadText(image, {400, 0, 520, 80});
    Check(blank && blank->empty(), "a blank selection returns no words");
    const auto read = ReadText(image, {190, 0, 520, 80});
    std::wstring text;
    bool inside = read && !read->empty();
    for (const auto& word : read ? *read : std::vector<ReadWord>{}) {
        text += word.text;
        inside &= word.bounds.left >= 190 && word.bounds.top >= 20 && word.bounds.bottom <= 60;
    }
    Check(text.find(L"1234-5678") != std::wstring::npos && text.find(L"연락처") == std::wstring::npos && inside,
          "OCR words come from the dragged area, boxed where the text is drawn");

    constexpr LONG wideWidth = 10800;
    Image wide({wideWidth, 80});
    if (!wide.pixels) { Check(false, "allocate wide OCR sample"); return; }
    auto* target = static_cast<DWORD*>(wide.pixels);
    const auto* sample = static_cast<const DWORD*>(image.pixels);
    std::fill_n(target, wideWidth * 80, 0xffffff);
    for (int row = 0; row < 80; ++row) std::copy_n(sample + row * 520, 520, target + row * wideWidth + wideWidth - 520);
    const auto farEdge = ReadText(wide, {0, 0, wideWidth, 80});
    Check(farEdge && std::any_of(farEdge->begin(), farEdge->end(), [](const ReadWord& word) {
        return word.bounds.left > 10000 && word.text.find(L"1234-5678") != std::wstring::npos;
    }), "Windows OCR reaches the far side of a capture wider than one tile");

    Image struck({520, 80});
    dc = CreateCompatibleDC(nullptr);
    const auto oldBitmap = dc && struck.bitmap ? SelectObject(dc, struck.bitmap) : nullptr;
    font = CreateFontW(-17, 0, 0, 0, FW_NORMAL, FALSE, FALSE, TRUE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Malgun Gothic");
    if (oldBitmap && font) {
        auto* pixels = static_cast<DWORD*>(struck.pixels);
        std::fill_n(pixels, 520 * 40, 0x202020);
        std::fill_n(pixels + 520 * 40, 520 * 40, 0xf5f5f5);
        const auto previous = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        const std::wstring_view label = L"Release 실행 파일 빌드 Windows OCR";
        SetTextColor(dc, RGB(170, 170, 170));
        TextOutW(dc, 20, 8, label.data(), static_cast<int>(label.size()));
        SetTextColor(dc, RGB(30, 30, 30));
        TextOutW(dc, 20, 48, label.data(), static_cast<int>(label.size()));
        SelectObject(dc, previous);
        GdiFlush();
        SelectObject(dc, oldBitmap);
        const std::vector<DWORD> originalPixels(pixels, pixels + 520 * 80);
        const auto struckWords = ReadText(struck, {0, 0, 520, 80});
        if (struckWords) {
            // Unsoftened, these lines read as three stray letters; single Latin letters here vary with the scaling method.
            std::array<bool, 2> start{}, end{};
            std::array<std::wstring, 2> rows;
            for (const auto& word : *struckWords) {
                const int row = word.bounds.top < 40 ? 0 : 1;
                start[row] |= word.bounds.left >= 18 && word.bounds.left <= 30;
                end[row] |= word.bounds.left >= 260;
                rows[row] += word.text;
            }
            Check(start[0] && end[0] && start[1] && end[1] && rows[0].find(L"파일빌드") != std::wstring::npos &&
                      rows[1].find(L"파일빌드") != std::wstring::npos,
                  "OCR recovers struck-through words on light and dark backgrounds");
        } else Check(false, "read struck-through OCR sample");
        Check(std::equal(originalPixels.begin(), originalPixels.end(), pixels), "OCR leaves captured pixels unchanged");
    } else {
        Check(false, "draw struck-through OCR sample");
        if (oldBitmap) SelectObject(dc, oldBitmap);
    }
    if (font) DeleteObject(font);
    if (dc) DeleteDC(dc);
}

void CheckUpdateJson() {
    const std::wstring json = LR"({"version": "1.2.10","url":"https://x/a.exe","notes":"한 \"a\"\nb"})";
    Check(JsonString(json, L"version") == L"1.2.10", "version.json version field");
    Check(JsonString(json, L"notes") == L"한 \"a\"\nb", "version.json notes escapes");
    Check(JsonString(json, L"sha256").empty(), "missing field reads empty");
    Check(NewerVersion(L"1.2.10", L"1.2.9") && !NewerVersion(L"1.2.9", L"1.2.10") && !NewerVersion(L"1.0.0", L"1.0.0"),
          "versions compare numerically");
}

void CheckUpdateHash() {
    constexpr std::wstring_view known = L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    Check(Sha256Hex("abc") == known && Sha256Hex("abd") != known, "update validation hashes the downloaded bytes");
}

// Odd sizes are trimmed to even ones, which H.264 needs.
void CheckRecording() {
    Check(StartRecording({0, 0, 65, 49}, RGB(255, 0, 0), nullptr, 0), "start recording a screen area");
    Check(Recording() && !StartRecording({0, 0, 64, 48}, RGB(255, 0, 0), nullptr, 0), "one recording at a time");
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    auto path = StopRecording();
    WIN32_FILE_ATTRIBUTE_DATA file{};
    Check(!path.empty() && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &file) && file.nFileSizeLow > 0 &&
          !Recording(), "recording writes an MP4");
    if (path.empty()) return;
    // Replaces the clipboard with the test clip.
    const auto recorded = path;
    Check(CopyVideoToClipboard(nullptr, path) && path != recorded && path.ends_with(L".mp4") &&
          GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW(recorded.c_str()) == INVALID_FILE_ATTRIBUTES &&
          IsClipboardFormatAvailable(CF_HDROP), "recording copied to the clipboard as a dated file");
    DeleteFileW(path.c_str());
}
}

void CheckOcrOverlay() {
    const SIZE size{64, 52};
    Image image(size);
    HDC dc = CreateCompatibleDC(nullptr);
    const auto old = dc && image.bitmap ? SelectObject(dc, image.bitmap) : nullptr;
    if (!old) {
        if (dc) DeleteDC(dc);
        Check(false, "allocate OCR overlay test surface");
        return;
    }
    auto* pixels = static_cast<DWORD*>(image.pixels);
    std::fill_n(pixels, size.cx * size.cy, 0xe8e8e8);
    pixels[16 * size.cx + 19] = 0x202020;  // ink within the first word
    pixels[11 * size.cx + 10] = 0x1c1c1c;  // dark background outside the recognized lines
    const std::vector<DWORD> captured(pixels, pixels + size.cx * size.cy);
    const std::array words{ReadWord{{15, 13, 23, 20}, L"한글", 0}, ReadWord{{26, 13, 45, 20}, L"추출", 0},
                           ReadWord{{14, 30, 46, 37}, L"둘째 줄", 1}};
    const auto lines = GroupOcrLines(words);
    const RECT canvas{0, 0, size.cx, size.cy};
    PaintOcrOverlay(dc, canvas, size, words, lines, -1, -1, defaultOcrBackdropPercent);
    GdiFlush();
    const auto at = [&](int x, int y) { return pixels[y * size.cx + x] & 0xffffff; };
    Check(lines.size() == 2 && lines.front().end == 2 && Same(lines.front().bounds, {15, 13, 45, 20}),
          "OCR groups words and their selection indexes by line");
    const auto darkBackdrop = at(10, 11), lightBackdrop = at(11, 11);
    Check(at(19, 16) == 0x202020 && at(24, 16) == 0xe8e8e8 &&
          darkBackdrop >= 0x434343 && lightBackdrop <= 0x999999,
          "recognition tints light and dark backgrounds and keeps text lines intact");
    std::copy(captured.begin(), captured.end(), pixels);
    PaintOcrOverlay(dc, canvas, size, words, lines, 0, 0, defaultOcrBackdropPercent);
    GdiFlush();
    Check(at(19, 16) != 0x202020 && at(19, 16) != at(18, 16) && at(32, 16) == 0xe8e8e8 &&
          at(10, 11) == darkBackdrop && at(11, 11) == lightBackdrop,
          "selection tints its text range and keeps the backdrop tint stable");
    const auto selectedInk = at(19, 16);
    std::copy(captured.begin(), captured.end(), pixels);
    PaintOcrOverlay(dc, canvas, size, words, lines, 0, 0, 0);
    GdiFlush();
    Check(at(10, 11) == 0x1c1c1c && at(11, 11) == 0xe8e8e8 && at(19, 16) == selectedInk,
          "zero backdrop percent preserves the source and still tints selected words");
    std::copy(captured.begin(), captured.end(), pixels);
    PaintOcrOverlay(dc, canvas, size, words, lines, -1, -1, 100);
    GdiFlush();
    Check(at(10, 11) == 0x606060 && at(11, 11) == 0x606060 && at(19, 16) == 0x202020,
          "maximum backdrop percent covers only the pixels outside recognized lines");
    SelectObject(dc, old);
    DeleteDC(dc);
}

void CheckOcrControlIcon() {
    const RECT bounds{0, 0, 40, 36};
    Image image({bounds.right, bounds.bottom});
    const HDC dc = CreateCompatibleDC(nullptr);
    const auto original = dc && image.bitmap ? SelectObject(dc, image.bitmap) : nullptr;
    if (!original) {
        if (dc) DeleteDC(dc);
        Check(false, "allocate OCR icon test surface");
        return;
    }
    DrawControlIcon(dc, bounds, ControlIcon::ExtractText, false, false, 96);
    const auto idle = GetPixel(dc, 20, 18);
    Check(idle != GetPixel(dc, 1, 1) && idle != CLR_INVALID, "OCR icon has visible ink");
    DrawControlIcon(dc, bounds, ControlIcon::ExtractText, false, true, 96);
    const auto active = GetPixel(dc, 20, 18);
    Check(active != idle && active != CLR_INVALID && active != GetPixel(dc, 1, 1), "active OCR icon changes color");
    SelectObject(dc, original);
    DeleteDC(dc);
}

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (argc == 2 && std::string_view(argv[1]) == "--ocr") {
        LoadAppFont(GetModuleHandleW(nullptr));
        CheckMasking();
        CheckOcrOverlay();
        CheckOcrControlIcon();
        CheckUpdateHash();
        ReleaseAppFont();
        return passed ? 0 : 1;
    }
    CheckGeometry();
    CheckUpdateJson();
    CheckUpdateHash();
    LoadAppFont(GetModuleHandleW(nullptr));
    CheckOcrOverlay();
    CheckOcrControlIcon();
    CheckPngAndIcon();
    CheckStampInk();
    CheckMasking();
    CheckRecording();
    ReleaseAppFont();
    if (passed) std::puts("4K PNG, mixed-DPI geometry, display layouts, ICO, masking and recording checks passed");
    return passed ? 0 : 1;
}
