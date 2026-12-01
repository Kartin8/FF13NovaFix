#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace novafix::game::lr_text_editor {

using GameTextToWideFn = unsigned int (__cdecl*)(wchar_t*, const char*);
using CreateSystemMessageFn = void* (__cdecl*)(const char*, void*, int, int);
using SetGuiLayerFn = void (__thiscall*)(void*, int);
using GameLanguageFn = int (__cdecl*)();
using GameWideToTextFn = int (__cdecl*)(char*, const wchar_t*, short);
using GameStringAssignFn = void (__thiscall*)(void*, const char*);
using TextLabelWrapperFn = void (__thiscall*)(void*, const void*);

struct NativeApi {
    GameTextToWideFn gameTextToWide{};
    CreateSystemMessageFn createSystemMessage{};
    SetGuiLayerFn setGuiLayer{};
    GameLanguageFn gameLanguage{};
    GameWideToTextFn gameWideToText{};
    GameStringAssignFn gameStringAssign{};
    TextLabelWrapperFn textLabelWrapper{};
};

class BackendRedirectScope {
public:
    BackendRedirectScope();
    BackendRedirectScope(const BackendRedirectScope&) = delete;
    BackendRedirectScope& operator=(const BackendRedirectScope&) = delete;
    ~BackendRedirectScope();
};

bool Initialize();
void Configure(const NativeApi& api);
bool BackendRedirectRequested();

bool Available();
bool OpenFromGameText(
    const char* initialText, std::size_t maximumCharacters);
bool TakeResult(std::string& text, bool& submitted);
bool ResultReady();
bool ConvertUtf8ToGameText(std::string_view source, std::string& text);
void RefreshPromptGlyphs();
void Pump();
bool IsOpen();
bool CapturesInput();
bool HandleInputMessage(const MSG& message, bool unicodeMessage);
bool HandleInputLanguageMessage(const MSG& message);
void ObserveControllerState(
    unsigned userIndex, bool connected, std::uint16_t buttons);

namespace detail {

struct EditorState {
    bool open{};
    bool resultReady{};
    bool submitted{};
    void* product{};
    std::wstring text;
    std::size_t cursor{};
    std::size_t maximumCharacters{};
    std::uint16_t reservedInputRows{};
    std::uint16_t wrapWidth{};
    std::uint16_t cursorWidth{};
    float visibleScaleX{};
    float visibleScaleY{};
    bool visualsSuppressed{};
    std::string resultUtf8;
    wchar_t pendingHighSurrogate{};
    char pendingAnsiLeadByte{};
    bool returnKeyHeldOnOpen{};
    bool escapeKeyHeldOnOpen{};
    bool refreshRequested{};
    bool closeRequested{};
    bool submitRequested{};
    unsigned releaseKeyboardKey{};
    std::uint16_t releaseControllerButtons{};
    bool cursorVisible{true};
    ULONGLONG nextCursorBlink{};
};

} // namespace detail

} // namespace novafix::game::lr_text_editor
