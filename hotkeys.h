#pragma once

#include <windows.h>
#include <string>
#include <vector>

// Two hotkeys per capture mode, each in its own field: IDC_HOTKEY_FIRST + index.
inline constexpr int captureHotkeyCount = 8;

bool RegisterCaptureHotkeys(HWND host);
void UnregisterCaptureHotkeys(HWND host);
int CaptureModeForHotkey(WPARAM id);
std::wstring CaptureMenuLabel(int mode);
// Key names of a chord as HKM_GETHOTKEY gives it, modifiers first: {"Ctrl", "Shift", "F1"}. Empty for 0.
std::vector<std::wstring> ChordParts(WORD chord);
// Registers and saves chord for index (mode - 1, or mode + 3 for the second hotkey) at once; the error to show, or nullptr. 0 removes the hotkey.
const wchar_t* SetCaptureHotkey(int index, WORD chord);
// Puts chord in a settings hotkey field and applies it as if typed; 0 clears it.
void SetHotkeyField(HWND field, WORD chord);
// The settings dialog holding the IDC_HOTKEY_FIRST fields, or nullptr once it closes.
void UseHotkeyFields(HWND dialog);
