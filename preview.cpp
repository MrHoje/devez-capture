#include "preview.h"
#include "drag_outline.h"
#include "geometry.h"
#include "ui_graphics.h"
#include "resource.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <commctrl.h>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <windowsx.h>

HWND preview;

namespace {
using geometry::ToCanvas;
using geometry::ToImage;
constexpr wchar_t previewClass[] = L"DevezCapture.Preview";
constexpr wchar_t previewTitle[] = L"Devez Capture · Ctrl+Z 실행 취소 · Ctrl+C 복사 · Ctrl+S 저장";
constexpr wchar_t editTitle[] = L"Devez Capture · 휠 글자 크기 · Enter 적용";
constexpr wchar_t settingsKey[] = L"Software\\Devez Capture";
constexpr DWORD previewStyle = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
constexpr DWORD previewExStyle = WS_EX_APPWINDOW;
constexpr COLORREF red = RGB(255, 0, 0);
constexpr UINT_PTR minimizeButton = 20;
constexpr UINT_PTR maximizeButton = 21;
constexpr UINT_PTR closeButton = 22;
constexpr UINT_PTR deleteButton = 30;
constexpr UINT_PTR resizeButton = 31;
constexpr UINT_PTR moveButton = 32;
constexpr UINT_PTR editButton = 33;
constexpr wchar_t strokeKey[] = L"BorderThickness";
constexpr wchar_t fontKey[] = L"TextSize";
constexpr wchar_t stampKey[] = L"StampSize";
constexpr UINT_PTR caretTimer = 1001;

enum class Tool { None, Box, Text, Stamp };

constexpr int WheelSize(bool text, int current, int steps) {
    return std::clamp(current + (text ? 2 : 1) * steps, text ? 8 : 1, text ? 200 : 40);
}

static_assert(WheelSize(false, 2, -2) == 1 && WheelSize(true, 24, 1) == 26);

struct Annotation {
    RECT bounds{};
    Tool tool = Tool::None;
    int size{};
    std::wstring text;
};

enum class Change { Add, Remove, Edit };
struct UndoEntry {
    Change change;
    int index;
    Annotation before;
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
DragOutline draftGuide;
std::vector<Annotation> annotations;
std::vector<UndoEntry> history;
Annotation draft;
int selected = -1;
int stroke = 2;
int fontSize = 24;
int stampSize = 40;
int nextStamp = 1;
int wheel = 0;
POINT dragStart;
bool paintDraft;
bool composing;
bool newText;
HWND editor;
HWND editorCaret;
bool caretLit;
RECT caretBounds;
RECT editorFrame;
int editorFontHeight;
Annotation editBefore;
HFONT editorFont;
HBRUSH editorBackground;
RECT savedBounds;
std::array<HWND, 3> captionButtons{};
std::array<HWND, 4> annotationButtons{};
int hovered = -1;
RECT hoverArea{};
struct Adjustment {
    int index = -1;
    bool resize{};
    POINT start{};
    Annotation value;
} adjustment;

void UpdateHover(POINT point);
void HideAnnotationButtons();
void BeginAdjustment(POINT point, bool resize);

void TrackLeave(HWND window) {
    TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, window, 0};
    TrackMouseEvent(&tracking);
}

void HoverAtCursor() {
    POINT cursor{};
    if (!GetCursorPos(&cursor)) return;
    const auto under = WindowFromPoint(cursor);
    if (under == preview || IsChild(preview, under)) {
        ScreenToClient(preview, &cursor);
        UpdateHover(cursor);
    } else HideAnnotationButtons();
}

int UiScale(HWND window, int pixels) {
    return geometry::UiPixels(pixels, GetDpiForWindow(window));
}

RECT CaptionRect(HWND window) {
    RECT client{};
    GetClientRect(window, &client);
    client.bottom = std::min<LONG>(client.bottom, UiScale(window, 32));
    return client;
}

LRESULT CALLBACK ControlProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    const auto id = static_cast<UINT_PTR>(GetDlgCtrlID(window));
    if (message == WM_LBUTTONDOWN && (id == moveButton || id == resizeButton)) {
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        MapWindowPoints(window, preview, &point, 1);
        BeginAdjustment(point, id == resizeButton);
        return 0;
    }
    if (message == WM_MOUSEMOVE) {
        TrackLeave(window);
        InvalidateRect(window, nullptr, FALSE);
    } else if (message == WM_MOUSELEAVE) {
        InvalidateRect(window, nullptr, FALSE);
        if (id >= deleteButton) HoverAtCursor();
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

HWND MakeControl(HWND owner, UINT_PTR id, const wchar_t* label) {
    const auto control = CreateWindowExW(0, L"BUTTON", label, WS_CHILD | BS_OWNERDRAW,
                                          0, 0, 1, 1, owner, reinterpret_cast<HMENU>(id), GetModuleHandleW(nullptr), nullptr);
    if (control) SetWindowSubclass(control, ControlProc, 1, 0);
    return control;
}

void PositionCaptionButtons(HWND window) {
    const auto top = CaptionRect(window);
    const int width = UiScale(window, 40);
    const int height = UiScale(window, 26);
    for (int i = 0; i < static_cast<int>(captionButtons.size()); ++i) {
        if (captionButtons[i]) SetWindowPos(captionButtons[i], nullptr, top.right - (3 - i) * width,
                                            (top.bottom - height) / 2, width, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    if (captionButtons[1]) SetWindowTextW(captionButtons[1], IsZoomed(window) ? L"이전 크기로" : L"최대화");
}

void PaintTitleBar(HDC dc, HWND window, RECT dirty) {
    RECT title = CaptionRect(window);
    RECT part{};
    if (!IntersectRect(&part, &title, &dirty)) return;
    SetDCBrushColor(dc, RGB(31, 31, 31));
    FillRect(dc, &part, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    title.left = UiScale(window, 12);
    title.right -= 3 * UiScale(window, 40) + UiScale(window, 8);
    if (IsRectEmpty(&title)) return;
    if (HFONT font = AppFont(UiScale(window, 13))) {
        const auto original = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(225, 225, 225));
        wchar_t text[180]{};
        GetWindowTextW(window, text, static_cast<int>(std::size(text)));
        DrawTextW(dc, text, -1, &title, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, original);
        DeleteObject(font);
    }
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

void RememberToolSize(Tool tool, int size) {
    auto& setting = tool == Tool::Stamp ? stampSize : tool == Tool::Text ? fontSize : stroke;
    if (tool == Tool::Stamp) size = std::clamp(size, 16, 160);
    if (setting == size) return;
    setting = size;
    const DWORD value = static_cast<DWORD>(size);
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, tool == Tool::Stamp ? stampKey : tool == Tool::Text ? fontKey : strokeKey,
                    REG_DWORD, &value, sizeof(value));
}

RECT Canvas(HWND window) {
    RECT client{};
    GetClientRect(window, &client);
    client.top = CaptionRect(window).bottom;
    return latest ? geometry::FitImage(ImageSize(*latest), client) : RECT{};
}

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
    if (HPEN pen = CreatePen(PS_INSIDEFRAME, thickness, red)) {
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
    if (IsRectEmpty(&box)) return;
    if (note.tool == Tool::Box) {
        DrawBox(dc, box, Scaled(note.size, canvas, source));
        return;
    }
    if (note.tool == Tool::Stamp) {
        DrawStamp(dc, box, note.text);
        return;
    }
    if (note.text.empty()) return;
    auto text = TextBounds(note, canvas, source);
    if (HFONT font = AnnotationFont(Scaled(note.size, canvas, source))) {
        const auto original = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, red);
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

bool CopyImage(HWND owner) {
    const auto annotated = annotations.empty() ? nullptr : ComposePreview();
    if (!annotations.empty() && !annotated) return false;
    const auto* image = annotated ? annotated.get() : latest.get();
    const auto size = ImageSize(*image);
    const size_t bytes = static_cast<size_t>(size.cx) * size.cy * 4;
    const auto header = image->info.bmiHeader;
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, sizeof(header) + bytes);
    if (!data) return false;
    auto* memory = static_cast<char*>(GlobalLock(data));
    if (!memory) {
        GlobalFree(data);
        return false;
    }
    std::memcpy(memory, &header, sizeof(header));
    std::memcpy(memory + sizeof(header), image->pixels, bytes);
    GlobalUnlock(data);

    bool copied = false;
    if (OpenClipboard(owner)) {
        copied = EmptyClipboard() && SetClipboardData(CF_DIB, data);
        CloseClipboard();
    }
    if (!copied) GlobalFree(data);
    return copied;
}

void DeleteNote(int index) {
    HideAnnotationButtons();
    history.push_back({Change::Remove, index, std::move(annotations[index])});
    annotations.erase(annotations.begin() + index);
    selected = -1;
    InvalidateRect(preview, nullptr, FALSE);
}

void UndoNote() {
    if (history.empty()) return;
    HideAnnotationButtons();
    auto entry = std::move(history.back());
    history.pop_back();
    const auto at = annotations.begin() + entry.index;
    switch (entry.change) {
    case Change::Add:
        if (at->tool == Tool::Stamp) --nextStamp;
        annotations.erase(at);
        break;
    case Change::Remove: annotations.insert(at, std::move(entry.before)); break;
    case Change::Edit: *at = std::move(entry.before); break;
    }
    selected = -1;
    InvalidateRect(preview, nullptr, FALSE);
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
            }
            note.text = std::move(text);
        }
    } else note = editBefore;
    if (newText && note.text.empty()) {
        annotations.erase(annotations.begin() + selected);
        selected = -1;
    }
    editor = nullptr;
    editorCaret = nullptr;
    composing = false;
    newText = false;
    wheel = 0;
    DestroyWindow(window);
    if (editorFont) DeleteObject(editorFont);
    editorFont = nullptr;
    editorFontHeight = 0;
    editBefore = {};
    if (editorBackground) DeleteObject(editorBackground);
    editorBackground = nullptr;
    SetWindowTextW(preview, previewTitle);
    InvalidateRect(preview, nullptr, FALSE);
}

void ReflowEditor();

void ShowEditorCaret(HWND window) {
    if (!editorCaret || GetFocus() != window) return;
    GUITHREADINFO info{};
    info.cbSize = sizeof(info);
    if (!GetGUIThreadInfo(GetCurrentThreadId(), &info) || info.hwndCaret != window) {
        ShowWindow(editorCaret, SW_HIDE);
        return;
    }
    if (info.flags & GUI_CARETBLINKING) HideCaret(window);
    if (!caretLit) {
        if (IsWindowVisible(editorCaret)) {
            ShowWindow(editorCaret, SW_HIDE);
            InvalidateRect(window, &caretBounds, TRUE);
        }
        return;
    }
    const int width = std::max(1, MulDiv(2, GetDpiForWindow(window), 96));
    RECT bounds = info.rcCaret;
    if (bounds.right - bounds.left > width * 2) bounds.left = bounds.right;
    bounds.right = bounds.left + width;
    if (!EqualRect(&caretBounds, &bounds) || !IsWindowVisible(editorCaret)) {
        const auto previous = caretBounds;
        SetWindowPos(editorCaret, nullptr, bounds.left, bounds.top, width, bounds.bottom - bounds.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        caretBounds = bounds;
        if (!IsRectEmpty(&previous) && !EqualRect(&previous, &bounds)) InvalidateRect(window, &previous, TRUE);
    }
}

void RepaintEditor(HWND window) {
    if (editorCaret) ShowWindow(editorCaret, SW_HIDE);
    if (HDC dc = GetDC(window)) {
        SendMessageW(window, WM_ERASEBKGND, reinterpret_cast<WPARAM>(dc), 0);
        ReleaseDC(window, dc);
    }
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    ShowEditorCaret(window);
}

LRESULT CALLBACK EditProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    if (message == WM_IME_STARTCOMPOSITION) composing = true;
    if (message == WM_IME_ENDCOMPOSITION) composing = false;
    if (message == WM_MOUSEWHEEL) return SendMessageW(preview, message, wParam, lParam);
    if (message == WM_MOUSEMOVE) {
        TrackLeave(window);
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        MapWindowPoints(window, preview, &point, 1);
        UpdateHover(point);
    } else if (message == WM_MOUSELEAVE) HoverAtCursor();
    if (message == WM_SETCURSOR) {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
    }
    if (message == WM_CTLCOLORSTATIC && reinterpret_cast<HWND>(lParam) == editorCaret) {
        const auto dc = reinterpret_cast<HDC>(wParam);
        SetDCBrushColor(dc, red);
        SetBkColor(dc, red);
        return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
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
        case 26: SendMessageW(window, EM_UNDO, 0, 0); return 0;
        }
    }
    if (message == WM_KEYDOWN && wParam == 'S' && GetKeyState(VK_CONTROL) < 0) {
        if ((lParam & 0x40000000) == 0) PostMessageW(preview, previewSaveMessage, 0, 0);
        return 0;
    }
    if (message == WM_KEYDOWN && !composing) {
        if ((wParam == VK_RETURN && GetKeyState(VK_SHIFT) >= 0) || wParam == VK_ESCAPE) {
            FinishEditor(wParam == VK_RETURN);
            return 0;
        }
    }
    const auto result = DefSubclassProc(window, message, wParam, lParam);
    if (window != editor) return result;
    switch (message) {
    case WM_SETFOCUS: {
        caretLit = true;
        const UINT interval = GetCaretBlinkTime();
        if (editorCaret && interval != 0 && interval != INFINITE) SetTimer(window, caretTimer, interval, nullptr);
        ShowEditorCaret(window);
        break;
    }
    case WM_KILLFOCUS:
        KillTimer(window, caretTimer);
        if (editorCaret) ShowWindow(editorCaret, SW_HIDE);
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
        ReflowEditor();
        [[fallthrough]];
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
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_MOUSEMOVE:
        ShowEditorCaret(window);
        break;
    }
    return result;
}

void PaintPreview(HDC dc, HWND window, RECT dirty);

void SetEditorBackground(RECT bounds) {
    HDC dc = GetDC(preview);
    HDC buffer = dc ? CreateCompatibleDC(dc) : nullptr;
    HBITMAP bitmap = buffer ? CreateCompatibleBitmap(dc, bounds.right - bounds.left, bounds.bottom - bounds.top) : nullptr;
    const auto original = bitmap ? SelectObject(buffer, bitmap) : nullptr;
    HBRUSH brush = nullptr;
    if (original) {
        SetViewportOrgEx(buffer, -bounds.left, -bounds.top, nullptr);
        PaintPreview(buffer, preview, bounds);
        SelectObject(buffer, original);
        brush = CreatePatternBrush(bitmap);
    }
    if (bitmap) DeleteObject(bitmap);
    if (buffer) DeleteDC(buffer);
    if (dc) ReleaseDC(preview, dc);
    if (editorBackground) DeleteObject(editorBackground);
    editorBackground = brush;
}

void PositionEditor(bool repaintBackground = false) {
    if (!editor) return;
    const auto canvas = Canvas(preview);
    if (IsRectEmpty(&canvas)) return;
    const auto size = ImageSize(*latest);
    const auto& note = annotations[selected];
    const auto bounds = TextBounds(note, canvas, size);
    const bool moved = !EqualRect(&editorFrame, &bounds);
    if (moved || repaintBackground) SetEditorBackground(bounds);
    const int height = Scaled(note.size, canvas, size);
    if (height != editorFontHeight) {
        if (HFONT font = AnnotationFont(height)) {
            SendMessageW(editor, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            if (editorFont) DeleteObject(editorFont);
            editorFont = font;
            editorFontHeight = height;
        }
    }
    if (moved) {
        SetWindowPos(editor, nullptr, bounds.left, bounds.top, std::max(1L, bounds.right - bounds.left),
                     std::max(1L, bounds.bottom - bounds.top), SWP_NOZORDER | SWP_NOACTIVATE);
        editorFrame = bounds;
    }
}

void ReflowEditor() {
    if (!editor) return;
    auto& note = annotations[selected];
    const RECT before = editBefore.bounds;
    const auto fitted = FitText({before.left, before.top}, EditorText(editor), note.size, ImageSize(*latest),
                                {before.right - before.left, before.bottom - before.top});
    if (!EqualRect(&fitted, &note.bounds)) {
        note.bounds = fitted;
        InvalidateRect(preview, nullptr, FALSE);
    }
    PositionEditor();
}

bool OpenEditor(bool adding = false) {
    if (editor || selected < 0 || annotations[selected].tool != Tool::Text) return false;
    HideAnnotationButtons();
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
    editorCaret = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | SS_LEFT,
                                    0, 0, 1, 1, edit, nullptr, GetModuleHandleW(nullptr), nullptr);
    caretBounds = {};
    editorFrame = {};
    newText = adding;
    wheel = 0;
    SendMessageW(edit, EM_SETLIMITTEXT, 4096, 0);
    SendMessageW(edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
    PositionEditor();
    ShowWindow(edit, SW_SHOW);
    SetFocus(edit);
    const int caret = GetWindowTextLengthW(edit);
    SendMessageW(edit, EM_SETSEL, caret, caret);
    SetWindowTextW(preview, editTitle);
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
    const RECT controls{std::max(bounds.left, bounds.right - 3 * UiScale(window, 40)), bounds.top,
                        bounds.right, bounds.top + UiScale(window, 32)};
    const auto work = MonitorWorkArea(MonitorFromRect(&controls, MONITOR_DEFAULTTONEAREST));
    RECT visible{};
    if (IntersectRect(&visible, &controls, &work) && EqualRect(&visible, &controls)) return;
    const auto fitted = geometry::FitWorkArea(bounds, work);
    if (!EqualRect(&bounds, &fitted)) {
        SetWindowPos(window, nullptr, fitted.left, fitted.top, fitted.right - fitted.left, fitted.bottom - fitted.top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
    }
}

void UpdateDraft(POINT point, RECT canvas) {
    draft.bounds = {
        std::clamp(std::min(dragStart.x, point.x), canvas.left, canvas.right),
        std::clamp(std::min(dragStart.y, point.y), canvas.top, canvas.bottom),
        std::clamp(std::max(dragStart.x, point.x), canvas.left, canvas.right),
        std::clamp(std::max(dragStart.y, point.y), canvas.top, canvas.bottom),
    };
}

void MoveDraftGuide(HWND window, RECT canvas) {
    if (paintDraft) return;
    const bool box = draft.tool == Tool::Box;
    const LONG thickness = box ? Scaled(draft.size, canvas, ImageSize(*latest)) : 1;
    paintDraft = !draftGuide.Move(window, draft.bounds, thickness, box ? DragGuide::Box : DragGuide::Text);
}

int HitNote(POINT point, Tool tool = Tool::None) {
    for (int i = static_cast<int>(annotations.size()) - 1; i >= 0; --i) {
        const auto& note = annotations[i];
        if ((tool == Tool::None || note.tool == tool) && PtInRect(&note.bounds, point)) return i;
    }
    return -1;
}

void HideAnnotationButtons() {
    for (const auto button : annotationButtons) if (button) ShowWindow(button, SW_HIDE);
    hovered = -1;
    hoverArea = {};
}

void PositionAnnotationButtons() {
    const auto canvas = Canvas(preview);
    if (hovered < 0 || IsRectEmpty(&canvas)) return;
    const auto& note = annotations[hovered];
    const auto box = ToCanvas(note.bounds, canvas, ImageSize(*latest));
    auto area = CaptionRect(preview);
    const LONG title = area.bottom;
    GetClientRect(preview, &area);
    area.top = title;
    const int size = UiScale(preview, 16);
    if (area.right < 2 * size || area.bottom - area.top < 2 * size) return;
    const LONG left = std::clamp(box.left - size / 2, 0L, area.right - size * 2);
    const LONG right = std::clamp(box.right - size / 2, left + size, area.right - size);
    const LONG top = std::clamp(box.top - size / 2, area.top, area.bottom - size * 2);
    const LONG bottom = std::clamp(box.bottom - size / 2, top + size, area.bottom - size);
    const std::array<POINT, 4> points{{{right, top}, {right, bottom}, {left, bottom}, {left, top}}};
    for (size_t i = 0; i < annotationButtons.size(); ++i) {
        const auto button = annotationButtons[i];
        if (!button) continue;
        if (i == 3 && note.tool != Tool::Text) {
            ShowWindow(button, SW_HIDE);
            continue;
        }
        if (HRGN circle = CreateEllipticRgn(0, 0, size, size)) {
            if (!SetWindowRgn(button, circle, FALSE)) DeleteObject(circle);
        }
        SetWindowPos(button, HWND_TOP, points[i].x, points[i].y, size, size, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(button, nullptr, FALSE);
    }
    hoverArea = {left, top, right + size, bottom + size};
}

void UpdateHover(POINT point) {
    if (!preview || draft.tool != Tool::None || adjustment.index >= 0) return;
    const auto canvas = Canvas(preview);
    int index = PtInRect(&canvas, point) ? HitNote(geometry::ImagePixelAt(point, canvas, ImageSize(*latest))) : -1;
    if (editor && index == selected) index = -1;
    if (index == hovered || (hovered >= 0 && index < hovered && PtInRect(&hoverArea, point))) return;
    HideAnnotationButtons();
    if (index >= 0) {
        hovered = index;
        PositionAnnotationButtons();
    }
}

int CommitHoveredEdit() {
    int index = hovered;
    const int edited = selected;
    const auto count = annotations.size();
    FinishEditor(true);
    if (annotations.size() < count && index == edited) return -1;
    if (annotations.size() < count && index > edited) --index;
    return index;
}

void BeginAdjustment(POINT point, bool resize) {
    const int index = CommitHoveredEdit();
    const auto canvas = Canvas(preview);
    if (index < 0 || IsRectEmpty(&canvas)) return;
    adjustment = {index, resize, ToImage(point, canvas, ImageSize(*latest)), annotations[index]};
    HideAnnotationButtons();
    SetFocus(preview);
    SetCapture(preview);
}

void UpdateAdjustment(POINT point) {
    const auto canvas = Canvas(preview);
    if (IsRectEmpty(&canvas)) return;
    const auto source = ImageSize(*latest);
    const auto position = ToImage(point, canvas, source);
    const LONG dx = position.x - adjustment.start.x;
    const LONG dy = position.y - adjustment.start.y;
    const auto& before = annotations[adjustment.index];
    RECT bounds = before.bounds;
    int size = before.size;
    if (!adjustment.resize) {
        OffsetRect(&bounds, std::clamp(dx, -bounds.left, source.cx - bounds.right),
                   std::clamp(dy, -bounds.top, source.cy - bounds.bottom));
    } else if (before.tool == Tool::Text) {
        const float horizontal = float(dx) / (bounds.right - bounds.left);
        const float vertical = float(dy) / (bounds.bottom - bounds.top);
        const float change = std::abs(horizontal) >= std::abs(vertical) ? horizontal : vertical;
        size = std::clamp(static_cast<int>(std::lround(size * (1 + change))), 8, 200);
        bounds = FitText({bounds.left, bounds.top}, before.text, size, source);
    } else if (before.tool == Tool::Stamp) {
        const LONG room = std::min(source.cx - bounds.left, source.cy - bounds.top);
        const LONG delta = std::abs(dx) >= std::abs(dy) ? dx : dy;
        const LONG diameter = std::clamp<LONG>(bounds.right - bounds.left + delta, std::min(16L, room), std::min(160L, room));
        size = static_cast<int>(diameter);
        bounds.right = bounds.left + diameter;
        bounds.bottom = bounds.top + diameter;
    } else {
        bounds.right = std::clamp(bounds.right + dx, bounds.left + 1, source.cx);
        bounds.bottom = std::clamp(bounds.bottom + dy, bounds.top + 1, source.cy);
    }
    if (!EqualRect(&bounds, &adjustment.value.bounds) || size != adjustment.value.size) {
        adjustment.value.bounds = bounds;
        adjustment.value.size = size;
        draftGuide.Move(preview, ToCanvas(bounds, canvas, source), 1, DragGuide::Text);
    }
}

void FinishAdjustment(bool keep) {
    const int index = std::exchange(adjustment.index, -1);
    if (index < 0) return;
    if (keep) {
        auto& note = annotations[index];
        if (!EqualRect(&note.bounds, &adjustment.value.bounds) || note.size != adjustment.value.size) {
            if (note.size != adjustment.value.size) RememberToolSize(note.tool, adjustment.value.size);
            history.push_back({Change::Edit, index, std::move(note)});
            note = std::move(adjustment.value);
            selected = index;
            InvalidateRect(preview, nullptr, FALSE);
            UpdateWindow(preview);
        }
    }
    adjustment.value = {};
    draftGuide.Clear();
    if (GetCapture() == preview) ReleaseCapture();
}

void PaintPreview(HDC dc, HWND window, RECT dirty) {
    FillRect(dc, &dirty, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
    PaintTitleBar(dc, window, dirty);
    const auto canvas = Canvas(window);
    if (IsRectEmpty(&canvas)) return;
    const auto size = ImageSize(*latest);
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, canvas.left, canvas.top, canvas.right - canvas.left, canvas.bottom - canvas.top,
                  0, 0, size.cx, size.cy, latest->pixels, &latest->info, DIB_RGB_COLORS, SRCCOPY);
    for (size_t i = 0; i < annotations.size(); ++i) {
        if (!editor || i != static_cast<size_t>(selected)) DrawAnnotation(dc, annotations[i], canvas, size);
    }
    if (editor) {
        const auto bounds = ToCanvas(annotations[selected].bounds, canvas, size);
        if (!IsRectEmpty(&bounds)) DrawFocusRect(dc, &bounds);
    }
}

void DrawDraft(HDC dc, HWND window) {
    if (!paintDraft || IsRectEmpty(&draft.bounds)) return;
    if (draft.tool == Tool::Box) DrawBox(dc, draft.bounds, Scaled(draft.size, Canvas(window), ImageSize(*latest)));
    if (draft.tool == Tool::Text) DrawFocusRect(dc, &draft.bounds);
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
        BitBlt(dc, dirty.left, dirty.top, width, height, buffer.dc, dirty.left, dirty.top, SRCCOPY);
    } else {
        PaintPreview(dc, window, dirty);
        DrawDraft(dc, window);
    }
}

void LayoutPreview(HWND window) {
    PositionCaptionButtons(window);
    if (adjustment.index >= 0) FinishAdjustment(false);
    else draftGuide.Clear();
    HideAnnotationButtons();
    PositionEditor(true);
    InvalidateRect(window, nullptr, FALSE);
}

LRESULT CALLBACK PreviewProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE:
        captionButtons = {MakeControl(window, minimizeButton, L"최소화"),
                          MakeControl(window, maximizeButton, L"최대화"),
                          MakeControl(window, closeButton, L"닫기")};
        annotationButtons = {MakeControl(window, deleteButton, L"주석 삭제"), MakeControl(window, resizeButton, L"주석 크기 변경"),
                             MakeControl(window, moveButton, L"주석 이동"), MakeControl(window, editButton, L"텍스트 수정")};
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
    case WM_NCACTIVATE:
        return DefWindowProcW(window, message, wParam, -1);
    case WM_GETMINMAXINFO: {
        DefWindowProcW(window, message, wParam, lParam);
        auto& limits = *reinterpret_cast<MINMAXINFO*>(lParam);
        limits.ptMinTrackSize.x = std::max<LONG>(limits.ptMinTrackSize.x, UiScale(window, 230));
        limits.ptMinTrackSize.y = std::max<LONG>(limits.ptMinTrackSize.y, UiScale(window, 120));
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
        if (point.y < CaptionRect(window).bottom && point.x < client.right - 3 * UiScale(window, 40)) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_SETTEXT: {
        const auto result = DefWindowProcW(window, message, wParam, lParam);
        const auto title = CaptionRect(window);
        InvalidateRect(window, &title, FALSE);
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
                          IsZoomed(window) ? ControlIcon::Restore : ControlIcon::Maximize;
        if (item.CtlID >= deleteButton && item.CtlID <= editButton) {
            constexpr std::array icons{ControlIcon::Delete, ControlIcon::Resize, ControlIcon::Move, ControlIcon::Edit};
            icon = icons[item.CtlID - deleteButton];
        }
        DrawControlIcon(item.hDC, item.rcItem, icon, hot, (item.itemState & ODS_SELECTED) != 0, GetDpiForWindow(window));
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
            case closeButton: DestroyWindow(window); return 0;
            case deleteButton:
                if (const int index = CommitHoveredEdit(); index >= 0) DeleteNote(index);
                SetFocus(window);
                return 0;
            case editButton:
                selected = CommitHoveredEdit();
                OpenEditor();
                return 0;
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
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        if (draft.tool != Tool::None || adjustment.index >= 0) return 0;
        HideAnnotationButtons();
        FinishEditor(true);
        const auto canvas = Canvas(window);
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (PtInRect(&canvas, point)) {
            dragStart = point;
            const bool box = message == WM_LBUTTONDOWN;
            draft = {{}, box ? Tool::Box : Tool::Text, box ? stroke : fontSize, {}};
            paintDraft = false;
            wheel = 0;
            SetCapture(window);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (adjustment.index >= 0) {
            UpdateAdjustment({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        } else if (draft.tool != Tool::None) {
            const auto canvas = Canvas(window);
            const auto previous = draft.bounds;
            UpdateDraft({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}, canvas);
            if (!EqualRect(&previous, &draft.bounds)) {
                MoveDraftGuide(window, canvas);
                if (paintDraft) {
                    RECT dirty{};
                    UnionRect(&dirty, &previous, &draft.bounds);
                    InvalidateRect(window, &dirty, FALSE);
                }
            }
        } else {
            TrackLeave(window);
            UpdateHover({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        }
        return 0;
    case WM_MOUSELEAVE:
        HoverAtCursor();
        return 0;
    case WM_LBUTTONUP:
    case WM_RBUTTONUP: {
        const auto tool = message == WM_LBUTTONUP ? Tool::Box : Tool::Text;
        if (adjustment.index >= 0 && tool == Tool::Box) {
            UpdateAdjustment({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            FinishAdjustment(true);
            HoverAtCursor();
            return 0;
        }
        if (draft.tool == tool) {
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
            const auto dpi = GetDpiForWindow(window);
            const bool valid = !IsRectEmpty(&bounds) &&
                (bounds.right - bounds.left >= GetSystemMetricsForDpi(SM_CXDRAG, dpi) ||
                 bounds.bottom - bounds.top >= GetSystemMetricsForDpi(SM_CYDRAG, dpi));
            note.bounds = {};
            if (valid) {
                const auto start = ToImage({bounds.left, bounds.top}, canvas, source);
                const auto end = ToImage({bounds.right, bounds.bottom}, canvas, source);
                const LONG x = std::min(start.x, source.cx - 1);
                const LONG y = std::min(start.y, source.cy - 1);
                note.bounds = {x, y, std::max(x + 1, end.x), std::max(y + 1, end.y)};
            }
            selected = !valid && tool == Tool::Text ? HitNote(anchor, Tool::Text) : -1;
            if (!valid && tool == Tool::Text && selected < 0) {
                note.bounds = FitText(anchor, {}, note.size, source, {160, 0});
            }
            if (!valid && tool == Tool::Box && selected < 0) {
                note = {StampBounds(anchor, source, stampSize), Tool::Stamp, stampSize, std::to_wstring(nextStamp++)};
            }
            const bool adding = !IsRectEmpty(&note.bounds);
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
                history.push_back({Change::Add, selected, {}});
            }
            InvalidateRect(window, nullptr, FALSE);
            UpdateWindow(window);
            draftGuide.Clear();
            if (tool == Tool::Box) UpdateHover({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK:
        return 0;
    case WM_CAPTURECHANGED:
        if (adjustment.index >= 0) FinishAdjustment(false);
        if (draft.tool != Tool::None) {
            draft = {};
            draftGuide.Clear();
            InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSEWHEEL: {
        if (adjustment.index >= 0) return 0;
        wheel += GET_WHEEL_DELTA_WPARAM(wParam);
        const int steps = wheel / WHEEL_DELTA;
        wheel %= WHEEL_DELTA;
        if (!steps) return 0;
        const int index = !editor && hovered >= 0 ? hovered : selected;
        auto* note = draft.tool != Tool::None ? &draft : (index >= 0 ? &annotations[index] : nullptr);
        const bool text = note && note->tool == Tool::Text;
        const bool stamp = note && note->tool == Tool::Stamp;
        const int setting = stamp ? stampSize : (text ? fontSize : stroke);
        const int current = note ? note->size : setting;
        const int size = stamp ? std::clamp(current + 4 * steps, 16, 160) : WheelSize(text, current, steps);
        if (note) {
            note->size = size;
            if (stamp) {
                const auto& old = note->bounds;
                const POINT center{old.left + (old.right - old.left) / 2, old.top + (old.bottom - old.top) / 2};
                note->bounds = StampBounds(center, ImageSize(*latest), size);
            } else if (text && !editor && draft.tool == Tool::None) {
                note->bounds = FitText({note->bounds.left, note->bounds.top}, note->text, size, ImageSize(*latest));
            }
        }
        RememberToolSize(note ? note->tool : Tool::Box, size);
        if (draft.tool == Tool::Box) MoveDraftGuide(window, Canvas(window));
        if (draft.tool == Tool::None || paintDraft) {
            ReflowEditor();
            PositionAnnotationButtons();
            InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        const auto dc = reinterpret_cast<HDC>(wParam);
        SetTextColor(dc, red);
        SetBkMode(dc, TRANSPARENT);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        return editorBackground ? reinterpret_cast<LRESULT>(editorBackground) :
                                  reinterpret_cast<LRESULT>(GetStockObject(HOLLOW_BRUSH));
    }
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            if (adjustment.index >= 0) FinishAdjustment(false);
            else DestroyWindow(window);
            return 0;
        }
        if (wParam == VK_RETURN) {
            OpenEditor();
            return 0;
        }
        if (GetKeyState(VK_CONTROL) >= 0) break;
        if (wParam == 'S') {
            if ((lParam & 0x40000000) == 0) PostMessageW(window, previewSaveMessage, 0, 0);
            return 0;
        }
        if (wParam == 'Z') {
            if (adjustment.index >= 0) FinishAdjustment(false);
            FinishEditor(true);
            UndoNote();
            return 0;
        }
        if (wParam == 'C' && latest) {
            FinishEditor(true);
            if (CopyImage(window)) {
                DestroyWindow(window);
                NotifyPreviewCopied();
            } else SetWindowTextW(window, L"Devez Capture · 복사 실패");
            return 0;
        }
        break;
    case previewSaveMessage: {
        if (!latest || !IsWindowEnabled(window)) return 0;
        const HWND editing = editor;
        const auto snapshot = ComposePreview();
        const HRESULT result = snapshot ? SavePngAs(window, *snapshot) : E_OUTOFMEMORY;
        if (window == preview && result != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
            SetWindowTextW(window, SUCCEEDED(result) ? L"Devez Capture · PNG 저장됨" : L"Devez Capture · PNG 저장 실패");
        }
        if (editing && editing == editor && GetForegroundWindow() == window) SetFocus(editing);
        return 0;
    }
    case WM_SIZE:
        LayoutPreview(window);
        return 0;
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
            HideAnnotationButtons();
            if (adjustment.index >= 0) FinishAdjustment(false);
            if (draft.tool != Tool::None) {
                draftGuide.Clear();
                draft = {};
                if (GetCapture() == window) ReleaseCapture();
            }
        }
        break;
    case WM_DESTROY:
        RememberBounds(window);
        FinishEditor(false);
        FinishAdjustment(false);
        HideAnnotationButtons();
        preview = nullptr;
        latest.reset();
        annotations.clear();
        history.clear();
        selected = -1;
        draft = {};
        draftGuide.Clear();
        captionButtons = {};
        annotationButtons = {};
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}
}

bool RegisterPreview(HINSTANCE instance) {
    DWORD bytes = sizeof(savedBounds);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, L"PreviewBounds", RRF_RT_REG_BINARY,
                     nullptr, &savedBounds, &bytes) != ERROR_SUCCESS || bytes != sizeof(savedBounds)) savedBounds = {};
    DWORD value{};
    bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, strokeKey, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS &&
        value >= 1 && value <= 40) stroke = static_cast<int>(value);
    bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, fontKey, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS &&
        value >= 8 && value <= 200) fontSize = static_cast<int>(value);
    bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, stampKey, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS &&
        value >= 16 && value <= 160) stampSize = static_cast<int>(value);
    WNDCLASSW type{};
    type.style = CS_DBLCLKS;
    type.hInstance = instance;
    type.lpfnWndProc = PreviewProc;
    type.lpszClassName = previewClass;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_CAPTURE));
    return RegisterClassW(&type) != 0;
}

bool PresentPreview(std::unique_ptr<Image> image, POINT anchor, HINSTANCE instance) {
    if (!preview) {
        const auto bounds = PreviewBounds(anchor);
        preview = CreateWindowExW(previewExStyle, previewClass, previewTitle, previewStyle,
                                  bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                                  nullptr, nullptr, instance, nullptr);
        if (!preview) return false;
    }
    FinishEditor(false);
    FinishAdjustment(false);
    HideAnnotationButtons();
    annotations.clear();
    history.clear();
    nextStamp = 1;
    selected = -1;
    draft = {};
    draftGuide.Clear();
    if (GetCapture() == preview) ReleaseCapture();
    latest = std::move(image);
    SetWindowTextW(preview, previewTitle);
    ShowWindow(preview, IsIconic(preview) ? SW_RESTORE : SW_SHOW);
    KeepPreviewReachable(preview);
    SetForegroundWindow(preview);
    RedrawWindow(preview, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    return true;
}
