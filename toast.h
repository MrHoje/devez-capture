#pragma once

#include <windows.h>

bool RegisterToast(HINSTANCE instance);
// Card at the bottom-right of the primary work area, closing after a few seconds unless the mouse is on it.
// failed picks the warning icon over the check.
void ShowToast(const wchar_t* message, bool failed);
