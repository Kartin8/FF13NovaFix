#include "game/titles/lightning_returns/snapshot/mode_controller.h"

#include "diagnostics/hook_profiler.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/titles/lightning_returns/snapshot/capture_pipeline.h"
#include "game/titles/lightning_returns/snapshot/outerworld_menu.h"
#include "game/titles/lightning_returns/ui/message_window.h"
#include "game/titles/lightning_returns/ui/text_editor/editor.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"

#include <windows.h>
#include <d3d9.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::lr_snapshot {
namespace {

// Bypass SNS checks only for Snapshot call sites
constexpr patch::RelativeCallSite kAvailabilityCalls[6] = {
    {0x338D9Du, {0xE8, 0xEE, 0x47, 0x06, 0x00}},
    {0x3B0877u, {0xE8, 0x14, 0xCD, 0xFE, 0xFF}},
    {0x3F40B0u, {0xE8, 0xDB, 0x94, 0xFA, 0xFF}},
    {0x3F4333u, {0xE8, 0x58, 0x92, 0xFA, 0xFF}},
    {0x3F4460u, {0xE8, 0x2B, 0x91, 0xFA, 0xFF}},
    {0x3F4508u, {0xE8, 0x83, 0x90, 0xFA, 0xFF}},
};

// Restore the Lightning Message field alert ($m_res_atcr_sn + SnsPlate)
// without requiring the dead Outerworld online flag (sub_9243A0(16)).
constexpr patch::RelativeCallSite kLightningMessageAlertCalls[1] = {
    {0x1BB174u, {0xE8, 0xA7, 0x22, 0x1E, 0x00}},
};

constexpr uint32_t kModalStateRva = 0x395C50u;
constexpr uint32_t kFieldConditionRva = 0x276B00u;
constexpr uint32_t kGameStateSlotRva = 0x1F50974u;
constexpr uint32_t kSnapshotContextSlotRva = 0x1F4F130u;

struct GameState {
    BYTE pad_00[2944];
    void* fieldApp; // +2944 (736 * 4)
};
static_assert(offsetof(GameState, fieldApp) == 736u * 4u);

struct SnapshotContext {
    BYTE pad_00[2072];
    void* lockHandle;   // +2072 (518 * 4)
    uint32_t pad_81C;
    uint32_t lockDepth; // +2080 (520 * 4): non-zero intentionally traps in sub_676B00
};
static_assert(offsetof(SnapshotContext, lockHandle) == 518u * 4u);
static_assert(offsetof(SnapshotContext, lockDepth) == 520u * 4u);

using PredicateFn = int (__cdecl*)();
using FieldConditionFn = int (__cdecl*)(int);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
PredicateFn g_modalState = nullptr;
FieldConditionFn g_fieldCondition = nullptr;
const GameState* const* g_gameStateSlot = nullptr;
const SnapshotContext* const* g_snapshotContextSlot = nullptr;
bool g_installed = false;

template <size_t Count>
bool CallSitesMatch(const ImageView& image,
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

bool IsFieldSnapshotReady() {
    const GameState* const state =
        g_gameStateSlot ? *g_gameStateSlot : nullptr;
    if (!state || !state->fieldApp) {
        return false;
    }
    const SnapshotContext* const context =
        g_snapshotContextSlot ? *g_snapshotContextSlot : nullptr;
    if (!context || !context->lockHandle || context->lockDepth != 0u) {
        return false;
    }
    return g_fieldCondition && g_fieldCondition(3) != 0;
}

int __cdecl LightningMessageAlertAvailabilityHook() {
    return IsFieldSnapshotReady() ? 1 : 0;
}

int __cdecl SnapshotAvailabilityHook() {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-availability-total");
    if (!IsFieldSnapshotReady()) return 0;
    return (g_modalState && g_modalState() == 0) ? 1 : 0;
}

void ClearBindings() {
    g_modalState = nullptr;
    g_fieldCondition = nullptr;
    g_gameStateSlot = nullptr;
    g_snapshotContextSlot = nullptr;
    outerworld_menu::ClearBindings();
}

void RollBackInitialization(patch::Transaction& redirects) {
    bool clean = true;
    clean = capture_pipeline::RevertHooks() && clean;
    clean = outerworld_menu::RevertHooks() && clean;

    const bool redirectsClean =
        !redirects.IsApplied() || redirects.Revert();
    if (clean && redirectsClean) {
        ClearBindings();
    }
}

BOOL CALLBACK InitializeFeature(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::SnapshotPhotoMode) ||
        !lr_text_editor::Initialize()) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    const auto modalState = image->At(kModalStateRva, 1u);
    const auto fieldCondition = image->At(kFieldConditionRva, 1u);
    const auto gameStateSlot =
        image->At(kGameStateSlotRva, sizeof(void*));
    const auto snapshotContextSlot =
        image->At(kSnapshotContextSlotRva, sizeof(void*));
    if (!modalState || !fieldCondition || !gameStateSlot ||
        !snapshotContextSlot ||
        !CallSitesMatch(*image, kAvailabilityCalls) ||
        !outerworld_menu::HasExpectedContract(*image) ||
        !capture_pipeline::HasExpectedContract(*image) ||
        !lr_message_window::Bind(*image)) {
        return TRUE;
    }

    const auto bytes = image->Bytes();
    patch::Transaction callPatch(
        "lr-native-offline-snapshot",
        {const_cast<std::byte*>(bytes.data()), bytes.size()},
        patch::registry::Kind::Detour);

    g_modalState = reinterpret_cast<PredicateFn>(
        const_cast<std::byte*>(modalState->data()));
    g_fieldCondition = reinterpret_cast<FieldConditionFn>(
        const_cast<std::byte*>(fieldCondition->data()));
    g_gameStateSlot = reinterpret_cast<const GameState* const*>(
        gameStateSlot->data());
    g_snapshotContextSlot = reinterpret_cast<const SnapshotContext* const*>(
        snapshotContextSlot->data());
    if (!outerworld_menu::Bind(*image)) {
        ClearBindings();
        return TRUE;
    }

    const bool availabilityDefined = patch::AddRelativeCalls(
        callPatch, *image, kAvailabilityCalls,
        reinterpret_cast<const void*>(&SnapshotAvailabilityHook));
    const bool alertDefined =
        !CallSitesMatch(*image, kLightningMessageAlertCalls) ||
        patch::AddRelativeCalls(
            callPatch, *image, kLightningMessageAlertCalls,
            reinterpret_cast<const void*>(
                &LightningMessageAlertAvailabilityHook));
    const bool outerworldDefined =
        outerworld_menu::AddRedirects(callPatch, *image);
    if (!availabilityDefined || !alertDefined || !outerworldDefined ||
        callPatch.Apply() != patch::ApplyStatus::Applied) {
        ClearBindings();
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
    InitOnceExecuteOnce(
        &g_initializeOnce, &InitializeFeature, nullptr, nullptr);
    return g_installed;
}

void OnPresent(IDirect3DDevice9* device) {
    capture_pipeline::OnPresent(device);
}

} // namespace novafix::game::lr_snapshot
