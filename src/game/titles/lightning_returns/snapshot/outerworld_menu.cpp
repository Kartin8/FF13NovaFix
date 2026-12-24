#include "game/titles/lightning_returns/snapshot/outerworld_menu.h"

#include "diagnostics/hook_profiler.h"
#include "diagnostics/log.h"
#include "game/core/image_view.h"
#include "game/shared/crystal_language.h"
#include "game/titles/lightning_returns/ui/message_window.h"
#include "patch/detour32.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"

#include <windows.h>
#include <d3d9.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

namespace novafix::game::lr_snapshot::outerworld_menu {
namespace {

// SnsMenu normally opens the dead Outerworld confirmation here, then starts SnsPost.
// Replace only this submit call
constexpr patch::RelativeCallSite kOuterworldSubmitCalls[1] = {
    {0x000587EBu, {0xE8, 0xD0, 0xA8, 0xFF, 0xFF}},
};

// Keep profile-less Snapshot; block all rows of the online message menu
constexpr patch::RelativeCallSite kOuterworldCommandCalls[1] = {
    {0x000587C1u, {0xE8, 0x2A, 0xFB, 0xFF, 0xFF}},
};

// Replace SnsModelSnap's #backup restore (which reads an unloaded #backup and
// paints white) with our own render-thread copy of the pause RT
constexpr patch::RelativeCallSite kPauseBackupRefreshCalls[1] = {
    {0x0004F746u, {0xE8, 0x55, 0xA9, 0x36, 0x00}},
};

constexpr uint32_t kSnsMenuUpdateRva = 0x00050480u;
constexpr uint32_t kSnsMenuCloseRva = 0x00052F10u;
constexpr uint32_t kSnsMenuCommandRva = 0x000582F0u;
constexpr uint32_t kPauseRtGetterRva = 0x003BA0B0u;
constexpr uint32_t kBackupSyncRva = 0x003BAD50u;
constexpr uint32_t kD3dDeviceSlotRva = 0x04D0E944u;

constexpr BYTE kSnsMenuUpdatePrefix[16] = {
    0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x0C, 0x56, 0x57,
    0x8B, 0x7D, 0x08, 0x50, 0x57, 0x8B, 0xF1, 0xE8};
constexpr BYTE kSnsMenuClosePrefix[16] = {
    0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1, 0x83, 0xBE,
    0xEC, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x85, 0x8B};
constexpr BYTE kBackupSyncPrefix[6] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x4C};

struct SnsList {
    BYTE pad_00[388];
    int32_t commands[4]; // +388 (0x184)
    BYTE pad_194[116];
    int32_t selection;   // +520 (0x208)
};
static_assert(offsetof(SnsList, commands) == 388u);
static_assert(offsetof(SnsList, selection) == 520u);

// SnsMenu keeps the native Snapshot route and the removed Outerworld post
// workflow in the same object. A negative profile selects the former
struct SnsMenu {
    BYTE pad_00[140];
    SnsList* mainList;     // +140 (0x8C)
    BYTE pad_90[8];
    SnsList* activeList;   // +152 (0x98)
    BYTE pad_9C[88];
    int32_t postFinished;  // +244 (0xF4)
    BYTE pad_F8[28];
    int32_t profileIndex;  // +276 (0x114)
    BYTE pad_118[4];
    int32_t nicknameReady; // +284 (0x11C)
};
static_assert(offsetof(SnsMenu, mainList) == 140u);
static_assert(offsetof(SnsMenu, activeList) == 152u);
static_assert(offsetof(SnsMenu, postFinished) == 244u);
static_assert(offsetof(SnsMenu, profileIndex) == 276u);
static_assert(offsetof(SnsMenu, nicknameReady) == 284u);

struct RenderTargetWrapper {
    BYTE pad_00[0x20];
    IDirect3DSurface9* surface; // +0x20
};
static_assert(offsetof(RenderTargetWrapper, surface) == 0x20u);

using SnsMenuUpdateFn = int (__thiscall*)(SnsMenu*, int, int);
using SnsMenuCloseFn = void (__thiscall*)(SnsMenu*, int);
using SnsMenuCommandFn = void (__thiscall*)(SnsMenu*);
using PauseRtGetterFn = RenderTargetWrapper* (__cdecl*)();
using BackupSyncFn = void (__cdecl*)();

patch::Detour32 g_snsMenuUpdateDetour;
patch::Detour32 g_snsMenuCloseDetour;
patch::Detour32 g_backupSyncDetour;
SnsMenuUpdateFn g_originalSnsMenuUpdate = nullptr;
SnsMenuCloseFn g_originalSnsMenuClose = nullptr;
SnsMenuCommandFn g_originalSnsMenuCommand = nullptr;
PauseRtGetterFn g_getPauseRt = nullptr;
BackupSyncFn g_originalBackupSync = nullptr;
IDirect3DDevice9* const* g_d3dDeviceSlot = nullptr;

PVOID volatile g_offlineSnapshotMenu = nullptr;
PVOID volatile g_capturedMenu = nullptr;
volatile LONG g_capturePauseBg = 0;
volatile LONG g_restorePauseBg = 0;
// render-thread only
IDirect3DSurface9* g_savedPauseBg = nullptr;
IDirect3DDevice9* g_savedPauseBgDevice = nullptr;

constexpr BYTE kXboxXGlyph[2] = {0xF1u, 0x42u};

struct LocalizedOuterworldText {
    const wchar_t* shortMessage;
    const wchar_t* snapshotPrefix;
    const wchar_t* snapshotSuffix;
};

// Ordered by settings::InterfaceLanguage; keep X as a native inline glyph.
constexpr LocalizedOuterworldText kOuterworldTexts[8] = {
    // English
    {L"Maybe someday. Not today.",
     L"Press ", L" in the pause menu to open Snapshot mode. This original Outerworld option is currently unavailable, but has been preserved in case someone restores it in the future."},
    // Japanese
    {L"\x3044\x3064\x304B\x306F\x3002\x4ECA\x65E5\x3067\x306F\x3042\x308A\x307E\x305B\x3093\x3002",
     L"\x30DD\x30FC\x30BA\x30E1\x30CB\x30E5\x30FC\x3067", L"\x3092\x62BC\x3059\x3068\x3001\x30B9\x30CA\x30C3\x30D7\x30B7\x30E7\x30C3\x30C8\x30E2\x30FC\x30C9\x3092\x958B\x3051\x307E\x3059\x3002\x3053\x306E\x65E7Outerworld\x30AA\x30D7\x30B7\x30E7\x30F3\x306F\x73FE\x5728\x5229\x7528\x3067\x304D\x307E\x305B\x3093\x304C\x3001\x5C06\x6765\x8AB0\x304B\x304C\x5FA9\x5143\x3067\x304D\x308B\x3088\x3046\x306B\x6B8B\x3055\x308C\x3066\x3044\x307E\x3059\x3002"},
    // German
    {L"Vielleicht irgendwann. Heute nicht.",
     L"Drucke im Pausenmenu ", L", um den Schnappschussmodus zu offnen. Diese alte Outerworld-Option ist derzeit nicht verfugbar, wurde aber fur eine mogliche spatere Wiederherstellung beibehalten."},
    // French
    {L"Peut-etre un jour. Pas aujourd'hui.",
     L"Appuyez sur ", L" dans le menu de pause pour ouvrir le mode Photo. Cette ancienne option Outerworld est indisponible, mais elle a ete conservee au cas ou quelqu'un la restaurerait un jour."},
    // Italian
    {L"Forse un giorno. Non oggi.",
     L"Premi ", L" nel menu di pausa per aprire la modalita Istantanea. Questa vecchia opzione Outerworld non e disponibile, ma e stata conservata nel caso qualcuno la ripristini in futuro."},
    // Spanish
    {L"Quizas algun dia. Hoy no.",
     L"Pulsa ", L" en el menu de pausa para abrir el modo Instantanea. Esta antigua opcion de Outerworld no esta disponible, pero se ha conservado por si alguien la restaura en el futuro."},
    // Korean
    {L"\xC5B8\xC820\xAC00\xB294 \xB420\xACA0\xC9C0\xB9CC\xB2E4. \xC624\xB298\xC740 \xC544\xB2D9\xB2E4.",
     L"\xC77C\xC2DC \xC815\xC9C0 \xBA54\xB274\xC5D0\xC11C ", L"\xB97C \xB204\xB974\xBA74 \xC2A4\xB0C5\xC0C \xBAA8\xB4DC\xB97C \xC5F4 \xC218 \xC788\xC2B5\xB2C8\xB2E4. \xC774 \xC608\xC804 Outerworld \xC635\xC158\xC740 \xD604\xC7AC \xC0AC\xC6A9\xD560 \xC218 \xC5C6\xC9C0\xB9CC, \xBBF8\xB0C0\xC5D0 \xB204\xAD70\xAC00 \xBCF5\xC6D0\xD560 \xC218 \xC788\xB3C4\xB85D \xB0A8\xACA8 \xB450\xC5C8\xC2B5\xB2C8\xB2E4."},
    // Traditional Chinese
    {L"\x4E5F\x8A31\x6709\x4E00\x5929\x3002\x4F46\x4E0D\x662F\x4ECA\x5929\x3002",
     L"\x5728\x66AB\x505C\x9078\x55AE\x4E2D\x6309\x4E0B", L"\x5373\x53EF\x958B\x555F\x5FEB\x7167\x6A21\x5F0F\x3002\x6B64\x820A Outerworld \x9078\x9805\x76EE\x524D\x7121\x6CD5\x4F7F\x7528\xFF0C\x4F46\x4ECD\x4FDD\x7559\x4EE5\x4FBF\x672A\x4F86\x6709\x4EBA\x80FD\x5920\x5FA9\x539F\x6B64\x529F\x80FD\x3002"},
};

bool IsOfflineSnapshotMenu(const SnsMenu* menu) {
    return menu && menu->profileIndex < 0;
}

int SelectedSnsMenuCommand(const SnsMenu* menu) {
    if (!menu || !menu->mainList || menu->activeList != menu->mainList) {
        return -1;
    }
    const int32_t selection = menu->mainList->selection;
    if (selection < 0) return 0;
    if (selection > 3) return -1;
    return menu->mainList->commands[selection];
}

int __fastcall SnsMenuUpdateHook(SnsMenu* menu, void*, int a2, int a3) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-menu-update-total");
    const SnsMenuUpdateFn original = g_originalSnsMenuUpdate;
    if (!original) return 0;

    if (menu) {
        // Satisfy the offline nickname prerequisite before native UI builds a prompt
        menu->nicknameReady = 1;
        // Snapshot the gameplay pause RT once per SnsMenu instance before SnsModelSnap overwrites it
        if (InterlockedExchangePointer(&g_capturedMenu, menu) != menu) {
            InterlockedExchange(&g_restorePauseBg, 0);
            InterlockedExchange(&g_capturePauseBg, 1);
        }
        if (IsOfflineSnapshotMenu(menu)) {
            InterlockedExchangePointer(&g_offlineSnapshotMenu, menu);
        } else {
            InterlockedCompareExchangePointer(
                &g_offlineSnapshotMenu, nullptr, menu);
        }
    }
    return original(menu, a2, a3);
}

void __fastcall SnsMenuCloseHook(SnsMenu* menu, void*, int playSound) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-menu-close-total");
    const SnsMenuCloseFn original = g_originalSnsMenuClose;
    if (!original) return;

    if (IsOfflineSnapshotMenu(menu)) {
        // Profile-less Snapshot has no post. The successful-post branch is
        // the game's own direct cleanup path
        menu->postFinished = 1;
    }
    original(menu, playSound);
    if (menu) {
        InterlockedCompareExchangePointer(
            &g_offlineSnapshotMenu, nullptr, menu);
        InterlockedCompareExchangePointer(
            &g_capturedMenu, nullptr, menu);
    }
}

const LocalizedOuterworldText& CurrentOuterworldText() {
    return LookupByNativeLanguageId(
        kOuterworldTexts, lr_message_window::Language());
}

bool AppendWideText(char* dst, size_t dstCap, size_t& ioLen,
                    const wchar_t* text) {
    return text &&
           lr_message_window::AppendText(
               dst, dstCap, ioLen, text, wcslen(text));
}

bool BuildOuterworldMessage(bool explainSnapshots,
                            char* dst, size_t dstCap) {
    if (!dst || dstCap == 0u) return false;
    dst[0] = '\0';
    size_t len = 0u;
    const LocalizedOuterworldText& localized = CurrentOuterworldText();
    if (!explainSnapshots) {
        return AppendWideText(dst, dstCap, len, localized.shortMessage) &&
               len > 0u;
    }
    if (!AppendWideText(dst, dstCap, len, localized.snapshotPrefix)) {
        return false;
    }
    if (len + 2u >= dstCap) return false;
    dst[len++] = static_cast<char>(kXboxXGlyph[0]);
    dst[len++] = static_cast<char>(kXboxXGlyph[1]);
    dst[len] = '\0';
    return AppendWideText(dst, dstCap, len, localized.snapshotSuffix);
}

void ShowOuterworldUnavailableMessage(bool explainSnapshots = false) {
    if (!lr_message_window::Available()) return;

    char message[1024];
    if (!BuildOuterworldMessage(explainSnapshots, message, sizeof(message))) {
        return;
    }
    lr_message_window::Open(message);
}

void __fastcall OfflineOuterworldSubmitHook(void*, void*, int) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-offline-submit-total");
    ShowOuterworldUnavailableMessage();
}

void __fastcall OuterworldMenuCommandHook(SnsMenu* menu, void*) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-menu-command-total");
    if (IsOfflineSnapshotMenu(menu)) {
        if (g_originalSnsMenuCommand) g_originalSnsMenuCommand(menu);
        return;
    }
    const int command = SelectedSnsMenuCommand(menu);
    // Native commands: 0 category, 1 message, 2 item, 3 snapshot
    ShowOuterworldUnavailableMessage(command == 0 || command == 3);
}

IDirect3DSurface9* CurrentPauseRtSurface() {
    if (!g_getPauseRt) return nullptr;
    RenderTargetWrapper* const wrapper = g_getPauseRt();
    return wrapper ? wrapper->surface : nullptr;
}

void ReleasePauseBgOnRenderThread() {
    if (g_savedPauseBg) {
        g_savedPauseBg->Release();
        g_savedPauseBg = nullptr;
    }
    g_savedPauseBgDevice = nullptr;
}

void CapturePauseBgOnRenderThread() {
    ReleasePauseBgOnRenderThread();
    if (!g_d3dDeviceSlot || !*g_d3dDeviceSlot) return;
    IDirect3DDevice9* const device = *g_d3dDeviceSlot;
    IDirect3DSurface9* const src = CurrentPauseRtSurface();
    if (!src) return;

    D3DSURFACE_DESC desc = {};
    if (FAILED(src->GetDesc(&desc))) return;

    IDirect3DSurface9* sys = nullptr;
    if (FAILED(device->CreateOffscreenPlainSurface(
            desc.Width, desc.Height, desc.Format,
            D3DPOOL_SYSTEMMEM, &sys, nullptr)) || !sys) {
        return;
    }
    const HRESULT hr = device->GetRenderTargetData(src, sys);
    if (FAILED(hr)) {
        LogWarning("LR pause bg capture failed: hr=0x%08lX", hr);
        sys->Release();
        return;
    }
    g_savedPauseBg = sys;
    g_savedPauseBgDevice = device;
}

void RestorePauseBgOnRenderThread() {
    if (!g_savedPauseBg) return;
    if (g_d3dDeviceSlot && *g_d3dDeviceSlot &&
        *g_d3dDeviceSlot == g_savedPauseBgDevice) {
        IDirect3DDevice9* const device = *g_d3dDeviceSlot;
        IDirect3DSurface9* const dst = CurrentPauseRtSurface();
        if (dst) {
            const HRESULT hr = device->UpdateSurface(
                g_savedPauseBg, nullptr, dst, nullptr);
            if (FAILED(hr)) {
                LogWarning("LR pause bg restore failed: hr=0x%08lX", hr);
            }
        }
    }
    ReleasePauseBgOnRenderThread();
}

void __cdecl PauseBackupRefreshHook() {
    InterlockedExchange(&g_restorePauseBg, 1);
}

void __cdecl BackupSyncHook() {
    if (InterlockedExchange(&g_capturePauseBg, 0) != 0) {
        CapturePauseBgOnRenderThread();
    }
    if (g_originalBackupSync) {
        g_originalBackupSync();
    }
    if (InterlockedExchange(&g_restorePauseBg, 0) != 0) {
        RestorePauseBgOnRenderThread();
    }
}

template <size_t Size>
bool PrefixMatches(const ImageView& image, uint32_t rva,
                   const BYTE (&expected)[Size]) {
    const auto bytes = image.At(rva, Size);
    return bytes && memcmp(bytes->data(), expected, Size) == 0;
}

template <size_t Count>
bool HasCallSites(const ImageView& image,
                  const patch::RelativeCallSite (&sites)[Count]) {
    for (size_t i = 0u; i < Count; ++i) {
        const auto bytes = image.At(sites[i].rva, sites[i].expected.size());
        if (!bytes || memcmp(bytes->data(), sites[i].expected.data(),
                             sites[i].expected.size()) != 0) {
            return false;
        }
    }
    return true;
}

} // namespace

bool HasExpectedContract(const ImageView& image) {
    return PrefixMatches(image, kSnsMenuUpdateRva, kSnsMenuUpdatePrefix) &&
        PrefixMatches(image, kSnsMenuCloseRva, kSnsMenuClosePrefix) &&
        PrefixMatches(image, kBackupSyncRva, kBackupSyncPrefix) &&
        image.At(kSnsMenuCommandRva, 1u) &&
        image.At(kPauseRtGetterRva, 1u) &&
        image.At(kD3dDeviceSlotRva, sizeof(IDirect3DDevice9*)) &&
        HasCallSites(image, kOuterworldSubmitCalls) &&
        HasCallSites(image, kOuterworldCommandCalls) &&
        HasCallSites(image, kPauseBackupRefreshCalls);
}

bool Bind(const ImageView& image) {
    const auto snsMenuCommand = image.At(kSnsMenuCommandRva, 1u);
    const auto pauseRtGetter = image.At(kPauseRtGetterRva, 1u);
    const auto deviceSlot =
        image.At(kD3dDeviceSlotRva, sizeof(IDirect3DDevice9*));
    if (!snsMenuCommand || !pauseRtGetter || !deviceSlot) return false;
    g_originalSnsMenuCommand = reinterpret_cast<SnsMenuCommandFn>(
        const_cast<std::byte*>(snsMenuCommand->data()));
    g_getPauseRt = reinterpret_cast<PauseRtGetterFn>(
        const_cast<std::byte*>(pauseRtGetter->data()));
    g_d3dDeviceSlot = reinterpret_cast<IDirect3DDevice9* const*>(
        deviceSlot->data());
    return true;
}

bool AddRedirects(patch::Transaction& transaction,
                  const ImageView& image) {
    return patch::AddRelativeCalls(
               transaction, image, kOuterworldSubmitCalls,
               reinterpret_cast<const void*>(
                   &OfflineOuterworldSubmitHook)) &&
        patch::AddRelativeCalls(
               transaction, image, kOuterworldCommandCalls,
               reinterpret_cast<const void*>(&OuterworldMenuCommandHook)) &&
        patch::AddRelativeCalls(
               transaction, image, kPauseBackupRefreshCalls,
               reinterpret_cast<const void*>(&PauseBackupRefreshHook));
}

bool InstallHooks(const ImageView& image) {
    const auto snsMenuUpdate =
        image.At(kSnsMenuUpdateRva, sizeof(kSnsMenuUpdatePrefix));
    const auto snsMenuClose =
        image.At(kSnsMenuCloseRva, sizeof(kSnsMenuClosePrefix));
    const auto backupSync =
        image.At(kBackupSyncRva, sizeof(kBackupSyncPrefix));
    if (!snsMenuUpdate || !snsMenuClose || !backupSync) return false;

    if (!g_snsMenuUpdateDetour.Install(
            "lr-offline-snapshot-nickname-bypass",
            const_cast<std::byte*>(snsMenuUpdate->data()),
            reinterpret_cast<void*>(&SnsMenuUpdateHook),
            {reinterpret_cast<const std::byte*>(kSnsMenuUpdatePrefix),
             sizeof(kSnsMenuUpdatePrefix)},
            reinterpret_cast<void**>(&g_originalSnsMenuUpdate))) {
        return false;
    }
    if (!g_snsMenuCloseDetour.Install(
            "lr-offline-snapshot-direct-close",
            const_cast<std::byte*>(snsMenuClose->data()),
            reinterpret_cast<void*>(&SnsMenuCloseHook),
            {reinterpret_cast<const std::byte*>(kSnsMenuClosePrefix),
             sizeof(kSnsMenuClosePrefix)},
            reinterpret_cast<void**>(&g_originalSnsMenuClose))) {
        return false;
    }
    if (!g_backupSyncDetour.Install(
            "lr-offline-snapshot-pause-bg-sync",
            const_cast<std::byte*>(backupSync->data()),
            reinterpret_cast<void*>(&BackupSyncHook),
            {reinterpret_cast<const std::byte*>(kBackupSyncPrefix),
             sizeof(kBackupSyncPrefix)},
            reinterpret_cast<void**>(&g_originalBackupSync))) {
        return false;
    }
    return true;
}

bool RevertHooks() {
    bool clean = true;
    clean = g_backupSyncDetour.RevertAndClear(
                g_originalBackupSync) && clean;
    clean = g_snsMenuCloseDetour.RevertAndClear(
                g_originalSnsMenuClose) && clean;
    clean = g_snsMenuUpdateDetour.RevertAndClear(
                g_originalSnsMenuUpdate) && clean;
    return clean;
}

void ClearBindings() {
    g_originalSnsMenuCommand = nullptr;
    g_getPauseRt = nullptr;
    g_d3dDeviceSlot = nullptr;
    InterlockedExchangePointer(&g_offlineSnapshotMenu, nullptr);
    InterlockedExchangePointer(&g_capturedMenu, nullptr);
    InterlockedExchange(&g_capturePauseBg, 0);
    InterlockedExchange(&g_restorePauseBg, 0);
}

bool HasOfflineSnapshotMenu() {
    return InterlockedCompareExchangePointer(
               &g_offlineSnapshotMenu, nullptr, nullptr) != nullptr;
}

} // namespace novafix::game::lr_snapshot::outerworld_menu
