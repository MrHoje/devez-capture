#pragma once

#include <windows.h>
#include <string>

// Records bounds (screen coordinates) to an MP4 in the temp folder, with a frame in color and a stop button with the
// elapsed time outside it. ended is posted to notify when the stop button is clicked or encoding fails.
bool StartRecording(RECT bounds, COLORREF color, HWND notify, UINT ended);
bool Recording();
// Ends the recording; the temp MP4 path, or empty when nothing usable was written.
std::wstring StopRecording();
// Moves the temp MP4 to a path the user picks, or deletes it when the dialog is cancelled.
HRESULT SaveVideoAs(HWND owner, const std::wstring& recorded);
// Moves the temp MP4 into the temp DevezCapture folder and puts it on the clipboard as a file to paste.
// video is updated to wherever the file ends up, so a failure can point to it.
bool CopyVideoToClipboard(HWND owner, std::wstring& video);
