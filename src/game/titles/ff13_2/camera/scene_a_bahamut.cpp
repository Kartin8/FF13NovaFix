#include "game/titles/ff13_2/camera/scene_a_bahamut.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/shared/timing/frame_pacing.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"
#include "settings/performance_settings.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace novafix::game::xiii2_scene_a_bahamut {
namespace {

constexpr std::uint32_t kAcosContextRva = 0x00129C42u;
constexpr std::uint32_t kAcosCallRva = 0x00129C4Eu;
constexpr std::uint32_t kNativeAcosRva = 0x008EB7F6u;
constexpr std::size_t kCallOffset = kAcosCallRva - kAcosContextRva;

constexpr std::array<std::uint8_t, 24> kAcosContext{
    0xF3, 0x0F, 0x10, 0x84, 0x24, 0x20, 0x02, 0x00,
    0x00, 0x0F, 0x5A, 0xC0, 0xE8, 0xA3, 0x1B, 0x7C,
    0x00, 0x0F, 0x57, 0xD2, 0xF2, 0x0F, 0x5A, 0xC0};
constexpr std::array<std::uint8_t, 5> kAcosCall{
    0xE8, 0xA3, 0x1B, 0x7C, 0x00};

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
std::atomic_bool g_installed{false};
volatile LONG g_enabled{};
[[maybe_unused]] alignas(8) double g_upperBound = 1.0;
[[maybe_unused]] alignas(8) double g_lowerBound = -1.0;
const void* g_nativeAcos{};

// Unrelated NaNs keep their native behavior; only ordered values are
// clamped into [-1.0, 1.0] before tail-jumping to native acos(xmm0).
void __declspec(naked) ClampedAcosStub() {
    __asm {
        cmp dword ptr [g_enabled], 0
        je passthrough
        ucomisd xmm0, xmm0
        jp passthrough
        minsd xmm0, qword ptr [g_upperBound]
        maxsd xmm0, qword ptr [g_lowerBound]
    passthrough:
        jmp dword ptr [g_nativeAcos]
    }
}

BOOL CALLBACK InitializeOnce(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::FramePacing)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    const auto context = image
        ? image->At(kAcosContextRva, kAcosContext.size())
        : std::nullopt;
    const auto nativeAcos = image ? image->At(kNativeAcosRva, 1u)
                                  : std::nullopt;
    if (!image || !context || !nativeAcos ||
        std::memcmp(context->data(), kAcosContext.data(),
                    kAcosContext.size()) != 0) {
        LogWarning("XIII-2 Scene A camera correction disabled: executable contract mismatch");
        return TRUE;
    }

    g_nativeAcos = nativeAcos->data();
    const auto replacement = patch::EncodeRelativeCall32(
        reinterpret_cast<std::uintptr_t>(context->data() + kCallOffset),
        reinterpret_cast<std::uintptr_t>(&ClampedAcosStub));
    if (!replacement) {
        g_nativeAcos = nullptr;
        LogWarning("XIII-2 Scene A camera correction disabled: clamp stub is outside call range");
        return TRUE;
    }

    std::byte* const call = const_cast<std::byte*>(
        context->data() + kCallOffset);
    patch::Transaction transaction(
        "ff13-2-scene-a-bahamut-acos", std::span<std::byte>(call, 5u),
        patch::registry::Kind::Detour);
    if (!transaction.Add(
            0u, std::as_bytes(std::span{kAcosCall}), *replacement)) {
        g_nativeAcos = nullptr;
        LogWarning("XIII-2 Scene A camera correction disabled: invalid call redirect");
        return TRUE;
    }
    const patch::ApplyStatus status = transaction.Apply();
    if (status != patch::ApplyStatus::Applied &&
        status != patch::ApplyStatus::AlreadyApplied) {
        g_nativeAcos = nullptr;
        LogWarning("XIII-2 Scene A camera correction disabled: patch status=%s",
                   patch::ApplyStatusName(status));
        return TRUE;
    }

    g_installed.store(true, std::memory_order_release);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &InitializeOnce, nullptr, nullptr);
    return g_installed.load(std::memory_order_acquire);
}

void Pump() {
    if (!g_installed.load(std::memory_order_acquire)) return;
    const settings::PerformanceSettings profile =
        settings::ActivePerformance();
    const bool enabled = profile.highFpsCorrectness &&
        (profile.frameRateLimit == 0u || profile.frameRateLimit > 30u) &&
        frame_pacing::IsHighRefreshPresentationActive();
    InterlockedExchange(&g_enabled, enabled ? 1 : 0);
}

} // namespace novafix::game::xiii2_scene_a_bahamut
