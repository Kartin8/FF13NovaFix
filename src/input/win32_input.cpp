#include "input/win32_input.h"

#include "compat/addons/native_notifications.h"
#include "diagnostics/hook_profiler.h"
#include "diagnostics/log.h"
#include "patch/iat_hook.h"
#include "display/display_profile.h"
#include "game/core/features.h"
#include "game/titles/lightning_returns/ui/text_editor/editor.h"
#include "game/titles/lightning_returns/ui/window_menu_win32.h"
#include "input/activity.h"
#include "input/direct_input/direct_input.h"
#include "overlay/input/overlay_gamepad.h"
#include "overlay/input/overlay_hotkey.h"
#include "overlay/overlay.h"
#include "settings/input_settings.h"

#include <windows.h>
#include <commctrl.h>
#include <dbt.h>

#include <array>
#include <atomic>

#include "imgui.h"

namespace novafix::input {
namespace {

using ClipCursorFn = BOOL (WINAPI*)(const RECT*);
using SetCursorPosFn = BOOL (WINAPI*)(int, int);
using GetCursorPosFn = BOOL (WINAPI*)(LPPOINT);
using SetCaptureFn = HWND (WINAPI*)(HWND);
using ShowCursorFn = int (WINAPI*)(BOOL);
using GetAsyncKeyStateFn = SHORT (WINAPI*)(int);
using PeekMessageAFn = BOOL (WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
using PeekMessageWFn = BOOL (WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);

ClipCursorFn g_gameClipCursor = nullptr;
SetCursorPosFn g_gameSetCursorPos = nullptr;
GetCursorPosFn g_gameGetCursorPos = nullptr;
SetCaptureFn g_gameSetCapture = nullptr;
ShowCursorFn g_gameShowCursor = nullptr;
GetAsyncKeyStateFn g_gameGetAsyncKeyState = nullptr;
PeekMessageAFn g_gamePeekMessageA = nullptr;
PeekMessageWFn g_gamePeekMessageW = nullptr;
PeekMessageAFn g_systemPeekMessageA = nullptr;
PeekMessageWFn g_systemPeekMessageW = nullptr;

struct QueuedMouseButton {
    int button{};
    bool down{};
};

std::atomic<LONG> g_frozenCursorX{0};
std::atomic<LONG> g_frozenCursorY{0};
std::atomic<LONG> g_pendingWheel{0};
std::atomic<LONG> g_pendingHWheel{0};
SRWLOCK g_mouseEventLock = SRWLOCK_INIT;
std::array<QueuedMouseButton, 64> g_mouseButtons{};
std::size_t g_mouseButtonCount{};
bool g_buttonDown[5]{};

// Thread-affine Win32 cursor/capture state applied exclusively on the window thread.
std::atomic_bool g_desiredOverlayCursorVisible{false};
std::atomic_bool g_releaseCapturePending{false};
bool g_overlayNativeCursorVisible = false;
int g_overlayShowCursorBalance = 0;

constexpr UINT_PTR kDeviceChangeSubclassId = 0x4E464443u; // 'NFDC'
HWND g_deviceChangeSubclassedWindow = nullptr;

// WM_DEVICECHANGE is a sent (non-queued) message and never appears in PeekMessage.
// Subclassing the game window on its own thread receives it reliably for all 3 titles.
LRESULT CALLBACK DeviceChangeSubclassProc(
    HWND window, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR) {
    if (message == WM_DEVICECHANGE &&
        (wParam == DBT_DEVICEARRIVAL ||
         wParam == DBT_DEVICEREMOVECOMPLETE ||
         wParam == DBT_DEVNODES_CHANGED)) {
        overlay_gamepad::NotifyDeviceTopologyChanged();
        game::features::NotifyDeviceTopologyChanged();
    } else if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, &DeviceChangeSubclassProc, subclassId);
        if (g_deviceChangeSubclassedWindow == window) {
            g_deviceChangeSubclassedWindow = nullptr;
        }
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

void EnsureDeviceChangeSubclass(HWND window) {
    if (g_deviceChangeSubclassedWindow == window) return;
    if (g_deviceChangeSubclassedWindow && IsWindow(g_deviceChangeSubclassedWindow)) {
        RemoveWindowSubclass(
            g_deviceChangeSubclassedWindow, &DeviceChangeSubclassProc,
            kDeviceChangeSubclassId);
    }
    g_deviceChangeSubclassedWindow = nullptr;
    if (SetWindowSubclass(
            window, &DeviceChangeSubclassProc, kDeviceChangeSubclassId, 0u)) {
        g_deviceChangeSubclassedWindow = window;
    }
}

void ApplyOverlayWindowThreadState(HWND window) {
    if (!window) return;
    if (GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) return;

    EnsureDeviceChangeSubclass(window);

    if (g_releaseCapturePending.exchange(false, std::memory_order_acq_rel)) {
        ::ReleaseCapture();
    }

    const bool visible = g_desiredOverlayCursorVisible.load(std::memory_order_acquire);
    if (visible == g_overlayNativeCursorVisible) return;

    if (visible) {
        constexpr int kMaximumCounterAdjustments = 64;
        g_overlayShowCursorBalance = 0;
        int counter = -1;
        do {
            counter = ::ShowCursor(TRUE);
            ++g_overlayShowCursorBalance;
        } while (counter < 0 &&
                 g_overlayShowCursorBalance < kMaximumCounterAdjustments);

        ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
        g_overlayNativeCursorVisible = true;
        return;
    }

    for (int adjustment = 0; adjustment < g_overlayShowCursorBalance; ++adjustment) {
        ::ShowCursor(FALSE);
    }
    g_overlayShowCursorBalance = 0;
    g_overlayNativeCursorVisible = false;
}

void QueueMouseButtonEvent(int button, bool down) {
    AcquireSRWLockExclusive(&g_mouseEventLock);
    if (g_mouseButtonCount < g_mouseButtons.size()) {
        g_mouseButtons[g_mouseButtonCount++] = {button, down};
    }
    ReleaseSRWLockExclusive(&g_mouseEventLock);
}

void CaptureOverlayMouseMessage(const MSG& message) {
    switch (message.message) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        QueueMouseButtonEvent(0, true);
        break;
    case WM_LBUTTONUP:
        QueueMouseButtonEvent(0, false);
        break;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
        QueueMouseButtonEvent(1, true);
        break;
    case WM_RBUTTONUP:
        QueueMouseButtonEvent(1, false);
        break;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
        QueueMouseButtonEvent(2, true);
        break;
    case WM_MBUTTONUP:
        QueueMouseButtonEvent(2, false);
        break;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK:
        QueueMouseButtonEvent(GET_XBUTTON_WPARAM(message.wParam) == XBUTTON1 ? 3 : 4, true);
        break;
    case WM_XBUTTONUP:
        QueueMouseButtonEvent(GET_XBUTTON_WPARAM(message.wParam) == XBUTTON1 ? 3 : 4, false);
        break;
    case WM_MOUSEWHEEL:
        g_pendingWheel.fetch_add(static_cast<SHORT>(HIWORD(message.wParam)), std::memory_order_relaxed);
        break;
    case WM_MOUSEHWHEEL:
        g_pendingHWheel.fetch_add(static_cast<SHORT>(HIWORD(message.wParam)), std::memory_order_relaxed);
        break;
    default:
        break;
    }
}

bool IsInputMessage(UINT message) {
    return (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) ||
           (message >= WM_KEYFIRST && message <= WM_KEYLAST);
}

bool IsKeyboardMessage(UINT message) {
    return message >= WM_KEYFIRST && message <= WM_KEYLAST;
}

bool IsConfiguredOverlayHotkey(int key) {
    return IsOverlayHotkeyVirtualKey(key, settings::ActiveInput());
}

bool IsMovementVirtualKey(int key) {
    switch (key) {
    case 'W':
    case 'A':
    case 'S':
    case 'D':
    case VK_UP:
    case VK_DOWN:
    case VK_LEFT:
    case VK_RIGHT:
    case VK_NUMPAD8:
    case VK_NUMPAD2:
    case VK_NUMPAD4:
    case VK_NUMPAD6:
        return true;
    default:
        return false;
    }
}

bool IsOverlayHotkeyMessage(const MSG& message) {
    return (message.message == WM_KEYDOWN || message.message == WM_KEYUP ||
            message.message == WM_SYSKEYDOWN || message.message == WM_SYSKEYUP) &&
           IsConfiguredOverlayHotkey(static_cast<int>(message.wParam));
}

bool IsApplicationCloseAttempt(const MSG& message) {
    if (message.message == WM_CLOSE || message.message == WM_QUERYENDSESSION ||
        message.message == WM_ENDSESSION || message.message == WM_QUIT) {
        return true;
    }
    if (message.message == WM_SYSCOMMAND &&
        (message.wParam & 0xFFF0u) == SC_CLOSE) {
        return true;
    }
    if (message.message == WM_NCLBUTTONDOWN && message.wParam == HTCLOSE) {
        return true;
    }
    return message.message == WM_SYSKEYDOWN && message.wParam == VK_F4 &&
           (message.lParam & (1ll << 29)) != 0;
}

bool IsControllerTopologyMessage(const MSG& message) {
    if (message.message == WM_INPUT_DEVICE_CHANGE) return true;
    if (message.message != WM_DEVICECHANGE) return false;

    return message.wParam == DBT_DEVICEARRIVAL ||
           message.wParam == DBT_DEVICEREMOVECOMPLETE ||
           message.wParam == DBT_DEVNODES_CHANGED;
}

bool IsInputLanguageTransition(const MSG& message) {
    return message.message == WM_INPUTLANGCHANGEREQUEST ||
           (message.message == WM_ACTIVATEAPP &&
            message.wParam != FALSE);
}

BOOL WINAPI GameClipCursor(const RECT* rectangle) {
    if (!g_gameClipCursor) return FALSE;
    return GameInputSuppressed() ? g_gameClipCursor(nullptr) : g_gameClipCursor(rectangle);
}

BOOL WINAPI GameSetCursorPos(int x, int y) {
    if (!g_gameSetCursorPos) return FALSE;
    return GameInputSuppressed() ? TRUE : g_gameSetCursorPos(x, y);
}

BOOL WINAPI GameGetCursorPos(LPPOINT point) {
    if (!g_gameGetCursorPos || !point) return FALSE;
    if (GameInputSuppressed()) {
        point->x = g_frozenCursorX.load(std::memory_order_relaxed);
        point->y = g_frozenCursorY.load(std::memory_order_relaxed);
        return TRUE;
    }

    const BOOL result = g_gameGetCursorPos(point);
    if (result) {
        g_frozenCursorX.store(point->x, std::memory_order_relaxed);
        g_frozenCursorY.store(point->y, std::memory_order_relaxed);
    }
    return result;
}

HWND WINAPI GameSetCapture(HWND window) {
    if (!g_gameSetCapture) return nullptr;
    return GameInputSuppressed() ? GetCapture() : g_gameSetCapture(window);
}

int WINAPI GameShowCursor(BOOL show) {
    if (!g_gameShowCursor) return 0;
    if (overlay::IsOpen()) {
        // End the game's normalization loop without touching USER32's cursor counter
        return show ? 0 : -1;
    }
    // Preserve USER32's counter; returning zero here would hang the game's
    // while (ShowCursor(FALSE) >= 0) loop when unfocused
    return g_gameShowCursor(show);
}

SHORT WINAPI GameGetAsyncKeyState(int key) {
    if (!g_gameGetAsyncKeyState) return 0;
    if (GameInputSuppressed() ||
        compat::native_notifications::BlocksGameplayInput() ||
        IsConfiguredOverlayHotkey(key) ||
        (compat::native_notifications::BlocksGameplayMovement() &&
         IsMovementVirtualKey(key))) {
        return 0;
    }
    return g_gameGetAsyncKeyState(key);
}

template <typename PeekMessageFn>
BOOL ProcessPeekMessage(PeekMessageFn original, PeekMessageFn system,
                        LPMSG message, HWND window, UINT minimum,
                        UINT maximum, UINT remove, bool unicodeMessages) {
    NOVAFIX_PROFILE_SAMPLED_NAMED_SCOPE(
        totalTiming, "hook.win32.peek-message-total", 16u);
    if (!original || !message) return FALSE;

    const HWND presentationWindow = overlay::PresentationWindow();
    if (presentationWindow) {
        ApplyOverlayWindowThreadState(presentationWindow);
    }
    game::lr_native_menu::PumpOnWindowThread();

    // Drain suppressed messages inside the hook so a high-rate mouse moving over
    // the overlay does not stall the game's `while (PeekMessage(...))` pump.
    constexpr unsigned kMaxSuppressedPerCall = 64u;
    for (unsigned skipped = 0u; skipped < kMaxSuppressedPerCall; ++skipped) {
        BOOL result = FALSE;
        {
            NOVAFIX_PROFILE_SAMPLED_NAMED_SCOPE(
                originalTiming, "hook.win32.peek-message-original", 16u);
            result = original(message, window, minimum, maximum, remove);
        }
        if (!result) return FALSE;

        // Shut down ImGui before the game begins D3D teardown
        if (IsApplicationCloseAttempt(*message)) {
            overlay::PrepareForApplicationClose();
            return TRUE;
        }

        if (IsInputLanguageTransition(*message) &&
            game::lr_text_editor::HandleInputLanguageMessage(*message)) {
            if ((remove & PM_REMOVE) == 0) {
                MSG discarded{};
                (system ? system : original)(
                    &discarded, window, message->message,
                    message->message, PM_REMOVE);
            }
            continue;
        }

        if (IsControllerTopologyMessage(*message)) {
            overlay_gamepad::NotifyDeviceTopologyChanged();
            game::features::NotifyDeviceTopologyChanged();
        }
        if (message->message == WM_DISPLAYCHANGE ||
            message->message == WM_DPICHANGED ||
            (message->message == WM_ACTIVATEAPP && message->wParam != FALSE)) {
            display::NotifyWindowEnvironmentChanged();
        }

        const bool deactivated =
            (message->message == WM_ACTIVATEAPP && message->wParam == FALSE) ||
            (message->message == WM_ACTIVATE && LOWORD(message->wParam) == WA_INACTIVE);
        const HWND gameWindow = overlay::PresentationWindow();
        if (deactivated || (gameWindow && GetForegroundWindow() != gameWindow)) {
            overlay::CloseForFocusLoss();
        }

        if (message->message == WM_ACTIVATEAPP) {
            NotifyDirectInputFocusChanged(message->wParam != FALSE);
        } else if (message->message == WM_ACTIVATE) {
            NotifyDirectInputFocusChanged(LOWORD(message->wParam) != WA_INACTIVE);
        }

        const bool nativeTextInput =
            game::lr_text_editor::CapturesInput() &&
            IsKeyboardMessage(message->message);
        const bool overlayInput = overlay::CapturesInput() && IsInputMessage(message->message);
        const bool nativeNotificationInput =
            compat::native_notifications::BlocksGameplayInput() &&
            IsInputMessage(message->message);
        const bool backgroundInput = !GameInputHasFocus() && IsInputMessage(message->message);
        if (!nativeTextInput && !overlayInput && !nativeNotificationInput &&
            !backgroundInput &&
            !IsOverlayHotkeyMessage(*message)) {
            return TRUE;
        }

        if (nativeTextInput) {
            if ((message->message == WM_KEYDOWN ||
                 message->message == WM_SYSKEYDOWN) &&
                !IsOverlayHotkeyMessage(*message)) {
                // Report keyboard activity before the text editor suppresses DirectInput
                NotifyActivity(InputSource::KeyboardMouse);
            }
            const bool handled =
                game::lr_text_editor::HandleInputMessage(
                    *message, unicodeMessages);
            if (!handled &&
                (message->message == WM_KEYDOWN ||
                 message->message == WM_SYSKEYDOWN)) {
                TranslateMessage(message);
            }
            if ((remove & PM_REMOVE) == 0) {
                MSG discarded{};
                (system ? system : original)(
                    &discarded, window, message->message,
                    message->message, PM_REMOVE);
            }
            continue;
        }

        if (overlayInput) {
            if (IsKeyboardMessage(message->message) &&
                !IsOverlayHotkeyMessage(*message)) {
                const HWND target = message->hwnd ? message->hwnd : gameWindow;
                overlay::ForwardWin32InputMessage(
                    target, message->message, message->wParam, message->lParam);

                // Generate WM_CHAR here because suppressed keys never reach the game loop
                if (message->message == WM_KEYDOWN ||
                    message->message == WM_SYSKEYDOWN) {
                    TranslateMessage(message);
                }
            } else if (message->message >= WM_MOUSEFIRST &&
                       message->message <= WM_MOUSELAST) {
                CaptureOverlayMouseMessage(*message);
            }
        }

        if ((remove & PM_REMOVE) == 0) {
            MSG discarded{};
            (system ? system : original)(
                &discarded, window, message->message,
                message->message, PM_REMOVE);
        }
    }
    return FALSE;
}

BOOL WINAPI GamePeekMessageA(LPMSG message, HWND window, UINT minimum, UINT maximum, UINT remove) {
    return ProcessPeekMessage(
        g_gamePeekMessageA, g_systemPeekMessageA, message, window,
        minimum, maximum, remove, false);
}

BOOL WINAPI GamePeekMessageW(LPMSG message, HWND window, UINT minimum, UINT maximum, UINT remove) {
    return ProcessPeekMessage(
        g_gamePeekMessageW, g_systemPeekMessageW, message, window,
        minimum, maximum, remove, true);
}

} // namespace

bool GameInputHasFocus() {
    const HWND window = overlay::PresentationWindow();
    if (!window || !IsWindow(window)) return true;
    if (IsIconic(window)) return false;
    const HWND foreground = GetForegroundWindow();
    if (!foreground) return false;
    const HWND gameOwner = GetAncestor(window, GA_ROOTOWNER);
    const HWND foregroundOwner = GetAncestor(foreground, GA_ROOTOWNER);
    return gameOwner && gameOwner == foregroundOwner;
}

bool GameInputSuppressed() {
    const HWND window = overlay::PresentationWindow();
    if (!window || !IsWindow(window)) return false;
    if (!GameInputHasFocus()) return true;
    return (overlay::IsOpen() || game::lr_text_editor::CapturesInput()) &&
           GetForegroundWindow() == window;
}

void InstallWin32Hooks() {
    const HMODULE user32 = GetModuleHandleW(L"USER32.dll");
    if (user32) {
        g_systemPeekMessageA = reinterpret_cast<PeekMessageAFn>(
            GetProcAddress(user32, "PeekMessageA"));
        g_systemPeekMessageW = reinterpret_cast<PeekMessageWFn>(
            GetProcAddress(user32, "PeekMessageW"));
    }
    PatchExecutableImport("USER32.dll", "ClipCursor", reinterpret_cast<void*>(&GameClipCursor),
                          reinterpret_cast<void**>(&g_gameClipCursor));
    PatchExecutableImport("USER32.dll", "SetCursorPos", reinterpret_cast<void*>(&GameSetCursorPos),
                          reinterpret_cast<void**>(&g_gameSetCursorPos));
    PatchExecutableImport("USER32.dll", "GetCursorPos", reinterpret_cast<void*>(&GameGetCursorPos),
                          reinterpret_cast<void**>(&g_gameGetCursorPos));
    PatchExecutableImport("USER32.dll", "SetCapture", reinterpret_cast<void*>(&GameSetCapture),
                          reinterpret_cast<void**>(&g_gameSetCapture));
    PatchExecutableImport("USER32.dll", "ShowCursor", reinterpret_cast<void*>(&GameShowCursor),
                          reinterpret_cast<void**>(&g_gameShowCursor));
    PatchExecutableImport("USER32.dll", "GetAsyncKeyState", reinterpret_cast<void*>(&GameGetAsyncKeyState),
                          reinterpret_cast<void**>(&g_gameGetAsyncKeyState));
    PatchExecutableImport("USER32.dll", "PeekMessageA", reinterpret_cast<void*>(&GamePeekMessageA),
                          reinterpret_cast<void**>(&g_gamePeekMessageA));
    PatchExecutableImport("USER32.dll", "PeekMessageW", reinterpret_cast<void*>(&GamePeekMessageW),
                          reinterpret_cast<void**>(&g_gamePeekMessageW));
}

void FeedOverlayMouse() {
    ImGuiIO& io = ImGui::GetIO();
    POINT cursor{};
    const HWND gameWindow = overlay::PresentationWindow();
    if (GetCursorPos(&cursor) && gameWindow && ScreenToClient(gameWindow, &cursor)) {
        io.AddMousePosEvent(
            static_cast<float>(cursor.x),
            static_cast<float>(cursor.y));
    }

    std::array<QueuedMouseButton, 64> localButtons{};
    std::size_t count = 0u;
    AcquireSRWLockExclusive(&g_mouseEventLock);
    count = g_mouseButtonCount;
    for (std::size_t i = 0u; i < count; ++i) {
        localButtons[i] = g_mouseButtons[i];
    }
    g_mouseButtonCount = 0u;
    ReleaseSRWLockExclusive(&g_mouseEventLock);

    for (std::size_t i = 0u; i < count; ++i) {
        const QueuedMouseButton& ev = localButtons[i];
        if (ev.button >= 0 && ev.button < 5) {
            g_buttonDown[ev.button] = ev.down;
            io.AddMouseButtonEvent(ev.button, ev.down);
        }
    }

    // Reconcile buttons released outside the game window (respecting left-handed mouse).
    const bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
    const int vkForButton[5] = {
        swapped ? VK_RBUTTON : VK_LBUTTON,
        swapped ? VK_LBUTTON : VK_RBUTTON,
        VK_MBUTTON,
        VK_XBUTTON1,
        VK_XBUTTON2,
    };
    for (int b = 0; b < 5; ++b) {
        if (g_buttonDown[b] && (GetAsyncKeyState(vkForButton[b]) & 0x8000) == 0) {
            g_buttonDown[b] = false;
            io.AddMouseButtonEvent(b, false);
        }
    }

    const LONG wheel = g_pendingWheel.exchange(0, std::memory_order_relaxed);
    const LONG hwheel = g_pendingHWheel.exchange(0, std::memory_order_relaxed);
    if (wheel || hwheel) {
        io.AddMouseWheelEvent(
            static_cast<float>(hwheel) / static_cast<float>(WHEEL_DELTA),
            static_cast<float>(wheel) / static_cast<float>(WHEEL_DELTA));
    }
}

void SetOverlayNativeCursorVisible(bool visible) {
    const bool previous =
        g_desiredOverlayCursorVisible.exchange(visible, std::memory_order_acq_rel);
    const HWND gameWindow = overlay::PresentationWindow();
    if (!gameWindow) return;
    if (GetWindowThreadProcessId(gameWindow, nullptr) == GetCurrentThreadId()) {
        ApplyOverlayWindowThreadState(gameWindow);
    } else if (previous != visible) {
        PostMessageW(gameWindow, WM_NULL, 0, 0);
    }
}

void RequestOverlayReleaseCapture() {
    g_releaseCapturePending.store(true, std::memory_order_release);
    const HWND gameWindow = overlay::PresentationWindow();
    if (!gameWindow) return;
    if (GetWindowThreadProcessId(gameWindow, nullptr) == GetCurrentThreadId()) {
        ApplyOverlayWindowThreadState(gameWindow);
    } else {
        PostMessageW(gameWindow, WM_NULL, 0, 0);
    }
}

} // namespace novafix::input
