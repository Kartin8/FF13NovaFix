#include "game/titles/ff13/titan_route_correction.h"

#include "diagnostics/hook_profiler.h"
#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"

#include <windows.h>

#include <intrin.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::ff13_titan_route_correction {
namespace {

static_assert(sizeof(void*) == 4u);

constexpr std::uint32_t kTitanMoveControlUpdateRva = 0x3D6ED0u;
constexpr std::uint32_t kTitanSignedTurnAngleRva = 0x3F1470u;
constexpr std::uint32_t kTitanYawDeadZoneGateRva = 0x3DFB41u;
constexpr std::uint32_t kTitanYawDeadZoneDecisionRva = 0x3DFB49u;
constexpr std::uint32_t kTitanYawAngleReturnRva = 0x3DF8EDu;
constexpr std::uint32_t kFrameManagerGlobalRva = 0x2401FACu;

constexpr std::size_t kActorInternalVtableSlot = 0x124u / sizeof(void*);
constexpr std::size_t kInternalCharacterSpecNameOffset = 0x338u;
constexpr std::int32_t kTitanHighFpsReferenceFrameMs = 34;

constexpr std::array<std::uint8_t, 9> kMoveControlUpdatePrefix{
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x81, 0xEC, 0x30,
};
constexpr std::array<std::uint8_t, 9> kSignedTurnAnglePrefix{
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC, 0x70,
};
constexpr std::array<std::uint8_t, 8> kYawDeadZoneGatePrefix{
    0xF3, 0x0F, 0x10, 0x4D, 0x98, 0x0F, 0x2F, 0xC8,
};

struct FrameManager {
    BYTE pad[0x4C];
    std::int32_t frameMs;
};
static_assert(offsetof(FrameManager, frameMs) == 0x4Cu);

using ActorInternalFn = void*(__thiscall*)(void* actor);
using TitanMoveControlUpdateFn = unsigned int(__thiscall*)(
    void* control, void* actor, int, int);
using TitanSignedTurnAngleFn = float*(__cdecl*)(
    float* output, const void* desiredDirection,
    const void* currentDirection, const void* upDirection);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_titanMoveControlUpdateDetour;
patch::Detour32 g_titanSignedTurnAngleDetour;
patch::Detour32 g_titanYawDeadZoneGateDetour;

TitanMoveControlUpdateFn g_originalTitanMoveControlUpdate{};
TitanSignedTurnAngleFn g_originalTitanSignedTurnAngle{};
void* g_originalTitanYawDeadZoneGate{};
void* g_titanYawDeadZoneDecision{};
void* g_titanYawAngleReturn{};
FrameManager* const* g_frameManagerGlobal{};

thread_local bool g_applyTitanHighFpsCorrection{};
thread_local std::uint32_t g_titanYawDeadZoneBits{};

float ComputeYawDeadZone(float nativeThreshold, float effectiveDelta) {
    constexpr float kNativeFrameSeconds = 1.0f / 30.0f;
    if (!std::isfinite(nativeThreshold) || !std::isfinite(effectiveDelta) ||
        nativeThreshold <= 0.0f || effectiveDelta <= 0.0f) {
        return nativeThreshold;
    }
    const float ratio = (std::min)(1.0f, effectiveDelta / kNativeFrameSeconds);
    return nativeThreshold * ratio;
}

// acos(dot / lengths) loses small turns when the float quotient rounds to 1.
// Compute the same signed planar angle without forming that quotient.
bool TryComputeTurnAngle(const std::array<float, 3>& desired,
                         const std::array<float, 3>& current,
                         const std::array<float, 3>& up,
                         float& angle) {
    for (std::size_t i = 0; i < 3; ++i) {
        if (!std::isfinite(desired[i]) || !std::isfinite(current[i]) ||
            !std::isfinite(up[i])) {
            return false;
        }
    }

    using Vector = std::array<double, 3>;
    const auto cross = [](const Vector& a, const Vector& b) -> Vector {
        return {a[1] * b[2] - a[2] * b[1],
                a[2] * b[0] - a[0] * b[2],
                a[0] * b[1] - a[1] * b[0]};
    };
    const auto dot = [](const Vector& a, const Vector& b) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };

    const Vector axis{up[0], up[1], up[2]};
    const Vector from = cross(axis, {current[0], current[1], current[2]});
    const Vector to = cross(axis, {desired[0], desired[1], desired[2]});
    const double axisSquared = dot(axis, axis);
    if (axisSquared <= 0.0 || dot(from, from) <= 0.0 || dot(to, to) <= 0.0) {
        return false; // Leave degenerate inputs to the original helper.
    }

    const double sine = dot(cross(from, to), axis) / std::sqrt(axisSquared);
    const double cosine = dot(from, to);
    const double magnitude = std::atan2(std::fabs(sine), cosine);
    // Native code uses crossDot < 0, so an exact half-turn (including -0) resolves to +pi.
    const float result = static_cast<float>(sine < 0.0 ? -magnitude : magnitude);
    if (!std::isfinite(result)) return false;
    angle = result;
    return true;
}

bool HasTitanSpecName(const void* object) {
    if (!object) return false;
    return std::memcmp(
        static_cast<const char*>(object) + kInternalCharacterSpecNameOffset,
        "f091", 5u) == 0;
}

bool HasTitanIdentity(void* actor) {
    if (!actor) return false;
    if (HasTitanSpecName(actor)) return true;

    void** vtable{};
    std::memcpy(&vtable, actor, sizeof(vtable));
    if (!vtable || !vtable[kActorInternalVtableSlot]) return false;

    const auto internalMethod =
        reinterpret_cast<ActorInternalFn>(vtable[kActorInternalVtableSlot]);
    return HasTitanSpecName(internalMethod(actor));
}

bool ReadTitanEffectiveDelta(void* actor, std::int32_t milliseconds,
                             float& delta) {
    if (!actor || milliseconds <= 0) return false;
    std::uint32_t actorFlags{};
    float timeScale{};
    std::memcpy(&actorFlags,
                static_cast<const std::byte*>(actor) + 0x6Cu,
                sizeof(actorFlags));
    std::memcpy(&timeScale,
                static_cast<const std::byte*>(actor) + 0x438u,
                sizeof(timeScale));
    if ((actorFlags & 0x20000u) != 0u || !std::isfinite(timeScale)) {
        return false;
    }
    delta = timeScale * static_cast<float>(milliseconds) / 1000.0f;
    return std::isfinite(delta) && delta > 0.0f;
}

float* __cdecl TitanSignedTurnAngleHook(
    float* output, const void* desiredDirection,
    const void* currentDirection, const void* upDirection) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.ff13.titan-turn-angle-total");
    float* result = g_originalTitanSignedTurnAngle
        ? g_originalTitanSignedTurnAngle(output, desiredDirection,
                                         currentDirection, upDirection)
        : output;
    if (!g_applyTitanHighFpsCorrection ||
        _ReturnAddress() != g_titanYawAngleReturn || !result ||
        !std::isfinite(*result) || !desiredDirection || !currentDirection ||
        !upDirection) {
        return result;
    }

    std::array<float, 3> desired{}, current{}, up{};
    std::memcpy(desired.data(), desiredDirection, sizeof(desired));
    std::memcpy(current.data(), currentDirection, sizeof(current));
    std::memcpy(up.data(), upDirection, sizeof(up));
    float stableAngle{};
    if (TryComputeTurnAngle(desired, current, up, stableAngle)) {
        *result = stableAngle;
    }
    return result;
}

bool __cdecl ShouldApplyTitanHighFpsCorrection() {
    return g_applyTitanHighFpsCorrection;
}

std::uint32_t __cdecl TitanYawDeadZoneBits() {
    return g_titanYawDeadZoneBits;
}

void __declspec(naked) TitanYawDeadZoneGateHook() {
    __asm {
        sub esp, 20h
        movups xmmword ptr [esp], xmm0
        movups xmmword ptr [esp + 10h], xmm1
        pushfd
        pushad
        call ShouldApplyTitanHighFpsCorrection
        test al, al
        jnz scaled_dead_zone
        popad
        popfd
        movups xmm0, xmmword ptr [esp]
        movups xmm1, xmmword ptr [esp + 10h]
        add esp, 20h
        jmp dword ptr [g_originalTitanYawDeadZoneGate]
    scaled_dead_zone:
        call TitanYawDeadZoneBits
        mov dword ptr [esp + 34h], eax
        popad
        popfd
        movups xmm0, xmmword ptr [esp]
        movups xmm1, xmmword ptr [esp + 10h]
        add esp, 20h
        comiss xmm1, xmm0
        jmp dword ptr [g_titanYawDeadZoneDecision]
    }
}

unsigned int __fastcall TitanMoveControlUpdateHook(
    void* control, void*, void* actor, int a3, int a4) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.ff13.titan-move-control-total");
    const bool previousCorrection = g_applyTitanHighFpsCorrection;
    const std::uint32_t previousDeadZoneBits = g_titanYawDeadZoneBits;

    bool applyCorrection = false;
    const FrameManager* const frameManager =
        g_frameManagerGlobal ? *g_frameManagerGlobal : nullptr;
    const std::int32_t frameMs = frameManager ? frameManager->frameMs : 0;
    if (control && actor && frameMs > 0 &&
        frameMs < kTitanHighFpsReferenceFrameMs) {
        std::uint32_t packedState{};
        std::uint32_t options{};
        std::memcpy(&packedState,
                    static_cast<const std::byte*>(control) + 0x214u,
                    sizeof(packedState));
        std::memcpy(&options,
                    static_cast<const std::byte*>(control) + 0x180u,
                    sizeof(options));
        float delta{};
        if ((packedState & 0xFFFFu) == 0x0D03u && (options & 2u) == 0u &&
            HasTitanIdentity(actor) &&
            ReadTitanEffectiveDelta(actor, frameMs, delta)) {
            const float threshold = ComputeYawDeadZone(0.001f, delta);
            std::memcpy(&g_titanYawDeadZoneBits, &threshold, sizeof(threshold));
            applyCorrection = true;
        }
    }

    g_applyTitanHighFpsCorrection = previousCorrection || applyCorrection;
    const unsigned int result = g_originalTitanMoveControlUpdate
        ? g_originalTitanMoveControlUpdate(control, actor, a3, a4) : 0u;
    g_titanYawDeadZoneBits = previousDeadZoneBits;
    g_applyTitanHighFpsCorrection = previousCorrection;
    return result;
}

void RevertTitanSteeringCorrection() {
    if (g_titanYawDeadZoneGateDetour.RevertAndClear(
            g_originalTitanYawDeadZoneGate)) {
        g_titanYawDeadZoneDecision = nullptr;
        g_titanYawAngleReturn = nullptr;
    }
    g_titanSignedTurnAngleDetour.RevertAndClear(
        g_originalTitanSignedTurnAngle);
    g_titanMoveControlUpdateDetour.RevertAndClear(
        g_originalTitanMoveControlUpdate);
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII ||
        !Supports(Capability::TitanRouteCorrection)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) {
        LogWarning("XIII Titan route correction disabled: main image unavailable");
        return TRUE;
    }

    const auto moveControl = image->At(kTitanMoveControlUpdateRva,
                                       kMoveControlUpdatePrefix.size());
    const auto signedTurnAngle = image->At(kTitanSignedTurnAngleRva,
                                           kSignedTurnAnglePrefix.size());
    const auto yawDeadZoneGate = image->At(kTitanYawDeadZoneGateRva,
                                           kYawDeadZoneGatePrefix.size());
    const auto yawDeadZoneDecision = image->At(kTitanYawDeadZoneDecisionRva, 1u);
    const auto yawAngleReturn = image->At(kTitanYawAngleReturnRva, 1u);
    const auto frameManagerGlobal = image->At(kFrameManagerGlobalRva,
                                              sizeof(FrameManager*));
    if (!moveControl || !signedTurnAngle || !yawDeadZoneGate ||
        !yawDeadZoneDecision || !yawAngleReturn || !frameManagerGlobal) {
        LogWarning("XIII Titan high-FPS route correction disabled: contract unavailable");
        return TRUE;
    }

    g_titanYawDeadZoneDecision = const_cast<std::byte*>(
        yawDeadZoneDecision->data());
    g_titanYawAngleReturn = const_cast<std::byte*>(yawAngleReturn->data());
    g_frameManagerGlobal = reinterpret_cast<FrameManager* const*>(
        frameManagerGlobal->data());

    bool installed = g_titanMoveControlUpdateDetour.Install(
        "ff13-titan-move-control",
        const_cast<std::byte*>(moveControl->data()),
        reinterpret_cast<void*>(&TitanMoveControlUpdateHook),
        std::as_bytes(std::span{kMoveControlUpdatePrefix}),
        reinterpret_cast<void**>(&g_originalTitanMoveControlUpdate));
    installed = installed && g_titanSignedTurnAngleDetour.Install(
        "ff13-titan-turn-angle",
        const_cast<std::byte*>(signedTurnAngle->data()),
        reinterpret_cast<void*>(&TitanSignedTurnAngleHook),
        std::as_bytes(std::span{kSignedTurnAnglePrefix}),
        reinterpret_cast<void**>(&g_originalTitanSignedTurnAngle));
    installed = installed && g_titanYawDeadZoneGateDetour.Install(
        "ff13-titan-yaw-dead-zone",
        const_cast<std::byte*>(yawDeadZoneGate->data()),
        reinterpret_cast<void*>(&TitanYawDeadZoneGateHook),
        std::as_bytes(std::span{kYawDeadZoneGatePrefix}),
        &g_originalTitanYawDeadZoneGate);
    if (!installed) {
        RevertTitanSteeringCorrection();
        g_frameManagerGlobal = nullptr;
        LogWarning("XIII Titan high-FPS route correction disabled: hook installation failed");
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &Initialize, nullptr, nullptr);
    return g_titanMoveControlUpdateDetour.IsInstalled();
}

} // namespace novafix::game::ff13_titan_route_correction
