#pragma once

#include <windows.h>
#include <d3d9.h>

namespace novafix::game::ff13_hw_shadow_pcf {

using CreatePixelShaderFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**);

extern volatile LONG g_activeFast;

void Configure(bool enabled);
void InstallDeviceHooks(IDirect3DDevice9* device);
void OnBeforeReset(IDirect3DDevice9* device);
void OnStateBlockApply() noexcept;

__forceinline bool IsActiveFast() noexcept {
    return g_activeFast != 0;
}

bool IsInstalled() noexcept;
UINT ActiveShadowWidth() noexcept;

// Called from SetTextureHook; returns hwTex if texture is a tracked shadow map.
IDirect3DBaseTexture9* ResolveTexture(IDirect3DDevice9* device, DWORD stage,
                                      IDirect3DBaseTexture9* texture,
                                      bool& swappedOut) noexcept;

// Called from SetSamplerStateHook; returns true if sampler state was overridden.
bool OverrideSamplerState(DWORD stage, D3DSAMPLERSTATETYPE type,
                          DWORD& value) noexcept;

// Called from CreatePixelShaderHook when FF13 hardware shadow PCF is installed.
void OnCreatePixelShader(IDirect3DDevice9* device, const DWORD* bytecode,
                         IDirect3DPixelShader9* origShader,
                         CreatePixelShaderFn origCreate);

// Called from SetPixelShaderHook; returns patched hardware-PCF shader if active
// and keeps bound shadow texture stages synced with shader patched state.
IDirect3DPixelShader9* ResolvePixelShader(
    IDirect3DDevice9* device, IDirect3DPixelShader9* shader) noexcept;

} // namespace novafix::game::ff13_hw_shadow_pcf
