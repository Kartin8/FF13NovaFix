#pragma once

#include <d3d9.h>

#include <stdint.h>

namespace novafix::d3d9::redundant_state_filter {

struct StreamSnapshot {
    LONG generation;
    uint32_t streamEpoch;
    uint32_t declEpoch;
    uint16_t nullStreamMask;
    uint16_t unitFreqMask;
    UINT stream7Freq;
    BYTE stream7FreqValid;
};

using SetRenderStateFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, D3DRENDERSTATETYPE, DWORD);
using SetSamplerStateFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);
using SetTextureFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
using SetPixelShaderFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DPixelShader9*);
using SetVertexShaderFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DVertexShader9*);
using SetVertexShaderConstantBFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, const BOOL*, UINT);
using SetVertexShaderConstantFFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, const float*, UINT);
using SetPixelShaderConstantFFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, const float*, UINT);
using SetStreamSourceFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT);
using SetStreamSourceFreqFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, UINT);
using SetIndicesFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DIndexBuffer9*);
using SetVertexDeclarationFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DVertexDeclaration9*);

extern volatile LONG g_enabledFast;

__forceinline bool IsEnabledFast() noexcept {
    return g_enabledFast != 0;
}

void Configure(bool enabled);
IDirect3DDevice9* ActiveDevice();
IDirect3DDevice9* TrackedDevice();
void BeginFrame(IDirect3DDevice9* device);
void DetachDevice(IDirect3DDevice9* device);
void Invalidate(IDirect3DDevice9* device = nullptr);
void BeginStateBlock(IDirect3DDevice9* device, bool succeeded);
void EndStateBlock(IDirect3DDevice9* device, bool succeeded);
bool IsRecordingStateBlock(IDirect3DDevice9* device);
void InvalidateIndices(IDirect3DDevice9* device);

bool IsRedundantRawSamplerState(IDirect3DDevice9* device, DWORD sampler,
                                D3DSAMPLERSTATETYPE type, DWORD rawValue,
                                LONG policyVersion);
HRESULT FilterSamplerStateWithRaw(IDirect3DDevice9* device,
                                  SetSamplerStateFn orig, DWORD sampler,
                                  D3DSAMPLERSTATETYPE type, DWORD rawValue,
                                  DWORD adjustedValue, LONG policyVersion,
                                  bool recordRaw);
HRESULT FilterRenderState(IDirect3DDevice9* device, SetRenderStateFn orig,
                          D3DRENDERSTATETYPE state, DWORD value);
HRESULT FilterTexture(IDirect3DDevice9* device, SetTextureFn orig,
                      DWORD stage, IDirect3DBaseTexture9* texture);
HRESULT FilterPixelShader(IDirect3DDevice9* device, SetPixelShaderFn orig,
                          IDirect3DPixelShader9* shader);
HRESULT FilterVertexShader(IDirect3DDevice9* device, SetVertexShaderFn orig,
                           IDirect3DVertexShader9* shader);
HRESULT FilterVertexShaderConstantB(IDirect3DDevice9* device,
                                    SetVertexShaderConstantBFn orig,
                                    UINT startRegister, const BOOL* values,
                                    UINT boolCount);
HRESULT FilterVertexShaderConstantF(IDirect3DDevice9* device,
                                    SetVertexShaderConstantFFn orig,
                                    UINT startRegister, const float* values,
                                    UINT vectorCount);
HRESULT FilterPixelShaderConstantF(IDirect3DDevice9* device,
                                   SetPixelShaderConstantFFn orig,
                                   UINT startRegister, const float* values,
                                   UINT vectorCount);
HRESULT FilterStreamSource(IDirect3DDevice9* device, SetStreamSourceFn orig,
                           UINT stream, IDirect3DVertexBuffer9* buffer,
                           UINT offset, UINT stride);
HRESULT FilterStreamSourceFreq(IDirect3DDevice9* device,
                               SetStreamSourceFreqFn orig, UINT stream,
                               UINT setting);
HRESULT FilterIndices(IDirect3DDevice9* device, SetIndicesFn orig,
                      IDirect3DIndexBuffer9* indexBuffer);
HRESULT FilterVertexDeclaration(IDirect3DDevice9* device,
                                SetVertexDeclarationFn orig,
                                IDirect3DVertexDeclaration9* decl);
bool ReadStreamEpochs(IDirect3DDevice9* device, LONG* outGen,
                      uint32_t* outStreamEpoch, uint32_t* outDeclEpoch);
bool ReadTextureEpoch(IDirect3DDevice9* device, LONG* outGen,
                      uint32_t* outTextureEpoch);

bool TryGetRenderState(IDirect3DDevice9* device, D3DRENDERSTATETYPE state,
                       DWORD* outValue);
bool CaptureStreamSnapshot(IDirect3DDevice9* device, StreamSnapshot* out);
void InvalidateVertexDeclaration(IDirect3DDevice9* device);

} // namespace novafix::d3d9::redundant_state_filter
