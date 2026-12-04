#include "hotkeys.h"
#include "preview.h"
#include "resource.h"

#include <array>
#include <commctrl.h>

namespace {
constexpr wchar_t settingsKey[] = L"Software\\Devez Capture";
constexpr wchar_t hotkeyKey[] = L"CaptureHotkeys";
constexpr BYTE modifierMask = HOTKEYF_CONTROL | HOTKEYF_SHIFT | HOTKEYF_ALT;
constexpr auto titles = std::array{L"전체 화면 캡처", L"영역 캡처", L"창 캡처"};
using Chords = std::array<WORD, titles.size()>;
Chords chords{MAKEWORD(VK_F1, HOTKEYF_CONTROL | HOTKEYF_SHIFT),
              MAKEWORD(VK_F2, HOTKEYF_CONTROL | HOTKEYF_SHIFT),
              MAKEWORD(VK_F3, HOTKEYF_CONTROL | HOTKEYF_SHIFT)};
std::array<bool, titles.size()> registered{};
HWND settings;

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
        if (registered[i] && chords[i] != next[0] && chords[i] != next[1] && chords[i] != next[2]) {
            UnregisterHotKey(host, chords[i]);
        }
    }
    chords = next;
    for (size_t i = 0; i < chords.size(); ++i) registered[i] = chords[i] != 0;
    return nullptr;
}

// Windows sends Print Screen only as a key-up, which the hotkey control ignores, so record it here.
LRESULT CALLBACK HotkeyFieldProc(HWND field, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    if ((message == WM_KEYUP || message == WM_SYSKEYUP) && wParam == VK_SNAPSHOT) {
        BYTE modifiers = 0;
        if (GetKeyState(VK_CONTROL) < 0) modifiers |= HOTKEYF_CONTROL;
        if (GetKeyState(VK_SHIFT) < 0) modifiers |= HOTKEYF_SHIFT;
        if (GetKeyState(VK_MENU) < 0) modifiers |= HOTKEYF_ALT;
        SendMessageW(field, HKM_SETHOTKEY, MAKEWORD(VK_SNAPSHOT, modifiers), 0);
        return 0;
    }
    return DefSubclassProc(field, message, wParam, lParam);
}

INT_PTR CALLBACK HotkeyDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM) {
    switch (message) {
    case WM_INITDIALOG:
        settings = dialog;
        for (int i = 0; i < static_cast<int>(chords.size()); ++i) {
            SendDlgItemMessageW(dialog, IDC_HOTKEY_FIRST + i, HKM_SETHOTKEY, chords[i], 0);
            SetWindowSubclass(GetDlgItem(dialog, IDC_HOTKEY_FIRST + i), HotkeyFieldProc, 1, 0);
        }
        for (const auto& [field, current] : {std::pair{IDC_STAMP_KEY, TextKey()}, std::pair{IDC_PLAIN_BOX_KEY, PlainBoxKey()},
                                             std::pair{IDC_ARROW_KEY, ArrowKey()}}) {
            for (size_t i = 0; i < textKeys.size(); ++i) {
                SendDlgItemMessageW(dialog, field, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(textKeys[i].second));
                if (textKeys[i].first == current) SendDlgItemMessageW(dialog, field, CB_SETCURSEL, i, 0);
            }
        }
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wParam) == IDOK) {
            Chords next{};
            for (int i = 0; i < static_cast<int>(next.size()); ++i) {
                const auto chord = SendDlgItemMessageW(dialog, IDC_HOTKEY_FIRST + i, HKM_GETHOTKEY, 0, 0);
                next[i] = LOBYTE(chord) ? MAKEWORD(LOBYTE(chord), HIBYTE(chord) & modifierMask) : 0;
            }
            const auto stamp = SendDlgItemMessageW(dialog, IDC_STAMP_KEY, CB_GETCURSEL, 0, 0);
            const auto plain = SendDlgItemMessageW(dialog, IDC_PLAIN_BOX_KEY, CB_GETCURSEL, 0, 0);
            const auto arrow = SendDlgItemMessageW(dialog, IDC_ARROW_KEY, CB_GETCURSEL, 0, 0);
            if (stamp == plain || stamp == arrow || plain == arrow) {
                SetDlgItemTextW(dialog, IDC_HOTKEY_ERROR, L"스탬프, 번호 빼기, 화살표 키는 서로 달라야 합니다.");
            } else if (const auto error = ApplyChords(GetWindow(dialog, GW_OWNER), next)) {
                SetDlgItemTextW(dialog, IDC_HOTKEY_ERROR, error);
            } else {
                SetTextKey(textKeys[stamp].first);
                SetPlainBoxKey(textKeys[plain].first);
                SetArrowKey(textKeys[arrow].first);
                EndDialog(dialog, IDOK);
            }
            return TRUE;
        }
        if (LOWORD(wParam) == IDCANCEL) {
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
        break;
    case WM_DESTROY:
        settings = nullptr;
        break;
    }
    return FALSE;
}
}

bool RegisterCaptureHotkeys(HWND host) {
    Chords saved{};
    DWORD bytes = sizeof(saved);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, hotkeyKey, RRF_RT_REG_BINARY, nullptr, saved.data(), &bytes) == ERROR_SUCCESS &&
        bytes == sizeof(saved) && ValidChords(saved)) chords = saved;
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
            if (focus == GetDlgItem(settings, IDC_HOTKEY_FIRST + field)) SendMessageW(focus, HKM_SETHOTKEY, id, 0);
        }
        break;
    }
    return 0;
}

std::wstring CaptureMenuLabel(int mode) {
    const int index = mode - 1;
    std::wstring label = titles[index];
    if (!registered[index]) return label;
    const auto chord = chords[index];
    const auto modifiers = HIBYTE(chord);
    label += L'\t';
    if (modifiers & HOTKEYF_CONTROL) label += L"Ctrl+";
    if (modifiers & HOTKEYF_SHIFT) label += L"Shift+";
    if (modifiers & HOTKEYF_ALT) label += L"Alt+";
    const auto scan = MapVirtualKeyW(LOBYTE(chord), MAPVK_VK_TO_VSC_EX);
    wchar_t name[48]{};
    if (GetKeyNameTextW((LOBYTE(scan) << 16) | (HIBYTE(scan) ? 1 << 24 : 0), name, 48)) label += name;
    return label;
}

void ShowHotkeySettings(HWND host, HINSTANCE instance) {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_HOTKEY_CLASS};
    if (!InitCommonControlsEx(&controls) || DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_HOTKEYS), host, HotkeyDialog, 0) == -1) {
        MessageBoxW(host, L"단축키 설정을 열 수 없습니다.", L"Devez Capture", MB_OK | MB_ICONERROR);
    }
}
