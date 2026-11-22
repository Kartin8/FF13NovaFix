#include "d3d9/shaders/alpha_shadow_variants.h"

#include "d3d9/shaders/bytecode/alpha_shadow_fixed_depth.h"
#include "d3d9/shaders/shader_variant_table.h"

#include <windows.h>

#include <atomic>

namespace novafix::d3d9::alpha_shadow_variants {
namespace {

ShaderVariantTable<IDirect3DPixelShader9> g_table;
std::atomic_bool g_fixedDepthEnabled{false};

} // namespace

volatile long g_alphaFixedDepthActive = 0;
volatile long g_alphaVariantCountFast = 0;
IDirect3DPixelShader9* volatile g_fastAlphaOriginal = nullptr;
IDirect3DPixelShader9* volatile g_fastAlphaFixedDepth = nullptr;

namespace {

void SyncAlphaFastStateLocked(unsigned count) noexcept {
    const bool enabled = g_fixedDepthEnabled.load(std::memory_order_acquire);
    g_alphaVariantCountFast = static_cast<long>(count);
    g_alphaFixedDepthActive = (enabled && count != 0u) ? 1L : 0L;
}

} // namespace

bool NeedsVariant(const shader_corrections::Resolution& resolution) {
    return resolution.kind == ShaderKind::AlphaShadow &&
           resolution.replaced;
}

const DWORD* FixedDepthBytecode() {
    return reinterpret_cast<const DWORD*>(g_alpha_shadow_fixed_depth);
}

void RecordVariant(
    IDirect3DDevice9* device, IDirect3DPixelShader9* original,
    IDirect3DPixelShader9* fixedDepth, HRESULT result) {
    if (!original || FAILED(result) || !fixedDepth) return;
    (void)g_table.Record(
        device, original, fixedDepth,
        [](const auto& recorded, IDirect3DPixelShader9* firstOrig,
           IDirect3DPixelShader9* firstFixed) {
            if (recorded.updatedFirst) {
                g_fastAlphaFixedDepth = firstFixed;
                MemoryBarrier();
                g_fastAlphaOriginal = firstOrig;
            }
            SyncAlphaFastStateLocked(recorded.count);
        });
}

IDirect3DPixelShader9* ResolveFixedDepth(
    IDirect3DPixelShader9* original, bool enabled) {
    if (!enabled || !original) return original;
    return g_table.Resolve(original);
}

void SetFixedDepthEnabled(bool enabled) {
    AcquireSRWLockExclusive(&g_table.Lock());
    g_fixedDepthEnabled.store(enabled, std::memory_order_release);
    SyncAlphaFastStateLocked(g_table.Count());
    ReleaseSRWLockExclusive(&g_table.Lock());
}

void ReleaseForDevice(IDirect3DDevice9* device) {
    g_table.ReleaseForDevice(
        device,
        [](unsigned remaining, IDirect3DPixelShader9* firstOrig,
           IDirect3DPixelShader9* firstFixed) {
            g_fastAlphaFixedDepth = firstFixed;
            MemoryBarrier();
            g_fastAlphaOriginal = firstOrig;
            SyncAlphaFastStateLocked(remaining);
        });
}

} // namespace novafix::d3d9::alpha_shadow_variants
