#include "preview.h"
#include "drag_outline.h"
#include "geometry.h"
#include "mask.h"
#include "ocr_overlay.h"
#include "ui_graphics.h"
#include "resource.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <commctrl.h>
#include <commdlg.h>
#include <cstring>
#include <dwmapi.h>
#include <imm.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <windowsx.h>

HWND preview;

namespace {
using geometry::ToCanvas;
using geometry::ToImage;
constexpr wchar_t previewClass[] = L"DevezCapture.Preview";
wchar_t capturedAt[20]{};  // 제목 맨 앞에 보이는 캡처 시각 "YYYY-MM-DD HH:MM:SS"

std::wstring titleStatus;  // the title after the capture time; the status bar shows it after the turn buttons

void SetTitle(HWND window, std::wstring_view status = {}) {
    titleStatus = status;
    std::wstring title = capturedAt;
    if (!status.empty()) title.append(L" · ").append(status);
    SetWindowTextW(window, title.c_str());
}
constexpr wchar_t settingsKey[] = L"Software\\Devez Capture";
constexpr DWORD previewStyle = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
constexpr DWORD previewExStyle = WS_EX_APPWINDOW;
constexpr COLORREF red = RGB(255, 0, 0);
constexpr UINT_PTR minimizeButton = 20;
constexpr UINT_PTR maximizeButton = 21;
constexpr UINT_PTR closeButton = 22;
constexpr UINT_PTR settingsButton = 23;
constexpr UINT_PTR updateButton = 24;
constexpr UINT_PTR ocrButton = 25;
constexpr wchar_t strokeKey[] = L"BorderThickness";
constexpr wchar_t fontKey[] = L"TextSize";
constexpr wchar_t stampKey[] = L"StampSize";
// Stamp modifier key (the variable names still say text from when this key drew text).
constexpr wchar_t textModifierKey[] = L"StampKey";
constexpr wchar_t plainBoxKey[] = L"PlainBoxKey";
constexpr wchar_t arrowKey[] = L"ArrowKey";
constexpr wchar_t mosaicKey[] = L"MosaicKey";
constexpr wchar_t lineKey[] = L"LineKey";
constexpr wchar_t ocrKey[] = L"OcrKey";
constexpr wchar_t ocrBackdropKey[] = L"OcrBackdropPercent";
constexpr COLORREF emptyArea = RGB(232, 232, 232);  // gray only: the image shadow is mixed from its red channel
constexpr COLORREF selectionFrame = RGB(0, 120, 215);
constexpr COLORREF windowBorder = RGB(112, 112, 112);
constexpr COLORREF headerLine = RGB(224, 224, 224);  // under the tab strip and over the status bar
// Box, stamp and text share one color; the key keeps the name the border color was saved under.
constexpr wchar_t colorKey[] = L"BorderColor";
COLORREF noteColor = red;
constexpr UINT_PTR caretTimer = 1001;
constexpr UINT_PTR autoCopyTimer = 1002;
constexpr UINT_PTR copyToastTimer = 1003;
constexpr UINT editorReflow = WM_APP + 4;
constexpr UINT maskFound = WM_APP + 5;
constexpr UINT previewPresented = WM_APP + 6;
constexpr UINT ocrFound = WM_APP + 7;
constexpr UINT sizeEntered = WM_APP + 8;  // wParam: TRUE applies the typed size, FALSE drops it

enum class Tool { None, Box, Text, Stamp, Mask, Arrow, Mosaic, Picture };

struct OcrResult {
    unsigned request;
    std::optional<std::vector<ReadWord>> words;
};
unsigned ocrRequest;  // cancelling or changing captures invalidates an in-flight result
enum class OcrPhase { Off, WaitForMask, Reading, Selecting };
OcrPhase ocrPhase;
int ocrBackdropPercent = defaultOcrBackdropPercent;
std::vector<ReadWord> ocrWords;
std::vector<OcrLine> ocrLines;
int ocrAnchor = -1, ocrFocus = -1;  // the selection runs between these word indexes; -1 is none
bool ocrSelecting;
void ReadEntireCapture(HWND window);
void CloseOcrText();

struct MaskResult {
    unsigned generation;
    std::optional<std::vector<RECT>> areas;
};
unsigned maskGeneration;
bool masking;
unsigned pendingMask;  // generation the shown capture's masking waits for
bool copyAfterMask;
bool saveAfterMask;
bool autoMask = true;
constexpr wchar_t autoMaskKey[] = L"AutoMask";
bool autoSave;
std::wstring saveFolder;
std::wstring autoSavePath;  // where the shown capture is saved once its masking ends; empty when nothing is due
constexpr wchar_t autoSaveKey[] = L"AutoSave";
constexpr wchar_t saveFolderKey[] = L"SaveFolder";

constexpr int WheelSize(bool text, int current, int steps) {
    return std::clamp(current + (text ? 2 : 1) * steps, text ? 8 : 1, text ? 200 : 40);
}

static_assert(WheelSize(false, 2, -2) == 1 && WheelSize(true, 24, 1) == 26);

struct Annotation {
    RECT bounds{};
    Tool tool = Tool::None;
    int size{};
    std::wstring text;
    bool filled{};  // Box only: painted solid in the note color
    bool plain{};  // Arrow only: a line with no head
    std::shared_ptr<const Image> picture;  // Picture only: the pasted image, stretched over bounds
};
// An arrow keeps its tail in bounds' left/top and its tip in right/bottom, so its bounds may be inverted.

constexpr RECT Normalized(RECT bounds) { return geometry::DragBounds({bounds.left, bounds.top}, {bounds.right, bounds.bottom}); }
// Head length in image pixels for an arrow drawn `size` thick.
constexpr int ArrowHead(int size) { return std::max(12, size * 5); }

// Squared distance from a point to the segment a-b, for picking thin arrows.
constexpr long long SegmentDistance2(POINT a, POINT b, POINT p) {
    const long long dx = b.x - a.x, dy = b.y - a.y, px = p.x - a.x, py = p.y - a.y;
    const long long length = dx * dx + dy * dy;
    const long long t = length ? std::clamp(px * dx + py * dy, 0LL, length) : 0;
    // Scaled by length so the projection stays in integers.
    const long long ex = px * (length ? length : 1) - t * dx, ey = py * (length ? length : 1) - t * dy;
    return length ? (ex * ex + ey * ey) / (length * length) : px * px + py * py;
}

static_assert(SegmentDistance2({0, 0}, {10, 0}, {5, 3}) == 9 && SegmentDistance2({0, 0}, {10, 0}, {13, 4}) == 25 &&
              SegmentDistance2({5, 5}, {5, 5}, {8, 9}) == 25 && Normalized({10, 20, 0, 5}).left == 0);

// A quarter turn of image coordinates, which run along pixel edges from 0 to cx and cy; the turned image is cy wide.
constexpr POINT RotatedPoint(POINT point, SIZE size, bool clockwise) {
    return clockwise ? POINT{size.cy - point.y, point.x} : POINT{point.y, size.cx - point.x};
}
// Both corners turned in place, so an arrow keeps its tail and tip; Normalized gives the turned area.
constexpr RECT RotatedRect(RECT bounds, SIZE size, bool clockwise) {
    const auto a = RotatedPoint({bounds.left, bounds.top}, size, clockwise);
    const auto b = RotatedPoint({bounds.right, bounds.bottom}, size, clockwise);
    return {a.x, a.y, b.x, b.y};
}

// Pixel (0, 0) of a 4 x 2 image goes to (1, 0) clockwise and (0, 3) the other way, as RotateShown copies it.
static_assert(Normalized(RotatedRect({0, 0, 1, 1}, {4, 2}, true)).left == 1 &&
              Normalized(RotatedRect({0, 0, 1, 1}, {4, 2}, false)).top == 3 &&
              RotatedRect({0, 0, 3, 1}, {4, 2}, true).right == 1 &&
              RotatedPoint(RotatedPoint({3, 1}, {4, 2}, true), {2, 4}, false).x == 3);
// Typed sizes: "W x H" (x, X, ×, * or a comma between), or a width alone keeping the shape; {} when it is not one.
constexpr SIZE ParseSize(std::wstring_view text, SIZE current) {
    LONG numbers[2]{};
    int count = 0;
    bool digits = false;
    for (const wchar_t c : text) {
        if (c >= L'0' && c <= L'9') {
            if (count == 2 || numbers[count] > 100000) return {};
            numbers[count] = numbers[count] * 10 + (c - L'0');
            digits = true;
        } else if (c == L' ') {
            continue;
        } else if ((c == L'x' || c == L'X' || c == L'×' || c == L'*' || c == L',') && digits && count == 0) {
            ++count;
            digits = false;
        } else return {};
    }
    if (!digits || current.cx <= 0) return {};
    const LONG width = numbers[0];
    const LONG height = count ? numbers[1] : static_cast<LONG>((static_cast<long long>(current.cy) * width + current.cx / 2) / current.cx);
    if (width < 1 || height < 1 || width > 16384 || height > 16384) return {};
    return {width, height};
}

static_assert(ParseSize(L"1280 x 720", {1920, 1080}).cy == 720 && ParseSize(L"960", {1920, 1080}).cy == 540 &&
              ParseSize(L"800×600", {1, 1}).cx == 800 && ParseSize(L"0x5", {1, 1}).cx == 0 && ParseSize(L"x5", {1, 1}).cx == 0 &&
              ParseSize(L"5x", {1, 1}).cx == 0 && ParseSize(L"20000", {1, 1}).cx == 0 && ParseSize(L"12a", {1, 1}).cx == 0);

enum class Change { Add, Remove, Edit, Image };
struct UndoEntry {
    Change change;
    int index;  // Image: 0 or 1 for a turn left or right, which keeps no pixels; -1 otherwise
    Annotation before;
    std::unique_ptr<Image> image;  // Image: the capture before a crop, border or resize
    std::vector<Annotation> notes;  // Image: every note as it was
};

struct PaintBitmap {
    HDC dc{};
    HBITMAP bitmap{};

    bool Create(HDC target, LONG width, LONG height) {
        dc = CreateCompatibleDC(target);
        bitmap = dc ? CreateCompatibleBitmap(target, width, height) : nullptr;
        return bitmap && SelectObject(dc, bitmap);
    }

    ~PaintBitmap() {
        if (dc) DeleteDC(dc);
        if (bitmap) DeleteObject(bitmap);
    }
};

std::unique_ptr<Image> latest;
bool captureExcluded;
bool basicFrame;  // DWM has not drawn the frame since SetPreviewCaptureExcluded turned it off
std::unique_ptr<Image> fittedView;  // latest shrunk to the fitted canvas; see FittedImage
DragOutline draftGuide;
std::vector<Annotation> annotations;
std::vector<UndoEntry> history;
Annotation draft;
int selected = -1;
std::optional<Annotation> copiedNote;  // note held by Ctrl+C/X for Ctrl+V
// Capture held by Ctrl+C for Ctrl+V to combine, since auto copies keep replacing the clipboard.
std::shared_ptr<const Image> copiedImage;
DWORD copySequence;  // clipboard sequence at the last Ctrl+C here; a newer image there came from another app
int stroke = 2;
int fontSize = 24;
int stampSize = 40;
// Boxes and stamps count apart, each from its highest number still on the image; clearing them restarts at 1.
int NextStamp(Tool tool) {
    int highest = 0;
    for (const auto& note : annotations)
        if (note.tool == tool) highest = std::max(highest, _wtoi(note.text.c_str()));
    return highest + 1;
}
// Image rect in client pixels while zoomed with Ctrl+wheel; empty means fit to the window.
RECT zoomView{};

// The shown capture lives in the globals above; its slot holds the empties until SwapActive trades them back.
struct Tab {
    std::unique_ptr<Image> image;
    std::vector<Annotation> annotations;
    std::vector<UndoEntry> history;
    wchar_t capturedAt[20]{};
    RECT zoomView{};
    bool masking{};
    unsigned pendingMask{};
    std::wstring autoSavePath;
    std::unique_ptr<Image> thumb;  // stays in the slot; SwapActive leaves it alone
};
constexpr size_t maxTabs = 10;
std::vector<Tab> tabs;
int activeTab = -1;
int hotTab = -1;  // tab under the pointer
int pressedTab = -1;  // tab held by the left button; dropping it on another tab or the image combines them
POINT tabPress;
POINT tabCursor;
bool tabDragging;

void SwapActive() {
    auto& tab = tabs[activeTab];
    std::swap(latest, tab.image);
    std::swap(annotations, tab.annotations);
    std::swap(history, tab.history);
    std::swap(capturedAt, tab.capturedAt);
    std::swap(zoomView, tab.zoomView);
    std::swap(masking, tab.masking);
    std::swap(pendingMask, tab.pendingMask);
    std::swap(autoSavePath, tab.autoSavePath);
    fittedView.reset();
}
UINT textModifier = VK_MENU;
UINT plainBoxModifier = VK_CONTROL;
UINT arrowModifier = VK_SHIFT;
UINT mosaicModifier = 'M';
UINT lineModifier = 'L';
UINT ocrModifier = 'T';
// Stamp, plain box, arrow, mosaic, line and text reading, in the order the registry values are read.
constexpr std::array<UINT, 6> defaultToolKeys{VK_MENU, VK_CONTROL, VK_SHIFT, 'M', 'L', 'T'};

// Held tools keep their existing keys. The last key starts OCR on its own.
constexpr std::array<UINT, 6> DistinctToolKeys(std::array<UINT, 6> keys) {
    for (size_t i = 1; i + 1 < keys.size(); ++i) {
        const auto used = [&keys, i](UINT key) {
            for (size_t j = 0; j < i; ++j) if (keys[j] == key) return true;
            return false;
        };
        if (!used(keys[i])) continue;
        for (const UINT key : defaultToolKeys) {
            if (!used(key)) {
                keys[i] = key;
                break;
            }
        }
    }
    const auto taken = [&](UINT key) { return std::find(keys.begin(), keys.end() - 1, key) != keys.end() - 1; };
    if (!IsOcrKey(keys.back()) || taken(keys.back())) {
        keys.back() = 'T';
        if (taken(keys.back())) {
            for (const auto& [key, label] : textKeys) {
                if (IsOcrKey(key) && !taken(key)) {
                    keys.back() = key;
                    break;
                }
            }
        }
    }
    return keys;
}

static_assert(DistinctToolKeys({VK_CONTROL, VK_CONTROL, VK_SHIFT, 'M', 'L', 'T'})[1] == VK_MENU &&
              DistinctToolKeys({VK_MENU, VK_CONTROL, 'M', 'M', 'L', 'T'})[3] == VK_SHIFT &&
              DistinctToolKeys({'Q', VK_CONTROL, VK_SHIFT, 'Q', 'L', 'T'})[3] == VK_MENU &&
              DistinctToolKeys({VK_MENU, VK_CONTROL, VK_SHIFT, 'M', 'M', 'T'})[4] == 'L' &&
              DistinctToolKeys({VK_MENU, VK_CONTROL, VK_SHIFT, 'M', 'L', 'L'})[5] == 'T' &&
              DistinctToolKeys({VK_SPACE, VK_CONTROL, VK_SHIFT, 'T', 'L', VK_MENU})[5] == 'A');
int wheel = 0;
int wheelNote = -1;
size_t wheelHistory;
POINT dragStart;
bool paintDraft;
bool composing;
bool reflowPending;
bool newText;
HWND editor;
bool caretLit;
RECT caretBounds;
RECT editorFrame;
int editorFontHeight;
Annotation editBefore;
HFONT editorFont;
RECT savedBounds;
bool savedMaximized;
std::array<HWND, 3> captionButtons{};  // minimize, maximize, close
constexpr int captionCount = 3;
constexpr int minPreviewWidth = 320;
std::array<HWND, 3> toolButtons{};  // update, text extraction, settings
bool updateAvailable;
constexpr int updateWidth = 88;  // icon plus the "업데이트" label
std::array<RECT, 2> rotateButtons{};  // turn left, turn right: where the status bar last drew them, empty when hidden
int hotRotate = -1;
RECT sizeLabel{};  // where the status bar last drew the image size; double-clicking it types a new size
HWND sizeEditor;
HFONT sizeEditorFont;
int cropHandle = -1;  // image handle being dragged, in handleSides order
RECT cropFrame{};  // the area the drag keeps, in client pixels
// Resize handles clockwise from the top-left corner, as the side each one pulls.
constexpr std::array<POINT, 8> handleSides{{{-1, -1}, {0, -1}, {1, -1}, {1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}}};
struct Adjustment {
    int index = -1;
    int handle = -1;  // -1 moves the note
    bool dragging{};
    POINT click{};
    POINT start{};
    Annotation before;
} adjustment;

void Select(int index);

void TrackLeave(HWND window) {
    TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, window, 0};
    TrackMouseEvent(&tracking);
}

int UiScale(HWND window, int pixels) {
    return geometry::UiPixels(pixels, GetDpiForWindow(window));
}

RECT CaptionRect(HWND window) {
    RECT client{};
    GetClientRect(window, &client);
    client.bottom = std::min<LONG>(client.bottom, UiScale(window, 36));
    return client;
}

// The tabs' own row under the title bar.
RECT TabStrip(HWND window) {
    RECT strip = CaptionRect(window);
    strip.top = strip.bottom;
    strip.bottom += UiScale(window, 80);
    return strip;
}

RECT StatusRect(HWND window) {
    RECT client{};
    GetClientRect(window, &client);
    client.top = std::max<LONG>(TabStrip(window).bottom, client.bottom - UiScale(window, 30));
    return client;
}

LRESULT CALLBACK ControlProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    if (message == WM_MOUSEMOVE) {
        TrackLeave(window);
        InvalidateRect(window, nullptr, FALSE);
    } else if (message == WM_MOUSELEAVE) InvalidateRect(window, nullptr, FALSE);
    return DefSubclassProc(window, message, wParam, lParam);
}

HWND MakeControl(HWND owner, UINT_PTR id, const wchar_t* label) {
    const auto control = CreateWindowExW(0, L"BUTTON", label, WS_CHILD | BS_OWNERDRAW,
                                          0, 0, 1, 1, owner, reinterpret_cast<HMENU>(id), GetModuleHandleW(nullptr), nullptr);
    if (control) SetWindowSubclass(control, ControlProc, 1, 0);
    return control;
}

// Left edge of the divider between the tool buttons and the caption buttons.
LONG DividerLeft(HWND window) {
    return CaptionRect(window).right - captionCount * UiScale(window, 40) - UiScale(window, 9);
}

// Left edge of everything on the right of the title bar; the title and the drag area stop here.
LONG ControlsLeft(HWND window) {
    return DividerLeft(window) - 2 * UiScale(window, 40) - (updateAvailable ? UiScale(window, updateWidth) : 0);
}

void PositionCaptionButtons(HWND window) {
    const auto top = CaptionRect(window);
    const int width = UiScale(window, 40);
    for (int i = 0; i < captionCount; ++i) {
        if (captionButtons[i]) SetWindowPos(captionButtons[i], nullptr, top.right - (captionCount - i) * width,
                                            0, width, top.bottom, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    const LONG divider = DividerLeft(window);
    if (toolButtons[2]) SetWindowPos(toolButtons[2], nullptr, divider - width, 0, width, top.bottom,
                                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (toolButtons[1]) SetWindowPos(toolButtons[1], nullptr, divider - 2 * width, 0, width, top.bottom,
                                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    const int update = UiScale(window, updateWidth);
    if (toolButtons[0]) SetWindowPos(toolButtons[0], nullptr, divider - 2 * width - update, 0, update, top.bottom,
                                     SWP_NOZORDER | SWP_NOACTIVATE | (updateAvailable ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    if (captionButtons[1]) SetWindowTextW(captionButtons[1], IsZoomed(window) ? L"이전 크기로" : L"최대화");
}

void PaintTitleBar(HDC dc, HWND window, RECT dirty) {
    RECT title = CaptionRect(window);
    RECT part{};
    if (!IntersectRect(&part, &title, &dirty)) return;
    SetDCBrushColor(dc, RGB(243, 243, 243));
    FillRect(dc, &part, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    const LONG dividerX = DividerLeft(window) + UiScale(window, 4);
    const LONG dividerHalf = UiScale(window, 8);
    const RECT divider{dividerX, title.bottom / 2 - dividerHalf, dividerX + std::max(1, UiScale(window, 1)), title.bottom / 2 + dividerHalf};
    SetDCBrushColor(dc, RGB(204, 204, 204));
    FillRect(dc, &divider, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

SIZE ImageSize(const Image& image) {
    return {image.info.bmiHeader.biWidth, -image.info.bmiHeader.biHeight};
}

constexpr RECT StampBounds(POINT center, SIZE image, int diameter) {
    const LONG size = std::min<LONG>(diameter, std::min(image.cx, image.cy));
    const LONG left = std::clamp(center.x - size / 2, 0L, image.cx - size);
    const LONG top = std::clamp(center.y - size / 2, 0L, image.cy - size);
    return {left, top, left + size, top + size};
}

static_assert(StampBounds({99, 59}, {100, 60}, 40).left == 60 &&
              StampBounds({0, 0}, {15, 10}, 40).bottom == 10);

// A box's number sits just outside its right border, below the corner handle, and grows with the border.
constexpr RECT BoxStampBounds(RECT box, int thickness, SIZE image) {
    // Only multiples of the border, which already follows the screen scale, so the number scales with it.
    const int diameter = std::max(20, thickness * 7);
    return StampBounds({box.right + thickness * 2 + diameter / 2, box.top + diameter + diameter / 2}, image, diameter);
}

static_assert(BoxStampBounds({10, 30, 50, 60}, 4, {200, 200}).left == 58 &&
              BoxStampBounds({10, 30, 50, 60}, 2, {200, 200}).bottom == 70 &&
              BoxStampBounds({10, 0, 100, 60}, 4, {100, 100}).right == 100);

// Box and stamp sizes are saved for a 1080p screen and grow with the monitor so they read the same on 1440p or 4K.
constexpr int ScreenSize(int saved, LONG shortSide) {
    return shortSide > 1080 ? static_cast<int>((saved * static_cast<long long>(shortSide) + 540) / 1080) : saved;
}
constexpr int SavedSize(int size, LONG shortSide) {
    return shortSide > 1080 ? std::max(1, static_cast<int>((size * 1080LL + shortSide / 2) / shortSide)) : size;
}

static_assert(ScreenSize(2, 2160) == 4 && ScreenSize(40, 1440) == 53 && ScreenSize(40, 768) == 40 &&
              SavedSize(4, 2160) == 2 && SavedSize(1, 2160) == 1 && SavedSize(53, 1440) == 40);

// Widths stay fixed up to the full ten tabs so a tab never moves under the pointer as captures arrive.
RECT TabRect(HWND window, int index) {
    const auto strip = TabStrip(window);
    const LONG inset = UiScale(window, 6), gap = UiScale(window, 6);
    const LONG step = std::min<LONG>(UiScale(window, 108) + gap, (strip.right - strip.left - 2 * inset) / static_cast<LONG>(maxTabs));
    const LONG left = strip.left + inset + index * step;
    return {left, strip.top + inset, left + std::max(1L, step - gap), strip.bottom - inset};
}

// The thumbnail box inside a tab; the time sits below it.
RECT ThumbBox(HWND window, RECT tab) {
    const LONG pad = UiScale(window, 4);
    return {tab.left + pad, tab.top + pad, std::max(tab.left + pad, tab.right - pad), tab.top + pad + UiScale(window, 44)};
}

// HALFTONE reads every source pixel, so shrinking a multi-monitor capture is slow; callers keep the result.
std::unique_ptr<Image> Shrink(const Image& source, SIZE size) {
    auto image = std::make_unique<Image>(size);
    if (!image->bitmap) return {};
    bool drawn = false;
    HDC from = CreateCompatibleDC(nullptr), to = CreateCompatibleDC(nullptr);
    if (from && to) {
        const auto oldFrom = SelectObject(from, source.bitmap);
        const auto oldTo = SelectObject(to, image->bitmap);
        SetStretchBltMode(to, HALFTONE);
        SetBrushOrgEx(to, 0, 0, nullptr);
        const auto full = ImageSize(source);
        drawn = StretchBlt(to, 0, 0, size.cx, size.cy, from, 0, 0, full.cx, full.cy, SRCCOPY) != FALSE;
        GdiFlush();
        SelectObject(from, oldFrom);
        SelectObject(to, oldTo);
    }
    if (from) DeleteDC(from);
    if (to) DeleteDC(to);
    if (!drawn) return {};
    return image;
}

// Shrunk once per capture so painting the strip only copies a few small bitmaps.
std::unique_ptr<Image> MakeThumb(HWND window, const Image& source) {
    const auto fit = geometry::FitImage(ImageSize(source), {0, 0, UiScale(window, 100), UiScale(window, 44)});
    return Shrink(source, {fit.right - fit.left, fit.bottom - fit.top});
}

int TabAt(HWND window, POINT point) {
    for (int i = 0; i < static_cast<int>(tabs.size()); ++i) {
        const auto bounds = TabRect(window, i);
        if (PtInRect(&bounds, point)) return i;
    }
    return -1;
}

constexpr COLORREF stripColor = RGB(243, 243, 243);  // the title bar's gray, behind the tabs and the status bar
RECT Viewport(HWND window);
RECT Canvas(HWND window);

// The tab a drop would combine the dragged one into: the tab under the pointer, or the shown one over the image.
int DropTarget(HWND window) {
    if (!tabDragging) return -1;
    int target = TabAt(window, tabCursor);
    const auto viewport = Viewport(window);
    if (target < 0 && PtInRect(&viewport, tabCursor)) target = activeTab;
    return target == pressedTab ? -1 : target;
}

// One tab card: rounded fill, the capture's thumbnail and its time. Shared by the strip and the drag ghost.
void DrawTabFace(HDC dc, HWND window, RECT bounds, int index, COLORREF fill, COLORREF border, HFONT font) {
    if (fill != stripColor || border != fill) FillRounded(dc, bounds, UiScale(window, 6), fill, border);
    const auto box = ThumbBox(window, bounds);
    if (const auto* thumb = tabs[index].thumb.get(); thumb && !IsRectEmpty(&box)) {
        // Fitted again at paint time so a DPI change after the capture still lands in the box.
        const auto size = ImageSize(*thumb);
        const auto at = geometry::FitImage(size, box);
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        StretchDIBits(dc, at.left, at.top, at.right - at.left, at.bottom - at.top, 0, 0, size.cx, size.cy,
                      thumb->pixels, &thumb->info, DIB_RGB_COLORS, SRCCOPY);
        RECT edge = at;
        InflateRect(&edge, 1, 1);
        SetDCBrushColor(dc, RGB(212, 212, 212));
        FrameRect(dc, &edge, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }
    const bool active = index == activeTab;
    if (font) SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(92, 92, 92));  // the blue ring alone marks the shown tab
    // Only the time part of "YYYY-MM-DD HH:MM:SS"; the status bar shows the full date.
    const wchar_t* time = (active ? capturedAt : tabs[index].capturedAt) + 11;
    RECT label{bounds.left, box.bottom, bounds.right, bounds.bottom};
    RECT measured{};
    DrawTextW(dc, time, -1, &measured, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    // Narrow windows shrink the tabs; a clipped time reads wrong, so it is left out instead.
    if (measured.right <= label.right - label.left) DrawTextW(dc, time, -1, &label, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
}

void PaintTabs(HDC dc, HWND window, RECT dirty) {
    const auto strip = TabStrip(window);
    RECT part{};
    if (!IntersectRect(&part, &strip, &dirty)) return;
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, stripColor);
    FillRect(dc, &part, brush);
    const RECT line{strip.left, strip.bottom - std::max(1, UiScale(window, 1)), strip.right, strip.bottom};
    SetDCBrushColor(dc, headerLine);
    FillRect(dc, &line, brush);
    const LONG fontHeight = UiScale(window, 12);
    HFONT regular = AppFont(fontHeight, CLEARTYPE_QUALITY);
    const auto originalFont = regular ? SelectObject(dc, regular) : nullptr;
    const int target = DropTarget(window);
    for (int i = 0; i < static_cast<int>(tabs.size()); ++i) {
        const auto bounds = TabRect(window, i);
        const bool active = i == activeTab;
        // While a tab is dragged, the tab it would join turns pale blue; the dragged one stays as a faded slot.
        const COLORREF fill = i == target ? RGB(229, 241, 251) : active ? RGB(255, 255, 255) : i == hotTab ? RGB(233, 233, 233) : stripColor;
        const COLORREF border = i == target || active ? selectionFrame : fill;
        auto face = bounds;
        if (active && i != target) {
            // A blue card under the tab's own blue border makes the shown tab's ring two pixels thick.
            FillRounded(dc, bounds, UiScale(window, 6), selectionFrame, selectionFrame);
            const int ring = std::max(1, UiScale(window, 1));
            InflateRect(&face, -ring, -ring);
        }
        DrawTabFace(dc, window, face, i, fill, border, regular);
        if (tabDragging && i == pressedTab) {
            // Wash the source tab out so the ghost reads as the one being moved.
            PaintBitmap wash;
            const LONG width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
            if (wash.Create(dc, width, height)) {
                RECT local{0, 0, width, height};
                SetDCBrushColor(wash.dc, stripColor);
                FillRect(wash.dc, &local, brush);
                const BLENDFUNCTION blend{AC_SRC_OVER, 0, 170, 0};
                GdiAlphaBlend(dc, bounds.left, bounds.top, width, height, wash.dc, 0, 0, width, height, blend);
            }
        }
    }
    if (regular) {
        SelectObject(dc, originalFont);
        DeleteObject(regular);
    }
}

// Width of one legend entry: the tool name, a small gap and the key drawn as a keycap.
LONG LegendWidth(HDC dc, HFONT name, HFONT key, const std::wstring& label, const wchar_t* keyName, LONG gap, LONG keyPad) {
    RECT text{}, cap{};
    SelectObject(dc, name);
    DrawTextW(dc, label.c_str(), -1, &text, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, key);
    DrawTextW(dc, keyName, -1, &cap, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    return text.right + gap + cap.right + 2 * keyPad;
}

// Bottom bar: the title (capture time and the latest status), the image size and zoom, and the modifier legend.
void PaintStatusBar(HDC dc, HWND window, RECT dirty) {
    const auto bar = StatusRect(window);
    RECT part{};
    if (!IntersectRect(&part, &bar, &dirty)) return;
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, stripColor);
    FillRect(dc, &part, brush);
    const RECT line{bar.left, bar.top, bar.right, bar.top + std::max(1, UiScale(window, 1))};
    SetDCBrushColor(dc, headerLine);
    FillRect(dc, &line, brush);
    HFONT regular = AppFont(UiScale(window, 12), CLEARTYPE_QUALITY);
    HFONT bold = CreateFontW(-UiScale(window, 11), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Pretendard");
    // A held key's name turns bold; every name is measured bold so pressing one never shifts the legend.
    HFONT strong = CreateFontW(-UiScale(window, 12), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Pretendard");
    if (!regular || !bold || !strong) {
        if (regular) DeleteObject(regular);
        if (bold) DeleteObject(bold);
        if (strong) DeleteObject(strong);
        return;
    }
    const auto originalFont = SelectObject(dc, regular);
    SetBkMode(dc, TRANSPARENT);
    const LONG margin = UiScale(window, 14), nameGap = UiScale(window, 5), keyPad = UiScale(window, 5);
    const auto name = [](UINT key) {
        for (const auto& [vk, label] : textKeys) if (vk == key) return label;
        return L"";
    };
    struct LegendItem {
        std::wstring label;
        UINT vk;
        const wchar_t* key;
    };
    std::vector<LegendItem> legend{{L"번호 없는 사각형", plainBoxModifier, name(plainBoxModifier)},
                                   {L"스탬프", textModifier, name(textModifier)},
                                   {L"화살표", arrowModifier, name(arrowModifier)},
                                   {L"밑줄", lineModifier, name(lineModifier)},
                                   {L"모자이크", mosaicModifier, name(mosaicModifier)},
                                   {ocrPhase == OcrPhase::Off ? L"글자 추출" : L"추출 종료", ocrModifier, name(ocrModifier)}};
    // A selected stamp or numbered box takes Up/Down as its number, so the legend says so while it is selected.
    if (selected >= 0 && selected < static_cast<int>(annotations.size()) &&
        (annotations[selected].tool == Tool::Stamp || (annotations[selected].tool == Tool::Box && !annotations[selected].text.empty())))
        legend.insert(legend.begin(), {L"번호 변경", 0, L"↑↓"});
    // A held tool key lights its cap, so the tool the next click or drag uses is visible before it starts.
    const bool active = GetActiveWindow() == window;
    LONG legendWidth = margin * static_cast<LONG>(legend.size() - 1);
    for (const auto& [label, vk, key] : legend) legendWidth += LegendWidth(dc, strong, bold, label, key, nameGap, keyPad);
    RECT left{bar.left + margin, bar.top, bar.right - margin, bar.bottom};
    // The legend gives way to the title on a narrow window, since the title carries copy and save results.
    if (left.right - left.left >= legendWidth + UiScale(window, 240)) {
        LONG x = left.right - legendWidth;
        left.right = x - margin;
        const LONG capHeight = UiScale(window, 18), capTop = (bar.top + bar.bottom - capHeight) / 2;
        for (const auto& [label, vk, key] : legend) {
            const bool held = active && vk && GetKeyState(static_cast<int>(vk)) < 0;
            const LONG width = LegendWidth(dc, strong, bold, label, key, nameGap, keyPad);
            RECT text{x, bar.top, x + width, bar.bottom};
            SelectObject(dc, held ? strong : regular);
            SetTextColor(dc, held ? selectionFrame : RGB(92, 92, 92));
            DrawTextW(dc, label.c_str(), -1, &text, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
            RECT cap{};
            SelectObject(dc, bold);
            DrawTextW(dc, key, -1, &cap, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
            cap = {x + width - cap.right - 2 * keyPad, capTop, x + width, capTop + capHeight};
            // A darker copy one pixel lower gives the keycap its thicker bottom edge.
            RECT base = cap;
            OffsetRect(&base, 0, std::max(1, UiScale(window, 1)));
            const COLORREF edge = held ? RGB(0, 84, 153) : RGB(196, 196, 196);
            FillRounded(dc, base, UiScale(window, 4), edge, edge);
            FillRounded(dc, cap, UiScale(window, 4), held ? selectionFrame : RGB(255, 255, 255), held ? selectionFrame : RGB(212, 212, 212));
            SetTextColor(dc, held ? RGB(255, 255, 255) : RGB(27, 27, 27));
            DrawTextW(dc, key, -1, &cap, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
            x += width + margin;
        }
    }
    // The capture time and the size keep widths for their widest values, so the turn buttons never move.
    SelectObject(dc, regular);
    const auto slot = [&](const wchar_t* widest) {
        RECT measured{};
        DrawTextW(dc, widest, -1, &measured, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        const RECT at{left.left, bar.top, std::min(left.right, left.left + measured.right), bar.bottom};
        left.left = at.right + margin * 2;
        return at;
    };
    SetTextColor(dc, RGB(27, 27, 27));
    RECT time = slot(L"8888-88-88 88:88:88");
    DrawTextW(dc, capturedAt, -1, &time, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    rotateButtons = {};
    sizeLabel = {};
    if (latest && left.left < left.right) {
        const auto image = ImageSize(*latest);
        const auto canvas = Canvas(window);
        const std::wstring size = std::to_wstring(image.cx) + L" × " + std::to_wstring(image.cy) + L"    " +
                                  std::to_wstring(MulDiv(canvas.right - canvas.left, 100, image.cx)) + L"%";
        SetTextColor(dc, RGB(107, 107, 107));
        sizeLabel = slot(L"88888 × 88888    888%");
        left.left -= margin;  // the buttons sit closer to the size they belong with
        DrawTextW(dc, size.c_str(), -1, &sizeLabel, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        // The turn buttons follow the size, drawn here like the tabs and clicked through RotateButtonAt.
        if (HFONT arrows = CreateFontW(-UiScale(window, 16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI Symbol")) {
            SelectObject(dc, arrows);
            SetTextColor(dc, RGB(27, 27, 27));
            const LONG side = UiScale(window, 24), top = (bar.top + bar.bottom - side) / 2;
            LONG x = left.left;
            for (int i = 0; i < 2 && x + side <= left.right; ++i, x += side + UiScale(window, 2)) {
                rotateButtons[i] = {x, top, x + side, top + side};
                if (i == hotRotate) FillRounded(dc, rotateButtons[i], UiScale(window, 4), RGB(229, 229, 229), RGB(229, 229, 229));
                DrawTextW(dc, i ? L"\x21BB" : L"\x21BA", 1, &rotateButtons[i], DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            }
            left.left = x + margin;
            SelectObject(dc, regular);
            DeleteObject(arrows);
        }
    }
    if (!titleStatus.empty() && left.left < left.right) {
        SetTextColor(dc, RGB(27, 27, 27));
        DrawTextW(dc, titleStatus.c_str(), -1, &left, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
    SelectObject(dc, originalFont);
    DeleteObject(regular);
    DeleteObject(bold);
    DeleteObject(strong);
}

void SetHotTab(HWND window, int index) {
    if (index == hotTab) return;
    hotTab = index;
    if (index >= 0) TrackLeave(window);
    const auto strip = TabStrip(window);
    InvalidateRect(window, &strip, FALSE);
}

// 0 turns left, 1 right, -1 is neither.
int RotateButtonAt(POINT point) {
    for (int i = 0; i < 2; ++i) if (PtInRect(&rotateButtons[i], point)) return i;
    return -1;
}

void SetHotRotate(HWND window, int index) {
    if (index == hotRotate) return;
    hotRotate = index;
    if (index >= 0) TrackLeave(window);
    const auto status = StatusRect(window);
    InvalidateRect(window, &status, FALSE);
}

RECT Viewport(HWND window) {
    RECT client{};
    GetClientRect(window, &client);
    client.top = std::min(client.bottom, TabStrip(window).bottom);
    client.bottom = std::max(client.top, StatusRect(window).top);
    return client;
}

// Where the fitted image goes: a margin inside the viewport keeps the image's crop handles whole.
RECT FitArea(HWND window) {
    RECT area = Viewport(window);
    InflateRect(&area, -UiScale(window, 12), -UiScale(window, 12));
    return area;
}

// The larger of the monitor's short side and the 1080 the image would need to fit the window at 1:1, so a
// multi-monitor capture shrunk to fit still shows boxes and stamps at the usual size.
LONG ScreenShortSide() {
    MONITORINFO info{sizeof(info)};
    LONG side = GetMonitorInfoW(MonitorFromWindow(preview, MONITOR_DEFAULTTONEAREST), &info)
                    ? std::min(info.rcMonitor.right - info.rcMonitor.left, info.rcMonitor.bottom - info.rcMonitor.top)
                    : 1080;
    if (latest) {
        const auto image = ImageSize(*latest);
        const auto fit = geometry::FitImage(image, FitArea(preview));
        if (fit.right > fit.left) side = std::max<LONG>(side, MulDiv(1080, image.cx, fit.right - fit.left));
    }
    return side;
}

int MaxStamp() { return ScreenSize(160, ScreenShortSide()); }

void RememberToolSize(Tool tool, int size) {
    auto& setting = tool == Tool::Stamp ? stampSize : tool == Tool::Text ? fontSize : stroke;
    if (tool != Tool::Text) size = SavedSize(size, ScreenShortSide());
    if (tool == Tool::Stamp) size = std::clamp(size, 16, 160);
    if (setting == size) return;
    setting = size;
    const DWORD value = static_cast<DWORD>(size);
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, tool == Tool::Stamp ? stampKey : tool == Tool::Text ? fontKey : strokeKey,
                    REG_DWORD, &value, sizeof(value));
}

POINT panFrom{};
bool panning;

RECT Canvas(HWND window) {
    if (!latest) return {};
    return IsRectEmpty(&zoomView) ? geometry::FitImage(ImageSize(*latest), FitArea(window)) : zoomView;
}

// Scale the image rect to `width` keeping the pixel under `anchor` in place, then keep the viewport covered.
constexpr RECT ZoomView(RECT view, POINT anchor, LONG width, SIZE image, RECT viewport) {
    const LONG height = static_cast<LONG>(static_cast<long long>(width) * image.cy / image.cx);
    const LONG left = anchor.x - static_cast<LONG>(static_cast<long long>(anchor.x - view.left) * width / (view.right - view.left));
    const LONG top = anchor.y - static_cast<LONG>(static_cast<long long>(anchor.y - view.top) * height / (view.bottom - view.top));
    const auto place = [](LONG start, LONG extent, LONG low, LONG high) {
        return extent <= high - low ? low + (high - low - extent) / 2 : std::clamp(start, high - extent, low);
    };
    const LONG x = place(left, width, viewport.left, viewport.right);
    const LONG y = place(top, height, viewport.top, viewport.bottom);
    return {x, y, x + width, y + height};
}

static_assert(ZoomView({0, 0, 100, 50}, {50, 25}, 200, {400, 200}, {0, 0, 100, 50}).left == -50 &&
              ZoomView({0, 0, 100, 50}, {0, 0}, 200, {400, 200}, {0, 0, 100, 50}).top == 0 &&
              ZoomView({-90, 0, 110, 100}, {0, 0}, 200, {400, 200}, {0, 0, 100, 50}).left == -90 &&
              ZoomView({-150, 0, 50, 100}, {0, 0}, 200, {400, 200}, {0, 0, 100, 50}).left == -100);

int Scaled(int value, RECT canvas, SIZE source) {
    return std::max(1, MulDiv(value, canvas.right - canvas.left, source.cx));
}

RECT TextBounds(const Annotation& note, RECT canvas, SIZE source) {
    auto bounds = ToCanvas(note.bounds, canvas, source);
    const auto shorter = std::min(bounds.right - bounds.left, bounds.bottom - bounds.top);
    const auto inset = std::min<LONG>(Scaled(2, canvas, source), std::max(0L, (shorter - 1) / 2));
    InflateRect(&bounds, -inset, -inset);
    return bounds;
}

HFONT AnnotationFont(int height) {
    return AppFont(height);
}

void DrawBox(HDC dc, RECT box, int thickness) {
    if (HPEN pen = CreatePen(PS_INSIDEFRAME, thickness, noteColor)) {
        const auto oldPen = SelectObject(dc, pen);
        const auto oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, box.left, box.top, box.right, box.bottom);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(pen);
    }
}

void DrawAnnotation(HDC dc, const Annotation& note, RECT canvas, SIZE source) {
    const auto box = ToCanvas(note.bounds, canvas, source);
    if (note.tool == Tool::Arrow) {
        DrawArrow(dc, {box.left, box.top}, {box.right, box.bottom}, Scaled(note.size, canvas, source),
                  note.plain ? 0 : Scaled(ArrowHead(note.size), canvas, source), noteColor);
        return;
    }
    if (IsRectEmpty(&box)) return;
    if (note.tool == Tool::Picture) {
        const auto size = ImageSize(*note.picture);
        const int mode = SetStretchBltMode(dc, HALFTONE);
        StretchDIBits(dc, box.left, box.top, box.right - box.left, box.bottom - box.top, 0, 0, size.cx, size.cy,
                      note.picture->pixels, &note.picture->info, DIB_RGB_COLORS, SRCCOPY);
        SetStretchBltMode(dc, mode);
        return;
    }
    if (note.tool == Tool::Mask) {
        // A solid fill, unlike a mosaic, leaves no pixels to reconstruct digits from.
        FillRect(dc, &box, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        return;
    }
    if (note.tool == Tool::Mosaic) {
        // Blocks average the capture itself, so notes drawn earlier under the mosaic stay as they are.
        const RECT image{0, 0, source.cx, source.cy};
        RECT area{};
        if (!IntersectRect(&area, &note.bounds, &image)) return;
        const auto* pixels = static_cast<const BYTE*>(latest->pixels);
        const LONG block = std::max(1, note.size);
        for (LONG y = area.top; y < area.bottom; y += block) {
            for (LONG x = area.left; x < area.right; x += block) {
                const RECT cell{x, y, std::min(x + block, area.right), std::min(y + block, area.bottom)};
                unsigned long long sumBlue = 0, sumGreen = 0, sumRed = 0;
                for (LONG py = cell.top; py < cell.bottom; ++py) {
                    const BYTE* pixel = pixels + (static_cast<size_t>(py) * source.cx + cell.left) * 4;
                    for (LONG px = cell.left; px < cell.right; ++px, pixel += 4) {
                        sumBlue += pixel[0];
                        sumGreen += pixel[1];
                        sumRed += pixel[2];
                    }
                }
                const auto count = static_cast<unsigned long long>(cell.right - cell.left) * (cell.bottom - cell.top);
                SetDCBrushColor(dc, RGB(sumRed / count, sumGreen / count, sumBlue / count));
                const auto shown = ToCanvas(cell, canvas, source);
                FillRect(dc, &shown, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
            }
        }
        return;
    }
    if (note.tool == Tool::Box) {
        if (note.filled) {
            if (HBRUSH fill = CreateSolidBrush(noteColor)) {
                FillRect(dc, &box, fill);
                DeleteObject(fill);
            }
        }
        DrawBox(dc, box, Scaled(note.size, canvas, source));
        if (!note.text.empty()) {
            DrawStamp(dc, ToCanvas(BoxStampBounds(note.bounds, note.size, source), canvas, source), note.text, noteColor);
        }
        return;
    }
    if (note.tool == Tool::Stamp) {
        DrawStamp(dc, box, note.text, noteColor);
        return;
    }
    if (note.text.empty()) return;
    auto text = TextBounds(note, canvas, source);
    // A scaled font can run wider than the box measured at image size; the room keeps the last word off a hidden line.
    text.right += Scaled(note.size, canvas, source);
    if (HFONT font = AnnotationFont(Scaled(note.size, canvas, source))) {
        const auto original = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, noteColor);
        DrawTextW(dc, note.text.c_str(), static_cast<int>(note.text.size()), &text,
                  DT_NOPREFIX | DT_WORDBREAK | DT_EDITCONTROL);
        SelectObject(dc, original);
        DeleteObject(font);
    }
}

std::wstring EditorText(HWND window);

std::unique_ptr<Image> ComposePreview() {
    const auto size = ImageSize(*latest);
    auto image = std::make_unique<Image>(size);
    if (!image->bitmap) return {};
    std::memcpy(image->pixels, latest->pixels, static_cast<size_t>(size.cx) * size.cy * 4);
    if (annotations.empty()) return image;

    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return {};
    const auto original = SelectObject(dc, image->bitmap);
    if (!original) {
        DeleteDC(dc);
        return {};
    }
    const RECT bounds{0, 0, size.cx, size.cy};
    for (size_t i = 0; i < annotations.size(); ++i) {
        if (editor && i == static_cast<size_t>(selected)) {
            auto pending = annotations[i];
            pending.text = EditorText(editor);
            DrawAnnotation(dc, pending, bounds, size);
        } else DrawAnnotation(dc, annotations[i], bounds, size);
    }
    GdiFlush();
    SelectObject(dc, original);
    DeleteDC(dc);
    return image;
}

// keepHistory=false marks the copy so Win+V history skips it; the current clipboard is still replaced.
bool CopyImage(HWND owner, bool keepHistory = true) {
    const auto annotated = annotations.empty() ? nullptr : ComposePreview();
    if (!annotations.empty() && !annotated) return false;
    const auto* image = annotated ? annotated.get() : latest.get();
    const auto size = ImageSize(*image);
    const size_t bytes = static_cast<size_t>(size.cx) * size.cy * 4;
    auto header = image->info.bmiHeader;
    header.biHeight = size.cy;  // Many apps reject top-down clipboard DIBs, so store rows bottom-up.
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, sizeof(header) + bytes);
    if (!data) return false;
    auto* memory = static_cast<char*>(GlobalLock(data));
    if (!memory) {
        GlobalFree(data);
        return false;
    }
    std::memcpy(memory, &header, sizeof(header));
    const size_t stride = static_cast<size_t>(size.cx) * 4;
    const auto* source = static_cast<const BYTE*>(image->pixels);
    auto* target = reinterpret_cast<BYTE*>(memory + sizeof(header));
    for (LONG y = 0; y < size.cy; ++y) {
        std::memcpy(target + (size.cy - 1 - y) * stride, source + y * stride, stride);
    }
    // GDI leaves alpha at 0, which apps reading the synthesized CF_DIBV5 paste as fully transparent.
    for (size_t i = 3; i < bytes; i += 4) target[i] = 0xFF;
    GlobalUnlock(data);

    bool copied = false;
    if (OpenClipboard(owner)) {
        copied = EmptyClipboard() && SetClipboardData(CF_DIB, data);
        if (copied && !keepHistory) {
            if (HGLOBAL flag = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD))) {
                auto* value = static_cast<DWORD*>(GlobalLock(flag));
                if (value) *value = 0;
                GlobalUnlock(flag);
                if (!value || !SetClipboardData(RegisterClipboardFormatW(L"CanIncludeInClipboardHistory"), flag)) GlobalFree(flag);
            }
        }
        CloseClipboard();
    }
    if (!copied) GlobalFree(data);
    return copied;
}

// Copy notice after the devezLite image viewer: a pill centered over the image that holds, then fades.
constexpr ULONGLONG copyToastHold = 1400, copyToastFade = 400;
std::wstring copyToastText;
ULONGLONG copyToastShown;

int CopyToastAlpha() {
    return copyToastText.empty() ? 0 : geometry::FadeAlpha(GetTickCount64() - copyToastShown, copyToastHold, copyToastFade);
}

RECT CopyToastRect(HWND window) {
    RECT text{};
    if (HDC dc = GetDC(window)) {
        if (HFONT font = AppFont(UiScale(window, 13), CLEARTYPE_QUALITY)) {
            const auto original = SelectObject(dc, font);
            DrawTextW(dc, copyToastText.c_str(), -1, &text, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, original);
            DeleteObject(font);
        }
        ReleaseDC(window, dc);
    }
    const auto view = Viewport(window);
    const LONG width = text.right + UiScale(window, 32), height = text.bottom + UiScale(window, 18);
    const LONG left = (view.left + view.right - width) / 2, top = (view.top + view.bottom - height) / 2;
    return {left, top, left + width, top + height};
}

void ShowCopyToast(HWND window, std::wstring_view text) {
    // The old pill goes too, or a shorter message would leave the longer one's ends behind.
    auto bounds = CopyToastRect(window);
    InvalidateRect(window, &bounds, FALSE);
    copyToastText = text;
    copyToastShown = GetTickCount64();
    bounds = CopyToastRect(window);
    InvalidateRect(window, &bounds, FALSE);
    SetTimer(window, copyToastTimer, static_cast<UINT>(copyToastHold), nullptr);
}

void DrawCopyToast(HDC dc, HWND window) {
    const int alpha = CopyToastAlpha();
    if (alpha <= 0) return;
    const auto bounds = CopyToastRect(window);
    const LONG width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
    PaintBitmap toast;
    if (!toast.Create(dc, width, height)) return;
    // Starting from what is underneath keeps the rounded ends clean after the blend.
    BitBlt(toast.dc, 0, 0, width, height, dc, bounds.left, bounds.top, SRCCOPY);
    RECT pill{0, 0, width, height};
    FillRounded(toast.dc, pill, height / 2, selectionFrame, selectionFrame);
    if (HFONT font = AppFont(UiScale(window, 13), CLEARTYPE_QUALITY)) {
        const auto original = SelectObject(toast.dc, font);
        SetBkMode(toast.dc, TRANSPARENT);
        SetTextColor(toast.dc, RGB(255, 255, 255));
        DrawTextW(toast.dc, copyToastText.c_str(), -1, &pill, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(toast.dc, original);
        DeleteObject(font);
    }
    const BLENDFUNCTION blend{AC_SRC_OVER, 0, static_cast<BYTE>(alpha), 0};
    GdiAlphaBlend(dc, bounds.left, bounds.top, width, height, toast.dc, 0, 0, width, height, blend);
}

void CopyPreview(HWND window) {
    const bool copied = CopyImage(window);
    SetTitle(window, copied ? L"복사됨" : L"복사 실패");
    ShowCopyToast(window, copied ? L"복사되었습니다" : L"복사에 실패했습니다");
    if (!copied) return;
    copiedImage = ComposePreview();
    copiedNote.reset();
    copySequence = GetClipboardSequenceNumber();
}

// An image another app put on the clipboard after the last Ctrl+C here; this app's own copies never count.
std::unique_ptr<Image> ForeignClipboardImage(HWND window) {
    DWORD process = 0;
    if (const HWND owner = GetClipboardOwner()) GetWindowThreadProcessId(owner, &process);
    if (process == GetCurrentProcessId() || GetClipboardSequenceNumber() == copySequence ||
        !IsClipboardFormatAvailable(CF_BITMAP) || !OpenClipboard(window)) return nullptr;
    std::unique_ptr<Image> image;
    BITMAP shape{};
    if (const auto bitmap = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP)); bitmap && GetObjectW(bitmap, sizeof(shape), &shape)) {
        image = std::make_unique<Image>(SIZE{shape.bmWidth, shape.bmHeight});
        auto info = image->info;  // GetDIBits writes back into it
        const HDC screen = GetDC(nullptr);
        if (!image->pixels || GetDIBits(screen, bitmap, 0, shape.bmHeight, image->pixels, &info, DIB_RGB_COLORS) != shape.bmHeight) image.reset();
        ReleaseDC(nullptr, screen);
    }
    CloseClipboard();
    return image;
}

// Debounced so a burst of edits copies once; skipped while masking, which copies when it ends.
void ScheduleAutoCopy() {
    if (preview) SetTimer(preview, autoCopyTimer, 300, nullptr);
}

void StartMasking() {
    const auto generation = pendingMask = ++maskGeneration;
    copyAfterMask = saveAfterMask = masking = false;
    if (!autoMask) return;
    const auto size = ImageSize(*latest);
    auto copy = std::make_shared<Image>(size);
    masking = copy->bitmap != nullptr;
    if (masking) {
        std::memcpy(copy->pixels, latest->pixels, static_cast<size_t>(size.cx) * size.cy * 4);
        try {
            std::thread([copy, generation, window = preview] {
                auto* result = new MaskResult{generation, FindSensitiveRects(*copy)};
                if (!PostMessageW(window, maskFound, 0, reinterpret_cast<LPARAM>(result))) delete result;
            }).detach();
        } catch (...) {
            masking = false;
        }
    }
    if (!masking) SetTitle(preview, L"개인정보 자동 가림 실패");
}

void AddMasks(std::vector<Annotation>& notes, std::vector<UndoEntry>& undo, const std::vector<RECT>& areas) {
    for (const auto& area : areas) {
        undo.push_back({Change::Add, static_cast<int>(notes.size()), {}});
        notes.push_back({area, Tool::Mask, 0, {}});
    }
}

// Writes the shown capture with its notes to autoSavePath, once.
bool SaveAutoCapture() {
    if (autoSavePath.empty()) return true;
    const auto image = ComposePreview();
    const bool saved = image && WritePng(*image, autoSavePath.c_str());
    autoSavePath.clear();
    return saved;
}

void ApplyMasks(HWND window, std::unique_ptr<MaskResult> result) {
    if (result->generation != pendingMask || !masking) {
        // The capture was moved to a background tab while OCR ran; a dropped tab's result finds no match.
        for (auto& tab : tabs) {
            if (!tab.masking || tab.pendingMask != result->generation) continue;
            tab.masking = false;
            if (result->areas) AddMasks(tab.annotations, tab.history, *result->areas);
            if (tab.autoSavePath.empty()) continue;
            // Briefly show the tab's capture so ComposePreview draws it; selected belongs to the shown tab.
            const int shown = activeTab;
            const int keep = std::exchange(selected, -1);
            SwapActive();
            activeTab = static_cast<int>(&tab - tabs.data());
            SwapActive();
            SaveAutoCapture();
            SwapActive();
            activeTab = shown;
            SwapActive();
            selected = keep;
        }
        return;
    }
    masking = false;
    const bool copy = std::exchange(copyAfterMask, false);
    const bool save = std::exchange(saveAfterMask, false);
    if (!result->areas) {
        SetTitle(window, L"개인정보 자동 가림 실패 · Windows OCR 언어를 확인하세요");
    } else {
        AddMasks(annotations, history, *result->areas);
        if (!result->areas->empty()) {
            SetTitle(window, L"개인정보 " + std::to_wstring(result->areas->size()) + L"곳 가림");
            InvalidateRect(window, nullptr, FALSE);
        }
    }
    if (copy) CopyPreview(window);
    else CopyImage(window, false);
    if (!SaveAutoCapture()) SetTitle(window, L"바로 저장 실패");
    if (save) PostMessageW(window, previewSaveMessage, 0, 0);
    if (ocrPhase == OcrPhase::WaitForMask) {
        if (result->areas) ReadEntireCapture(window);
        else {
            CloseOcrText();
            SetTitle(window, L"개인정보 자동 가림 실패");
        }
    }
}

void DeleteNote(int index) {
    history.push_back({Change::Remove, index, std::move(annotations[index])});
    annotations.erase(annotations.begin() + index);
    selected = -1;
    InvalidateRect(preview, nullptr, FALSE);
    ScheduleAutoCopy();
}

// A quarter turn of the pixels; empty when the copy cannot be made.
std::unique_ptr<Image> Turned(const Image& source, bool clockwise) {
    const auto size = ImageSize(source);
    auto image = std::make_unique<Image>(SIZE{size.cy, size.cx});
    if (!image->pixels) return {};
    const auto* in = static_cast<const DWORD*>(source.pixels);
    auto* out = static_cast<DWORD*>(image->pixels);
    for (LONG y = 0; y < size.cy; ++y) {
        for (LONG x = 0; x < size.cx; ++x) {
            // Where RotatedRect puts this pixel's square; checked by the static_assert beside it.
            const LONG left = clockwise ? size.cy - 1 - y : y, top = clockwise ? x : size.cx - 1 - x;
            out[static_cast<size_t>(top) * size.cy + left] = in[static_cast<size_t>(y) * size.cx + x];
        }
    }
    return image;
}

// Puts a new image in place of the shown one and returns the old; its words and a read still running no longer match.
std::unique_ptr<Image> ReplaceShown(std::unique_ptr<Image> image) {
    auto old = std::exchange(latest, std::move(image));
    CloseOcrText();
    ++ocrRequest;
    fittedView.reset();
    zoomView = {};
    tabs[activeTab].thumb = MakeThumb(preview, *latest);
    return old;
}

void UndoNote() {
    if (history.empty()) return;
    auto entry = std::move(history.back());
    history.pop_back();
    wheelNote = -1;
    if (entry.change == Change::Image) {
        // Undo pops in order, so older steps' notes are already back in these coordinates.
        auto image = entry.image ? std::move(entry.image) : Turned(*latest, entry.index == 0);
        if (!image) {
            history.push_back(std::move(entry));
            return;
        }
        ReplaceShown(std::move(image));
        annotations = std::move(entry.notes);
        selected = -1;
        InvalidateRect(preview, nullptr, FALSE);
        ScheduleAutoCopy();
        return;
    }
    const auto at = annotations.begin() + entry.index;
    switch (entry.change) {
    case Change::Add:
        annotations.erase(at);
        break;
    case Change::Remove: annotations.insert(at, std::move(entry.before)); break;
    case Change::Edit: *at = std::move(entry.before); break;
    case Change::Image: break;
    }
    selected = -1;
    InvalidateRect(preview, nullptr, FALSE);
    ScheduleAutoCopy();
}

std::wstring EditorText(HWND window) {
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(window)) + 1, L'\0');
    text.resize(GetWindowTextW(window, text.data(), static_cast<int>(text.size())));
    return text;
}

RECT FitText(POINT anchor, std::wstring_view text, int size, SIZE image, SIZE minimum = {}) {
    constexpr LONG padding = 4;
    const LONG available = std::max(1L, image.cx - padding);
    LONG width = 1, height = size;
    if (HDC dc = CreateCompatibleDC(nullptr)) {
        if (HFONT font = AnnotationFont(size)) {
            const auto original = SelectObject(dc, font);
            TEXTMETRICW metrics{};
            if (GetTextMetricsW(dc, &metrics)) height = metrics.tmHeight;
            if (!text.empty()) {
                const LONG lineHeight = height;
                RECT measured{0, 0, available, 0};
                DrawTextW(dc, text.data(), static_cast<int>(text.size()), &measured,
                          DT_CALCRECT | DT_NOPREFIX | DT_WORDBREAK | DT_EDITCONTROL);
                width = std::max(1L, measured.right);
                const auto lines = 1 + std::count(text.begin(), text.end(), L'\n');
                height = std::max<LONG>(lineHeight * static_cast<LONG>(lines), measured.bottom);
            }
            SelectObject(dc, original);
            DeleteObject(font);
        }
        DeleteDC(dc);
    }
    width = std::clamp<LONG>(std::max(width + padding, minimum.cx), 1, image.cx);
    height = std::clamp<LONG>(std::max(height + padding, minimum.cy), 1, image.cy);
    const LONG x = std::clamp(anchor.x, 0L, image.cx - width);
    const LONG y = std::clamp(anchor.y, 0L, image.cy - height);
    return {x, y, x + width, y + height};
}

void FinishEditor(bool keep) {
    if (!editor) return;
    HWND window = editor;
    auto& note = annotations[selected];
    if (keep) {
        SetFocus(preview);
        auto text = EditorText(window);
        if (text.empty() && !newText) {
            note = editBefore;
            DeleteNote(selected);
        } else if (!text.empty()) {
            note.bounds = FitText({editBefore.bounds.left, editBefore.bounds.top}, text, note.size, ImageSize(*latest));
            if (newText || text != editBefore.text || note.size != editBefore.size || !EqualRect(&note.bounds, &editBefore.bounds)) {
                history.push_back({newText ? Change::Add : Change::Edit, selected, newText ? Annotation{} : editBefore});
                ScheduleAutoCopy();
            }
            note.text = std::move(text);
        }
    } else note = editBefore;
    if (newText && note.text.empty()) {
        annotations.erase(annotations.begin() + selected);
        selected = -1;
    }
    editor = nullptr;
    composing = false;
    newText = false;
    wheel = 0;
    DestroyWindow(window);
    if (editorFont) DeleteObject(editorFont);
    editorFont = nullptr;
    editorFontHeight = 0;
    editBefore = {};
    SetTitle(preview);
    InvalidateRect(preview, nullptr, FALSE);
}

void ReflowEditor();

// Paint the red caret beside the native one: moving a caret window or HideCaret between IME keys dropped jamo.
void ShowEditorCaret(HWND window) {
    if (GetFocus() != window) return;
    GUITHREADINFO info{};
    info.cbSize = sizeof(info);
    RECT bounds{};
    if (GetGUIThreadInfo(GetCurrentThreadId(), &info) && info.hwndCaret == window) {
        if (caretLit) {
            const int width = std::max(1, MulDiv(2, GetDpiForWindow(window), 96));
            bounds = info.rcCaret;
            if (bounds.right - bounds.left > width * 2) bounds.left = bounds.right;
            bounds.right = bounds.left + width;
        }
    }
    if (EqualRect(&caretBounds, &bounds)) return;
    if (!IsRectEmpty(&caretBounds)) InvalidateRect(window, &caretBounds, TRUE);
    caretBounds = bounds;
    if (!IsRectEmpty(&bounds)) InvalidateRect(window, &bounds, FALSE);
}

void PaintEditorCaret(HWND window) {
    if (IsRectEmpty(&caretBounds) || GetFocus() != window) return;
    if (HDC dc = GetDC(window)) {
        SetDCBrushColor(dc, noteColor);
        FillRect(dc, &caretBounds, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        ReleaseDC(window, dc);
    }
}

void RepaintEditor(HWND window) {
    if (HDC dc = GetDC(window)) {
        SendMessageW(window, WM_ERASEBKGND, reinterpret_cast<WPARAM>(dc), 0);
        ReleaseDC(window, dc);
    }
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    ShowEditorCaret(window);
}

// Repaints the status bar when a tool key goes down or up, so its cap lights while held.
void RefreshHeldKey(UINT message, WPARAM key, LPARAM flags) {
    const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
    if (!preview || (!down && message != WM_KEYUP && message != WM_SYSKEYUP) || (down && (flags & 0x40000000))) return;
    if (key != textModifier && key != plainBoxModifier && key != arrowModifier && key != mosaicModifier && key != lineModifier && key != ocrModifier) return;
    const auto status = StatusRect(preview);
    InvalidateRect(preview, &status, FALSE);
}

void SetOcrPhase(HWND window, OcrPhase phase) {
    const bool wasActive = ocrPhase != OcrPhase::Off;
    const bool active = phase != OcrPhase::Off;
    ocrPhase = phase;
    if (wasActive != active) {
        if (const auto button = GetDlgItem(window, ocrButton)) {
            SetWindowTextW(button, active ? L"추출 종료" : L"글자 추출");
            InvalidateRect(button, nullptr, FALSE);
        }
    }
}

void CloseOcrText() {
    if (ocrPhase == OcrPhase::Off) return;
    ++ocrRequest;
    SetOcrPhase(preview, OcrPhase::Off);
    ocrWords.clear();
    ocrLines.clear();
    ocrAnchor = ocrFocus = -1;
    if (std::exchange(ocrSelecting, false) && GetCapture() == preview) ReleaseCapture();
    if (preview) InvalidateRect(preview, nullptr, FALSE);
}

bool InOcrArea(HWND window, POINT point) {
    if (ocrPhase != OcrPhase::Selecting) return false;
    const auto viewport = Viewport(window);
    const auto canvas = Canvas(window);
    if (!PtInRect(&viewport, point) || !PtInRect(&canvas, point)) return false;
    const auto source = ImageSize(*latest);
    return std::any_of(ocrLines.begin(), ocrLines.end(), [&](const OcrLine& line) {
        auto band = ToCanvas(line.bounds, canvas, source);
        InflateRect(&band, 2, 1);
        return PtInRect(&band, point);
    });
}

// The word nearest a client point, so a drag between or past words still lands on one.
int OcrWordAt(HWND window, POINT point) {
    const auto canvas = Canvas(window);
    const auto source = ImageSize(*latest);
    int nearest = -1;
    long long best = LLONG_MAX;
    for (int i = 0; i < static_cast<int>(ocrWords.size()); ++i) {
        const auto box = ToCanvas(ocrWords[i].bounds, canvas, source);
        const long long dx = std::max({box.left - point.x, 0L, point.x - box.right + 1});
        const long long dy = std::max({box.top - point.y, 0L, point.y - box.bottom + 1});
        // Rows weigh more than columns, so the pointer between two lines picks its own line's words.
        if (const long long distance = dx * dx + 16 * dy * dy; distance < best) {
            best = distance;
            nearest = i;
        }
    }
    return nearest;
}

// The selected words, or every word when none is selected: a space apart within a line, a line break between lines.
std::wstring OcrText() {
    const bool all = ocrAnchor < 0;
    const int first = all ? 0 : std::min(ocrAnchor, ocrFocus);
    const int last = all ? static_cast<int>(ocrWords.size()) - 1 : std::max(ocrAnchor, ocrFocus);
    std::wstring text;
    for (int i = first; i <= last; ++i) {
        if (i > first) text += ocrWords[i].line == ocrWords[i - 1].line ? L" " : L"\r\n";
        text += ocrWords[i].text;
    }
    return text;
}

void CopyOcrText(HWND window) {
    const auto text = OcrText();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool copied = false;
    if (void* memory = data ? GlobalLock(data) : nullptr) {
        std::memcpy(memory, text.c_str(), bytes);
        GlobalUnlock(data);
        if (OpenClipboard(window)) {
            copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data);
            CloseClipboard();
        }
    }
    if (!copied && data) GlobalFree(data);
    SetTitle(window, copied ? L"글자 복사됨" : L"글자 복사 실패");
    ShowCopyToast(window, copied ? L"복사되었습니다" : L"복사에 실패했습니다");
}

// Reads the shown pixels, including any completed masks, off the UI thread.
void ReadEntireCapture(HWND window) {
    if (!latest) return;
    if (masking) {
        SetOcrPhase(window, OcrPhase::WaitForMask);
        SetTitle(window, L"개인정보 가림 후 글자를 읽습니다…");
        return;
    }
    if (KillTimer(window, autoCopyTimer)) CopyImage(window, false);
    const std::shared_ptr<Image> composed = ComposePreview();
    if (!composed) {
        CloseOcrText();
        SetTitle(window, L"글자 읽기 실패");
        return;
    }
    SetOcrPhase(window, OcrPhase::Reading);
    try {
        std::thread([composed, request = ++ocrRequest, window] {
            const auto size = ImageSize(*composed);
            auto* result = new OcrResult{request, ReadText(*composed, {0, 0, size.cx, size.cy})};
            if (!PostMessageW(window, ocrFound, 0, reinterpret_cast<LPARAM>(result))) delete result;
        }).detach();
    } catch (...) {
        CloseOcrText();
        SetTitle(window, L"글자 읽기 실패");
        return;
    }
    SetTitle(window, L"글자 읽는 중…");
}

void ToggleOcr(HWND window) {
    if (ocrPhase != OcrPhase::Off) {
        CloseOcrText();
        SetTitle(window);
    } else if (!editor && draft.tool == Tool::None && adjustment.index < 0 && !panning && pressedTab < 0) {
        ReadEntireCapture(window);
    }
}

LRESULT CALLBACK EditProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    RefreshHeldKey(message, wParam, lParam);
    if (message == WM_IME_STARTCOMPOSITION) composing = true;
    if (message == WM_IME_ENDCOMPOSITION) composing = false;
    if (message == WM_MOUSEWHEEL) return SendMessageW(preview, message, wParam, lParam);
    if (message == editorReflow) {
        reflowPending = false;
        ReflowEditor();
        caretLit = true;
        ShowEditorCaret(window);
        RepaintEditor(window);
        return 0;
    }
    if (message == WM_SETCURSOR) {
        SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
        return TRUE;
    }
    if (message == WM_TIMER && wParam == caretTimer) {
        caretLit = !caretLit;
        ShowEditorCaret(window);
        return 0;
    }
    if (message == WM_CHAR) {
        switch (wParam) {
        case 1:  SendMessageW(window, EM_SETSEL, 0, -1); return 0;
        case 3:  SendMessageW(window, WM_COPY, 0, 0); return 0;
        case 19: return 0;
        case 22: SendMessageW(window, WM_PASTE, 0, 0); return 0;
        case 24: SendMessageW(window, WM_CUT, 0, 0); return 0;
        case 127: {
            // EDIT types Ctrl+Backspace as a box character, so delete the word before the caret here.
            DWORD start = 0, end = 0;
            SendMessageW(window, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
            if (start == end) {
                const auto text = EditorText(window);
                while (start > 0 && iswspace(text[start - 1])) --start;
                while (start > 0 && !iswspace(text[start - 1])) --start;
                SendMessageW(window, EM_SETSEL, start, end);
            }
            SendMessageW(window, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L""));
            return 0;
        }
        case 26:
            // EDIT keeps one undo step that a second Ctrl+Z would redo, so drop it and fall through to layer undo next time.
            if (SendMessageW(window, EM_CANUNDO, 0, 0)) {
                SendMessageW(window, EM_UNDO, 0, 0);
                SendMessageW(window, EM_EMPTYUNDOBUFFER, 0, 0);
            } else SendMessageW(preview, WM_KEYDOWN, 'Z', 0);
            return 0;
        }
    }
    if (message == WM_KEYDOWN && wParam == 'S' && GetKeyState(VK_CONTROL) < 0) {
        if ((lParam & 0x40000000) == 0) PostMessageW(preview, previewSaveMessage, 0, 0);
        return 0;
    }
    if (message == WM_KEYDOWN && !composing) {
        if ((wParam == VK_RETURN && GetKeyState(VK_SHIFT) >= 0) || wParam == VK_ESCAPE) {
            const bool commit = wParam == VK_RETURN;
            FinishEditor(commit);
            if (commit) Select(-1);
            return 0;
        }
    }
    const auto result = DefSubclassProc(window, message, wParam, lParam);
    if (window != editor) return result;
    switch (message) {
    case WM_SETFOCUS: {
        caretLit = true;
        const UINT interval = GetCaretBlinkTime();
        if (interval != 0 && interval != INFINITE) SetTimer(window, caretTimer, interval, nullptr);
        ShowEditorCaret(window);
        break;
    }
    case WM_KILLFOCUS:
        KillTimer(window, caretTimer);
        InvalidateRect(window, &caretBounds, TRUE);
        caretBounds = {};
        break;
    case WM_CHAR:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
    case WM_CLEAR:
    case WM_CUT:
    case WM_PASTE:
    case WM_SETTEXT:
    case EM_REPLACESEL:
    case EM_UNDO:
        // Repainting inside an IME message put the next syllable at the start, so reflow afterwards.
        if (!reflowPending) reflowPending = PostMessageW(window, editorReflow, 0, 0);
        break;
    case EM_SETSEL:
        caretLit = true;
        ShowEditorCaret(window);
        RepaintEditor(window);
        break;
    case WM_KEYDOWN:
        caretLit = true;
        ShowEditorCaret(window);
        if (wParam == VK_DELETE) {
            ReflowEditor();
            RepaintEditor(window);
        }
        break;
    case WM_PAINT:
        ShowEditorCaret(window);
        PaintEditorCaret(window);
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_MOUSEMOVE:
        ShowEditorCaret(window);
        break;
    }
    return result;
}

void PaintPreview(HDC dc, HWND window, RECT dirty);

void PositionEditor() {
    if (!editor) return;
    const auto canvas = Canvas(preview);
    if (IsRectEmpty(&canvas)) return;
    const auto size = ImageSize(*latest);
    const auto& note = annotations[selected];
    auto bounds = TextBounds(note, canvas, size);
    const int height = Scaled(note.size, canvas, size);
    if (height != editorFontHeight) {
        if (HFONT font = AnnotationFont(height)) {
            SendMessageW(editor, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            if (editorFont) DeleteObject(editorFont);
            editorFont = font;
            editorFontHeight = height;
        }
    }
    // A multiline EDIT even 1px shorter than its lines shrinks its format rect and clips the typed text,
    // and scaling the box and the font separately can round it that short.
    if (HDC dc = editorFont ? GetDC(editor) : nullptr) {
        const auto original = SelectObject(dc, editorFont);
        TEXTMETRICW metrics{};
        if (GetTextMetricsW(dc, &metrics)) {
            // Count typed lines, not EDIT's: while still 1px wide on open it wraps every character onto its own line.
            const auto text = EditorText(editor);
            const LONG lines = 1 + static_cast<LONG>(std::count(text.begin(), text.end(), L'\n'));
            bounds.bottom = std::max(bounds.bottom, bounds.top + lines * metrics.tmHeight);
        }
        SelectObject(dc, original);
        ReleaseDC(editor, dc);
    }
    if (!EqualRect(&editorFrame, &bounds)) {
        SetWindowPos(editor, nullptr, bounds.left, bounds.top, std::max(1L, bounds.right - bounds.left),
                     std::max(1L, bounds.bottom - bounds.top), SWP_NOZORDER | SWP_NOACTIVATE);
        editorFrame = bounds;
    }
}

void ReflowEditor() {
    if (!editor) return;
    auto& note = annotations[selected];
    const RECT before = editBefore.bounds;
    const auto image = ImageSize(*latest);
    auto fitted = FitText({before.left, before.top}, EditorText(editor), note.size, image,
                          {before.right - before.left, before.bottom - before.top});
    // Leave one character of room so the edit never wraps the next keystroke or IME composition.
    fitted.right = std::min(image.cx, fitted.right + note.size);
    if (!EqualRect(&fitted, &note.bounds)) {
        note.bounds = fitted;
        InvalidateRect(preview, nullptr, FALSE);
    }
    PositionEditor();
}

bool OpenEditor(bool adding = false) {
    if (editor || selected < 0 || annotations[selected].tool != Tool::Text) return false;
    HWND edit = CreateWindowExW(0, L"EDIT", annotations[selected].text.c_str(),
                                WS_CHILD | WS_CLIPCHILDREN | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
                                0, 0, 1, 1, preview, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!edit) return false;
    if (!SetWindowSubclass(edit, EditProc, 1, 0)) {
        DestroyWindow(edit);
        return false;
    }
    editor = edit;
    editBefore = annotations[selected];
    caretBounds = {};
    editorFrame = {};
    reflowPending = false;
    newText = adding;
    wheel = 0;
    SendMessageW(edit, EM_SETLIMITTEXT, 4096, 0);
    SendMessageW(edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
    PositionEditor();
    ShowWindow(edit, SW_SHOW);
    SetFocus(edit);
    const int caret = GetWindowTextLengthW(edit);
    SendMessageW(edit, EM_SETSEL, caret, caret);
    SetTitle(preview, L"텍스트 편집");
    InvalidateRect(preview, nullptr, FALSE);  // swap the selection handles for the editing frame
    return true;
}

void RememberBounds(HWND window) {
    RECT bounds{};
    if (IsIconic(window) || IsZoomed(window) || !GetWindowRect(window, &bounds) || EqualRect(&bounds, &savedBounds)) return;
    savedBounds = bounds;
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, L"PreviewBounds", REG_BINARY, &bounds, sizeof(bounds));
}

RECT MonitorWorkArea(HMONITOR monitor) {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info)) return info.rcWork;
    RECT work{};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) return work;
    return {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}

RECT PreviewBounds(POINT anchor) {
    const bool saved = !IsRectEmpty(&savedBounds);
    const auto monitor = saved ? MonitorFromRect(&savedBounds, MONITOR_DEFAULTTONEAREST)
                               : MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    const auto work = MonitorWorkArea(monitor);
    if (saved) return geometry::FitWorkArea(savedBounds, work);
    const LONG workWidth = work.right - work.left;
    const LONG workHeight = work.bottom - work.top;
    const LONG width = workWidth * 4 / 5;
    const LONG height = workHeight * 4 / 5;
    const LONG left = work.left + (workWidth - width) / 2;
    const LONG top = work.top + (workHeight - height) / 2;
    return {left, top, left + width, top + height};
}

void KeepPreviewReachable(HWND window) {
    RECT bounds{};
    if (IsIconic(window) || IsZoomed(window) || !GetWindowRect(window, &bounds)) return;
    const RECT controls{std::max(bounds.left, bounds.left + ControlsLeft(window)), bounds.top,
                        bounds.right, bounds.top + UiScale(window, 32)};
    const auto work = MonitorWorkArea(MonitorFromRect(&controls, MONITOR_DEFAULTTONEAREST));
    const LONG minimum = std::min<LONG>(UiScale(window, minPreviewWidth), work.right - work.left);
    RECT visible{};
    if (bounds.right - bounds.left >= minimum &&
        IntersectRect(&visible, &controls, &work) && EqualRect(&visible, &controls)) return;
    RECT requested = bounds;
    requested.right = std::max(requested.right, requested.left + minimum);
    const auto fitted = geometry::FitWorkArea(requested, work);
    if (!EqualRect(&bounds, &fitted)) {
        SetWindowPos(window, nullptr, fitted.left, fitted.top, fitted.right - fitted.left, fitted.bottom - fitted.top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
    }
}

void UpdateDraft(POINT point, RECT canvas) {
    if (draft.tool == Tool::Arrow) {
        draft.bounds = {dragStart.x, dragStart.y, std::clamp(point.x, canvas.left, canvas.right - 1),
                        std::clamp(point.y, canvas.top, canvas.bottom - 1)};
        return;
    }
    draft.bounds = {
        std::clamp(std::min(dragStart.x, point.x), canvas.left, canvas.right),
        std::clamp(std::min(dragStart.y, point.y), canvas.top, canvas.bottom),
        std::clamp(std::max(dragStart.x, point.x), canvas.left, canvas.right),
        std::clamp(std::max(dragStart.y, point.y), canvas.top, canvas.bottom),
    };
}

// A dark ring around a white one stays visible on any screenshot, unlike a focus rect.
void DrawTextFrame(HDC dc, RECT bounds) {
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, RGB(32, 32, 32));
    FrameRect(dc, &bounds, brush);
    InflateRect(&bounds, -1, -1);
    SetDCBrushColor(dc, RGB(255, 255, 255));
    FrameRect(dc, &bounds, brush);
}

// Drags shorter than this on either side count as clicks, so a slight hand shake never draws a border.
bool DraftBigEnough(const Annotation& note, HWND window) {
    const int least = MulDiv(5, GetDpiForWindow(window), 96);
    const LONG width = std::abs(note.bounds.right - note.bounds.left), height = std::abs(note.bounds.bottom - note.bounds.top);
    // An arrow is a line, so only its length counts.
    return note.tool == Tool::Arrow ? std::max(width, height) >= least : width >= least && height >= least;
}

void MoveDraftGuide(HWND window, RECT canvas) {
    if (paintDraft) return;
    if (!DraftBigEnough(draft, window)) {
        draftGuide.Clear();
        return;
    }
    const bool box = draft.tool == Tool::Box;
    const LONG thickness = box ? Scaled(draft.size, canvas, ImageSize(*latest)) : 2;
    paintDraft = !draftGuide.Move(window, draft.bounds, thickness, box ? DragGuide::Box : DragGuide::Text, noteColor);
}

constexpr bool HitsNote(RECT bounds, LONG slop, POINT point) {
    return point.x >= bounds.left - slop && point.x < bounds.right + slop &&
           point.y >= bounds.top - slop && point.y < bounds.bottom + slop;
}

static_assert(HitsNote({0, 0, 100, 100}, 3, {-2, 50}) && HitsNote({0, 0, 100, 100}, 3, {50, 50}) &&
              !HitsNote({0, 0, 100, 100}, 3, {104, 50}));

int HitNote(POINT point, Tool tool = Tool::None, LONG slop = 0) {
    for (int i = static_cast<int>(annotations.size()) - 1; i >= 0; --i) {
        const auto& note = annotations[i];
        if (tool != Tool::None && note.tool != tool) continue;
        if (note.tool == Tool::Arrow) {
            const LONG reach = slop + note.size;
            if (SegmentDistance2({note.bounds.left, note.bounds.top}, {note.bounds.right, note.bounds.bottom}, point) <=
                static_cast<long long>(reach) * reach) return i;
        } else if (HitsNote(note.bounds, slop, point)) return i;
    }
    return -1;
}

int NoteAt(POINT point) {
    const auto canvas = Canvas(preview);
    const auto viewport = Viewport(preview);
    // A zoomed image runs under the tab strip and status bar, where clicks do not reach it.
    if (!PtInRect(&canvas, point) || !PtInRect(&viewport, point)) return -1;
    const auto source = ImageSize(*latest);
    // A band around each note makes thin strokes easy to grab.
    return HitNote(geometry::ImagePixelAt(point, canvas, source), Tool::None,
                   MulDiv(UiScale(preview, 10), source.cx, canvas.right - canvas.left));
}

// Canvas pixels the selected note's frame and handles sit on.
// An arrow's frame is its tail and tip, where handles 0 and 4 sit.
RECT SelectionFrame(RECT canvas) {
    auto frame = ToCanvas(annotations[selected].bounds, canvas, ImageSize(*latest));
    if (annotations[selected].tool == Tool::Arrow) return {frame.left, frame.top, frame.right + 1, frame.bottom + 1};
    InflateRect(&frame, 1, 1);
    return frame;
}

bool HasHandle(int handle) { return annotations[selected].tool != Tool::Arrow || handle % 4 == 0; }

constexpr RECT HandleRect(RECT frame, int handle, LONG half) {
    const auto side = handleSides[handle];
    const LONG x = side.x < 0 ? frame.left : side.x > 0 ? frame.right - 1 : (frame.left + frame.right) / 2;
    const LONG y = side.y < 0 ? frame.top : side.y > 0 ? frame.bottom - 1 : (frame.top + frame.bottom) / 2;
    return {x - half, y - half, x + half + 1, y + half + 1};
}

int HandleAt(POINT point) {
    const auto canvas = Canvas(preview);
    const auto viewport = Viewport(preview);  // a zoomed note's handle may sit under the tab strip or status bar
    if (selected < 0 || editor || IsRectEmpty(&canvas) || !PtInRect(&viewport, point)) return -1;
    const auto frame = SelectionFrame(canvas);
    for (int i = 0; i < static_cast<int>(handleSides.size()); ++i) {
        const auto grab = HandleRect(frame, i, UiScale(preview, 5));
        if (HasHandle(i) && PtInRect(&grab, point)) return i;
    }
    return -1;
}

// The image's own handles, which crop it; hidden while text is read or typed.
int CropHandleAt(HWND window, POINT point) {
    const auto canvas = Canvas(window);
    const auto viewport = Viewport(window);
    if (ocrPhase != OcrPhase::Off || editor || IsRectEmpty(&canvas) || !PtInRect(&viewport, point)) return -1;
    for (int i = 0; i < static_cast<int>(handleSides.size()); ++i) {
        const auto grab = HandleRect(canvas, i, UiScale(window, 5));
        if (PtInRect(&grab, point)) return i;
    }
    return -1;
}

// Moves only the edges a handle pulls, keeping at least one pixel inside the image.
constexpr RECT ResizeEdges(RECT bounds, POINT side, LONG dx, LONG dy, SIZE image) {
    if (side.x < 0) bounds.left = std::clamp(bounds.left + dx, 0L, bounds.right - 1);
    if (side.x > 0) bounds.right = std::clamp(bounds.right + dx, bounds.left + 1, image.cx);
    if (side.y < 0) bounds.top = std::clamp(bounds.top + dy, 0L, bounds.bottom - 1);
    if (side.y > 0) bounds.bottom = std::clamp(bounds.bottom + dy, bounds.top + 1, image.cy);
    return bounds;
}

static_assert(ResizeEdges({10, 10, 50, 50}, {-1, 0}, -20, 5, {100, 100}).left == 0 &&
              ResizeEdges({10, 10, 50, 50}, {-1, 0}, -20, 5, {100, 100}).top == 10 &&
              ResizeEdges({10, 10, 50, 50}, {1, 1}, 100, -60, {100, 100}).right == 100 &&
              ResizeEdges({10, 10, 50, 50}, {1, 1}, 100, -60, {100, 100}).bottom == 11);

void Select(int index) {
    selected = index;
    wheel = 0;
    InvalidateRect(preview, nullptr, FALSE);
}

// Canvas pixels a note can paint, including text that runs past its box and the selection frame.
RECT NoteArea(const Annotation& note, RECT canvas, SIZE source) {
    auto area = Normalized(ToCanvas(note.bounds, canvas, source));
    if (note.tool == Tool::Box) {
        const auto stamp = ToCanvas(BoxStampBounds(note.bounds, note.size, source), canvas, source);
        UnionRect(&area, &area, &stamp);
    }
    // Covers the resize handles and an arrow's head.
    const int room = Scaled(note.tool == Tool::Arrow ? ArrowHead(note.size) : note.size, canvas, source) + UiScale(preview, 8);
    InflateRect(&area, room, room);
    return area;
}

void BeginAdjustment(POINT point, int handle) {
    const auto canvas = Canvas(preview);
    if (selected < 0 || IsRectEmpty(&canvas)) return;
    adjustment = {selected, handle, false, point, ToImage(point, canvas, ImageSize(*latest)), annotations[selected]};
    SetFocus(preview);
    SetCapture(preview);
}

void UpdateAdjustment(POINT point) {
    const auto canvas = Canvas(preview);
    if (IsRectEmpty(&canvas)) return;
    if (!adjustment.dragging) {
        // A click that only selects a note must not nudge it by a pixel.
        const auto dpi = GetDpiForWindow(preview);
        if (std::abs(point.x - adjustment.click.x) < GetSystemMetricsForDpi(SM_CXDRAG, dpi) &&
            std::abs(point.y - adjustment.click.y) < GetSystemMetricsForDpi(SM_CYDRAG, dpi)) return;
        adjustment.dragging = true;
        // A text note hovers with the arrow, but moving it shows the box's move cursor.
        if (adjustment.handle < 0) SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
    }
    const auto source = ImageSize(*latest);
    const auto position = ToImage(point, canvas, source);
    const LONG dx = position.x - adjustment.start.x;
    const LONG dy = position.y - adjustment.start.y;
    const auto& before = adjustment.before;
    RECT bounds = before.bounds;
    int size = before.size;
    if (adjustment.handle < 0) {
        const auto box = Normalized(bounds);
        OffsetRect(&bounds, std::clamp(dx, -box.left, source.cx - box.right), std::clamp(dy, -box.top, source.cy - box.bottom));
    } else if (before.tool == Tool::Arrow) {
        // Handle 0 drags the tail and handle 4 the tip.
        auto& x = adjustment.handle ? bounds.right : bounds.left;
        auto& y = adjustment.handle ? bounds.bottom : bounds.top;
        x = std::clamp(x + dx, 0L, source.cx - 1);
        y = std::clamp(y + dy, 0L, source.cy - 1);
    } else if (const auto side = handleSides[adjustment.handle];
               before.tool == Tool::Text || before.tool == Tool::Stamp) {
        // Text and stamps scale as a whole: pulling the handle outward grows them and the opposite side stays put.
        const LONG width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
        const float horizontal = float(side.x * dx) / width;
        const float vertical = float(side.y * dy) / height;
        const float change = side.y == 0 || (side.x != 0 && std::abs(horizontal) >= std::abs(vertical)) ? horizontal : vertical;
        if (before.tool == Tool::Text) {
            size = std::clamp(static_cast<int>(std::lround(size * (1 + change))), 8, 200);
            bounds = FitText({}, before.text, size, source);
        } else {
            const LONG largest = std::min({160L, source.cx, source.cy});
            const LONG diameter = std::clamp<LONG>(std::lround(width * (1 + change)), std::min(16L, largest), largest);
            size = static_cast<int>(diameter);
            bounds = {0, 0, diameter, diameter};
        }
        const LONG newWidth = bounds.right, newHeight = bounds.bottom;
        const auto& old = before.bounds;
        const LONG left = side.x < 0 ? old.right - newWidth : side.x > 0 ? old.left : (old.left + old.right - newWidth) / 2;
        const LONG top = side.y < 0 ? old.bottom - newHeight : side.y > 0 ? old.top : (old.top + old.bottom - newHeight) / 2;
        OffsetRect(&bounds, std::clamp(left, 0L, source.cx - newWidth), std::clamp(top, 0L, source.cy - newHeight));
    } else {
        bounds = ResizeEdges(bounds, side, dx, dy, source);
    }
    auto& note = annotations[adjustment.index];
    if (EqualRect(&bounds, &note.bounds) && size == note.size) return;
    RECT dirty = NoteArea(note, canvas, source);
    note.bounds = bounds;
    note.size = size;
    const auto next = NoteArea(note, canvas, source);
    UnionRect(&dirty, &dirty, &next);
    InvalidateRect(preview, &dirty, FALSE);
}

void FinishAdjustment(bool keep) {
    const int index = std::exchange(adjustment.index, -1);
    if (index < 0) return;
    auto& note = annotations[index];
    auto before = std::exchange(adjustment.before, {});
    if (!keep) note = std::move(before);
    else if (!EqualRect(&note.bounds, &before.bounds) || note.size != before.size) {
        if (note.size != before.size) RememberToolSize(note.tool, note.size);
        history.push_back({Change::Edit, index, std::move(before)});
        ScheduleAutoCopy();
    }
    if (GetCapture() == preview) ReleaseCapture();
    InvalidateRect(preview, nullptr, FALSE);
}

// steps 0 re-fits the current zoom after a resize or pan.
void ZoomAt(HWND window, POINT anchor, int steps) {
    if (!latest) return;
    const auto viewport = Viewport(window);
    const auto image = ImageSize(*latest);
    const auto fit = geometry::FitImage(image, FitArea(window));
    const auto view = Canvas(window);
    if (IsRectEmpty(&fit) || IsRectEmpty(&view)) return;
    const LONG current = view.right - view.left, fitWidth = fit.right - fit.left;
    // Down to 1/8 of the fitted size, keeping at least one pixel of height.
    const LONG smallest = std::max(fitWidth / 8, image.cx / image.cy + 1);
    LONG width = std::clamp<LONG>(std::lround(current * std::pow(1.25, steps)), std::min(smallest, fitWidth), image.cx * 8);
    // Stop at the fitted size when a step crosses it, so the default view is always reachable.
    if ((current < fitWidth && width > fitWidth) || (current > fitWidth && width < fitWidth)) width = fitWidth;
    zoomView = width == fitWidth ? RECT{} : ZoomView(view, anchor, width, image, viewport);
    PositionEditor();
    InvalidateRect(window, nullptr, FALSE);
}

// The fitted view is shrunk once and then only copied, so repaints while drawing notes skip the full-size filter.
const Image* FittedImage(HWND window) {
    const auto canvas = Canvas(window);
    const SIZE size{canvas.right - canvas.left, canvas.bottom - canvas.top};
    if (!IsRectEmpty(&zoomView) || size.cx <= 0 || size.cy <= 0 || size.cx >= ImageSize(*latest).cx) return nullptr;
    if (!fittedView || ImageSize(*fittedView).cx != size.cx || ImageSize(*fittedView).cy != size.cy) {
        fittedView = Shrink(*latest, size);
    }
    return fittedView.get();
}

void PaintPreview(HDC dc, HWND window, RECT dirty) {
    SetDCBrushColor(dc, emptyArea);
    FillRect(dc, &dirty, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    PaintTitleBar(dc, window, dirty);
    PaintTabs(dc, window, dirty);
    PaintStatusBar(dc, window, dirty);
    const auto canvas = Canvas(window);
    if (IsRectEmpty(&canvas)) return;
    const auto size = ImageSize(*latest);
    // A zoomed image is larger than the viewport and must not paint over the header or status bar.
    const int state = SaveDC(dc);
    const auto viewport = Viewport(window);
    IntersectClipRect(dc, viewport.left, viewport.top, viewport.right, viewport.bottom);
    // A soft shadow falling slightly down lifts the capture off the gray, so a light capture keeps its edge.
    const int depth = UiScale(window, 8);
    for (int ring = depth; ring > 0; --ring) {
        const int inner = depth - ring + 1;  // 1 at the outer ring, depth next to the image
        const int shade = GetRValue(emptyArea) * (1000 - 120 * inner * inner / (depth * depth)) / 1000;
        RECT halo = canvas;
        InflateRect(&halo, ring, ring);
        OffsetRect(&halo, 0, UiScale(window, 2));
        SetDCBrushColor(dc, RGB(shade, shade, shade));
        FillRect(dc, &halo, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }
    const auto* shrunk = FittedImage(window);
    const auto& source = shrunk ? *shrunk : *latest;
    const auto from = ImageSize(source);
    // Halftone blurs enlarged pixels, so only use it when shrinking.
    SetStretchBltMode(dc, canvas.right - canvas.left < from.cx ? HALFTONE : COLORONCOLOR);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, canvas.left, canvas.top, canvas.right - canvas.left, canvas.bottom - canvas.top,
                  0, 0, from.cx, from.cy, source.pixels, &source.info, DIB_RGB_COLORS, SRCCOPY);
    for (size_t i = 0; i < annotations.size(); ++i) {
        if (!editor || i != static_cast<size_t>(selected)) DrawAnnotation(dc, annotations[i], canvas, size);
    }
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    const auto drawHandle = [&](RECT handle) {
        SetDCBrushColor(dc, RGB(255, 255, 255));
        FillRect(dc, &handle, brush);
        SetDCBrushColor(dc, RGB(0, 0, 0));
        FrameRect(dc, &handle, brush);
    };
    if (ocrPhase == OcrPhase::Off && !editor) {
        // The image's own handles crop it; while one is dragged, the part to cut away is dimmed and the part to add is white.
        const auto frame = cropHandle >= 0 ? cropFrame : canvas;
        if (cropHandle >= 0) {
            const int added = SaveDC(dc);
            ExcludeClipRect(dc, canvas.left, canvas.top, canvas.right, canvas.bottom);
            SetDCBrushColor(dc, RGB(255, 255, 255));
            FillRect(dc, &frame, brush);
            RestoreDC(dc, added);
        }
        PaintBitmap shade;
        if (cropHandle >= 0 && shade.Create(dc, 1, 1)) {
            SetPixelV(shade.dc, 0, 0, RGB(0, 0, 0));
            const int kept = SaveDC(dc);
            ExcludeClipRect(dc, frame.left, frame.top, frame.right, frame.bottom);
            GdiAlphaBlend(dc, canvas.left, canvas.top, canvas.right - canvas.left, canvas.bottom - canvas.top,
                          shade.dc, 0, 0, 1, 1, {AC_SRC_OVER, 0, 128, 0});
            RestoreDC(dc, kept);
        }
        for (int i = 0; i < static_cast<int>(handleSides.size()); ++i) drawHandle(HandleRect(frame, i, UiScale(window, 3)));
    }
    if (ocrPhase == OcrPhase::Off && !editor && selected >= 0 && selected < static_cast<int>(annotations.size())) {
        const auto border = SelectionFrame(canvas);
        // Boxes and arrows already outline themselves, so only other notes get the blue selection frame.
        if (annotations[selected].tool != Tool::Box && annotations[selected].tool != Tool::Arrow) {
            SetDCBrushColor(dc, selectionFrame);
            FrameRect(dc, &border, brush);
        }
        for (int i = 0; i < static_cast<int>(handleSides.size()); ++i) {
            if (HasHandle(i)) drawHandle(HandleRect(border, i, UiScale(window, 3)));
        }
    }
    if (editor) {
        const auto bounds = ToCanvas(annotations[selected].bounds, canvas, size);
        if (!IsRectEmpty(&bounds)) DrawTextFrame(dc, bounds);
    }
    PaintOcrOverlay(dc, canvas, size, ocrWords, ocrLines, ocrAnchor, ocrFocus, ocrBackdropPercent);
    RestoreDC(dc, state);
}

void DrawDraft(HDC dc, HWND window) {
    if (!paintDraft || !DraftBigEnough(draft, window)) return;
    const auto canvas = Canvas(window);
    const auto source = ImageSize(*latest);
    if (draft.tool == Tool::Box) DrawBox(dc, draft.bounds, Scaled(draft.size, canvas, source));
    if (draft.tool == Tool::Arrow) {
        DrawArrow(dc, {draft.bounds.left, draft.bounds.top}, {draft.bounds.right, draft.bounds.bottom},
                  Scaled(draft.size, canvas, source), draft.plain ? 0 : Scaled(ArrowHead(draft.size), canvas, source), noteColor);
    }
    if (draft.tool == Tool::Text || draft.tool == Tool::Mosaic) DrawTextFrame(dc, draft.bounds);
}

// The dragged tab follows the pointer, keeping the spot where it was grabbed.
// The ghost's card plus room below and right for its shadow; it keeps the spot where the tab was grabbed.
RECT TabGhost(HWND window) {
    auto bounds = TabRect(window, pressedTab);
    OffsetRect(&bounds, tabCursor.x - tabPress.x, tabCursor.y - tabPress.y);
    bounds.right += UiScale(window, 3);
    bounds.bottom += UiScale(window, 3);
    return bounds;
}

void DrawTabGhost(HDC dc, HWND window) {
    if (!tabDragging) return;
    // Over the image, a frame shows the drop joins the shown capture.
    if (TabAt(window, tabCursor) < 0 && DropTarget(window) >= 0) {
        auto frame = Viewport(window);
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        SetDCBrushColor(dc, selectionFrame);
        for (int i = 0; i < UiScale(window, 2); ++i, InflateRect(&frame, -1, -1)) FrameRect(dc, &frame, brush);
    }
    const auto bounds = TabGhost(window);
    const LONG width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
    PaintBitmap ghost;
    if (!ghost.Create(dc, width, height)) return;
    // Starting from what is underneath keeps the rounded corners and shadow edges clean after the blend.
    BitBlt(ghost.dc, 0, 0, width, height, dc, bounds.left, bounds.top, SRCCOPY);
    const LONG lift = UiScale(window, 3);
    RECT card{0, 0, width - lift, height - lift};
    RECT shadow = card;
    OffsetRect(&shadow, lift, lift);
    FillRounded(ghost.dc, shadow, UiScale(window, 6), RGB(190, 190, 190), RGB(190, 190, 190));
    HFONT font = AppFont(UiScale(window, 12), CLEARTYPE_QUALITY);  // same as the strip's tabs
    const auto original = font ? SelectObject(ghost.dc, font) : nullptr;
    DrawTabFace(ghost.dc, window, card, pressedTab, RGB(255, 255, 255), selectionFrame, font);
    if (font) {
        SelectObject(ghost.dc, original);
        DeleteObject(font);
    }
    const BLENDFUNCTION blend{AC_SRC_OVER, 0, 225, 0};
    GdiAlphaBlend(dc, bounds.left, bounds.top, width, height, ghost.dc, 0, 0, width, height, blend);
}

void PaintBuffered(HDC dc, HWND window, RECT dirty) {
    if (IsRectEmpty(&dirty)) return;
    const auto width = dirty.right - dirty.left;
    const auto height = dirty.bottom - dirty.top;
    PaintBitmap buffer;
    if (buffer.Create(dc, width, height)) {
        SetViewportOrgEx(buffer.dc, -dirty.left, -dirty.top, nullptr);
        PaintPreview(buffer.dc, window, dirty);
        DrawDraft(buffer.dc, window);
        DrawTabGhost(buffer.dc, window);
        DrawCopyToast(buffer.dc, window);
        BitBlt(dc, dirty.left, dirty.top, width, height, buffer.dc, dirty.left, dirty.top, SRCCOPY);
    } else {
        PaintPreview(dc, window, dirty);
        DrawDraft(dc, window);
        DrawTabGhost(dc, window);
        DrawCopyToast(dc, window);
    }
}

void LayoutPreview(HWND window) {
    PositionCaptionButtons(window);
    if (adjustment.index >= 0) FinishAdjustment(false);
    else draftGuide.Clear();
    if (!IsRectEmpty(&zoomView)) ZoomAt(window, {}, 0);
    PositionEditor();
    InvalidateRect(window, nullptr, FALSE);
}

// Ends any edit on the shown capture and parks it in its tab.
void StashActive(HWND window) {
    if (activeTab < 0) return;
    FinishEditor(true);
    FinishAdjustment(false);
    // Read words and a read still running belong to this capture's pixels.
    CloseOcrText();
    ++ocrRequest;
    draft = {};
    draftGuide.Clear();
    if (GetCapture() == window) ReleaseCapture();
    // A pending auto copy belongs to this capture, so flush it before the capture leaves the globals.
    if (KillTimer(window, autoCopyTimer) && !masking) CopyImage(window, false);
    copyAfterMask = saveAfterMask = false;
    SwapActive();
}

void SwitchTab(HWND window, int index) {
    if (index == activeTab) return;
    StashActive(window);
    activeTab = index;
    SwapActive();
    selected = -1;
    wheelNote = -1;
    wheel = 0;
    SetTitle(window);
    if (!masking) CopyImage(window, false);
    InvalidateRect(window, nullptr, FALSE);
}

// Masking still reads the old pixels, so its areas would land in the wrong place.
bool ReadyToChangeImage(HWND window) {
    if (!latest || activeTab < 0) return false;
    if (masking) {
        SetTitle(window, L"개인정보를 가리는 중이라 이미지를 바꿀 수 없습니다");
        return false;
    }
    FinishEditor(true);
    FinishAdjustment(false);
    return true;
}

// Shows `image` as one undo step that restores `before`; a turn (0 left, 1 right) is undone by turning back, so its pixels are not kept.
void ApplyImageStep(HWND window, std::unique_ptr<Image> image, std::vector<Annotation> before, int turn) {
    auto old = ReplaceShown(std::move(image));
    history.push_back({Change::Image, turn, {}, turn < 0 ? std::move(old) : nullptr, std::move(before)});
    wheelNote = -1;
    selected = -1;
    ScheduleAutoCopy();
    InvalidateRect(window, nullptr, FALSE);
}

void RotateShown(HWND window, bool clockwise) {
    if (!ReadyToChangeImage(window)) return;
    auto image = Turned(*latest, clockwise);
    if (!image) return;
    const auto size = ImageSize(*latest);
    auto before = annotations;
    for (auto& note : annotations) {
        if (note.tool == Tool::Text || note.tool == Tool::Picture) {
            // Text and pictures keep their box and still read level; only the middle moves.
            const LONG width = note.bounds.right - note.bounds.left, height = note.bounds.bottom - note.bounds.top;
            const auto middle = RotatedPoint({note.bounds.left + width / 2, note.bounds.top + height / 2}, size, clockwise);
            note.bounds = {middle.x - width / 2, middle.y - height / 2, middle.x - width / 2 + width, middle.y - height / 2 + height};
        } else if (note.tool != Tool::None) {
            note.bounds = RotatedRect(note.bounds, size, clockwise);
            if (note.tool != Tool::Arrow) note.bounds = Normalized(note.bounds);
        }
    }
    ApplyImageStep(window, std::move(image), std::move(before), clockwise ? 1 : 0);
}

// Keeps `area` of the capture, in image pixels; parts beyond its edges come in white.
void ReframeShown(HWND window, RECT area) {
    if (!ReadyToChangeImage(window)) return;
    const SIZE size{area.right - area.left, area.bottom - area.top};
    if (size.cx > 16384 || size.cy > 16384) {
        SetTitle(window, L"이미지는 한 변이 16384px까지입니다");
        return;
    }
    auto image = std::make_unique<Image>(size);
    if (!image->pixels) return;
    auto* out = static_cast<DWORD*>(image->pixels);
    std::fill_n(out, static_cast<size_t>(size.cx) * size.cy, 0xFFFFFFFF);
    const auto source = ImageSize(*latest);
    const RECT whole{0, 0, source.cx, source.cy};
    if (RECT kept{}; IntersectRect(&kept, &area, &whole)) {
        for (LONG y = kept.top; y < kept.bottom; ++y) {
            std::copy_n(static_cast<const DWORD*>(latest->pixels) + static_cast<size_t>(y) * source.cx + kept.left, kept.right - kept.left,
                        out + static_cast<size_t>(y - area.top) * size.cx + (kept.left - area.left));
        }
    }
    auto before = annotations;
    for (auto& note : annotations) OffsetRect(&note.bounds, -area.left, -area.top);
    ApplyImageStep(window, std::move(image), std::move(before), -1);
}

// Scales the capture and its notes to `size`.
void ResizeShown(HWND window, SIZE size) {
    if (!ReadyToChangeImage(window)) return;
    const auto old = ImageSize(*latest);
    if (size.cx == old.cx && size.cy == old.cy) return;
    auto image = Shrink(*latest, size);
    if (!image) return;
    auto before = annotations;
    const auto x = [&](LONG v) { return MulDiv(v, size.cx, old.cx); };
    const auto y = [&](LONG v) { return MulDiv(v, size.cy, old.cy); };
    for (auto& note : annotations) {
        note.bounds = {x(note.bounds.left), y(note.bounds.top), x(note.bounds.right), y(note.bounds.bottom)};
        // Lines, letters and mosaic blocks scale too, so the result looks the same, only larger or smaller.
        if (note.size) note.size = std::max(1, MulDiv(note.size, size.cx + size.cy, old.cx + old.cy));
    }
    ApplyImageStep(window, std::move(image), std::move(before), -1);
}

// Enter applies and Esc or leaving drops; the box closes from the preview, never inside its own messages.
LRESULT CALLBACK SizeEditProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    if (message == WM_KEYDOWN && (wParam == VK_RETURN || wParam == VK_ESCAPE)) {
        PostMessageW(preview, sizeEntered, wParam == VK_RETURN, 0);
        return 0;
    }
    if (message == WM_CHAR && (wParam == VK_RETURN || wParam == VK_ESCAPE)) return 0;  // no beep
    if (message == WM_KILLFOCUS) PostMessageW(preview, sizeEntered, FALSE, 0);
    return DefSubclassProc(window, message, wParam, lParam);
}

void OpenSizeEditor(HWND window) {
    if (sizeEditor || !latest || IsRectEmpty(&sizeLabel)) return;
    FinishEditor(true);
    const auto size = ImageSize(*latest);
    const auto text = std::to_wstring(size.cx) + L" x " + std::to_wstring(size.cy);
    RECT box = sizeLabel;
    InflateRect(&box, 0, -UiScale(window, 4));
    sizeEditor = CreateWindowExW(0, L"EDIT", text.c_str(), WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, box.left, box.top,
                                 box.right - box.left, box.bottom - box.top, window, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!sizeEditor) return;
    sizeEditorFont = AppFont(UiScale(window, 12), CLEARTYPE_QUALITY);
    SendMessageW(sizeEditor, WM_SETFONT, reinterpret_cast<WPARAM>(sizeEditorFont), FALSE);
    SetWindowSubclass(sizeEditor, SizeEditProc, 1, 0);
    SetFocus(sizeEditor);
    SendMessageW(sizeEditor, EM_SETSEL, 0, -1);
    SetTitle(window, L"너비 x 높이, 또는 너비만 입력하고 Enter");
}

void CloseSizeEditor(HWND window, bool apply) {
    if (!sizeEditor) return;
    const auto text = EditorText(sizeEditor);
    DestroyWindow(std::exchange(sizeEditor, nullptr));
    if (sizeEditorFont) DeleteObject(std::exchange(sizeEditorFont, nullptr));
    SetFocus(window);
    SetTitle(window);
    if (!apply || !latest) return;
    if (const auto size = ParseSize(text, ImageSize(*latest)); size.cx) ResizeShown(window, size);
    else SetTitle(window, L"크기는 1~16384 사이 숫자로 입력하세요");
}

void CopyShown(HWND window) {
    FinishEditor(true);
    if (masking) {
        copyAfterMask = true;
        SetTitle(window, L"개인정보를 가린 뒤 복사합니다…");
    } else CopyPreview(window);
}

void CloseTab(HWND window) {
    // The last capture closes the window, the same as Esc.
    if (tabs.size() <= 1) {
        DestroyWindow(window);
        return;
    }
    StashActive(window);
    tabs.erase(tabs.begin() + activeTab);
    const int next = std::min(activeTab, static_cast<int>(tabs.size()) - 1);
    activeTab = hotTab = -1;  // the closed tab's slot is gone, so nothing to stash
    SwitchTab(window, next);
}

// Opens a new tab with `left`'s image and `right`'s side by side, notes included; both source tabs stay.
void CombineTabs(HWND window, int left, int right) {
    StashActive(window);
    const auto& a = tabs[left];
    const auto& b = tabs[right];
    // A pending masking would leave the combined copy unmasked.
    if (a.masking || b.masking) {
        SwapActive();
        SetTitle(window, L"개인정보를 가리는 중이라 합칠 수 없습니다");
        return;
    }
    const auto sa = ImageSize(*a.image), sb = ImageSize(*b.image);
    constexpr LONG line = 5;  // divider between the two images, in the note color
    const LONG offset = sa.cx + line;
    const SIZE size{offset + sb.cx, std::max(sa.cy, sb.cy)};
    auto image = std::make_unique<Image>(size);
    if (!image->pixels) {
        SwapActive();
        return;
    }
    auto* out = static_cast<DWORD*>(image->pixels);
    std::fill_n(out, static_cast<size_t>(size.cx) * size.cy, 0xFFFFFFFF);  // white under the shorter image
    for (LONG y = 0; y < sa.cy; ++y) {
        std::copy_n(static_cast<const DWORD*>(a.image->pixels) + y * sa.cx, sa.cx, out + y * size.cx);
    }
    const DWORD color = 0xFF000000 | GetRValue(noteColor) << 16 | GetGValue(noteColor) << 8 | GetBValue(noteColor);
    for (LONG y = 0; y < size.cy; ++y) std::fill_n(out + y * size.cx + sa.cx, line, color);
    for (LONG y = 0; y < sb.cy; ++y) {
        std::copy_n(static_cast<const DWORD*>(b.image->pixels) + y * sb.cx, sb.cx, out + y * size.cx + offset);
    }
    Tab merged;
    merged.thumb = MakeThumb(window, *image);
    merged.image = std::move(image);
    merged.annotations = a.annotations;
    for (auto note : b.annotations) {
        OffsetRect(&note.bounds, offset, 0);
        merged.annotations.push_back(std::move(note));
    }
    SYSTEMTIME now{};
    GetLocalTime(&now);
    swprintf_s(merged.capturedAt, L"%04d-%02d-%02d %02d:%02d:%02d", now.wYear, now.wMonth, now.wDay,
               now.wHour, now.wMinute, now.wSecond);
    tabs.push_back(std::move(merged));
    if (tabs.size() > maxTabs) tabs.erase(tabs.begin());
    activeTab = hotTab = -1;  // already stashed
    SwitchTab(window, static_cast<int>(tabs.size()) - 1);
}

// Lays `picture` over the middle of the capture, shrunk to fit, as a note to move, resize or delete like the rest.
void PastePicture(std::shared_ptr<const Image> picture) {
    FinishEditor(true);
    const auto source = ImageSize(*latest), size = ImageSize(*picture);
    const double scale = std::min({1.0, double(source.cx) / size.cx, double(source.cy) / size.cy});
    const LONG width = std::max(1L, std::lround(size.cx * scale)), height = std::max(1L, std::lround(size.cy * scale));
    const LONG left = (source.cx - width) / 2, top = (source.cy - height) / 2;
    Annotation note{{left, top, left + width, top + height}, Tool::Picture};
    note.picture = std::move(picture);
    annotations.push_back(std::move(note));
    history.push_back({Change::Add, static_cast<int>(annotations.size()) - 1, {}});
    Select(static_cast<int>(annotations.size()) - 1);
    ScheduleAutoCopy();
}

void ShowTabMenu(HWND window, POINT point, int tab) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    enum : UINT { save = 1, copy, close, closeAll };
    AppendMenuW(menu, MF_STRING, save, L"저장\tCtrl+S");
    AppendMenuW(menu, MF_STRING, copy, L"복사\tCtrl+C");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, close, L"지우기");
    AppendMenuW(menu, MF_STRING, closeAll, L"모두 지우기");
    ClientToScreen(window, &point);
    const UINT command = TrackAppMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point, window);
    DestroyMenu(menu);
    // No captures left means no preview, the same as closing the last one.
    if (command == closeAll) {
        DestroyWindow(window);
        return;
    }
    // Closing another tab leaves the shown one; save and copy act on the shown image, so they switch first.
    if (command == close && tab != activeTab) {
        tabs.erase(tabs.begin() + tab);
        if (tab < activeTab) --activeTab;
        hotTab = -1;
        InvalidateRect(window, nullptr, FALSE);
        return;
    }
    if (command) SwitchTab(window, tab);
    if (command == save) PostMessageW(window, previewSaveMessage, 0, 0);
    else if (command == copy) CopyShown(window);
    else if (command == close) CloseTab(window);
}

LRESULT CALLBACK PreviewProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    RefreshHeldKey(message, wParam, lParam);
    switch (message) {
    case WM_ACTIVATE: {  // a key let go in another window would leave its cap lit
        const auto status = StatusRect(window);
        InvalidateRect(window, &status, FALSE);
        break;
    }
    case WM_CREATE:
        captionButtons = {MakeControl(window, minimizeButton, L"최소화"),
                          MakeControl(window, maximizeButton, L"최대화"),
                          MakeControl(window, closeButton, L"닫기")};
        toolButtons = {MakeControl(window, updateButton, L"업데이트"),
                       MakeControl(window, ocrButton, L"글자 추출"),
                       MakeControl(window, settingsButton, L"설정")};
        {
            // The client covers the whole frame, so DWM must draw the Windows 11 corners, border and shadow
            // (the shadow comes from the one-pixel extended frame set in WM_SIZE).
            const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
            DwmSetWindowAttribute(window, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
            const COLORREF border = windowBorder;
            DwmSetWindowAttribute(window, DWMWA_BORDER_COLOR, &border, sizeof(border));
        }
        return 0;
    case WM_NCCALCSIZE:
        if (IsZoomed(window)) {
            auto* client = wParam ? &reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam)->rgrc[0] : reinterpret_cast<RECT*>(lParam);
            MONITORINFO monitor{};
            monitor.cbSize = sizeof(monitor);
            if (GetMonitorInfoW(MonitorFromRect(client, MONITOR_DEFAULTTONEAREST), &monitor)) {
                IntersectRect(client, client, &monitor.rcWork);
            }
        }
        return 0;
    case WM_DWMNCRENDERINGCHANGED:
        basicFrame = !wParam;
        // What Windows painted over the title bar and its buttons while the frame was basic (activation, show) stays put.
        if (wParam) RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
        break;
    case WM_NCACTIVATE:
        // Until DWM confirms it draws the frame again, DefWindowProc paints basic-theme caption buttons over the
        // custom title bar even with -1; the active state is restored when DWM takes the frame back.
        return basicFrame ? TRUE : DefWindowProcW(window, message, wParam, -1);
    case WM_GETMINMAXINFO: {
        DefWindowProcW(window, message, wParam, lParam);
        auto& limits = *reinterpret_cast<MINMAXINFO*>(lParam);
        limits.ptMinTrackSize.x = std::max<LONG>(limits.ptMinTrackSize.x, UiScale(window, minPreviewWidth));
        limits.ptMinTrackSize.y = std::max<LONG>(limits.ptMinTrackSize.y, UiScale(window, 200));  // header and status bar plus some image
        return 0;
    }
    case WM_NCHITTEST: {
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(window, &point);
        RECT client{};
        GetClientRect(window, &client);
        if (!IsZoomed(window)) {
            const auto edge = UiScale(window, 5);
            const bool left = point.x < edge, right = point.x >= client.right - edge;
            if (point.y < edge) return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
            if (point.y >= client.bottom - edge) return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
            if (left) return HTLEFT;
            if (right) return HTRIGHT;
        }
        if (point.y < CaptionRect(window).bottom && point.x < ControlsLeft(window)) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_SETTEXT: {
        // DefWindowProc paints the old basic-theme caption buttons over the custom title bar unless the window looks hidden.
        const auto style = GetWindowLongPtrW(window, GWL_STYLE);
        SetWindowLongPtrW(window, GWL_STYLE, style & ~WS_VISIBLE);
        const auto result = DefWindowProcW(window, message, wParam, lParam);
        SetWindowLongPtrW(window, GWL_STYLE, style);
        const auto status = StatusRect(window);  // the title is drawn in the status bar
        InvalidateRect(window, &status, FALSE);
        return result;
    }
    case WM_DRAWITEM: {
        const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        POINT cursor{};
        RECT bounds{};
        GetWindowRect(item.hwndItem, &bounds);
        const bool hot = GetCursorPos(&cursor) && PtInRect(&bounds, cursor);
        auto icon = item.CtlID == minimizeButton ? ControlIcon::Minimize :
                          item.CtlID == closeButton ? ControlIcon::Close :
                          item.CtlID == settingsButton ? ControlIcon::Settings :
                          item.CtlID == updateButton ? ControlIcon::Update :
                          item.CtlID == ocrButton ? ControlIcon::ExtractText :
                          IsZoomed(window) ? ControlIcon::Restore : ControlIcon::Maximize;
        const bool pressed = (item.itemState & ODS_SELECTED) || (item.CtlID == ocrButton && ocrPhase != OcrPhase::Off);
        DrawControlIcon(item.hDC, item.rcItem, icon, hot, pressed, GetDpiForWindow(window));
        return TRUE;
    }
    case WM_COMMAND:
        if (HIWORD(wParam) == BN_CLICKED) {
            switch (LOWORD(wParam)) {
            case minimizeButton: ShowWindow(window, SW_MINIMIZE); return 0;
            case maximizeButton:
                ShowWindow(window, IsZoomed(window) ? SW_RESTORE : SW_MAXIMIZE);
                SetFocus(window);
                return 0;
            case closeButton: ShowWindow(window, SW_HIDE); return 0;  // keep the capture; reopen from the tray menu
            case ocrButton:
                FinishEditor(true);
                SetFocus(window);
                ToggleOcr(window);
                return 0;
            case settingsButton: {
                RECT button{};
                GetWindowRect(reinterpret_cast<HWND>(lParam), &button);
                ShowAppMenu({button.left, button.bottom});
                return 0;
            }
            case updateButton: StartUpdate(window); return 0;
            }
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        PaintBuffered(dc, window, paint.rcPaint);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_RBUTTONDOWN: {
        if (draft.tool != Tool::None || adjustment.index >= 0 || panning) return 0;
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        // Right-clicking a tab offers save, copy and close for it without showing it.
        if (const int tab = TabAt(window, point); tab >= 0) {
            ShowTabMenu(window, point, tab);
            return 0;
        }
        const auto canvas = Canvas(window);
        const auto viewport = Viewport(window);
        if (ocrPhase != OcrPhase::Off || !PtInRect(&canvas, point) || !PtInRect(&viewport, point)) return 0;
        FinishEditor(true);
        Select(-1);
        dragStart = point;
        draft = {{}, Tool::Text, fontSize, {}};
        paintDraft = false;
        wheel = 0;
        SetCapture(window);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (draft.tool != Tool::None || adjustment.index >= 0 || panning) return 0;
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (const auto strip = TabStrip(window); PtInRect(&strip, point)) {
            // The tab shows on release, so it can be dragged onto the image still on screen.
            if (const int tab = TabAt(window, point); tab >= 0) {
                pressedTab = tab;
                tabPress = tabCursor = point;
                tabDragging = false;
                SetCapture(window);
            }
            return 0;
        }
        if (const int turn = RotateButtonAt(point); turn >= 0) {
            RotateShown(window, turn == 1);
            return 0;
        }
        // The status bar only shows; a zoomed image under it must not take stamps or boxes.
        if (const auto viewport = Viewport(window); !PtInRect(&viewport, point)) return 0;
        if (ocrPhase != OcrPhase::Off) {
            if (ocrPhase == OcrPhase::Selecting) {
                ocrAnchor = ocrFocus = InOcrArea(window, point) ? OcrWordAt(window, point) : -1;
                ocrSelecting = ocrAnchor >= 0;
                if (ocrSelecting) SetCapture(window);
                InvalidateRect(window, nullptr, FALSE);
            }
            return 0;
        }
        FinishEditor(true);
        const auto canvas = Canvas(window);
        // A selected note's handles win over the image's own where they overlap.
        if (const int edge = HandleAt(point) < 0 ? CropHandleAt(window, point) : -1; edge >= 0) {
            Select(-1);
            cropHandle = edge;
            cropFrame = canvas;
            SetCapture(window);
            return 0;
        }
        if (GetKeyState(static_cast<int>(textModifier)) < 0) {
            // Stamp key + click stamps a number, even on top of other notes.
            Select(-1);
            if (!PtInRect(&canvas, point)) return 0;
            const auto source = ImageSize(*latest);
            const auto anchor = geometry::ImagePixelAt(point, canvas, source);
            const int size = std::clamp(ScreenSize(stampSize, ScreenShortSide()), 16, MaxStamp());
            annotations.push_back({StampBounds(anchor, source, size), Tool::Stamp, size, std::to_wstring(NextStamp(Tool::Stamp))});
            selected = static_cast<int>(annotations.size()) - 1;
            history.push_back({Change::Add, selected, {}});
            ScheduleAutoCopy();
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        }
        if (GetKeyState(static_cast<int>(arrowModifier)) < 0 || GetKeyState(static_cast<int>(lineModifier)) < 0) {
            // Arrow or line key + drag draws an arrow, or a line with no head, from the press to the release, even over other notes.
            Select(-1);
            if (!PtInRect(&canvas, point)) return 0;
            dragStart = point;
            draft = {{point.x, point.y, point.x, point.y}, Tool::Arrow, std::max(1, ScreenSize(stroke, ScreenShortSide())), {}};
            draft.plain = GetKeyState(static_cast<int>(arrowModifier)) >= 0;
            paintDraft = true;  // painted in the window; the layered drag guide only draws rectangles
            wheel = 0;
            SetCapture(window);
            return 0;
        }
        if (GetKeyState(static_cast<int>(mosaicModifier)) < 0) {
            // Mosaic key + drag pixelates the area, even over other notes; blocks grow with the image.
            Select(-1);
            if (!PtInRect(&canvas, point)) return 0;
            const auto source = ImageSize(*latest);
            dragStart = point;
            draft = {{}, Tool::Mosaic, std::max(6, static_cast<int>(std::min(source.cx, source.cy) / 100)), {}};
            paintDraft = false;
            wheel = 0;
            SetCapture(window);
            return 0;
        }
        const int handle = HandleAt(point);
        const int hit = handle >= 0 ? selected : NoteAt(point);
        Select(hit);
        if (hit >= 0) BeginAdjustment(point, handle);
        else if (PtInRect(&canvas, point)) {
            dragStart = point;
            draft = {{}, Tool::Box, std::max(1, ScreenSize(stroke, ScreenShortSide())), {}};
            paintDraft = false;
            wheel = 0;
            SetCapture(window);
        }
        return 0;
    }
    case WM_MBUTTONDOWN:
        if (!IsRectEmpty(&zoomView) && draft.tool == Tool::None && adjustment.index < 0) {
            panFrom = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            panning = true;
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            SetCapture(window);
        }
        return 0;
    case WM_MBUTTONUP:
        if (panning) ReleaseCapture();
        return 0;
    case WM_MOUSELEAVE:
        SetHotTab(window, -1);
        SetHotRotate(window, -1);
        return 0;
    case WM_MOUSEMOVE:
        SetHotTab(window, panning || adjustment.index >= 0 || draft.tool != Tool::None
                              ? -1 : TabAt(window, {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}));
        SetHotRotate(window, panning || adjustment.index >= 0 || draft.tool != Tool::None || pressedTab >= 0
                                 ? -1 : RotateButtonAt({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}));
        if (ocrSelecting) {
            if (const int word = OcrWordAt(window, {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}); word != ocrFocus) {
                ocrFocus = word;
                InvalidateRect(window, nullptr, FALSE);
            }
        } else if (pressedTab >= 0) {
            const bool started = !tabDragging;
            if (std::abs(GET_X_LPARAM(lParam) - tabPress.x) > GetSystemMetrics(SM_CXDRAG) ||
                std::abs(GET_Y_LPARAM(lParam) - tabPress.y) > GetSystemMetrics(SM_CYDRAG)) tabDragging = true;
            if (tabDragging) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                const int before = started ? -2 : DropTarget(window);
                RECT dirty = TabGhost(window);
                tabCursor = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                const auto moved = TabGhost(window);
                UnionRect(&dirty, &dirty, &moved);
                // A new drop target or the first move repaints the highlights; otherwise only the ghost's path.
                InvalidateRect(window, before != DropTarget(window) ? nullptr : &dirty, FALSE);
            }
        } else if (panning) {
            const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            OffsetRect(&zoomView, point.x - panFrom.x, point.y - panFrom.y);
            panFrom = point;
            ZoomAt(window, point, 0);
        } else if (cropHandle >= 0) {
            // Each side follows the pointer, past the image to add white, and keeps the area at least a pixel wide.
            const auto side = handleSides[cropHandle];
            const LONG x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
            if (side.x < 0) cropFrame.left = std::min(x, cropFrame.right - 1);
            if (side.x > 0) cropFrame.right = std::max(x, cropFrame.left + 1);
            if (side.y < 0) cropFrame.top = std::min(y, cropFrame.bottom - 1);
            if (side.y > 0) cropFrame.bottom = std::max(y, cropFrame.top + 1);
            InvalidateRect(window, nullptr, FALSE);
        } else if (adjustment.index >= 0) {
            UpdateAdjustment({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        } else if (draft.tool != Tool::None) {
            const auto canvas = Canvas(window);
            const auto previous = draft.bounds;
            UpdateDraft({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}, canvas);
            if (!EqualRect(&previous, &draft.bounds)) {
                MoveDraftGuide(window, canvas);
                if (paintDraft) {
                    RECT dirty = Normalized(previous);
                    const auto next = Normalized(draft.bounds);
                    UnionRect(&dirty, &dirty, &next);
                    if (draft.tool == Tool::Arrow) {
                        const int head = Scaled(ArrowHead(draft.size), canvas, ImageSize(*latest)) + 2;
                        InflateRect(&dirty, head, head);
                    }
                    InvalidateRect(window, &dirty, FALSE);
                }
            }
        }
        return 0;
    case WM_SETCURSOR:
        if (reinterpret_cast<HWND>(wParam) == window && LOWORD(lParam) == HTCLIENT && ocrPhase != OcrPhase::Off) {
            POINT point{};
            GetCursorPos(&point);
            ScreenToClient(window, &point);
            SetCursor(LoadCursorW(nullptr, ocrSelecting || InOcrArea(window, point) ? IDC_IBEAM : IDC_ARROW));
            return TRUE;
        }
        if (reinterpret_cast<HWND>(wParam) == window && LOWORD(lParam) == HTCLIENT &&
            GetKeyState(static_cast<int>(textModifier)) >= 0 && GetKeyState(static_cast<int>(arrowModifier)) >= 0 &&
            GetKeyState(static_cast<int>(mosaicModifier)) >= 0 && GetKeyState(static_cast<int>(lineModifier)) >= 0) {
            POINT point{};
            GetCursorPos(&point);
            ScreenToClient(window, &point);
            int handle = HandleAt(point);
            if (handle < 0) handle = CropHandleAt(window, point);
            if (handle >= 0) {
                const std::array cursors{IDC_SIZENWSE, IDC_SIZENS, IDC_SIZENESW, IDC_SIZEWE};
                SetCursor(LoadCursorW(nullptr, cursors[handle % cursors.size()]));
                return TRUE;
            }
            if (const int hit = NoteAt(point); hit >= 0) {
                SetCursor(LoadCursorW(nullptr, annotations[hit].tool == Tool::Text ? IDC_ARROW : IDC_SIZEALL));
                return TRUE;
            }
        }
        break;
    case WM_SYSCOMMAND:
        // A lone Alt, the default text key, would open the hidden system menu and swallow the next click.
        if ((wParam & 0xFFF0) == SC_KEYMENU && lParam == 0) return 0;
        break;
    case WM_RBUTTONUP:
    case WM_LBUTTONUP: {
        const bool right = message == WM_RBUTTONUP;
        if (!right && std::exchange(ocrSelecting, false)) {
            ocrFocus = OcrWordAt(window, {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            if (GetCapture() == window) ReleaseCapture();
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        }
        if (!right && pressedTab >= 0) {
            const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const int source = std::exchange(pressedTab, -1);
            const bool dropped = std::exchange(tabDragging, false);
            ReleaseCapture();
            if (dropped) InvalidateRect(window, nullptr, FALSE);  // erase the ghost
            // Dropped on a tab joins that one on the left; dropped on the image joins the shown one.
            const auto viewport = Viewport(window);
            const int target = TabAt(window, point) >= 0 ? TabAt(window, point)
                               : PtInRect(&viewport, point) ? activeTab : -1;
            if (!dropped) SwitchTab(window, source);
            else if (target >= 0 && target != source) CombineTabs(window, target, source);
            return 0;
        }
        if (!right && cropHandle >= 0) {
            const auto canvas = Canvas(window);
            const auto source = ImageSize(*latest);
            // Not ToImage, which clamps to the image: the frame may reach past it.
            const auto x = [&](LONG v) -> LONG { return MulDiv(v - canvas.left, source.cx, canvas.right - canvas.left); };
            const auto y = [&](LONG v) -> LONG { return MulDiv(v - canvas.top, source.cy, canvas.bottom - canvas.top); };
            const LONG left = x(cropFrame.left), top = y(cropFrame.top);
            const RECT area{left, top, std::max(left + 1, x(cropFrame.right)), std::max(top + 1, y(cropFrame.bottom))};
            cropHandle = -1;
            ReleaseCapture();
            if (area.left || area.top || area.right != source.cx || area.bottom != source.cy) ReframeShown(window, area);
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        }
        if (!right && adjustment.index >= 0) {
            UpdateAdjustment({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            FinishAdjustment(true);
            return 0;
        }
        // Right button draws text and left draws boxes and arrows; the other button's release must not end the draft.
        if (right ? draft.tool == Tool::Text
                  : draft.tool == Tool::Box || draft.tool == Tool::Arrow || draft.tool == Tool::Mosaic) {
            const auto tool = draft.tool;
            const auto canvas = Canvas(window);
            UpdateDraft({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}, canvas);
            auto note = std::exchange(draft, {});
            ReleaseCapture();
            if (IsRectEmpty(&canvas)) {
                draftGuide.Clear();
                return 0;
            }
            const auto bounds = note.bounds;
            const auto source = ImageSize(*latest);
            const auto anchor = geometry::ImagePixelAt(dragStart, canvas, source);
            const bool valid = DraftBigEnough(note, window);
            note.bounds = {};
            if (valid && tool == Tool::Arrow) {
                const auto tail = ToImage({bounds.left, bounds.top}, canvas, source);
                const auto tip = ToImage({bounds.right, bounds.bottom}, canvas, source);
                note.bounds = {std::min(tail.x, source.cx - 1), std::min(tail.y, source.cy - 1),
                               std::min(tip.x, source.cx - 1), std::min(tip.y, source.cy - 1)};
            } else if (valid) {
                const auto start = ToImage({bounds.left, bounds.top}, canvas, source);
                const auto end = ToImage({bounds.right, bounds.bottom}, canvas, source);
                const LONG x = std::min(start.x, source.cx - 1);
                const LONG y = std::min(start.y, source.cy - 1);
                note.bounds = {x, y, std::max(x + 1, end.x), std::max(y + 1, end.y)};
            }
            selected =!valid && tool == Tool::Text ? HitNote(anchor, Tool::Text) : -1;
            if (!valid && tool == Tool::Text && selected < 0) {
                note.bounds = FitText(anchor, {}, note.size, source, {160, 0});
                // The click lands on the box's vertical middle, not its top edge; the image top still bounds it.
                OffsetRect(&note.bounds, 0, -std::min((note.bounds.bottom - note.bounds.top) / 2, note.bounds.top));
            }
            const bool adding = tool == Tool::Arrow ? valid : !IsRectEmpty(&note.bounds);
            if (adding) {
                annotations.push_back(std::move(note));
                selected = static_cast<int>(annotations.size()) - 1;
            }
            if (tool == Tool::Text) {
                if (!OpenEditor(adding) && adding) {
                    annotations.pop_back();
                    selected = -1;
                }
            } else if (adding) {
                if (tool == Tool::Box && GetKeyState(static_cast<int>(plainBoxModifier)) >= 0) annotations[selected].text = std::to_wstring(NextStamp(Tool::Box));
                history.push_back({Change::Add, selected, {}});
                ScheduleAutoCopy();
            }
            InvalidateRect(window, nullptr, FALSE);
            UpdateWindow(window);
            draftGuide.Clear();
        }
        return 0;
    }
    case sizeEntered:
        CloseSizeEditor(window, wParam != 0);
        return 0;
    case WM_LBUTTONDBLCLK:
        if (const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}; PtInRect(&sizeLabel, point)) {
            OpenSizeEditor(window);
            return 0;
        }
        // The first click selected the note; double-clicking that same text opens it for editing.
        // Double-clicking a box toggles its solid fill instead.
        if (ocrPhase == OcrPhase::Off && !editor && adjustment.index < 0 && draft.tool == Tool::None && selected >= 0 &&
            NoteAt({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}) == selected) {
            auto& note = annotations[selected];
            if (note.tool == Tool::Box) {
                history.push_back({Change::Edit, selected, note});
                note.filled = !note.filled;
                ScheduleAutoCopy();
                InvalidateRect(window, nullptr, FALSE);
            } else OpenEditor();
        }
        return 0;
    case WM_CAPTURECHANGED:
        if (std::exchange(cropHandle, -1) >= 0) InvalidateRect(window, nullptr, FALSE);
        panning = false;
        ocrSelecting = false;
        if (tabDragging) InvalidateRect(window, nullptr, FALSE);
        pressedTab = -1;
        tabDragging = false;
        if (adjustment.index >= 0) FinishAdjustment(false);
        if (draft.tool != Tool::None) {
            draft = {};
            draftGuide.Clear();
            InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSEWHEEL: {
        if (adjustment.index >= 0 || panning) return 0;
        if (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) {
            if (draft.tool != Tool::None) return 0;
            wheel += GET_WHEEL_DELTA_WPARAM(wParam);
            const int steps = wheel / WHEEL_DELTA;
            wheel %= WHEEL_DELTA;
            POINT anchor{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(window, &anchor);
            if (steps) ZoomAt(window, anchor, steps);
            return 0;
        }
        if (ocrPhase != OcrPhase::Off) return 0;
        auto* note = draft.tool != Tool::None ? &draft : (selected >= 0 ? &annotations[selected] : nullptr);
        if (!note || note->tool == Tool::Mask || note->tool == Tool::Mosaic || note->tool == Tool::Picture) return 0;
        wheel += GET_WHEEL_DELTA_WPARAM(wParam);
        const int steps = wheel / WHEEL_DELTA;
        wheel %= WHEEL_DELTA;
        if (!steps) return 0;
        const bool text = note->tool == Tool::Text;
        const bool stamp = note->tool == Tool::Stamp;
        const int size = stamp ? std::clamp(note->size + 4 * steps, 16, MaxStamp()) : WheelSize(text, note->size, steps);
        if (size == note->size) return 0;
        // One undo step per run of notches on the same note; the editor records its own change on finish.
        if (note != &draft && !editor && (wheelNote != selected || wheelHistory != history.size())) {
            history.push_back({Change::Edit, selected, *note});
            wheelNote = selected;
            wheelHistory = history.size();
        }
        note->size = size;
        if (stamp) {
            const auto& old = note->bounds;
            const POINT center{old.left + (old.right - old.left) / 2, old.top + (old.bottom - old.top) / 2};
            note->bounds = StampBounds(center, ImageSize(*latest), size);
        } else if (text && !editor && draft.tool == Tool::None) {
            note->bounds = FitText({note->bounds.left, note->bounds.top}, note->text, size, ImageSize(*latest));
        }
        RememberToolSize(note->tool, size);
        if (note != &draft && !editor) ScheduleAutoCopy();
        if (draft.tool == Tool::Box) MoveDraftGuide(window, Canvas(window));
        if (draft.tool == Tool::None || paintDraft) {
            ReflowEditor();
            InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        if (reinterpret_cast<HWND>(lParam) == sizeEditor) break;  // plain colors; the note color is for notes
        const auto dc = reinterpret_cast<HDC>(wParam);
        // A white box makes the text being typed readable on any screenshot.
        SetTextColor(dc, noteColor);
        SetBkColor(dc, RGB(255, 255, 255));
        return reinterpret_cast<LRESULT>(GetStockObject(WHITE_BRUSH));
    }
    case WM_KEYDOWN: {
        const bool control = GetKeyState(VK_CONTROL) < 0;
        if (wParam == ocrModifier && !control && GetKeyState(VK_MENU) >= 0 && GetKeyState(VK_SHIFT) >= 0) {
            if (lParam & (1 << 30)) return 0;
            ToggleOcr(window);
            return 0;
        }
        if (ocrPhase != OcrPhase::Off) {
            if (wParam == VK_ESCAPE) {
                CloseOcrText();
                SetTitle(window);
                return 0;
            }
            if (control && wParam == 'C') {
                if (!ocrWords.empty()) CopyOcrText(window);
                return 0;
            }
            if (control && wParam == 'A') {
                if (!ocrWords.empty()) {
                    ocrAnchor = 0;
                    ocrFocus = static_cast<int>(ocrWords.size()) - 1;
                    InvalidateRect(window, nullptr, FALSE);
                }
                return 0;
            }
            if (!control || wParam != 'S') return 0;
        }
        if (wParam == VK_ESCAPE) {
            if (cropHandle >= 0) ReleaseCapture();  // cancels the crop drag
            else if (adjustment.index >= 0) FinishAdjustment(false);
            else if (selected >= 0) Select(-1);
            else DestroyWindow(window);
            return 0;
        }
        if (wParam == VK_DELETE && selected >= 0 && adjustment.index < 0) {
            DeleteNote(selected);
            return 0;
        }
        if (wParam == VK_RETURN) {
            OpenEditor();
            return 0;
        }
        // Up/Down renumbers a selected stamp or numbered box; NextStamp then follows the new highest.
        if ((wParam == VK_UP || wParam == VK_DOWN) && selected >= 0 && adjustment.index < 0 && !editor) {
            auto& note = annotations[selected];
            if (note.tool != Tool::Stamp && (note.tool != Tool::Box || note.text.empty())) return 0;
            const int number = std::max(0, _wtoi(note.text.c_str()) + (wParam == VK_UP ? 1 : -1));
            if (std::to_wstring(number) == note.text) return 0;
            // One undo step per run of presses on the same note, like the wheel.
            if (wheelNote != selected || wheelHistory != history.size()) {
                history.push_back({Change::Edit, selected, note});
                wheelNote = selected;
                wheelHistory = history.size();
            }
            note.text = std::to_wstring(number);
            ScheduleAutoCopy();
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        }
        if (!control) break;
        if (wParam == 'S') {
            if ((lParam & 0x40000000) == 0) PostMessageW(window, previewSaveMessage, 0, 0);
            return 0;
        }
        if (wParam == 'Z') {
            if (adjustment.index >= 0) FinishAdjustment(false);
            // Discarding an empty new text box is the undo step itself; it leaves no history entry to pop.
            const bool discarded = editor && newText && GetWindowTextLengthW(editor) == 0;
            FinishEditor(true);
            if (!discarded) UndoNote();
            return 0;
        }
        if ((wParam == 'C' || wParam == 'X') && selected >= 0 && adjustment.index < 0) {
            copiedNote = annotations[selected];
            copiedImage.reset();
            copySequence = GetClipboardSequenceNumber();
            if (wParam == 'X') DeleteNote(selected);
            return 0;
        }
        // Ctrl+V lays an image copied in another app, or else the capture copied here, over the shown one; a held key pastes once.
        if (wParam == 'V' && latest && adjustment.index < 0 && !(lParam & 0x40000000)) {
            std::shared_ptr<const Image> picture = ForeignClipboardImage(window);
            if (!picture && !copiedNote) picture = copiedImage;
            if (picture) {
                PastePicture(std::move(picture));
                return 0;
            }
        }
        if (wParam == 'V' && copiedNote && latest && adjustment.index < 0) {
            // Each paste lands a step down-right of the last so copies do not stack invisibly.
            const auto source = ImageSize(*latest);
            auto& from = copiedNote->bounds;
            const auto box = Normalized(from);
            const LONG dx = std::clamp(20L, -box.left, source.cx - box.right);
            const LONG dy = std::clamp(20L, -box.top, source.cy - box.bottom);
            OffsetRect(&from, dx, dy);
            auto note = *copiedNote;
            if (!note.text.empty()) note.text = std::to_wstring(NextStamp(note.tool));
            annotations.push_back(std::move(note));
            history.push_back({Change::Add, static_cast<int>(annotations.size()) - 1, {}});
            Select(static_cast<int>(annotations.size()) - 1);
            ScheduleAutoCopy();
            return 0;
        }
        if (wParam == 'C' && latest) {
            CopyShown(window);
            return 0;
        }
        break;
    }
    case WM_TIMER:
        if (wParam == copyToastTimer) {
            const auto bounds = CopyToastRect(window);
            InvalidateRect(window, &bounds, FALSE);
            if (CopyToastAlpha() > 0) SetTimer(window, copyToastTimer, 16, nullptr);  // fade frames
            else KillTimer(window, copyToastTimer);
            return 0;
        }
        if (wParam != autoCopyTimer) break;
        KillTimer(window, autoCopyTimer);
        if (!masking && latest) CopyImage(window, false);
        return 0;
    case maskFound:
        ApplyMasks(window, std::unique_ptr<MaskResult>(reinterpret_cast<MaskResult*>(lParam)));
        return 0;
    case ocrFound: {
        const std::unique_ptr<OcrResult> result(reinterpret_cast<OcrResult*>(lParam));
        if (result->request != ocrRequest || ocrPhase != OcrPhase::Reading) return 0;
        auto& words = result->words;
        if (!words || words->empty()) {
            CloseOcrText();
            SetTitle(window, words ? L"Windows OCR · 읽을 글자가 없습니다" : L"글자 읽기 실패 · Windows OCR 언어를 확인하세요");
        }
        else {
            ocrWords = std::move(*words);
            ocrLines = GroupOcrLines(ocrWords);
            SetOcrPhase(window, OcrPhase::Selecting);
            ocrAnchor = ocrFocus = -1;
            std::wstring key;
            for (const auto& [vk, label] : textKeys) if (vk == ocrModifier) key = label;
            SetTitle(window, L"Windows OCR · 드래그로 글자를 고르고 Ctrl+C로 복사, 다시 " + key + L" 키로 닫기");
            InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    }
    case previewPresented:
        // Posted before any input, so this still belongs to the new capture, and its maskFound can only come after.
        StartMasking();
        CopyImage(window, false);  // replaced by the masked image once masking finishes
        if (!masking && !autoSavePath.empty()) SetTitle(window, SaveAutoCapture() ? L"바로 저장됨" : L"바로 저장 실패");
        return 0;
    case previewSaveMessage: {
        if (!latest || !IsWindowEnabled(window)) return 0;
        if (masking) {
            saveAfterMask = true;
            SetTitle(window, L"개인정보를 가린 뒤 저장합니다…");
            return 0;
        }
        const HWND editing = editor;
        const auto snapshot = ComposePreview();
        const HRESULT result = snapshot ? SavePngAs(window, *snapshot) : E_OUTOFMEMORY;
        if (window == preview && result != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
            SetTitle(window, SUCCEEDED(result) ? L"PNG 저장됨" : L"PNG 저장 실패");
        }
        if (editing && editing == editor && GetForegroundWindow() == window) SetFocus(editing);
        return 0;
    }
    case WM_SIZE: {
        // Maximized windows lose the DWM border that covers the 1px shadow frame, so it showed as a white top line.
        const MARGINS shadow{0, 0, wParam == SIZE_MAXIMIZED ? 0 : 1, 0};
        DwmExtendFrameIntoClientArea(window, &shadow);
        // Skip the hidden WM_SIZE that CreateWindow sends, or it would clear the saved state before the first show.
        if (IsWindowVisible(window) && (wParam == SIZE_MAXIMIZED || wParam == SIZE_RESTORED) &&
            savedMaximized != (wParam == SIZE_MAXIMIZED)) {
            savedMaximized = wParam == SIZE_MAXIMIZED;
            const DWORD value = savedMaximized;
            RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, L"PreviewMaximized", REG_DWORD, &value, sizeof(value));
        }
        LayoutPreview(window);
        return 0;
    }
    case WM_EXITSIZEMOVE:
        RememberBounds(window);
        return 0;
    case WM_DPICHANGED: {
        RECT rect = *reinterpret_cast<const RECT*>(lParam);
        if (!IsZoomed(window) && !IsIconic(window)) {
            const auto work = MonitorWorkArea(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST));
            rect = geometry::FitDpiChange(rect, work);
        }
        SetWindowPos(window, nullptr, rect.left, rect.top, rect.right - rect.left,
                     rect.bottom - rect.top, SWP_NOACTIVATE | SWP_NOZORDER);
        LayoutPreview(window);
        return 0;
    }
    case WM_DISPLAYCHANGE:
        KeepPreviewReachable(window);
        return 0;
    case WM_SETTINGCHANGE:
        if (wParam == SPI_SETWORKAREA) KeepPreviewReachable(window);
        break;
    case WM_SHOWWINDOW:
        if (!wParam) {
            if (adjustment.index >= 0) FinishAdjustment(false);
            if (draft.tool != Tool::None) {
                draftGuide.Clear();
                draft = {};
                if (GetCapture() == window) ReleaseCapture();
            }
        }
        break;
    case WM_DESTROY:
        CloseOcrText();
        RememberBounds(window);
        FinishEditor(false);
        FinishAdjustment(false);
        if (KillTimer(window, autoCopyTimer) && !masking) CopyImage(window, false);
        preview = nullptr;
        captureExcluded = false;
        basicFrame = false;
        latest.reset();
        fittedView.reset();
        ++maskGeneration;
        masking = false;
        for (MSG pending{}; PeekMessageW(&pending, window, maskFound, maskFound, PM_REMOVE);) {
            delete reinterpret_cast<MaskResult*>(pending.lParam);
        }
        ++ocrRequest;
        for (MSG pending{}; PeekMessageW(&pending, window, ocrFound, ocrFound, PM_REMOVE);) {
            delete reinterpret_cast<OcrResult*>(pending.lParam);
        }
        annotations.clear();
        history.clear();
        tabs.clear();
        activeTab = hotTab = -1;
        selected = -1;
        draft = {};
        draftGuide.Clear();
        sizeEditor = nullptr;  // destroyed with the window
        if (sizeEditorFont) DeleteObject(std::exchange(sizeEditorFont, nullptr));
        captionButtons = {};
        toolButtons = {};
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}
}

void SetUpdateAvailable(bool available) {
    updateAvailable = available;
    if (!preview) return;
    PositionCaptionButtons(preview);
    const auto title = CaptionRect(preview);
    InvalidateRect(preview, &title, FALSE);
}

COLORREF AnnotationColor() { return noteColor; }

void ChooseAnnotationColor(HWND owner) {
    static COLORREF custom[16]{};
    CHOOSECOLORW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.rgbResult = noteColor;
    dialog.lpCustColors = custom;
    dialog.Flags = CC_RGBINIT | CC_FULLOPEN;
    if (ChooseColorW(&dialog)) SetAnnotationColor(dialog.rgbResult);
}

void SetAnnotationColor(COLORREF color) {
    noteColor = color;
    const DWORD value = color;
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, colorKey, REG_DWORD, &value, sizeof(value));
    if (preview) InvalidateRect(preview, nullptr, FALSE);
    if (editor) InvalidateRect(editor, nullptr, TRUE);
}

bool AutoMaskEnabled() { return autoMask; }

// Applies from the next capture; a preview already being masked finishes.
void SetAutoMask(bool on) {
    autoMask = on;
    const DWORD value = on;
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, autoMaskKey, REG_DWORD, &value, sizeof(value));
}

bool AutoSaveEnabled() { return autoSave; }

void SetAutoSave(HWND owner, bool on) {
    if (on) {
        std::wstring folder = saveFolder;
        if (!PickFolder(owner, folder)) return;
        saveFolder = std::move(folder);
        RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, saveFolderKey, REG_SZ, saveFolder.c_str(),
                        static_cast<DWORD>((saveFolder.size() + 1) * sizeof(wchar_t)));
    }
    autoSave = on;
    const DWORD value = on;
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, autoSaveKey, REG_DWORD, &value, sizeof(value));
}

UINT TextKey() { return textModifier; }

void SetTextKey(UINT key) {
    textModifier = key;
    const DWORD value = key;
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, textModifierKey, REG_DWORD, &value, sizeof(value));
    if (preview) InvalidateRect(preview, nullptr, FALSE);  // the status bar lists the keys
}

UINT PlainBoxKey() { return plainBoxModifier; }

void SetPlainBoxKey(UINT key) {
    plainBoxModifier = key;
    const DWORD value = key;
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, plainBoxKey, REG_DWORD, &value, sizeof(value));
    if (preview) InvalidateRect(preview, nullptr, FALSE);
}

UINT ArrowKey() { return arrowModifier; }

void SetArrowKey(UINT key) {
    arrowModifier = key;
    const DWORD value = key;
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, arrowKey, REG_DWORD, &value, sizeof(value));
    if (preview) InvalidateRect(preview, nullptr, FALSE);
}

UINT MosaicKey() { return mosaicModifier; }

void SetMosaicKey(UINT key) {
    mosaicModifier = key;
    const DWORD value = key;
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, mosaicKey, REG_DWORD, &value, sizeof(value));
    if (preview) InvalidateRect(preview, nullptr, FALSE);
}

UINT LineKey() { return lineModifier; }

void SetLineKey(UINT key) {
    lineModifier = key;
    const DWORD value = key;
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, lineKey, REG_DWORD, &value, sizeof(value));
    if (preview) InvalidateRect(preview, nullptr, FALSE);
}

UINT OcrKey() { return ocrModifier; }

void SetOcrKey(UINT key) {
    ocrModifier = IsOcrKey(key) ? key : DistinctToolKeys({textModifier, plainBoxModifier, arrowModifier, mosaicModifier, lineModifier, key}).back();
    const DWORD value = ocrModifier;
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, ocrKey, REG_DWORD, &value, sizeof(value));
    if (preview) InvalidateRect(preview, nullptr, FALSE);
}

int OcrBackdropPercent() { return ocrBackdropPercent; }

bool SetOcrBackdropPercent(int percent) {
    if (percent < 0 || percent > 100) return false;
    if (percent == ocrBackdropPercent) return true;
    const DWORD value = static_cast<DWORD>(percent);
    if (RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, ocrBackdropKey, REG_DWORD, &value, sizeof(value)) != ERROR_SUCCESS) return false;
    ocrBackdropPercent = percent;
    if (preview) InvalidateRect(preview, nullptr, FALSE);
    return true;
}

bool RegisterPreview(HINSTANCE instance) {
    DWORD bytes = sizeof(savedBounds);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, L"PreviewBounds", RRF_RT_REG_BINARY,
                     nullptr, &savedBounds, &bytes) != ERROR_SUCCESS || bytes != sizeof(savedBounds)) savedBounds = {};
    DWORD value{};
    bytes = sizeof(value);
    savedMaximized = RegGetValueW(HKEY_CURRENT_USER, settingsKey, L"PreviewMaximized", RRF_RT_REG_DWORD,
                                  nullptr, &value, &bytes) == ERROR_SUCCESS && value != 0;
    bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, strokeKey, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS &&
        value >= 1 && value <= 40) stroke = static_cast<int>(value);
    bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, fontKey, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS &&
        value >= 8 && value <= 200) fontSize = static_cast<int>(value);
    bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, stampKey, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS &&
        value >= 16 && value <= 160) stampSize = static_cast<int>(value);
    bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, autoMaskKey, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS) {
        autoMask = value != 0;
    }
    bytes = sizeof(value);
    ocrBackdropPercent = RegGetValueW(HKEY_CURRENT_USER, settingsKey, ocrBackdropKey, RRF_RT_REG_DWORD,
                                      nullptr, &value, &bytes) == ERROR_SUCCESS && value <= 100
        ? static_cast<int>(value) : defaultOcrBackdropPercent;
    auto keys = defaultToolKeys;
    const std::array keyNames{textModifierKey, plainBoxKey, arrowKey, mosaicKey, lineKey, ocrKey};
    for (size_t i = 0; i < keys.size(); ++i) {
        bytes = sizeof(value);
        if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, keyNames[i], RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS &&
            std::any_of(textKeys.begin(), textKeys.end(), [value](const auto& key) { return key.first == value; })) keys[i] = value;
    }
    keys = DistinctToolKeys(keys);
    textModifier = keys[0];
    plainBoxModifier = keys[1];
    arrowModifier = keys[2];
    mosaicModifier = keys[3];
    lineModifier = keys[4];
    ocrModifier = keys[5];
    bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, colorKey, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS &&
        value <= 0xffffff) noteColor = value;
    wchar_t folder[MAX_PATH]{};
    bytes = sizeof(folder);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, saveFolderKey, RRF_RT_REG_SZ, nullptr, folder, &bytes) == ERROR_SUCCESS) {
        saveFolder = folder;
    }
    bytes = sizeof(value);
    autoSave = !saveFolder.empty() &&
               RegGetValueW(HKEY_CURRENT_USER, settingsKey, autoSaveKey, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS &&
               value != 0;
    WNDCLASSW type{};
    type.style = CS_DBLCLKS;
    type.hInstance = instance;
    type.lpfnWndProc = PreviewProc;
    type.lpszClassName = previewClass;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_CAPTURE));
    return RegisterClassW(&type) != 0;
}

void CloakPreview(BOOL cloak) {
    if (preview) DwmSetWindowAttribute(preview, DWMWA_CLOAK, &cloak, sizeof(cloak));
}

void SetPreviewCaptureExcluded(bool exclude) {
    if (!preview || captureExcluded == exclude || (exclude && !IsWindowVisible(preview))) return;
    captureExcluded = exclude;
    SetWindowDisplayAffinity(preview, exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    // Display affinity still leaves the DWM outline in screen captures.
    const DWMNCRENDERINGPOLICY frame = exclude ? DWMNCRP_DISABLED : DWMNCRP_USEWINDOWSTYLE;
    DwmSetWindowAttribute(preview, DWMWA_NCRENDERING_POLICY, &frame, sizeof(frame));
    if (!exclude) RedrawWindow(preview, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

bool PresentPreview(std::unique_ptr<Image> image, POINT anchor, HINSTANCE instance) {
    if (!preview) {
        const auto bounds = PreviewBounds(anchor);
        preview = CreateWindowExW(previewExStyle, previewClass, nullptr, previewStyle,
                                  bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                                  nullptr, nullptr, instance, nullptr);
        if (!preview) return false;
        // A Korean IME turns letter keys into VK_PROCESSKEY, so M/L/T never reach the window. Note editors keep the default IME.
        ImmAssociateContextEx(preview, nullptr, 0);
    }
    StashActive(preview);
    tabs.emplace_back();
    // Past ten, the oldest capture (leftmost tab) is dropped.
    if (tabs.size() > maxTabs) tabs.erase(tabs.begin());
    activeTab = static_cast<int>(tabs.size()) - 1;
    SwapActive();
    wheelNote = -1;
    wheel = 0;
    selected = -1;
    latest = std::move(image);
    SYSTEMTIME now{};
    GetLocalTime(&now);
    swprintf_s(capturedAt, L"%04d-%02d-%02d %02d:%02d:%02d", now.wYear, now.wMonth, now.wDay,
               now.wHour, now.wMinute, now.wSecond);
    SetTitle(preview);
    if (autoSave) {
        wchar_t name[48]{};
        swprintf_s(name, L"\\DevezCapture-%04d%02d%02d-%02d%02d%02d-%03d.png", now.wYear, now.wMonth, now.wDay,
                   now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
        autoSavePath = saveFolder + name;
    }
    CloakPreview(TRUE);
    SetPreviewCaptureExcluded(false);
    ShowWindow(preview, savedMaximized ? SW_SHOWMAXIMIZED : IsIconic(preview) ? SW_RESTORE : SW_SHOWNOACTIVATE);
    KeepPreviewReachable(preview);
    // Prepare and paint the complete frame while DWM keeps it off-screen.
    const auto* shrunk = FittedImage(preview);
    tabs[activeTab].thumb = MakeThumb(preview, shrunk ? *shrunk : *latest);
    PostMessageW(preview, previewPresented, 0, 0);
    RedrawWindow(preview, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    GdiFlush();
    DwmFlush();
    CloakPreview(FALSE);
    // 포그라운드 잠금으로 SetForegroundWindow가 무시되면 창이 뒤에 남으므로 Z순서를 강제로 올리고 입력을 잠시 연결한다.
    SetWindowPos(preview, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetWindowPos(preview, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    const auto foreground = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    const auto current = GetCurrentThreadId();
    const bool attached = foreground && foreground != current && AttachThreadInput(current, foreground, TRUE);
    SetForegroundWindow(preview);
    if (attached) AttachThreadInput(current, foreground, FALSE);
    return true;
}
