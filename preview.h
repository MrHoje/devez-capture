#pragma once

#include "capture.h"

#include <array>
#include <utility>

extern HWND preview;
inline constexpr UINT previewSaveMessage = WM_APP + 3;
bool RegisterPreview(HINSTANCE instance);
bool PresentPreview(std::unique_ptr<Image> image, POINT anchor, HINSTANCE instance);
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
inline constexpr std::array<std::pair<UINT, const wchar_t*>, 3> textKeys{
    {{VK_MENU, L"Alt"}, {VK_CONTROL, L"Ctrl"}, {VK_SHIFT, L"Shift"}}};
// Virtual key (VK_MENU, VK_CONTROL or VK_SHIFT) held with a left click or drag to add text.
UINT TextKey();
void SetTextKey(UINT key);
// Virtual key held while drawing a box to leave it without a number.
UINT PlainBoxKey();
void SetPlainBoxKey(UINT key);
// Virtual key held while dragging to draw an arrow.
UINT ArrowKey();
void SetArrowKey(UINT key);
