#pragma once

#include "d3d9/shaders/shader_corrections.h"

#include <d3d9.h>

namespace novafix::d3d9::alpha_shadow_variants {

bool NeedsVariant(const shader_corrections::Resolution& resolution);
const DWORD* FixedDepthBytecode();
void RecordVariant(
    IDirect3DDevice9* device, IDirect3DPixelShader9* original,
    IDirect3DPixelShader9* fixedDepth, HRESULT result);
extern volatile long g_alphaFixedDepthActive;
extern volatile long g_alphaVariantCountFast;
extern IDirect3DPixelShader9* volatile g_fastAlphaOriginal;
extern IDirect3DPixelShader9* volatile g_fastAlphaFixedDepth;

IDirect3DPixelShader9* ResolveFixedDepth(
    IDirect3DPixelShader9* original, bool enabled);

__forceinline IDirect3DPixelShader9* ResolveFixedDepthFast(
    IDirect3DPixelShader9* original) noexcept {
    if (!original || g_alphaFixedDepthActive == 0) return original;
    if (g_alphaVariantCountFast == 1) {
        if (original == g_fastAlphaOriginal) {
            IDirect3DPixelShader9* const fixed = g_fastAlphaFixedDepth;
            return fixed ? fixed : original;
        }
        return original;
    }
    return ResolveFixedDepth(original, true);
}

void SetFixedDepthEnabled(bool enabled);
void ReleaseForDevice(IDirect3DDevice9* device);

} // namespace novafix::d3d9::alpha_shadow_variants
