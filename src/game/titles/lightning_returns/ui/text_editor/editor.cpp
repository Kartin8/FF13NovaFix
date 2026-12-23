#include "game/titles/lightning_returns/ui/text_editor/editor.h"

#include "compat/platform.h"
#include "d3d9/backend.h"
#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/steam/steam_keyboard.h"
#include "game/titles/lightning_returns/ui/message_window.h"
#include "game/titles/lightning_returns/ui/prompt_mode_manager.h"
#include "game/titles/lightning_returns/ui/text_editor/game_text_converter.h"
#include "game/titles/lightning_returns/ui/text_editor/input_handler.h"
#include "game/titles/lightning_returns/ui/text_editor/message_window_adapter.h"
#include "input/win32_input.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

namespace novafix::game::lr_text_editor {
namespace {

constexpr uint32_t kGameStringAssignRva = 0x003BAF00u;
constexpr uint32_t kTextLabelWrapperRva = 0x004849C0u;

// Replace white::io::osk's 4 internal OskImpl calls so every native OSK user
// (Snapshot, Chocobo, Schemata, World Map) drives SystemMessage directly
// without subclassing HWND to ANSI via SetWindowLongA.
constexpr patch::RelativeCallSite kOskImplCtorCalls[1] = {
    {0x003527F2u, {0xE8, 0xC9, 0x13, 0x00, 0x00}},
};
constexpr patch::RelativeCallSite kOskImplOpenCalls[1] = {
    {0x003528B2u, {0xE8, 0xC9, 0x0E, 0x00, 0x00}},
};
constexpr patch::RelativeCallSite kOskImplIsDoneCalls[1] = {
    {0x003528D3u, {0xE8, 0xC8, 0x79, 0x15, 0x00}},
};
constexpr patch::RelativeCallSite kOskImplDtorCalls[1] = {
    {0x003529A9u, {0xE8, 0x82, 0x02, 0x00, 0x00}},
};

struct NativeOskImpl {
    wchar_t* resultWide; // +0x00
    int maxChars;        // +0x04
    LONG prevWndProc;    // +0x08
    void* window;        // +0x0C
    int canceled;        // +0x10
    BOOL isIme;          // +0x14
};
static_assert(sizeof(NativeOskImpl) == 0x18u);
static_assert(offsetof(NativeOskImpl, resultWide) == 0x00u);
static_assert(offsetof(NativeOskImpl, maxChars) == 0x04u);
static_assert(offsetof(NativeOskImpl, prevWndProc) == 0x08u);
static_assert(offsetof(NativeOskImpl, window) == 0x0Cu);
static_assert(offsetof(NativeOskImpl, canceled) == 0x10u);
static_assert(offsetof(NativeOskImpl, isIme) == 0x14u);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
NativeApi g_api = {};
bool g_installed = false;

SRWLOCK g_stateLock = SRWLOCK_INIT;
detail::EditorState g_state = {};
bool g_opening = false;
volatile LONG g_open = 0;
PVOID volatile g_activeImpl = nullptr;

bool CallSiteMatches(const ImageView& image,
                     const patch::RelativeCallSite& site) {
    const auto bytes = image.At(site.rva, site.expected.size());
    return bytes &&
           memcmp(bytes->data(), site.expected.data(),
                  site.expected.size()) == 0;
}

void OpenControllerKeyboard(const char* initialUtf8, size_t initialLen,
                            size_t maximumCharacters) {
    if ((!compat::IsWine() && d3d9::backend::IsDxvk()) ||
        steam::keyboard::IsOpen() ||
        !steam::keyboard::Open(
            {initialUtf8, initialLen}, maximumCharacters)) {
        return;
    }

    AcquireSRWLockExclusive(&g_stateLock);
    if (g_state.open) {
        (void)detail::SuppressProductVisuals(g_state, true);
    }
    ReleaseSRWLockExclusive(&g_stateLock);
}

bool OpenWide(const wchar_t* initialText, size_t maximumCharacters) {
    if (!g_installed || !maximumCharacters) return false;
    if (maximumCharacters > detail::kMaxEditorChars) {
        maximumCharacters = detail::kMaxEditorChars;
    }

    detail::EditorState editor = {};
    if (initialText && *initialText) {
        size_t copyLen = wcslen(initialText);
        if (copyLen >= detail::kMaxEditorWideUnits) {
            copyLen = detail::kMaxEditorWideUnits - 1u;
        }
        memcpy(editor.text, initialText, copyLen * sizeof(wchar_t));
        editor.text[copyLen] = L'\0';
        editor.textLen = detail::TrimToMaximum(
            editor.text, copyLen, maximumCharacters);
    }
    editor.cursor = editor.textLen;
    editor.maximumCharacters = maximumCharacters;
    detail::InitializeInput(editor);

    AcquireSRWLockExclusive(&g_stateLock);
    if (g_state.open || g_opening) {
        ReleaseSRWLockExclusive(&g_stateLock);
        return false;
    }
    g_opening = true;
    ReleaseSRWLockExclusive(&g_stateLock);

    if (!detail::CreateProduct(g_api, editor)) {
        AcquireSRWLockExclusive(&g_stateLock);
        g_opening = false;
        ReleaseSRWLockExclusive(&g_stateLock);
        return false;
    }

    editor.open = true;
    char controllerUtf8[detail::kMaxEditorChars * 4u + 1u] = {};
    size_t controllerUtf8Len = 0u;
    const bool openController =
        lr_prompts::CurrentMode() == input::NativePromptMode::Controller &&
        detail::WideToUtf8(editor.text, editor.textLen, controllerUtf8,
                           sizeof(controllerUtf8), controllerUtf8Len);
    const uint16_t previousButtons = detail::CurrentControllerButtons();

    AcquireSRWLockExclusive(&g_stateLock);
    g_state = editor;
    detail::SetPreviousControllerButtons(previousButtons);
    g_opening = false;
    InterlockedExchange(&g_open, 1);
    ReleaseSRWLockExclusive(&g_stateLock);

    if (openController) {
        OpenControllerKeyboard(controllerUtf8, controllerUtf8Len,
                               maximumCharacters);
    }
    return true;
}

void CopyResultToOskImpl(NativeOskImpl* impl, const wchar_t* src,
                         size_t srcLen) {
    if (!impl || !impl->resultWide || impl->maxChars <= 0) return;
    size_t len = srcLen;
    const size_t maxUnits = static_cast<size_t>(impl->maxChars);
    if (len > maxUnits) {
        len = maxUnits;
        if (len > 0u && IS_HIGH_SURROGATE(src[len - 1u])) {
            --len;
        }
    }
    if (len > 0u) {
        memcpy(impl->resultWide, src, len * sizeof(wchar_t));
    }
    impl->resultWide[len] = L'\0';
}

NativeOskImpl* __fastcall OskImplCtorHook(
    NativeOskImpl* impl, void*, wchar_t* resultWide, int maxChars) {
    if (!impl) return nullptr;
    impl->resultWide = resultWide;
    impl->maxChars = maxChars;
    impl->prevWndProc = 0;
    impl->window = nullptr;
    impl->canceled = 1;
    impl->isIme = FALSE;
    if (resultWide) resultWide[0] = L'\0';
    return impl;
}

int __fastcall OskImplOpenHook(
    NativeOskImpl* impl, void*, const wchar_t* /*titleWide*/,
    const wchar_t* initialWide) {
    if (!impl || impl->maxChars <= 0) {
        if (impl) impl->canceled = 1;
        return 0;
    }
    if (!OpenWide(initialWide, static_cast<size_t>(impl->maxChars))) {
        impl->canceled = 1;
        return 0;
    }
    impl->canceled = 0;
    InterlockedExchangePointer(&g_activeImpl, impl);
    return 1;
}

int __fastcall OskImplIsDoneHook(NativeOskImpl* impl, void*) {
    if (!impl ||
        InterlockedCompareExchangePointer(&g_activeImpl, nullptr, nullptr) !=
            impl) {
        return 1;
    }

    const bool focused = input::GameInputHasFocus();
    std::string steamUtf8;
    steam::keyboard::Result steamResult =
        steam::keyboard::TakeResult(steamUtf8);
    wchar_t steamWide[detail::kMaxEditorWideUnits] = {};
    size_t steamWideLen = 0u;
    if (steamResult == steam::keyboard::Result::Submitted &&
        !detail::Utf8ToWide(steamUtf8.data(), steamUtf8.size(), steamWide,
                            detail::kMaxEditorWideUnits, steamWideLen)) {
        steamResult = steam::keyboard::Result::Failed;
    }

    void* productToClose = nullptr;
    detail::EditorState refreshSnapshot = {};
    bool doRefresh = false;
    bool finished = false;
    bool submitted = false;

    AcquireSRWLockExclusive(&g_stateLock);
    if (!g_state.open) {
        ReleaseSRWLockExclusive(&g_stateLock);
        impl->canceled = 1;
        InterlockedExchangePointer(&g_activeImpl, nullptr);
        return 1;
    }

    if (steamResult != steam::keyboard::Result::None) {
        g_state.releaseControllerButtons = detail::CurrentControllerButtons();
        if (steamResult == steam::keyboard::Result::Submitted) {
            steamWideLen = detail::TrimToMaximum(
                steamWide, steamWideLen, g_state.maximumCharacters);
            memcpy(g_state.text, steamWide,
                   (steamWideLen + 1u) * sizeof(wchar_t));
            g_state.textLen = steamWideLen;
            g_state.cursor = steamWideLen;
            g_state.closeRequested = true;
            g_state.submitRequested = true;
        } else if (steamResult == steam::keyboard::Result::Canceled) {
            g_state.closeRequested = true;
            g_state.submitRequested = false;
        } else {
            detail::SuppressProductVisuals(g_state, false);
            detail::SetPreviousControllerButtons(
                detail::CurrentControllerButtons());
            LogWarning(
                "Steam keyboard result unavailable: native editor remains active");
        }
    }

    const ULONGLONG now = GetTickCount64();
    const bool atLimit =
        detail::UnicodeCharacterCount(g_state.text, g_state.textLen) >=
        g_state.maximumCharacters;
    if (!focused) {
        detail::ResetCursorBlink(g_state);
        detail::SetPreviousControllerButtons(
            detail::CurrentControllerButtons());
    } else if (!atLimit && now >= g_state.nextCursorBlink) {
        g_state.cursorVisible = !g_state.cursorVisible;
        g_state.nextCursorBlink = now + detail::kCursorBlinkIntervalMs;
        g_state.refreshRequested = true;
    }

    if (g_state.closeRequested) {
        finished = true;
        submitted = g_state.submitRequested;
        if (submitted) {
            CopyResultToOskImpl(impl, g_state.text, g_state.textLen);
        }
        productToClose = g_state.product;
        detail::BeginInputRelease(g_state);
        g_state = {};
        InterlockedExchange(&g_open, 0);
    } else if (g_state.refreshRequested) {
        g_state.refreshRequested = false;
        refreshSnapshot = g_state;
        doRefresh = true;
    }
    ReleaseSRWLockExclusive(&g_stateLock);

    if (finished) {
        if (productToClose) detail::CloseProduct(productToClose);
        impl->canceled = submitted ? 0 : 1;
        InterlockedExchangePointer(&g_activeImpl, nullptr);
        return 1;
    }
    if (doRefresh) {
        detail::RefreshProduct(g_api, refreshSnapshot);
    }
    return 0;
}

void __fastcall OskImplDtorHook(NativeOskImpl* impl, void*) {
    if (!impl ||
        InterlockedCompareExchangePointer(&g_activeImpl, nullptr, impl) !=
            impl) {
        return;
    }
    impl->canceled = 1;

    void* productToClose = nullptr;
    AcquireSRWLockExclusive(&g_stateLock);
    if (g_state.open) {
        productToClose = g_state.product;
        detail::BeginInputRelease(g_state);
    }
    g_state = {};
    InterlockedExchange(&g_open, 0);
    ReleaseSRWLockExclusive(&g_stateLock);

    if (productToClose) {
        detail::CloseProduct(productToClose);
    }
}

BOOL CALLBACK InitializeFeature(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::NativeTextEditor)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    const auto gameStringAssign = image->At(kGameStringAssignRva, 1u);
    const auto textLabelWrapper = image->At(kTextLabelWrapperRva, 1u);
    if (!gameStringAssign || !textLabelWrapper ||
        !lr_message_window::Bind(*image) ||
        !CallSiteMatches(*image, kOskImplCtorCalls[0]) ||
        !CallSiteMatches(*image, kOskImplOpenCalls[0]) ||
        !CallSiteMatches(*image, kOskImplIsDoneCalls[0]) ||
        !CallSiteMatches(*image, kOskImplDtorCalls[0])) {
        return TRUE;
    }

    const auto bytes = image->Bytes();
    patch::Transaction tx(
        "lr-native-osk",
        {const_cast<std::byte*>(bytes.data()), bytes.size()},
        patch::registry::Kind::Detour);
    if (!patch::AddRelativeCalls(
            tx, *image, kOskImplCtorCalls,
            reinterpret_cast<const void*>(&OskImplCtorHook)) ||
        !patch::AddRelativeCalls(
            tx, *image, kOskImplOpenCalls,
            reinterpret_cast<const void*>(&OskImplOpenHook)) ||
        !patch::AddRelativeCalls(
            tx, *image, kOskImplIsDoneCalls,
            reinterpret_cast<const void*>(&OskImplIsDoneHook)) ||
        !patch::AddRelativeCalls(
            tx, *image, kOskImplDtorCalls,
            reinterpret_cast<const void*>(&OskImplDtorHook)) ||
        tx.Apply() != patch::ApplyStatus::Applied) {
        return TRUE;
    }

    g_api = {
        reinterpret_cast<GameStringAssignFn>(
            const_cast<std::byte*>(gameStringAssign->data())),
        reinterpret_cast<TextLabelWrapperFn>(
            const_cast<std::byte*>(textLabelWrapper->data())),
    };
    g_installed = true;
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(
        &g_initializeOnce, &InitializeFeature, nullptr, nullptr);
    return g_installed;
}

bool Available() {
    return g_installed;
}

void RefreshPromptGlyphs() {
    if (!IsOpen()) return;
    char controllerUtf8[detail::kMaxEditorChars * 4u + 1u] = {};
    size_t controllerUtf8Len = 0u;
    size_t maximumCharacters = 0u;

    AcquireSRWLockExclusive(&g_stateLock);
    if (g_state.open) {
        g_state.refreshRequested = true;
        if (lr_prompts::CurrentMode() ==
                input::NativePromptMode::Controller &&
            detail::WideToUtf8(g_state.text, g_state.textLen, controllerUtf8,
                               sizeof(controllerUtf8), controllerUtf8Len)) {
            maximumCharacters = g_state.maximumCharacters;
        }
    }
    ReleaseSRWLockExclusive(&g_stateLock);

    if (maximumCharacters) {
        OpenControllerKeyboard(controllerUtf8, controllerUtf8Len,
                               maximumCharacters);
    }
}

void Pump() {
    detail::UpdateInputReleaseLatch();
}

bool IsOpen() {
    return InterlockedCompareExchange(&g_open, 0, 0) != 0;
}

bool CapturesInput() {
    return (IsOpen() || detail::InputReleasePending()) &&
           input::GameInputHasFocus();
}

void ObserveControllerState(
    unsigned userIndex, bool connected, uint16_t buttons) {
    if (!detail::RecordControllerState(userIndex, connected, buttons)) {
        return;
    }
    detail::UpdateInputReleaseLatch();
    if (!IsOpen()) return;

    const bool focused = input::GameInputHasFocus();
    AcquireSRWLockExclusive(&g_stateLock);
    if (g_state.open) {
        if (steam::keyboard::IsOpen()) {
            detail::SetPreviousControllerButtons(buttons);
        } else {
            detail::HandleControllerInput(
                g_state, focused, connected, buttons,
                lr_prompts::UsesOppositeConfirmLayout());
        }
    }
    ReleaseSRWLockExclusive(&g_stateLock);
}

bool HandleInputMessage(const MSG& message, bool unicodeMessage) {
    if (!IsOpen()) {
        return detail::ConsumeReleasedKeyboardMessage(message);
    }
    AcquireSRWLockExclusive(&g_stateLock);
    bool handled = false;
    if (g_state.open) {
        handled = steam::keyboard::IsOpen() ||
                  detail::HandleKeyboardMessage(
                      g_state, message, unicodeMessage);
    }
    ReleaseSRWLockExclusive(&g_stateLock);
    return handled;
}

bool HandleInputLanguageMessage(const MSG& message) {
    if (!IsOpen()) return false;

    HKL requested = nullptr;
    WPARAM requestFlags = 0;
    bool consume = false;
    if (message.message == WM_INPUTLANGCHANGEREQUEST) {
        requested = reinterpret_cast<HKL>(message.lParam);
        requestFlags = message.wParam;
        consume = true;
    } else if (message.message == WM_ACTIVATEAPP &&
               message.wParam != FALSE && message.lParam != 0) {
        requested = GetKeyboardLayout(static_cast<DWORD>(message.lParam));
    } else {
        return false;
    }
    if (!requested || !message.hwnd) return false;

    if (requested != GetKeyboardLayout(0)) {
        DefWindowProcW(
            message.hwnd, WM_INPUTLANGCHANGEREQUEST, requestFlags,
            reinterpret_cast<LPARAM>(requested));
    }

    AcquireSRWLockExclusive(&g_stateLock);
    if (g_state.open) {
        g_state.pendingHighSurrogate = 0;
        g_state.pendingAnsiLeadByte = 0;
    }
    ReleaseSRWLockExclusive(&g_stateLock);
    return consume;
}

} // namespace novafix::game::lr_text_editor
