#include "game/titles/ff13/animation/motion_blend_correction.h"

#include "diagnostics/hook_profiler.h"
#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace novafix::game::ff13_motion_blend_correction {
namespace {

static_assert(sizeof(void*) == 4u);

constexpr std::uint32_t kLayerActivationRva = 0xB928D0u;
constexpr std::uint32_t kEffectiveJointWeightRva = 0xB94040u;
constexpr std::size_t kActivationSlots = 1024u;
constexpr std::size_t kMotionResourceOffset = 0x78u;
constexpr std::size_t kMotionNameLength = 64u;
constexpr DWORD kRampDurationMilliseconds = 200u;
constexpr float kMinimumRampWeight = 0.025f;

bool IsFieldLocomotionResource(std::string_view name) {
    const bool fieldFamily =
        name.find("z_idle") != std::string_view::npos ||
        name.find("z_walk") != std::string_view::npos ||
        name.find("z_run") != std::string_view::npos ||
        name.find("z_turn") != std::string_view::npos;
    if (fieldFamily) return true;

    // Some field enemies switch to generic skeleton locomotion while still visible on the field.
    // Accept s1/s2 names, optionally under the x_ field-enemy namespace, but exclude action resources like summon, attack, appear and encounter.
    if (name.size() < 3u || name[0] != 's' ||
        name[1] < '0' || name[1] > '9') {
        return false;
    }
    std::string_view suffix = name.substr(2u);
    if (suffix.starts_with("x_")) suffix.remove_prefix(2u);
    return suffix.starts_with("idle") || suffix.starts_with("walk") ||
        suffix.starts_with("run") || suffix.starts_with("turn");
}

float ScaleActivatedWeight(float nativeWeight, DWORD elapsedMilliseconds) {
    if (!std::isfinite(nativeWeight) || nativeWeight <= 0.0f ||
        elapsedMilliseconds >= kRampDurationMilliseconds) {
        return nativeWeight;
    }

    const float progress = static_cast<float>(elapsedMilliseconds) /
        static_cast<float>(kRampDurationMilliseconds);
    return nativeWeight * std::max(progress, kMinimumRampWeight);
}

constexpr std::array<std::uint8_t, 9> kLayerActivationPrefix{
    0x83, 0xEC, 0x0C, 0x55, 0x8B, 0xE9, 0x8B, 0x4C, 0x24};
constexpr std::array<std::uint8_t, 9> kEffectiveJointWeightPrefix{
    0x8B, 0x51, 0x38, 0x85, 0xD2, 0x74, 0x10, 0x8B, 0x41};

using LayerActivationFn = void(__thiscall*)(
    void* activator, void* layer, void* channel, std::uint32_t priority);
using EffectiveJointWeightFn = float(__thiscall*)(
    void* layer, std::uint32_t jointIndex);
using MotionResourceNameFn = const char*(__thiscall*)(void* resource);

// Seqlock-protected slot: odd seq means a writer owns the slot.
// Only active locomotion ramps keep layer != 0; slots self-expire after 200 ms.
struct Activation {
    std::atomic_uint32_t seq{};
    std::atomic_uintptr_t layer{};
    std::atomic_uint32_t startedMs{};
};

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_layerActivationDetour;
patch::Detour32 g_effectiveJointWeightDetour;
LayerActivationFn g_originalLayerActivation{};
EffectiveJointWeightFn g_originalEffectiveJointWeight{};
std::array<Activation, kActivationSlots> g_activations{};

std::size_t ActivationSlot(const void* layer) {
    return (reinterpret_cast<std::uintptr_t>(layer) >> 4u) &
        (kActivationSlots - 1u);
}

void RecordActivation(void* layer, bool locomotion) {
    if (!layer) return;
    const auto key = reinterpret_cast<std::uintptr_t>(layer);
    Activation& slot = g_activations[ActivationSlot(layer)];

    if (!locomotion &&
        slot.layer.load(std::memory_order_relaxed) != key) {
        return;
    }

    const DWORD nowMs = locomotion ? GetTickCount() : 0u;
    std::uint32_t seq = slot.seq.load(std::memory_order_relaxed);
    for (;;) {
        if ((seq & 1u) != 0u) {
            YieldProcessor();
            seq = slot.seq.load(std::memory_order_relaxed);
            continue;
        }
        if (slot.seq.compare_exchange_weak(
                seq, seq + 1u, std::memory_order_acquire,
                std::memory_order_relaxed)) {
            break;
        }
    }

    if (locomotion) {
        slot.layer.store(key, std::memory_order_relaxed);
        slot.startedMs.store(nowMs, std::memory_order_relaxed);
    } else if (slot.layer.load(std::memory_order_relaxed) == key) {
        slot.layer.store(0u, std::memory_order_relaxed);
    }
    slot.seq.store(seq + 2u, std::memory_order_release);
}

std::string_view NativeMotionName(const void* layer) {
    if (!layer) return {};
    void* resource{};
    std::memcpy(&resource,
                static_cast<const std::byte*>(layer) + kMotionResourceOffset,
                sizeof(resource));
    if (!resource) return {};

    void** vtable{};
    std::memcpy(&vtable, resource, sizeof(vtable));
    if (!vtable || !vtable[1]) return {};

    const auto nativeName =
        reinterpret_cast<MotionResourceNameFn>(vtable[1]);
    const char* const source = nativeName(resource);
    if (!source || source[0] == '\0') return {};
    const auto* const end = static_cast<const char*>(
        std::memchr(source, '\0', kMotionNameLength));
    const std::size_t length = end
        ? static_cast<std::size_t>(end - source)
        : kMotionNameLength;
    return std::string_view(source, length);
}

void __fastcall LayerActivationHook(void* activator, void*, void* layer,
                                    void* channel,
                                    std::uint32_t priority) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.ff13.motion-layer-activation-total");
    const std::string_view name = NativeMotionName(layer);
    const bool locomotion = !name.empty() && IsFieldLocomotionResource(name);
    RecordActivation(layer, locomotion);
    if (g_originalLayerActivation) {
        g_originalLayerActivation(activator, layer, channel, priority);
    }
}

float __fastcall EffectiveJointWeightHook(void* layer, void*,
                                          std::uint32_t jointIndex) {
    NOVAFIX_PROFILE_SAMPLED_NAMED_SCOPE(
        hookTiming, "hook.ff13.effective-joint-weight-total", 256u);
    EffectiveJointWeightFn original = g_originalEffectiveJointWeight;
    if (!original) return 1.0f;

    const float nativeWeight = original(layer, jointIndex);
    if (!layer) return nativeWeight;

    const auto key = reinterpret_cast<std::uintptr_t>(layer);
    Activation& slot = g_activations[ActivationSlot(layer)];

    const std::uint32_t seq1 = slot.seq.load(std::memory_order_acquire);
    if ((seq1 & 1u) != 0u) return nativeWeight;
    if (slot.layer.load(std::memory_order_relaxed) != key) {
        return nativeWeight;
    }
    const DWORD started = slot.startedMs.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (slot.seq.load(std::memory_order_relaxed) != seq1) {
        return nativeWeight;
    }

    const DWORD elapsed = GetTickCount() - started;
    if (elapsed >= kRampDurationMilliseconds) {
        // Expire slot so subsequent calls skip GetTickCount().
        std::uint32_t expected = seq1;
        if (slot.seq.compare_exchange_strong(
                expected, expected + 1u, std::memory_order_acquire,
                std::memory_order_relaxed)) {
            if (slot.layer.load(std::memory_order_relaxed) == key) {
                slot.layer.store(0u, std::memory_order_relaxed);
            }
            slot.seq.store(expected + 2u, std::memory_order_release);
        }
        return nativeWeight;
    }

    return ScaleActivatedWeight(nativeWeight, elapsed);
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII ||
        !Supports(Capability::MotionBlendCorrection)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) {
        LogWarning("XIII motion blend correction disabled: main image unavailable");
        return TRUE;
    }

    const auto activation = image->At(
        kLayerActivationRva, kLayerActivationPrefix.size());
    const auto effectiveWeight = image->At(
        kEffectiveJointWeightRva, kEffectiveJointWeightPrefix.size());
    const bool activationMatches = activation &&
        std::memcmp(activation->data(), kLayerActivationPrefix.data(),
                    kLayerActivationPrefix.size()) == 0;
    const bool effectiveWeightMatches = effectiveWeight &&
        std::memcmp(effectiveWeight->data(),
                    kEffectiveJointWeightPrefix.data(),
                    kEffectiveJointWeightPrefix.size()) == 0;
    if (!activationMatches || !effectiveWeightMatches) {
        LogWarning("XIII motion blend correction disabled: contract mismatch "
            "activation=%d weight=%d", activationMatches,
            effectiveWeightMatches);
        return TRUE;
    }

    const bool activationInstalled = g_layerActivationDetour.Install(
        "ff13-motion-blend-activation",
        const_cast<std::byte*>(activation->data()),
        reinterpret_cast<void*>(&LayerActivationHook),
        std::as_bytes(std::span{kLayerActivationPrefix}),
        reinterpret_cast<void**>(&g_originalLayerActivation));
    const bool weightInstalled = activationInstalled &&
        g_effectiveJointWeightDetour.Install(
            "ff13-motion-blend-weight",
            const_cast<std::byte*>(effectiveWeight->data()),
            reinterpret_cast<void*>(&EffectiveJointWeightHook),
            std::as_bytes(std::span{kEffectiveJointWeightPrefix}),
            reinterpret_cast<void**>(&g_originalEffectiveJointWeight));
    if (!weightInstalled) {
        if (activationInstalled) {
            g_layerActivationDetour.RevertAndClear(
                g_originalLayerActivation);
        }
        g_originalEffectiveJointWeight = nullptr;
        LogWarning("XIII motion blend correction disabled: hook installation failed");
        return TRUE;
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &Initialize, nullptr, nullptr);
    return g_effectiveJointWeightDetour.IsInstalled();
}

} // namespace novafix::game::ff13_motion_blend_correction
