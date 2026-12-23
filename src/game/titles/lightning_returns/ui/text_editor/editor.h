#pragma once

#include <windows.h>

#include <stddef.h>
#include <stdint.h>

namespace novafix::game::lr_text_editor {

using GameStringAssignFn = void (__thiscall*)(void*, const char*);
using TextLabelWrapperFn = void (__thiscall*)(void*, const void*);

struct NativeApi {
    GameStringAssignFn gameStringAssign;
    TextLabelWrapperFn textLabelWrapper;
};

bool Initialize();
bool Available();
void RefreshPromptGlyphs();
void Pump();
bool IsOpen();
bool CapturesInput();
bool HandleInputMessage(const MSG& message, bool unicodeMessage);
bool HandleInputLanguageMessage(const MSG& message);
void ObserveControllerState(
    unsigned userIndex, bool connected, uint16_t buttons);

namespace detail {

inline constexpr size_t kMaxEditorChars = 256u;
inline constexpr size_t kMaxEditorWideUnits = kMaxEditorChars * 2u + 2u;

struct EditorState {
    bool open;
    void* product;
    wchar_t text[kMaxEditorWideUnits];
    size_t textLen;
    size_t cursor;
    size_t maximumCharacters;
    uint16_t reservedInputRows;
    uint16_t wrapWidth;
    uint16_t cursorWidth;
    float visibleScaleX;
    float visibleScaleY;
    bool visualsSuppressed;
    wchar_t pendingHighSurrogate;
    char pendingAnsiLeadByte;
    bool returnKeyHeldOnOpen;
    bool escapeKeyHeldOnOpen;
    bool refreshRequested;
    bool closeRequested;
    bool submitRequested;
    unsigned releaseKeyboardKey;
    uint16_t releaseControllerButtons;
    bool cursorVisible;
    ULONGLONG nextCursorBlink;
};

} // namespace detail

} // namespace novafix::game::lr_text_editor
