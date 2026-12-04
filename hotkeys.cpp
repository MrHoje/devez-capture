#include "hotkeys.h"
#include "resource.h"

#include <algorithm>
#include <array>
#include <commctrl.h>

namespace {
constexpr wchar_t settingsKey[] = L"Software\\Devez Capture";
constexpr wchar_t hotkeyKey[] = L"CaptureHotkeys";
constexpr BYTE modifierMask = HOTKEYF_CONTROL | HOTKEYF_SHIFT | HOTKEYF_ALT;
constexpr auto titles = std::array{L"전체 화면 캡처", L"영역 캡처", L"창 캡처", L"영역 녹화"};
using Chords = std::array<WORD, titles.size()>;
constexpr DWORD oldChordsBytes = 3 * sizeof(WORD);  // saved before recording had a hotkey
Chords chords{MAKEWORD(VK_F1, HOTKEYF_CONTROL | HOTKEYF_SHIFT),
              MAKEWORD(VK_F2, HOTKEYF_CONTROL | HOTKEYF_SHIFT),
              MAKEWORD(VK_F3, HOTKEYF_CONTROL | HOTKEYF_SHIFT),
              MAKEWORD(VK_F4, HOTKEYF_CONTROL | HOTKEYF_SHIFT)};
std::array<bool, titles.size()> registered{};
HWND settings;
HWND hotkeyHost;  // owns the hotkeys

constexpr bool ValidChord(WORD chord) {
    const BYTE key = LOBYTE(chord);
    const BYTE modifiers = HIBYTE(chord);
    if (!key || !modifiers || (modifiers & ~modifierMask) || key == VK_F12 || key == VK_PACKET ||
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
              !ValidChord(MAKEWORD('C', HOTKEYF_CONTROL)) && !ValidChord(MAKEWORD(VK_F12, HOTKEYF_ALT)));
static_assert(ValidChords({0, 0, MAKEWORD(VK_F1, HOTKEYF_ALT)}) &&
              !ValidChords({0, MAKEWORD(VK_F1, HOTKEYF_ALT), MAKEWORD(VK_F1, HOTKEYF_ALT)}));

bool RegisterChord(HWND host, WORD chord) {
    const auto modifiers = HIBYTE(chord);
    UINT flags = MOD_NOREPEAT;
    if (modifiers & HOTKEYF_CONTROL) flags |= MOD_CONTROL;
    if (modifiers & HOTKEYF_SHIFT) flags |= MOD_SHIFT;
    if (modifiers & HOTKEYF_ALT) flags |= MOD_ALT;
    return RegisterHotKey(host, chord, flags, LOBYTE(chord)) != FALSE;
}

const wchar_t* ApplyChords(HWND host, const Chords& next) {
    if (!ValidChords(next)) return L"서로 다른 조합을 입력하세요. Ctrl+C 같은 편집 단축키는 사용할 수 없습니다.";
    std::array<bool, titles.size()> added{};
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
    return nullptr;
}

// HKM_SETHOTKEY raises no EN_CHANGE, so the settings dialog is told here and applies the chord like a typed one.
void SetField(HWND field, WORD chord) {
    SendMessageW(field, HKM_SETHOTKEY, chord, 0);
    SendMessageW(GetParent(field), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(field), EN_CHANGE), reinterpret_cast<LPARAM>(field));
}

// Windows sends Print Screen only as a key-up, which the hotkey control ignores, so record it here.
LRESULT CALLBACK HotkeyFieldProc(HWND field, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    if ((message == WM_KEYUP || message == WM_SYSKEYUP) && wParam == VK_SNAPSHOT) {
        BYTE modifiers = 0;
        if (GetKeyState(VK_CONTROL) < 0) modifiers |= HOTKEYF_CONTROL;
        if (GetKeyState(VK_SHIFT) < 0) modifiers |= HOTKEYF_SHIFT;
        if (GetKeyState(VK_MENU) < 0) modifiers |= HOTKEYF_ALT;
        SetField(field, MAKEWORD(VK_SNAPSHOT, modifiers));
        return 0;
    }
    return DefSubclassProc(field, message, wParam, lParam);
}

}

bool RegisterCaptureHotkeys(HWND host) {
    hotkeyHost = host;
    Chords saved = chords;  // an older, shorter value keeps the default for the keys it lacks
    DWORD bytes = sizeof(saved);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, hotkeyKey, RRF_RT_REG_BINARY, nullptr, saved.data(), &bytes) == ERROR_SUCCESS &&
        (bytes == sizeof(saved) || bytes == oldChordsBytes)) {
        if (bytes == oldChordsBytes && !ValidChords(saved)) saved.back() = 0;  // the default clashed with a key already chosen
        if (ValidChords(saved)) chords = saved;
    }
    bool allRegistered = true;
    for (size_t i = 0; i < chords.size(); ++i) {
        if (!chords[i]) continue;
        registered[i] = RegisterChord(host, chords[i]);
        allRegistered &= registered[i];
    }
    return allRegistered;
}

void UnregisterCaptureHotkeys(HWND host) {
    for (size_t i = 0; i < chords.size(); ++i) if (registered[i]) UnregisterHotKey(host, chords[i]);
    registered.fill(false);
}

int CaptureModeForHotkey(WPARAM id) {
    for (size_t i = 0; i < chords.size(); ++i) {
        if (!registered[i] || id != chords[i]) continue;
        if (!settings) return static_cast<int>(i + 1);
        const HWND focus = GetFocus();
        for (int field = 0; field < static_cast<int>(chords.size()); ++field) {
            if (focus == GetDlgItem(settings, IDC_HOTKEY_FIRST + field)) SetField(focus, static_cast<WORD>(id));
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
    const int index = mode - 1;
    std::wstring label = titles[index];
    if (!registered[index]) return label;
    const auto parts = ChordParts(chords[index]);
    for (size_t i = 0; i < parts.size(); ++i) label += (i ? L"+" : L"\t") + parts[i];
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
