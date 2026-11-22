#include "d3d9/shaders/shader_corrections.h"

#include "diagnostics/log.h"
#include "compat/compatibility.h"
#include "d3d9/shaders/bytecode/alpha_shadow.h"
#include "d3d9/shaders/bytecode/opaque_shadow_fixed_depth.h"
#include "d3d9/shaders/shader_bytecode_identity.h"
#include "d3d9/shaders/shader_variant_table.h"
#include "game/core/game_profile.h"
#include "settings/graphics_settings.h"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace novafix::d3d9::shader_corrections {
namespace {

constexpr std::uint64_t kOpaqueShadowProducerHash =
    0x060B9A63A30B8F34ull;
ShaderVariantTable<IDirect3DPixelShader9> g_opaqueShadowTable;
std::atomic_bool g_opaqueShadowFixedDepthRejected{false};
std::atomic_bool g_shaderReplacementFailureLogged{false};
std::atomic_bool g_opaqueShadowTableFullLogged{false};
std::atomic<OpaqueShadowMode> g_opaqueShadowMode{OpaqueShadowMode::Native};
std::atomic_uint32_t g_opaqueShadowBiasBits{0};

} // namespace

volatile long g_opaqueShadowActive = 0;
volatile long g_opaqueShadowVariantCountFast = 0;
volatile long g_opaqueShadowProducerBoundFlag = 0;
IDirect3DPixelShader9* volatile g_fastOpaqueOriginal = nullptr;
IDirect3DPixelShader9* volatile g_fastOpaqueFixedDepth = nullptr;

namespace {

void SyncOpaqueShadowFastState() noexcept {
    const unsigned count = g_opaqueShadowTable.Count();
    const OpaqueShadowMode mode =
        g_opaqueShadowMode.load(std::memory_order_acquire);
    g_opaqueShadowVariantCountFast = static_cast<long>(count);
    g_opaqueShadowActive =
        (mode != OpaqueShadowMode::Native && count != 0u) ? 1L : 0L;
}

ShaderKind IdentifyOriginalShader(std::uint64_t hash) {
    return hash == 0xE3FFDEC520D824B2ull
        ? ShaderKind::AlphaShadow
        : ShaderKind::Unknown;
}

bool ShouldReplaceShader(ShaderKind kind, bool correctionsEnabled) {
    return correctionsEnabled && kind == ShaderKind::AlphaShadow;
}

const DWORD* ReplacementBytecode(ShaderKind kind) {
    return kind == ShaderKind::AlphaShadow
        ? reinterpret_cast<const DWORD*>(g_alpha_shadow)
        : nullptr;
}

const char* ShaderName(ShaderKind kind) {
    return kind == ShaderKind::AlphaShadow
        ? "alpha-tested shadow"
        : "unknown";
}

void PublishOpaqueShadowProducerBound(bool bound) {
    const long desired = bound ? 1L : 0L;
    if (g_opaqueShadowProducerBoundFlag != desired) {
        g_opaqueShadowProducerBoundFlag = desired;
    }
}

} // namespace

Resolution ResolveBytecode(const DWORD* original) {
    Resolution result{};
    result.bytecode = original;
    if (!original || !game::Supports(game::Capability::ShaderCorrection)) {
        return result;
    }

    const ShaderBytecodeIdentity identity = InspectShaderBytecode(
        reinterpret_cast<const std::uint32_t*>(original));
    if (!identity) return result;

    result.originalHash = identity.hash;
    result.originalBytes = static_cast<unsigned>(identity.bytes);
    result.kind = IdentifyOriginalShader(identity.hash);
    result.name = ShaderName(result.kind);
    const settings::GraphicsSettings graphics = settings::Active();
    const bool correctionsEnabled =
        compat::compatibility::AllowsNovaFixChanges() &&
        graphics.xiii2ShaderCorrections;
    if (!ShouldReplaceShader(result.kind, correctionsEnabled)) {
        return result;
    }

    const DWORD* replacement = ReplacementBytecode(result.kind);
    if (replacement) {
        result.bytecode = replacement;
        result.replaced = true;
    }
    return result;
}

void RecordCreation(const Resolution& resolution,
                    IDirect3DPixelShader9* created, HRESULT result) {
    if (!resolution.replaced) return;

    if (FAILED(result) || !created) {
        if (!g_shaderReplacementFailureLogged.exchange(
                true, std::memory_order_acq_rel)) {
            LogWarning("XIII-2 shader replacement creation failed: %s hash=%016llX result=0x%08lX retry=native-bytecode",
                resolution.name, resolution.originalHash,
                static_cast<unsigned long>(result));
        }
        return;
    }
    g_shaderReplacementFailureLogged.store(
        false, std::memory_order_release);
}

bool NeedsOpaqueShadowVariant(const Resolution& resolution) {
    return resolution.originalHash == kOpaqueShadowProducerHash &&
           resolution.originalBytes == 448u;
}

const DWORD* OpaqueShadowBytecode(OpaqueShadowMode mode) {
    switch (mode) {
    case OpaqueShadowMode::FixedFunctionDepth:
        return reinterpret_cast<const DWORD*>(g_opaque_shadow_fixed_depth);
    case OpaqueShadowMode::Native:
        return nullptr;
    }
    return nullptr;
}

void RecordOpaqueShadowVariant(
    IDirect3DDevice9* device, IDirect3DPixelShader9* original,
    OpaqueShadowMode mode, IDirect3DPixelShader9* variant, HRESULT result) {
    if (!original || mode == OpaqueShadowMode::Native) return;
    if (FAILED(result) || !variant) {
        if (mode == OpaqueShadowMode::FixedFunctionDepth) {
            if (!g_opaqueShadowFixedDepthRejected.exchange(
                    true, std::memory_order_acq_rel)) {
                LogWarning("XIII-2 fixed-depth shadow shader creation failed: mode=%u result=0x%08lX",
                    static_cast<unsigned>(mode),
                    static_cast<unsigned long>(result));
            }
        }
        return;
    }

    if (mode != OpaqueShadowMode::FixedFunctionDepth) return;
    const auto recorded = g_opaqueShadowTable.Record(
        device, original, variant,
        [](const auto& rec, IDirect3DPixelShader9* firstOrig,
           IDirect3DPixelShader9* firstFixed) {
            if (rec.updatedFirst) {
                g_fastOpaqueFixedDepth = firstFixed;
                MemoryBarrier();
                g_fastOpaqueOriginal = firstOrig;
            }
            SyncOpaqueShadowFastState();
        });
    if (recorded.full) {
        if (!g_opaqueShadowTableFullLogged.exchange(
                true, std::memory_order_acq_rel)) {
            LogWarning("XIII-2 fixed-depth shadow shader table full: variant discarded; repeats suppressed");
        }
    }
}

IDirect3DPixelShader9* ResolveOpaqueShadowMode(
    IDirect3DPixelShader9* original) {
    const OpaqueShadowMode mode =
        g_opaqueShadowMode.load(std::memory_order_acquire);
    if (!original || mode == OpaqueShadowMode::Native) {
        PublishOpaqueShadowProducerBound(false);
        return original;
    }

    bool matched = false;
    IDirect3DPixelShader9* const resolved =
        g_opaqueShadowTable.Resolve(original, &matched);
    PublishOpaqueShadowProducerBound(matched);
    return mode == OpaqueShadowMode::FixedFunctionDepth ? resolved : original;
}

void SetOpaqueShadowMode(OpaqueShadowMode mode) {
    AcquireSRWLockExclusive(&g_opaqueShadowTable.Lock());
    g_opaqueShadowMode.store(mode, std::memory_order_release);
    SyncOpaqueShadowFastState();
    ReleaseSRWLockExclusive(&g_opaqueShadowTable.Lock());
}

OpaqueShadowMode GetOpaqueShadowMode() {
    return g_opaqueShadowMode.load(std::memory_order_acquire);
}

bool OpaqueShadowModeAvailable(OpaqueShadowMode mode) {
    if (mode == OpaqueShadowMode::Native) return true;
    return mode == OpaqueShadowMode::FixedFunctionDepth &&
           g_opaqueShadowTable.AnyAvailable();
}

bool OpaqueShadowModeRejected(OpaqueShadowMode mode) {
    return mode == OpaqueShadowMode::FixedFunctionDepth &&
           g_opaqueShadowFixedDepthRejected.load(std::memory_order_acquire);
}

void ObserveOpaqueShadowConstants(std::uint32_t startRegister,
                                  const float* values,
                                  std::uint32_t vectorCount) {
    if (!values || vectorCount == 0u || g_opaqueShadowProducerBoundFlag == 0) {
        return;
    }
    constexpr std::uint32_t biasRegister = 4u;
    const std::uint64_t endRegister =
        static_cast<std::uint64_t>(startRegister) + vectorCount;
    if (startRegister > biasRegister || endRegister <= biasRegister) return;

    const std::size_t floatOffset =
        static_cast<std::size_t>(biasRegister - startRegister) * 4u;
    std::uint32_t bits{};
    std::memcpy(&bits, values + floatOffset, sizeof(bits));
    if (g_opaqueShadowBiasBits.load(std::memory_order_relaxed) != bits) {
        g_opaqueShadowBiasBits.store(bits, std::memory_order_release);
    }
}

std::uint32_t OpaqueShadowBiasBits() {
    return g_opaqueShadowBiasBits.load(std::memory_order_acquire);
}

void ReleaseOpaqueShadowVariantsForDevice(IDirect3DDevice9* device) {
    g_opaqueShadowTable.ReleaseForDevice(
        device,
        [](unsigned remaining, IDirect3DPixelShader9* firstOrig,
           IDirect3DPixelShader9* firstFixed) {
            g_opaqueShadowProducerBoundFlag = 0L;
            g_fastOpaqueFixedDepth = firstFixed;
            MemoryBarrier();
            g_fastOpaqueOriginal = firstOrig;
            g_opaqueShadowVariantCountFast = static_cast<long>(remaining);
            const OpaqueShadowMode mode =
                g_opaqueShadowMode.load(std::memory_order_acquire);
            g_opaqueShadowActive =
                (mode != OpaqueShadowMode::Native && remaining != 0u) ? 1L : 0L;
        });
}

} // namespace novafix::d3d9::shader_corrections
