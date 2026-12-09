#include "hotkeys.h"
#include "resource.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <commctrl.h>
#include <thread>
#include <utility>

// HKM_SETHOTKEY raises no EN_CHANGE, so the settings dialog is told here and applies the chord like a typed one.
void SetHotkeyField(HWND field, WORD chord) {
    SendMessageW(field, HKM_SETHOTKEY, chord, 0);
    SendMessageW(GetParent(field), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(field), EN_CHANGE), reinterpret_cast<LPARAM>(field));
}

namespace {
constexpr wchar_t settingsKey[] = L"Software\\Devez Capture";
constexpr wchar_t hotkeyKey[] = L"CaptureHotkeys";
constexpr BYTE modifierMask = HOTKEYF_CONTROL | HOTKEYF_SHIFT | HOTKEYF_ALT;
constexpr auto titles = std::array{L"전체 화면 캡처", L"영역 캡처", L"창 캡처", L"영역 녹화"};
using Chords = std::array<WORD, captureHotkeyCount>;  // capture i has chords i and i + titles.size()
static_assert(captureHotkeyCount == 2 * static_cast<int>(titles.size()));
constexpr DWORD oldChordsBytes = 3 * sizeof(WORD);  // saved before recording had a hotkey
constexpr DWORD singleChordsBytes = static_cast<DWORD>(titles.size() * sizeof(WORD));  // saved before each capture had two
Chords chords{MAKEWORD(VK_F1, HOTKEYF_CONTROL | HOTKEYF_SHIFT),
              MAKEWORD(VK_F2, HOTKEYF_CONTROL | HOTKEYF_SHIFT),
              MAKEWORD(VK_F3, HOTKEYF_CONTROL | HOTKEYF_SHIFT),
              MAKEWORD(VK_F4, HOTKEYF_CONTROL | HOTKEYF_SHIFT)};
std::array<bool, captureHotkeyCount> registered{};
HWND settings;
HWND hotkeyHost;  // owns the hotkeys
std::atomic<BYTE> appsChords;  // bit m set: the Menu key with HOTKEYF modifiers m is one of ours
bool appsHeld;  // the Menu key press now held went to us, and so does its release
HANDLE appsStop;  // set to end appsThread
std::thread appsThread;

// The Menu key is the one key allowed alone: it has no use of its own while typing.
constexpr bool ValidChord(WORD chord) {
    const BYTE key = LOBYTE(chord);
    const BYTE modifiers = HIBYTE(chord);
    if (!key || (!modifiers && key != VK_APPS) || (modifiers & ~modifierMask) || key == VK_F12 || key == VK_PACKET ||
        key == VK_SHIFT || key == VK_CONTROL || key == VK_MENU || key == VK_LWIN || key == VK_RWIN) return false;
    return modifiers != HOTKEYF_CONTROL ||
           (key != 'A' && key != 'C' && key != 'V' && key != 'X' && key != 'Y' && key != 'Z');
}

// 0 means the field was left empty: that capture has no hotkey, and empty fields never clash.
constexpr bool ValidChords(const Chords& values) {
    for (size_t i = 0; i < values.size(); ++i) {
        if (!values[i]) continue;
        if (!ValidChord(values[i])) return false;
        for (size_t j = i + 1; j < values.size(); ++j) if (values[i] == values[j]) return false;
    }
    return true;
}

static_assert(ValidChord(MAKEWORD('C', HOTKEYF_CONTROL | HOTKEYF_SHIFT)) &&
              !ValidChord(MAKEWORD('C', HOTKEYF_CONTROL)) && !ValidChord(MAKEWORD(VK_F12, HOTKEYF_ALT)) &&
              ValidChord(MAKEWORD(VK_APPS, 0)) && !ValidChord(MAKEWORD('C', 0)));
static_assert(ValidChords({0, 0, MAKEWORD(VK_F1, HOTKEYF_ALT)}) &&
              !ValidChords({0, MAKEWORD(VK_F1, HOTKEYF_ALT), MAKEWORD(VK_F1, HOTKEYF_ALT)}) &&
              !ValidChords({MAKEWORD(VK_APPS, 0), 0, 0, 0, MAKEWORD(VK_APPS, 0)}));

bool RegisterChord(HWND host, WORD chord) {
    const auto modifiers = HIBYTE(chord);
    UINT flags = MOD_NOREPEAT;
    if (modifiers & HOTKEYF_CONTROL) flags |= MOD_CONTROL;
    if (modifiers & HOTKEYF_SHIFT) flags |= MOD_SHIFT;
    if (modifiers & HOTKEYF_ALT) flags |= MOD_ALT;
    return RegisterHotKey(host, chord, flags, LOBYTE(chord)) != FALSE;
}

// A hotkey takes only the press, and the Menu key opens the context menu on its release, so both stop here.
LRESULT CALLBACK SwallowAppsKey(int code, WPARAM wParam, LPARAM lParam) {
    const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
    if (code == HC_ACTION && key->vkCode == VK_APPS) {
        if (key->flags & LLKHF_UP) {
            if (std::exchange(appsHeld, false)) return 1;
        } else {
            BYTE modifiers = 0;
            if (GetAsyncKeyState(VK_CONTROL) < 0) modifiers |= HOTKEYF_CONTROL;
            if (GetAsyncKeyState(VK_SHIFT) < 0) modifiers |= HOTKEYF_SHIFT;
            if (GetAsyncKeyState(VK_MENU) < 0) modifiers |= HOTKEYF_ALT;
            if (!appsHeld && (appsChords & (1 << modifiers))) {
                appsHeld = true;
                PostMessageW(hotkeyHost, WM_HOTKEY, MAKEWORD(VK_APPS, modifiers), 0);
            }
            if (appsHeld) return 1;  // auto-repeat of the press already taken
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

// The keyboard hook runs, on its own thread like HoldClicks, only while a Menu key chord is registered.
void WatchAppsKey() {
    BYTE mask = 0;
    for (size_t i = 0; i < chords.size(); ++i) {
        if (registered[i] && LOBYTE(chords[i]) == VK_APPS) mask |= 1 << HIBYTE(chords[i]);
    }
    appsChords = mask;
    if (mask && !appsStop && (appsStop = CreateEventW(nullptr, TRUE, FALSE, nullptr))) {
        try {
            appsThread = std::thread([stop = appsStop] {
                appsHeld = false;
                HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, SwallowAppsKey, GetModuleHandleW(nullptr), 0);
                while (hook && MsgWaitForMultipleObjects(1, &stop, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
                    for (MSG message{}; PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE);) {}
                }
                if (hook) UnhookWindowsHookEx(hook);
            });
        } catch (...) {
            CloseHandle(std::exchange(appsStop, nullptr));
        }
    } else if (!mask && appsStop) {
        SetEvent(appsStop);
        if (appsThread.joinable()) appsThread.join();
        CloseHandle(std::exchange(appsStop, nullptr));
    }
}

const wchar_t* ApplyChords(HWND host, const Chords& next) {
    if (!ValidChords(next)) return L"서로 다른 조합을 입력하세요. Ctrl+C 같은 편집 단축키는 사용할 수 없습니다.";
    std::array<bool, captureHotkeyCount> added{};
    const wchar_t* error = nullptr;
    for (size_t i = 0; i < next.size(); ++i) {
        if (!next[i]) continue;
        bool alreadyRegistered = false;
        for (size_t j = 0; j < chords.size(); ++j) alreadyRegistered |= registered[j] && chords[j] == next[i];
        if (!alreadyRegistered && !(added[i] = RegisterChord(host, next[i]))) {
            error = L"이미 사용 중이거나 등록할 수 없는 단축키가 있습니다.";
            break;
        }
    }
    if (!error && RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, hotkeyKey, REG_BINARY,
                                  next.data(), sizeof(next)) != ERROR_SUCCESS) {
        error = L"단축키 설정을 저장할 수 없습니다.";
    }
    if (error) {
        for (size_t i = 0; i < next.size(); ++i) if (added[i]) UnregisterHotKey(host, next[i]);
        return error;
    }

    for (size_t i = 0; i < chords.size(); ++i) {
        if (registered[i] && std::find(next.begin(), next.end(), chords[i]) == next.end()) {
            UnregisterHotKey(host, chords[i]);
        }
    }
    chords = next;
    for (size_t i = 0; i < chords.size(); ++i) registered[i] = chords[i] != 0;
    WatchAppsKey();
    return nullptr;
}

// Windows sends Print Screen only as a key-up, and the hotkey control ignores the Menu key, so both are recorded here.
LRESULT CALLBACK HotkeyFieldProc(HWND field, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    const bool up = message == WM_KEYUP || message == WM_SYSKEYUP, down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
    if ((up && wParam == VK_SNAPSHOT) || (down && wParam == VK_APPS)) {
        BYTE modifiers = 0;
        if (GetKeyState(VK_CONTROL) < 0) modifiers |= HOTKEYF_CONTROL;
        if (GetKeyState(VK_SHIFT) < 0) modifiers |= HOTKEYF_SHIFT;
        if (GetKeyState(VK_MENU) < 0) modifiers |= HOTKEYF_ALT;
        SetHotkeyField(field, MAKEWORD(static_cast<BYTE>(wParam), modifiers));
        return 0;
    }
    if (up && wParam == VK_APPS) return 0;  // its release would open the context menu
    return DefSubclassProc(field, message, wParam, lParam);
}

}

bool RegisterCaptureHotkeys(HWND host) {
    hotkeyHost = host;
    Chords saved = chords;  // an older, shorter value keeps the default for the keys it lacks
    DWORD bytes = sizeof(saved);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, hotkeyKey, RRF_RT_REG_BINARY, nullptr, saved.data(), &bytes) == ERROR_SUCCESS &&
        (bytes == sizeof(saved) || bytes == singleChordsBytes || bytes == oldChordsBytes)) {
        if (bytes == oldChordsBytes && !ValidChords(saved)) saved[titles.size() - 1] = 0;  // the recording default clashed with a key already chosen
        if (ValidChords(saved)) chords = saved;
    }
    bool allRegistered = true;
    for (size_t i = 0; i < chords.size(); ++i) {
        if (!chords[i]) continue;
        registered[i] = RegisterChord(host, chords[i]);
        allRegistered &= registered[i];
    }
    WatchAppsKey();
    return allRegistered;
}

void UnregisterCaptureHotkeys(HWND host) {
    for (size_t i = 0; i < chords.size(); ++i) if (registered[i]) UnregisterHotKey(host, chords[i]);
    registered.fill(false);
    WatchAppsKey();
}

int CaptureModeForHotkey(WPARAM id) {
    for (size_t i = 0; i < chords.size(); ++i) {
        if (!registered[i] || id != chords[i]) continue;
        if (!settings) return static_cast<int>(i % titles.size() + 1);
        const HWND focus = GetFocus();
        for (int field = 0; field < static_cast<int>(chords.size()); ++field) {
            if (focus == GetDlgItem(settings, IDC_HOTKEY_FIRST + field)) SetHotkeyField(focus, static_cast<WORD>(id));
        }
        break;
    }
    return 0;
}

std::vector<std::wstring> ChordParts(WORD chord) {
    std::vector<std::wstring> parts;
    const auto modifiers = HIBYTE(chord);
    if (modifiers & HOTKEYF_CONTROL) parts.emplace_back(L"Ctrl");
    if (modifiers & HOTKEYF_SHIFT) parts.emplace_back(L"Shift");
    if (modifiers & HOTKEYF_ALT) parts.emplace_back(L"Alt");
    if (!LOBYTE(chord)) return parts;
    if (LOBYTE(chord) == VK_SNAPSHOT) {  // its scan code is named "Sys Req", the key Alt+Print Screen once sent
        parts.emplace_back(L"PrtSc");
        return parts;
    }
    const auto scan = MapVirtualKeyW(LOBYTE(chord), MAPVK_VK_TO_VSC_EX);
    wchar_t name[48]{};
    if (GetKeyNameTextW((LOBYTE(scan) << 16) | (HIBYTE(scan) ? 1 << 24 : 0), name, 48)) parts.emplace_back(name);
    return parts;
}

std::wstring CaptureMenuLabel(int mode) {
    std::wstring label = titles[mode - 1];
    bool first = true;
    for (size_t index = mode - 1; index < chords.size(); index += titles.size()) {
        if (!registered[index]) continue;
        label += std::exchange(first, false) ? L"\t" : L", ";
        const auto parts = ChordParts(chords[index]);
        for (size_t i = 0; i < parts.size(); ++i) label += (i ? L"+" : L"") + parts[i];
    }
    return label;
}

const wchar_t* SetCaptureHotkey(int index, WORD chord) {
    Chords next = chords;
    next[index] = LOBYTE(chord) ? MAKEWORD(LOBYTE(chord), HIBYTE(chord) & modifierMask) : 0;
    return next == chords ? nullptr : ApplyChords(hotkeyHost, next);
}

void UseHotkeyFields(HWND dialog) {
    settings = dialog;
    if (!dialog) return;
    for (int i = 0; i < static_cast<int>(chords.size()); ++i) {
        SendDlgItemMessageW(dialog, IDC_HOTKEY_FIRST + i, HKM_SETHOTKEY, chords[i], 0);
        SetWindowSubclass(GetDlgItem(dialog, IDC_HOTKEY_FIRST + i), HotkeyFieldProc, 1, 0);
    }
}
