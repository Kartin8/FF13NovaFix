#include "game/titles/lightning_returns/ui/addon_notification.h"

#include "compat/addons/native_notifications.h"
#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/shared/ui/startup_module_notification.h"
#include "game/titles/lightning_returns/ui/message_window.h"
#include "input/xinput_backend.h"
#include "patch/detour32.h"
#include "settings/performance_settings.h"

#include <windows.h>
#include <xinput.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <string_view>
#include <utility>

namespace novafix::game::lr_addon_notification {
namespace {

constexpr uint32_t kModalStateRva = 0x395C50u;
constexpr uint32_t kCompanyLogoIsRunningRva = 0x004B6690u;
constexpr uint32_t kGuiMessageCloseRva = 0x0043E560u;

constexpr BYTE kCompanyLogoIsRunningPrefix[13] = {
    0x33, 0xC0, 0x83, 0xB9, 0x1C, 0x01, 0x00,
    0x00, 0x06, 0x0F, 0x95, 0xC0, 0xC3};
constexpr BYTE kGuiMessageClosePrefix[16] = {
    0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1, 0x8B, 0x4E,
    0x34, 0x6A, 0x02, 0xE8, 0x70, 0x51, 0xF5, 0xFF};

using PredicateFn = int (__cdecl*)();
using CompanyLogoIsRunningFn = int (__thiscall*)(void*);
using GuiMessageCloseFn = int (__thiscall*)(void*, int);

struct PendingNotification {
    std::wstring message;
    std::wstring signature;
    bool opening;
    bool opened;
    bool closed;
    int openFailures;
    void* product;
};

INIT_ONCE g_installOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_companyLogoDetour;
patch::Detour32 g_messageCloseDetour;
CompanyLogoIsRunningFn g_originalCompanyLogo = nullptr;
GuiMessageCloseFn g_originalMessageClose = nullptr;
volatile LONG g_hooksReady = 0;
PredicateFn g_modalState = nullptr;
SRWLOCK g_lock = SRWLOCK_INIT;
PendingNotification g_pending = {};

bool ConfirmInputReleased() {
    if ((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0) return false;
    uint16_t buttons = 0u;
    return !input::xinput::GetButtons(0u, buttons) ||
           (buttons & XINPUT_GAMEPAD_A) == 0;
}

int __fastcall CompanyLogoHook(void* companyLogo, void*) {
    const int running = g_originalCompanyLogo
        ? g_originalCompanyLogo(companyLogo) : 1;
    if (InterlockedCompareExchange(&g_hooksReady, 0, 0) == 0) return running;
    if (running) return running;

    std::wstring messageToOpen;
    std::wstring signature;
    bool shouldCheckModal = false;

    AcquireSRWLockExclusive(&g_lock);
    if (g_pending.message.empty()) {
        ReleaseSRWLockExclusive(&g_lock);
        return running;
    }
    if (!g_pending.opening && !g_pending.opened) {
        shouldCheckModal = true;
    } else {
        if (!g_pending.opened || !g_pending.closed ||
            !ConfirmInputReleased()) {
            ReleaseSRWLockExclusive(&g_lock);
            return 1;
        }
        signature = std::move(g_pending.signature);
        g_pending = {};
    }
    ReleaseSRWLockExclusive(&g_lock);

    if (shouldCheckModal) {
        if (g_modalState && g_modalState() != 0) return 1;
        std::wstring pendingMessage;
        AcquireSRWLockExclusive(&g_lock);
        if (g_pending.message.empty()) {
            ReleaseSRWLockExclusive(&g_lock);
            return running;
        }
        if (g_pending.opening || g_pending.opened) {
            ReleaseSRWLockExclusive(&g_lock);
            return 1;
        }
        g_pending.opening = true;
        pendingMessage = g_pending.message;
        ReleaseSRWLockExclusive(&g_lock);

        messageToOpen = startup_module_notification::LocalizeHeadingMessage(
            pendingMessage, lr_message_window::Language());
    }

    if (!messageToOpen.empty()) {
        char native[8192];
        void* const product =
            lr_message_window::ConvertText(
                messageToOpen.data(), messageToOpen.size(),
                native, sizeof(native))
                ? lr_message_window::Open(native)
                : nullptr;
        bool gaveUp = false;

        AcquireSRWLockExclusive(&g_lock);
        g_pending.opening = false;
        if (product) {
            g_pending.product = product;
            g_pending.opened = true;
        } else {
            ++g_pending.openFailures;
            constexpr int kMaximumOpenRetries = 30;
            if (g_pending.openFailures >= kMaximumOpenRetries) {
                g_pending = {};
                gaveUp = true;
            }
        }
        ReleaseSRWLockExclusive(&g_lock);

        if (gaveUp) {
            LogWarning("LR startup notification abandoned after repeated open failures to avoid boot softlock");
            return running;
        }
        return 1;
    }

    if (!signature.empty()) {
        (void)settings::SaveLoadedModulesNotificationSignature(signature);
    }
    return running;
}

bool CanOpenPluginNativeMessage() {
    if (!lr_message_window::Available() || !g_modalState ||
        g_modalState() != 0) {
        return false;
    }
    return !HasPending();
}

void* OpenPluginNativeMessage(
    std::wstring_view message,
    const compat::native_notifications::OpenRequest& request,
    bool) {
    char native[8192];
    size_t len = 0u;
    if (!lr_message_window::ConvertText(
            message.data(), message.size(), native, sizeof(native), &len)) {
        return nullptr;
    }
    if (request.mode == NOVAFIX_PLUGIN_NATIVE_NOTIFICATION_TIMED) {
        return lr_message_window::Open(
            native, request.exclusiveInput ? 2 : 10,
            request.horizontalAlignment, request.verticalAlignment);
    }
    if (len + 3u >= sizeof(native)) return nullptr;
    memcpy(native + len, "|OK", 4u);
    return lr_message_window::OpenChoice(
        native, 2,
        request.horizontalAlignment, request.verticalAlignment);
}

int __fastcall MessageCloseHook(void* product, void*, int reason) {
    if (compat::native_notifications::HasActiveNotification() &&
        compat::native_notifications::ShouldSuppressClose(product)) {
        return 0;
    }
    AcquireSRWLockExclusive(&g_lock);
    if (g_pending.opened && g_pending.product == product) {
        g_pending.closed = true;
        g_pending.product = nullptr;
    }
    ReleaseSRWLockExclusive(&g_lock);

    if (compat::native_notifications::HasActiveNotification()) {
        compat::native_notifications::NotifyClosed(product);
    }
    return g_originalMessageClose
        ? g_originalMessageClose(product, reason) : 0;
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::NativeNotifications)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    const auto companyLogo = image->At(
        kCompanyLogoIsRunningRva, sizeof(kCompanyLogoIsRunningPrefix));
    const auto messageClose = image->At(
        kGuiMessageCloseRva, sizeof(kGuiMessageClosePrefix));
    const auto modalState = image->At(kModalStateRva, 1u);
    if (!messageClose || !modalState ||
        !lr_message_window::Bind(*image)) {
        return TRUE;
    }

    g_modalState = reinterpret_cast<PredicateFn>(
        const_cast<std::byte*>(modalState->data()));
    if (!g_messageCloseDetour.Install(
            "lr-post-logo-loaded-modules-close",
            const_cast<std::byte*>(messageClose->data()),
            reinterpret_cast<void*>(&MessageCloseHook),
            {reinterpret_cast<const std::byte*>(kGuiMessageClosePrefix),
             sizeof(kGuiMessageClosePrefix)},
            reinterpret_cast<void**>(&g_originalMessageClose))) {
        g_modalState = nullptr;
        return TRUE;
    }

    compat::native_notifications::RegisterBackend({
        &CanOpenPluginNativeMessage, &OpenPluginNativeMessage,
        &lr_message_window::Close, &lr_message_window::FocusChoice});

    if (companyLogo && g_companyLogoDetour.Install(
            "lr-post-logo-loaded-modules",
            const_cast<std::byte*>(companyLogo->data()),
            reinterpret_cast<void*>(&CompanyLogoHook),
            {reinterpret_cast<const std::byte*>(kCompanyLogoIsRunningPrefix),
             sizeof(kCompanyLogoIsRunningPrefix)},
            reinterpret_cast<void**>(&g_originalCompanyLogo))) {
        InterlockedExchange(&g_hooksReady, 1);
    }
    return TRUE;
}

} // namespace

void Install() {
    InitOnceExecuteOnce(&g_installOnce, &Initialize, nullptr, nullptr);
}

void Queue(std::wstring message, std::wstring signature) {
    if (message.empty()) return;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_pending.message.empty()) {
        ReleaseSRWLockExclusive(&g_lock);
        return;
    }
    g_pending.message = std::move(message);
    g_pending.signature = std::move(signature);
    ReleaseSRWLockExclusive(&g_lock);
    Install();
}

bool HasPending() {
    AcquireSRWLockShared(&g_lock);
    const bool pending =
        !g_pending.message.empty() || g_pending.opening || g_pending.opened;
    ReleaseSRWLockShared(&g_lock);
    return pending;
}

} // namespace novafix::game::lr_addon_notification
