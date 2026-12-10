#pragma once

#include "capture.h"

#include <array>
#include <utility>

extern HWND preview;
inline constexpr UINT previewSaveMessage = WM_APP + 3;
bool RegisterPreview(HINSTANCE instance);
bool PresentPreview(std::unique_ptr<Image> image, POINT anchor, HINSTANCE instance);
void CloakPreview(BOOL cloak);
void SetPreviewCaptureExcluded(bool exclude);
// One color for boxes, stamps and text.
void ChooseAnnotationColor(HWND owner);
void SetAnnotationColor(COLORREF color);
COLORREF AnnotationColor();
// Modal help dialog listing every feature and the current capture hotkeys.
void ShowHelp(HWND owner);
// Defined in main.cpp: the tray menu at a screen point, and the prompt that installs a found update.
void ShowAppMenu(POINT screen);
void StartUpdate(HWND owner);
// Shows the title bar's update button once a newer release is found.
void SetUpdateAvailable(bool available);
bool AutoMaskEnabled();
void SetAutoMask(bool on);
// Saves each capture as a PNG into a chosen folder. Turning it on asks for the folder; cancelling leaves it off.
bool AutoSaveEnabled();
void SetAutoSave(HWND owner, bool on);
// Keys the preview's tools can be held with; they only act while the preview has focus, so letters are safe too.
inline constexpr std::array<std::pair<UINT, const wchar_t*>, 40> textKeys{{
    {VK_MENU, L"Alt"}, {VK_CONTROL, L"Ctrl"}, {VK_SHIFT, L"Shift"}, {VK_SPACE, L"Space"},
    {'A', L"A"}, {'B', L"B"}, {'C', L"C"}, {'D', L"D"}, {'E', L"E"}, {'F', L"F"}, {'G', L"G"}, {'H', L"H"},
    {'I', L"I"}, {'J', L"J"}, {'K', L"K"}, {'L', L"L"}, {'M', L"M"}, {'N', L"N"}, {'O', L"O"}, {'P', L"P"},
    {'Q', L"Q"}, {'R', L"R"}, {'S', L"S"}, {'T', L"T"}, {'U', L"U"}, {'V', L"V"}, {'W', L"W"}, {'X', L"X"},
    {'Y', L"Y"}, {'Z', L"Z"}, {'0', L"0"}, {'1', L"1"}, {'2', L"2"}, {'3', L"3"}, {'4', L"4"}, {'5', L"5"},
    {'6', L"6"}, {'7', L"7"}, {'8', L"8"}, {'9', L"9"}}};
// Virtual key from textKeys held with a left click to add a numbered stamp.
UINT TextKey();
void SetTextKey(UINT key);
// Virtual key held while drawing a box to leave it without a number.
UINT PlainBoxKey();
void SetPlainBoxKey(UINT key);
// Virtual key held while dragging to draw an arrow.
UINT ArrowKey();
void SetArrowKey(UINT key);
// Virtual key held while dragging to pixelate the area.
UINT MosaicKey();
void SetMosaicKey(UINT key);
// Virtual key held while dragging to draw a line with no head, for underlining.
UINT LineKey();
void SetLineKey(UINT key);
// A standalone key that toggles text extraction for the current capture.
inline constexpr bool IsOcrKey(UINT key) {
    return key == VK_SPACE || (key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9');
}
UINT OcrKey();
void SetOcrKey(UINT key);
int OcrBackdropPercent();
bool SetOcrBackdropPercent(int percent);
