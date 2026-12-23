#include "game/titles/lightning_returns/ui/text_editor/input_handler.h"

#include "game/titles/lightning_returns/ui/text_editor/game_text_converter.h"

#include <xinput.h>

#include <string.h>

namespace novafix::game::lr_text_editor::detail {
namespace {

volatile LONG g_controllerConnected = 0;
volatile LONG g_controllerButtons = 0;
volatile LONG g_inputReleasePending = 0;
volatile LONG g_releaseKeyboardKey = 0;
volatile LONG g_releaseControllerButtons = 0;
uint16_t g_previousControllerButtons = 0u;

UINT ActiveKeyboardAnsiCodePage() {
    const HKL layout = GetKeyboardLayout(0);
    const LANGID language = LOWORD(reinterpret_cast<ULONG_PTR>(layout));
    const LCID locale = MAKELCID(language, SORT_DEFAULT);
    wchar_t value[16] = {};
    if (GetLocaleInfoW(locale, LOCALE_IDEFAULTANSICODEPAGE, value, 16) > 1) {
        UINT codePage = 0u;
        for (size_t i = 0u; i < 16u; ++i) {
            const wchar_t ch = value[i];
            if (ch < L'0' || ch > L'9') break;
            codePage = codePage * 10u + static_cast<UINT>(ch - L'0');
        }
        if (codePage != 0u) return codePage;
    }
    return GetACP();
}

} // namespace

void InitializeInput(EditorState& state) {
    state.cursorVisible = true;
    state.nextCursorBlink = GetTickCount64() + kCursorBlinkIntervalMs;
    state.returnKeyHeldOnOpen =
        (GetAsyncKeyState(VK_RETURN) & 0x8000) != 0;
    state.escapeKeyHeldOnOpen =
        (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
}

void ResetCursorBlink(EditorState& state) {
    if (!state.cursorVisible) state.refreshRequested = true;
    state.cursorVisible = true;
    state.nextCursorBlink = GetTickCount64() + kCursorBlinkIntervalMs;
}

bool RecordControllerState(
    unsigned userIndex, bool connected, uint16_t buttons) {
    if (userIndex != 0u) return false;
    InterlockedExchange(&g_controllerButtons, connected ? buttons : 0);
    InterlockedExchange(&g_controllerConnected, connected ? 1 : 0);
    return true;
}

uint16_t CurrentControllerButtons() {
    if (InterlockedCompareExchange(&g_controllerConnected, 0, 0) == 0) {
        return 0u;
    }
    return static_cast<uint16_t>(
        InterlockedCompareExchange(&g_controllerButtons, 0, 0));
}

void SetPreviousControllerButtons(uint16_t buttons) {
    g_previousControllerButtons = buttons;
}

void HandleControllerInput(
    EditorState& state, bool focused, bool connected,
    uint16_t buttons, bool oppositeConfirm) {
    if (!focused || !connected) {
        g_previousControllerButtons = connected ? buttons : 0u;
        return;
    }

    const uint16_t pressed =
        static_cast<uint16_t>(buttons & ~g_previousControllerButtons);
    g_previousControllerButtons = buttons;
    if (!pressed) return;

    ResetCursorBlink(state);
    const uint16_t submitButton = oppositeConfirm
        ? XINPUT_GAMEPAD_B : XINPUT_GAMEPAD_A;
    const uint16_t cancelButton = oppositeConfirm
        ? XINPUT_GAMEPAD_A : XINPUT_GAMEPAD_B;
    if (pressed & submitButton) {
        state.closeRequested = true;
        state.submitRequested = true;
        state.releaseControllerButtons = submitButton;
    } else if (pressed & cancelButton) {
        state.closeRequested = true;
        state.submitRequested = false;
        state.releaseControllerButtons = cancelButton;
    } else if ((pressed & XINPUT_GAMEPAD_DPAD_LEFT) && state.cursor > 0u) {
        --state.cursor;
        if (state.cursor > 0u &&
            IS_LOW_SURROGATE(state.text[state.cursor])) {
            --state.cursor;
        }
        state.refreshRequested = true;
    } else if ((pressed & XINPUT_GAMEPAD_DPAD_RIGHT) &&
               state.cursor < state.textLen) {
        ++state.cursor;
        if (state.cursor < state.textLen &&
            IS_LOW_SURROGATE(state.text[state.cursor])) {
            ++state.cursor;
        }
        state.refreshRequested = true;
    }
}

void BeginInputRelease(const EditorState& state) {
    InterlockedExchange(
        &g_releaseKeyboardKey, static_cast<LONG>(state.releaseKeyboardKey));
    InterlockedExchange(
        &g_releaseControllerButtons,
        static_cast<LONG>(state.releaseControllerButtons));
    InterlockedExchange(
        &g_inputReleasePending,
        (state.releaseKeyboardKey != 0u ||
         state.releaseControllerButtons != 0u) ? 1 : 0);
    g_previousControllerButtons = 0u;
}

void UpdateInputReleaseLatch() {
    if (InterlockedCompareExchange(&g_inputReleasePending, 0, 0) == 0) return;

    const LONG keyboardKey =
        InterlockedCompareExchange(&g_releaseKeyboardKey, 0, 0);
    if (keyboardKey != 0 &&
        (GetAsyncKeyState(static_cast<int>(keyboardKey)) & 0x8000) == 0) {
        InterlockedExchange(&g_releaseKeyboardKey, 0);
    }

    const LONG controllerButtons =
        InterlockedCompareExchange(&g_releaseControllerButtons, 0, 0);
    if (controllerButtons != 0 &&
        (InterlockedCompareExchange(&g_controllerButtons, 0, 0) &
         controllerButtons) == 0) {
        InterlockedExchange(&g_releaseControllerButtons, 0);
    }

    if (InterlockedCompareExchange(&g_releaseKeyboardKey, 0, 0) == 0 &&
        InterlockedCompareExchange(&g_releaseControllerButtons, 0, 0) == 0) {
        InterlockedExchange(&g_inputReleasePending, 0);
    }
}

bool InputReleasePending() {
    return InterlockedCompareExchange(&g_inputReleasePending, 0, 0) != 0;
}

bool ConsumeReleasedKeyboardMessage(const MSG& message) {
    if (!InputReleasePending() ||
        (message.message != WM_KEYUP && message.message != WM_SYSKEYUP)) {
        return false;
    }
    const unsigned releasedKey = static_cast<unsigned>(
        InterlockedCompareExchange(&g_releaseKeyboardKey, 0, 0));
    if (releasedKey == 0u || message.wParam != releasedKey) {
        return false;
    }
    InterlockedExchange(&g_releaseKeyboardKey, 0);
    UpdateInputReleaseLatch();
    return true;
}

bool HandleKeyboardMessage(
    EditorState& state, const MSG& message, bool unicodeMessage) {
    ResetCursorBlink(state);

    if (message.message == WM_KEYUP || message.message == WM_SYSKEYUP) {
        if (message.wParam == VK_RETURN) {
            state.returnKeyHeldOnOpen = false;
        } else if (message.wParam == VK_ESCAPE) {
            state.escapeKeyHeldOnOpen = false;
        }
        return true;
    }

    if (message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN) {
        switch (message.wParam) {
        case VK_RETURN:
            if (!state.returnKeyHeldOnOpen) {
                state.closeRequested = true;
                state.submitRequested = true;
                state.releaseKeyboardKey = VK_RETURN;
            }
            return true;
        case VK_ESCAPE:
            if (!state.escapeKeyHeldOnOpen) {
                state.closeRequested = true;
                state.submitRequested = false;
                state.releaseKeyboardKey = VK_ESCAPE;
            }
            return true;
        case VK_LEFT:
            if (state.cursor > 0u) {
                --state.cursor;
                if (state.cursor > 0u &&
                    IS_LOW_SURROGATE(state.text[state.cursor])) {
                    --state.cursor;
                }
                state.refreshRequested = true;
            }
            return true;
        case VK_RIGHT:
            if (state.cursor < state.textLen) {
                ++state.cursor;
                if (state.cursor < state.textLen &&
                    IS_LOW_SURROGATE(state.text[state.cursor])) {
                    ++state.cursor;
                }
                state.refreshRequested = true;
            }
            return true;
        case VK_HOME:
            state.cursor = 0u;
            state.refreshRequested = true;
            return true;
        case VK_END:
            state.cursor = state.textLen;
            state.refreshRequested = true;
            return true;
        case VK_BACK:
            if (state.cursor > 0u) {
                size_t begin = state.cursor - 1u;
                if (begin > 0u && IS_LOW_SURROGATE(state.text[begin]) &&
                    IS_HIGH_SURROGATE(state.text[begin - 1u])) {
                    --begin;
                }
                const size_t removed = state.cursor - begin;
                memmove(state.text + begin, state.text + state.cursor,
                        (state.textLen - state.cursor + 1u) * sizeof(wchar_t));
                state.textLen -= removed;
                state.cursor = begin;
                state.refreshRequested = true;
            }
            return true;
        case VK_DELETE:
            if (state.cursor < state.textLen) {
                size_t removed = 1u;
                if (IS_HIGH_SURROGATE(state.text[state.cursor]) &&
                    state.cursor + 1u < state.textLen &&
                    IS_LOW_SURROGATE(state.text[state.cursor + 1u])) {
                    removed = 2u;
                }
                memmove(state.text + state.cursor,
                        state.text + state.cursor + removed,
                        (state.textLen - state.cursor - removed + 1u) *
                            sizeof(wchar_t));
                state.textLen -= removed;
                state.refreshRequested = true;
            }
            return true;
        default:
            return false;
        }
    }

    if (message.message != WM_CHAR && message.message != WM_SYSCHAR) {
        return true;
    }

    wchar_t insertion[2] = {};
    size_t insertionLen = 0u;
    if (unicodeMessage) {
        const wchar_t ch = static_cast<wchar_t>(message.wParam);
        if (ch < L' ' || ch == 0x7Fu) return true;
        if (IS_HIGH_SURROGATE(ch)) {
            state.pendingHighSurrogate = ch;
            return true;
        }
        if (IS_LOW_SURROGATE(ch) && state.pendingHighSurrogate) {
            insertion[0] = state.pendingHighSurrogate;
            insertion[1] = ch;
            insertionLen = 2u;
        } else if (!IS_LOW_SURROGATE(ch)) {
            insertion[0] = ch;
            insertionLen = 1u;
        }
        state.pendingHighSurrogate = 0;
        state.pendingAnsiLeadByte = 0;
    } else {
        const char byte = static_cast<char>(message.wParam & 0xFFu);
        const UINT codePage = ActiveKeyboardAnsiCodePage();
        char encoded[2] = {};
        int byteCount = 1;
        if (state.pendingAnsiLeadByte) {
            encoded[0] = state.pendingAnsiLeadByte;
            encoded[1] = byte;
            byteCount = 2;
            state.pendingAnsiLeadByte = 0;
        } else if (IsDBCSLeadByteEx(codePage, static_cast<BYTE>(byte))) {
            state.pendingAnsiLeadByte = byte;
            return true;
        } else {
            encoded[0] = byte;
        }

        int chars = MultiByteToWideChar(
            codePage, MB_ERR_INVALID_CHARS, encoded, byteCount, insertion, 2);
        if (chars <= 0) {
            chars = MultiByteToWideChar(
                codePage, 0, encoded, byteCount, insertion, 2);
        }
        if (chars <= 0) return true;
        insertionLen = static_cast<size_t>(chars);
        state.pendingHighSurrogate = 0;
    }

    if (insertionLen == 1u &&
        (insertion[0] < L' ' || insertion[0] == 0x7Fu)) {
        return true;
    }
    if (insertionLen == 0u ||
        state.textLen + insertionLen >= kMaxEditorWideUnits ||
        UnicodeCharacterCount(state.text, state.textLen) >=
            state.maximumCharacters) {
        return true;
    }

    memmove(state.text + state.cursor + insertionLen,
            state.text + state.cursor,
            (state.textLen - state.cursor + 1u) * sizeof(wchar_t));
    memcpy(state.text + state.cursor, insertion,
           insertionLen * sizeof(wchar_t));
    state.textLen += insertionLen;
    state.cursor += insertionLen;
    state.refreshRequested = true;
    return true;
}

} // namespace novafix::game::lr_text_editor::detail
