#pragma once

#include <windows.h>
#include <string>

bool RegisterCaptureHotkeys(HWND host);
void UnregisterCaptureHotkeys(HWND host);
int CaptureModeForHotkey(WPARAM id);
std::wstring CaptureMenuLabel(int mode);
void ShowHotkeySettings(HWND host, HINSTANCE instance);
