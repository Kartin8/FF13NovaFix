#include "game/titles/lightning_returns/snapshot/mode_controller.h"

#include "diagnostics/hook_profiler.h"
#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/titles/lightning_returns/snapshot/capture_pipeline.h"
#include "game/titles/lightning_returns/snapshot/message_editor_redirect.h"
#include "game/titles/lightning_returns/snapshot/outerworld_menu.h"
#include "game/titles/lightning_returns/ui/message_window.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"

#include <windows.h>
#include <d3d9.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::lr_snapshot {
namespace {

// Bypass SNS checks only for Snapshot call sites
constexpr std::array<patch::RelativeCallSite, 6> kAvailabilityCalls{{
    {0x338D9Du, {0xE8, 0xEE, 0x47, 0x06, 0x00}},
    {0x3B0877u, {0xE8, 0x14, 0xCD, 0xFE, 0xFF}},
    {0x3F40B0u, {0xE8, 0xDB, 0x94, 0xFA, 0xFF}},
    {0x3F4333u, {0xE8, 0x58, 0x92, 0xFA, 0xFF}},
    {0x3F4460u, {0xE8, 0x2B, 0x91, 0xFA, 0xFF}},
    {0x3F4508u, {0xE8, 0x83, 0x90, 0xFA, 0xFF}},
}};

// Restore the Lightning Message field alert ($m_res_atcr_sn + SnsPlate)
// without requiring the dead Outerworld online flag (sub_9243A0(16)).
constexpr std::array<patch::RelativeCallSite, 1> kLightningMessageAlertCalls{{
    {0x1BB174u, {0xE8, 0xA7, 0x22, 0x1E, 0x00}},
}};

constexpr std::uint32_t kModalStateRva = 0x395C50u;
constexpr std::uint32_t kFieldConditionRva = 0x276B00u;
constexpr std::uint32_t kGameStateSlotRva = 0x1F50974u;
constexpr std::uint32_t kSnapshotContextSlotRva = 0x1F4F130u;

using PredicateFn = int (__cdecl*)();
using FieldConditionFn = int (__cdecl*)(int);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
PredicateFn g_modalState{};
FieldConditionFn g_fieldCondition{};
std::uintptr_t* g_gameStateSlot{};
std::uintptr_t* g_snapshotContextSlot{};

bool AvailabilityCallsMatch(const ImageView& image) {
    for (const patch::RelativeCallSite& site : kAvailabilityCalls) {
        const auto bytes = image.At(site.rva, site.expected.size());
        if (!bytes || std::memcmp(bytes->data(), site.expected.data(),
                                  site.expected.size()) != 0) {
            return false;
        }
    }
    return true;
}

bool LightningMessageAlertCallMatches(const ImageView& image) {
    const auto& site = kLightningMessageAlertCalls[0];
    const auto bytes = image.At(site.rva, site.expected.size());
    return bytes &&
           std::memcmp(bytes->data(), site.expected.data(),
                       site.expected.size()) == 0;
}

int __cdecl LightningMessageAlertAvailabilityHook() {
    const std::uintptr_t gameState =
        g_gameStateSlot ? *g_gameStateSlot : 0u;
    if (!gameState) return 0;
    if (*reinterpret_cast<const std::uintptr_t*>(
            gameState + 736u * 4u) == 0u) {
        return 0;
    }
    if (!g_snapshotContextSlot || *g_snapshotContextSlot == 0u) {
        return 0;
    }
    return (g_fieldCondition && g_fieldCondition(3) != 0) ? 1 : 0;
}

int __cdecl SnapshotAvailabilityHook() {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-availability-total");
    const std::uintptr_t gameState =
        g_gameStateSlot ? *g_gameStateSlot : 0u;
    const bool appReady =
        gameState != 0u &&
        *reinterpret_cast<const std::uintptr_t*>(
            gameState + 736u * 4u) != 0u;
    const bool contextReady =
        g_snapshotContextSlot && *g_snapshotContextSlot != 0u;
    const std::uintptr_t context =
        contextReady ? *g_snapshotContextSlot : 0u;
    const bool fieldQueryReady =
        contextReady &&
        *reinterpret_cast<void* const*>(context + 518u * 4u) != nullptr &&
        *reinterpret_cast<const std::uint32_t*>(
            context + 520u * 4u) == 0u;
    const bool fieldAllowsSnapshot =
        fieldQueryReady && g_fieldCondition && g_fieldCondition(3) != 0;
    const bool modal = !g_modalState || g_modalState() != 0;
    const bool available =
        appReady && contextReady && fieldAllowsSnapshot && !modal;
    return available;
}

void ClearBindings() {
    g_modalState = nullptr;
    g_fieldCondition = nullptr;
    g_gameStateSlot = nullptr;
    g_snapshotContextSlot = nullptr;
    outerworld_menu::ClearBindings();
    lr_snapshot_message_editor::ClearBindings();
}

void RollBackInitialization(patch::Transaction& redirects) {
    bool clean = true;
    clean = capture_pipeline::RevertHooks() && clean;
    clean = outerworld_menu::RevertHooks() && clean;

    const bool redirectsClean =
        !redirects.IsApplied() || redirects.Revert();
    if (clean && redirectsClean) {
        ClearBindings();
    } else {
        clean = false;
    }
    if (!clean) {
        LogError("LR Snapshot initialization rollback incomplete: live hook bindings retained");
    }
}

bool g_installed{};

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::SnapshotPhotoMode)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) {
        LogWarning("LR Snapshot disabled: invalid executable image");
        return TRUE;
    }

    const auto modalState = image->At(kModalStateRva, 1u);
    const auto fieldCondition = image->At(kFieldConditionRva, 1u);
    const auto gameStateSlot =
        image->At(kGameStateSlotRva, sizeof(std::uintptr_t));
    const auto snapshotContextSlot =
        image->At(kSnapshotContextSlotRva, sizeof(std::uintptr_t));
    if (!modalState || !fieldCondition || !gameStateSlot ||
        !snapshotContextSlot ||
        !AvailabilityCallsMatch(*image) ||
        !outerworld_menu::HasExpectedContract(*image) ||
        !capture_pipeline::HasExpectedContract(*image) ||
        !lr_snapshot_message_editor::HasExpectedContract(*image) ||
        !lr_message_window::Bind(*image)) {
        LogWarning("LR Snapshot disabled: native contracts unavailable or modified by another mod");
        return TRUE;
    }

    const auto bytes = image->Bytes();
    patch::Transaction callPatch(
        "lr-native-offline-snapshot",
        std::span<std::byte>(const_cast<std::byte*>(bytes.data()),
                            bytes.size()),
        patch::registry::Kind::Detour);

    g_modalState = reinterpret_cast<PredicateFn>(
        const_cast<std::byte*>(modalState->data()));
    g_fieldCondition = reinterpret_cast<FieldConditionFn>(
        const_cast<std::byte*>(fieldCondition->data()));
    g_gameStateSlot = reinterpret_cast<std::uintptr_t*>(
        const_cast<std::byte*>(gameStateSlot->data()));
    g_snapshotContextSlot = reinterpret_cast<std::uintptr_t*>(
        const_cast<std::byte*>(snapshotContextSlot->data()));
    if (!outerworld_menu::Bind(*image)) {
        ClearBindings();
        LogWarning("LR Snapshot disabled: Outerworld menu contracts unavailable");
        return TRUE;
    }

    const bool availabilityDefined = patch::AddRelativeCalls(
        callPatch, *image, kAvailabilityCalls,
        reinterpret_cast<const void*>(&SnapshotAvailabilityHook));
    const bool alertDefined = !LightningMessageAlertCallMatches(*image) ||
        patch::AddRelativeCalls(
            callPatch, *image, kLightningMessageAlertCalls,
            reinterpret_cast<const void*>(
                &LightningMessageAlertAvailabilityHook));
    const bool outerworldDefined =
        outerworld_menu::AddRedirects(callPatch, *image);
    const bool composeMessageDefined =
        lr_snapshot_message_editor::AddRedirects(callPatch, *image);
    if (!availabilityDefined || !alertDefined || !outerworldDefined ||
        !composeMessageDefined ||
        callPatch.Apply() != patch::ApplyStatus::Applied) {
        ClearBindings();
        LogWarning("LR Snapshot disabled: native offline route redirect failed");
        return TRUE;
    }

    if (!outerworld_menu::InstallHooks(*image) ||
        !capture_pipeline::InstallHooks(*image)) {
        RollBackInitialization(callPatch);
        return TRUE;
    }

    g_installed = true;
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &Initialize, nullptr, nullptr);
    return g_installed;
}

void OnPresent(IDirect3DDevice9* device) {
    capture_pipeline::OnPresent(device);
}

} // namespace novafix::game::lr_snapshot
