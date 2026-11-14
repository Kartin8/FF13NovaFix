#include "game/titles/ff13/timing/step_counter_correction.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/transaction.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::ff13_step_counter_correction {
namespace {

constexpr uint32_t kCheckBlockRva = 0x0061CB50u - 0x00400000u;
constexpr uint32_t kDispOffsetInBlock = 0x0Cu;
constexpr uint32_t kVanillaConstRva = 0x010B12D0u - 0x00400000u;
constexpr uint32_t kFrameManagerGlobalRva = 0x02801FACu - 0x00400000u;

constexpr float kVanillaThresholdSq = 0.005f;
constexpr LONG kVanillaThresholdSqBits = 0x3BA3D70AL;
constexpr float kMinSpeedSq = kVanillaThresholdSq * 30.0f * 30.0f;
constexpr int32_t kReferenceFrameMs = 34;

constexpr BYTE kPrefixBytes[]{
    0xF3, 0x0F, 0x10, 0x84, 0x24, 0x0C, 0x01, 0x00, 0x00,
    0x0F, 0x2F, 0x05,
};
constexpr BYTE kSuffixBytes[]{0x76, 0x0B};

struct FrameManager {
    BYTE pad[0x4C];
    int32_t frameMs;
};

static_assert(sizeof(void*) == 4u);
static_assert(sizeof(float) == sizeof(LONG));
static_assert(offsetof(FrameManager, frameMs) == 0x4Cu);
static_assert(sizeof(kPrefixBytes) == kDispOffsetInBlock);

INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
alignas(4) volatile LONG g_thresholdSqBits = kVanillaThresholdSqBits;
FrameManager* const* g_frameManagerGlobal{};
volatile LONG g_active{};

void StoreThreshold(float value) {
    LONG bits{};
    memcpy(&bits, &value, sizeof(bits));
    if (g_thresholdSqBits != bits) {
        InterlockedExchange(&g_thresholdSqBits, bits);
    }
}

BOOL CALLBACK InitializeOnce(PINIT_ONCE, PVOID, PVOID*) {
    const HMODULE module = GetModuleHandleW(nullptr);
    const auto image = ImageView::FromModule(module);
    if (!image || CurrentProfile().title != Title::FinalFantasyXIII ||
        !Supports(Capability::FramePacing)) {
        return TRUE;
    }

    constexpr size_t kBlockSize =
        sizeof(kPrefixBytes) + sizeof(uint32_t) + sizeof(kSuffixBytes);
    const auto block = image->At(kCheckBlockRva, kBlockSize);
    const auto vanillaConst = image->At(kVanillaConstRva, sizeof(float));
    const auto frameMgr = image->At(kFrameManagerGlobalRva, sizeof(FrameManager*));
    if (!block || !vanillaConst || !frameMgr) {
        LogWarning("XIII step counter fix disabled: executable contract mismatch");
        return TRUE;
    }

    float nativeThreshold{};
    memcpy(&nativeThreshold, vanillaConst->data(), sizeof(nativeThreshold));
    const uint32_t expectedDisp = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(vanillaConst->data()));
    BYTE expectedBlock[kBlockSize]{};
    memcpy(expectedBlock, kPrefixBytes, sizeof(kPrefixBytes));
    memcpy(expectedBlock + kDispOffsetInBlock, &expectedDisp, sizeof(expectedDisp));
    memcpy(expectedBlock + kDispOffsetInBlock + sizeof(expectedDisp),
           kSuffixBytes, sizeof(kSuffixBytes));
    if (nativeThreshold != kVanillaThresholdSq ||
        memcmp(block->data(), expectedBlock, sizeof(expectedBlock)) != 0) {
        LogWarning("XIII step counter fix disabled: executable contract mismatch");
        return TRUE;
    }

    using ImageByte = decltype(image->Bytes())::value_type;
    const uint32_t replacementDisp = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(&g_thresholdSqBits));
    BYTE expectedDispBytes[sizeof(uint32_t)]{};
    BYTE replacementDispBytes[sizeof(uint32_t)]{};
    memcpy(expectedDispBytes, &expectedDisp, sizeof(expectedDisp));
    memcpy(replacementDispBytes, &replacementDisp, sizeof(replacementDisp));

    // Redirect comiss xmm0, [0x010B12D0] in FieldPlayerController (0x0061CB59)
    // to our frame-time-scaled squared displacement threshold.
    patch::Transaction tx(
        "ff13-step-counter-threshold",
        {const_cast<ImageByte*>(block->data() + kDispOffsetInBlock),
         sizeof(uint32_t)});
    if (!tx.Add(0u,
                {reinterpret_cast<const ImageByte*>(expectedDispBytes),
                 sizeof(expectedDispBytes)},
                {reinterpret_cast<const ImageByte*>(replacementDispBytes),
                 sizeof(replacementDispBytes)})) {
        LogWarning("XIII step counter fix disabled: transaction build failed");
        return TRUE;
    }

    const patch::ApplyStatus status = tx.Apply();
    if (status != patch::ApplyStatus::Applied &&
        status != patch::ApplyStatus::AlreadyApplied) {
        LogWarning("XIII step counter fix disabled: patch status=%s",
                   patch::ApplyStatusName(status));
        return TRUE;
    }

    g_frameManagerGlobal = reinterpret_cast<FrameManager* const*>(frameMgr->data());
    InterlockedExchange(&g_active, 1L);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_once, &InitializeOnce, nullptr, nullptr);
    return IsActive();
}

void Pump() {
    if (g_active == 0L || !g_frameManagerGlobal) return;
    const FrameManager* const manager = *g_frameManagerGlobal;
    if (!manager) {
        StoreThreshold(kVanillaThresholdSq);
        return;
    }

    const int32_t frameMs = manager->frameMs;
    float thresholdSq = kVanillaThresholdSq;
    if (frameMs > 0 && frameMs < kReferenceFrameMs) {
        const float dt = static_cast<float>(frameMs) * 0.001f;
        thresholdSq = kMinSpeedSq * dt * dt;
        if (thresholdSq > kVanillaThresholdSq) thresholdSq = kVanillaThresholdSq;
    }
    StoreThreshold(thresholdSq);
}

bool IsActive() {
    return g_active != 0L;
}

} // namespace novafix::game::ff13_step_counter_correction
