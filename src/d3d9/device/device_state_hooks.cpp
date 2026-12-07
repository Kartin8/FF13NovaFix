#include "d3d9/device/device_state_hooks.h"

#include "diagnostics/log.h"
#include "d3d9/device/device_registry.h"
#include "d3d9/shaders/minimap_shader_variant.h"
#include "d3d9/shaders/shader_corrections.h"
#include "d3d9/device/redundant_state_filter.h"
#include "game/titles/ff13/rendering/shadows/hw_pcf.h"
#include "game/titles/ff13_2/camera/aspect_ratio.h"
#include "patch/vtable_cache.h"

#include <windows.h>
#include <d3d9.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace novafix::d3d9::device_state_hooks {
namespace {

using SetRenderStateFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, D3DRENDERSTATETYPE, DWORD);
using SetTextureFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
using SetVertexShaderConstantFFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, const float*, UINT);
using SetVertexShaderConstantBFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, const BOOL*, UINT);
using SetVertexShaderFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DVertexShader9*);
using CreateVertexShaderFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**);
using SetVertexDeclarationFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DVertexDeclaration9*);
using SetFvfFn = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD);
using SetStreamSourceFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT);
using SetStreamSourceFreqFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, UINT);
using SetIndicesFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DIndexBuffer9*);
using DrawIndexedPrimitiveUPFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*,
    D3DFORMAT, const void*, UINT);
using CreateStateBlockFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, D3DSTATEBLOCKTYPE, IDirect3DStateBlock9**);
using BeginStateBlockFn = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using EndStateBlockFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DStateBlock9**);
using StateBlockApplyFn = HRESULT (STDMETHODCALLTYPE*)(IDirect3DStateBlock9*);

enum class Claim : std::uint8_t {
    RenderState,
    Texture,
    VertexShaderConstantF,
    VertexShaderConstantB,
    VertexShader,
    CreateVertexShader,
    VertexDeclaration,
    Fvf,
    StreamSource,
    StreamSourceFreq,
    Indices,
    DrawIndexedPrimitiveUp,
    CreateStateBlock,
    BeginStateBlock,
    EndStateBlock,
    Count,
};

constexpr std::size_t kClaimCount = static_cast<std::size_t>(Claim::Count);

struct VtableRecord {
    void** vtable{};
    SetRenderStateFn setRenderState{};
    SetTextureFn setTexture{};
    SetVertexShaderConstantFFn setVertexShaderConstantF{};
    SetVertexShaderConstantBFn setVertexShaderConstantB{};
    SetVertexShaderFn setVertexShader{};
    CreateVertexShaderFn createVertexShader{};
    SetVertexDeclarationFn setVertexDeclaration{};
    SetFvfFn setFvf{};
    SetStreamSourceFn setStreamSource{};
    SetStreamSourceFreqFn setStreamSourceFreq{};
    SetIndicesFn setIndices{};
    DrawIndexedPrimitiveUPFn drawIndexedPrimitiveUP{};
    CreateStateBlockFn createStateBlock{};
    BeginStateBlockFn beginStateBlock{};
    EndStateBlockFn endStateBlock{};
    std::array<patch::registry::ClaimId, kClaimCount> claims{};
};

struct StateBlockVtableRecord {
    void** vtable{};
    StateBlockApplyFn apply{};
    patch::registry::ClaimId claim{};
};

patch::VtableCache<VtableRecord, 4u> g_vtables;
patch::VtableCache<StateBlockVtableRecord, 1u> g_stateBlockVtables;
std::atomic_bool g_stateBlockHookFailureLogged{false};
std::atomic_bool g_minimapShaderFailureLogged{false};
volatile LONG g_minimapVariantBoundAny = 0;
thread_local bool g_minimapVariantBound{};

__forceinline void SetMinimapVariantBound(bool bound) noexcept {
    if (bound) {
        if (!g_minimapVariantBound) {
            g_minimapVariantBound = true;
            InterlockedIncrement(&g_minimapVariantBoundAny);
        }
    } else if (g_minimapVariantBoundAny != 0 && g_minimapVariantBound) {
        g_minimapVariantBound = false;
        InterlockedDecrement(&g_minimapVariantBoundAny);
    }
}

patch::registry::ClaimId* ClaimSlot(VtableRecord& record, Claim claim) {
    return &record.claims[static_cast<std::size_t>(claim)];
}

__forceinline const VtableRecord* FindVtable(IDirect3DDevice9* device) {
    return g_vtables.Find(device);
}

__forceinline const StateBlockVtableRecord* FindStateBlockVtable(
    IDirect3DStateBlock9* stateBlock) {
    return g_stateBlockVtables.Find(stateBlock);
}

HRESULT STDMETHODCALLTYPE StateBlockApplyHook(IDirect3DStateBlock9* self) {
    const StateBlockVtableRecord* record = FindStateBlockVtable(self);
    if (!record || !record->apply) return D3DERR_INVALIDCALL;
    const HRESULT result = record->apply(self);
    if (SUCCEEDED(result)) {
        SetMinimapVariantBound(false);
        shader_corrections::g_opaqueShadowProducerBoundFlag = 0;
        game::ff13_hw_shadow_pcf::OnStateBlockApply();
        redundant_state_filter::Invalidate();
    }
    return result;
}

void TrackStateBlock(IDirect3DStateBlock9* stateBlock) {
    if (!stateBlock) return;
    void** table = *reinterpret_cast<void***>(stateBlock);
    if (!table) return;
    bool installAttempted = false;
    bool installed = false;
    g_stateBlockVtables.RegisterIfAbsent(
        table, [&](StateBlockVtableRecord& record) {
            installAttempted = true;
            installed = patch::InstallVtableSlot(
                true, "d3d9-state-block:apply", table, 5u,
                reinterpret_cast<void*>(&StateBlockApplyHook),
                record.apply, &record.claim);
            return installed;
        });
    if (installAttempted && !installed &&
        !g_stateBlockHookFailureLogged.exchange(true)) {
        LogWarning("D3D9 state block hook failed: redundant-state filtering will fail open");
        redundant_state_filter::Configure(false);
    }
}

HRESULT STDMETHODCALLTYPE SetRenderStateHook(
    IDirect3DDevice9* self, D3DRENDERSTATETYPE state, DWORD value) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setRenderState) return D3DERR_INVALIDCALL;
    return redundant_state_filter::FilterRenderState(
        self, functions->setRenderState, state, value);
}

HRESULT STDMETHODCALLTYPE SetTextureHook(
    IDirect3DDevice9* self, DWORD stage, IDirect3DBaseTexture9* texture) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setTexture) return D3DERR_INVALIDCALL;
    IDirect3DBaseTexture9* effectiveTexture = texture;
    bool hwShadowSwapped = false;
    if (game::ff13_hw_shadow_pcf::IsActiveFast() &&
        !redundant_state_filter::IsRecordingStateBlock(self)) {
        effectiveTexture = game::ff13_hw_shadow_pcf::ResolveTexture(
            self, stage, texture, hwShadowSwapped);
    }
    const HRESULT hr = redundant_state_filter::FilterTexture(
        self, functions->setTexture, stage, effectiveTexture);
    if (hwShadowSwapped && SUCCEEDED(hr)) {
        (void)self->SetSamplerState(stage, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        (void)self->SetSamplerState(stage, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        (void)self->SetSamplerState(stage, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE SetVertexShaderConstantFHook(
    IDirect3DDevice9* self, UINT startRegister, const float* values,
    UINT vectorCount) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setVertexShaderConstantF) {
        return D3DERR_INVALIDCALL;
    }
    const HRESULT result = redundant_state_filter::IsEnabledFast()
        ? redundant_state_filter::FilterVertexShaderConstantF(
              self, functions->setVertexShaderConstantF,
              startRegister, values, vectorCount)
        : functions->setVertexShaderConstantF(
              self, startRegister, values, vectorCount);
    if (SUCCEEDED(result) &&
        g_minimapVariantBoundAny != 0 &&
        game::xiii2_aspect_ratio::IsMinimapClipActive() &&
        startRegister <= 3u && startRegister + vectorCount >= 4u &&
        g_minimapVariantBound) {
        const auto clip =
            game::xiii2_aspect_ratio::CurrentMinimapClipCorrection();
        if (clip.active) {
            (void)(redundant_state_filter::IsEnabledFast()
                ? redundant_state_filter::FilterVertexShaderConstantF(
                      self, functions->setVertexShaderConstantF,
                      254u, clip.constants.data(), 2u)
                : functions->setVertexShaderConstantF(
                      self, 254u, clip.constants.data(), 2u));
        }
    }
    return result;
}

HRESULT STDMETHODCALLTYPE CreateVertexShaderHook(
    IDirect3DDevice9* self, const DWORD* function,
    IDirect3DVertexShader9** output) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->createVertexShader) {
        return D3DERR_INVALIDCALL;
    }
    const HRESULT result = functions->createVertexShader(self, function, output);
    if (FAILED(result) || !output || !*output ||
        !minimap_shader_variant::MatchesNativeVertexShader(function)) {
        return result;
    }
    IDirect3DVertexShader9* corrected{};
    const HRESULT variantResult = functions->createVertexShader(
        self, minimap_shader_variant::CorrectedBytecode(), &corrected);
    if (SUCCEEDED(variantResult) && corrected) {
        minimap_shader_variant::Record(self, *output, corrected);
    } else if (!g_minimapShaderFailureLogged.exchange(true)) {
        LogWarning("XIII-2 minimap clip vertex shader creation failed: result=0x%08lX",
                   static_cast<unsigned long>(variantResult));
    }
    return result;
}

HRESULT STDMETHODCALLTYPE SetVertexShaderHook(
    IDirect3DDevice9* self, IDirect3DVertexShader9* shader) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setVertexShader) return D3DERR_INVALIDCALL;
    if (redundant_state_filter::IsRecordingStateBlock(self)) {
        return functions->setVertexShader(self, shader);
    }
    if (!game::xiii2_aspect_ratio::IsMinimapClipActive()) {
        SetMinimapVariantBound(false);
        if (!redundant_state_filter::IsEnabledFast()) {
            return functions->setVertexShader(self, shader);
        }
        return redundant_state_filter::FilterVertexShader(
            self, functions->setVertexShader, shader);
    }

    const auto clip = game::xiii2_aspect_ratio::CurrentMinimapClipCorrection();
    IDirect3DVertexShader9* const resolved = clip.active
        ? minimap_shader_variant::Resolve(shader) : shader;
    const bool variantBound = clip.active && resolved != shader;
    const HRESULT result = redundant_state_filter::IsEnabledFast()
        ? redundant_state_filter::FilterVertexShader(
              self, functions->setVertexShader, resolved)
        : functions->setVertexShader(self, resolved);
    if (SUCCEEDED(result)) {
        SetMinimapVariantBound(variantBound);
        if (variantBound && functions->setVertexShaderConstantF) {
            (void)(redundant_state_filter::IsEnabledFast()
                ? redundant_state_filter::FilterVertexShaderConstantF(
                      self, functions->setVertexShaderConstantF,
                      254u, clip.constants.data(), 2u)
                : functions->setVertexShaderConstantF(
                      self, 254u, clip.constants.data(), 2u));
        }
    }
    return result;
}

HRESULT STDMETHODCALLTYPE SetStreamSourceHook(
    IDirect3DDevice9* self, UINT stream, IDirect3DVertexBuffer9* buffer,
    UINT offset, UINT stride) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setStreamSource) return D3DERR_INVALIDCALL;
    return redundant_state_filter::FilterStreamSource(
        self, functions->setStreamSource, stream, buffer, offset, stride);
}

HRESULT STDMETHODCALLTYPE SetStreamSourceFreqHook(
    IDirect3DDevice9* self, UINT stream, UINT setting) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setStreamSourceFreq) {
        return D3DERR_INVALIDCALL;
    }
    return redundant_state_filter::FilterStreamSourceFreq(
        self, functions->setStreamSourceFreq, stream, setting);
}

HRESULT STDMETHODCALLTYPE SetIndicesHook(
    IDirect3DDevice9* self, IDirect3DIndexBuffer9* indexBuffer) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setIndices) {
        return D3DERR_INVALIDCALL;
    }
    return redundant_state_filter::FilterIndices(
        self, functions->setIndices, indexBuffer);
}

HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUPHook(
    IDirect3DDevice9* self, D3DPRIMITIVETYPE primitiveType,
    UINT minVertexIndex, UINT numVertices, UINT primitiveCount,
    const void* indexData, D3DFORMAT indexDataFormat,
    const void* vertexStreamZeroData, UINT vertexStreamZeroStride) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->drawIndexedPrimitiveUP) {
        return D3DERR_INVALIDCALL;
    }
    const HRESULT result = functions->drawIndexedPrimitiveUP(
        self, primitiveType, minVertexIndex, numVertices, primitiveCount,
        indexData, indexDataFormat, vertexStreamZeroData,
        vertexStreamZeroStride);
    if (SUCCEEDED(result)) {
        redundant_state_filter::InvalidateIndices(self);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE SetVertexDeclarationHook(
    IDirect3DDevice9* self, IDirect3DVertexDeclaration9* decl) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setVertexDeclaration) {
        return D3DERR_INVALIDCALL;
    }
    return redundant_state_filter::FilterVertexDeclaration(
        self, functions->setVertexDeclaration, decl);
}

HRESULT STDMETHODCALLTYPE SetFvfHook(IDirect3DDevice9* self, DWORD fvf) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setFvf) return D3DERR_INVALIDCALL;
    const HRESULT result = functions->setFvf(self, fvf);
    if (SUCCEEDED(result)) {
        redundant_state_filter::InvalidateVertexDeclaration(self);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE SetVertexShaderConstantBHook(
    IDirect3DDevice9* self, UINT startRegister, const BOOL* values,
    UINT boolCount) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setVertexShaderConstantB) {
        return D3DERR_INVALIDCALL;
    }
    return redundant_state_filter::FilterVertexShaderConstantB(
        self, functions->setVertexShaderConstantB,
        startRegister, values, boolCount);
}

HRESULT STDMETHODCALLTYPE CreateStateBlockHook(
    IDirect3DDevice9* self, D3DSTATEBLOCKTYPE type,
    IDirect3DStateBlock9** output) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->createStateBlock) return D3DERR_INVALIDCALL;
    const HRESULT result = functions->createStateBlock(self, type, output);
    if (SUCCEEDED(result) && output) TrackStateBlock(*output);
    return result;
}

HRESULT STDMETHODCALLTYPE BeginStateBlockHook(IDirect3DDevice9* self) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->beginStateBlock) return D3DERR_INVALIDCALL;
    const HRESULT result = functions->beginStateBlock(self);
    redundant_state_filter::BeginStateBlock(self, SUCCEEDED(result));
    return result;
}

HRESULT STDMETHODCALLTYPE EndStateBlockHook(
    IDirect3DDevice9* self, IDirect3DStateBlock9** output) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->endStateBlock) return D3DERR_INVALIDCALL;
    const HRESULT result = functions->endStateBlock(self, output);
    redundant_state_filter::EndStateBlock(self, SUCCEEDED(result));
    if (SUCCEEDED(result) && output) TrackStateBlock(*output);
    return result;
}

} // namespace

void Install(void** table, const DeviceHookPolicy& policy) {
    bool createStateBlock = true;
    bool beginStateBlock = true;
    bool endStateBlock = true;
    const bool installed = g_vtables.RegisterIfAbsent(
        table, [&](VtableRecord& record) {
            (void)patch::InstallVtableSlot(
                policy.setRenderState,
                "d3d9-device:set-render-state", table, 57u,
                reinterpret_cast<void*>(&SetRenderStateHook),
                record.setRenderState, ClaimSlot(record, Claim::RenderState));
            (void)patch::InstallVtableSlot(
                policy.setTexture, "d3d9-device:set-texture", table,
                65u, reinterpret_cast<void*>(&SetTextureHook),
                record.setTexture, ClaimSlot(record, Claim::Texture));
            (void)patch::InstallVtableSlot(
                policy.setVertexShaderConstantF,
                "d3d9-device:set-vertex-constants", table, 94u,
                reinterpret_cast<void*>(&SetVertexShaderConstantFHook),
                record.setVertexShaderConstantF,
                ClaimSlot(record, Claim::VertexShaderConstantF));
            (void)patch::InstallVtableSlot(
                policy.setVertexShaderConstantB,
                "d3d9-device:set-vertex-constants-b", table, 98u,
                reinterpret_cast<void*>(&SetVertexShaderConstantBHook),
                record.setVertexShaderConstantB,
                ClaimSlot(record, Claim::VertexShaderConstantB));
            (void)patch::InstallVtableSlot(
                policy.createVertexShader,
                "d3d9-device:create-vertex-shader", table, 91u,
                reinterpret_cast<void*>(&CreateVertexShaderHook),
                record.createVertexShader,
                ClaimSlot(record, Claim::CreateVertexShader));
            (void)patch::InstallVtableSlot(
                policy.setVertexShader,
                "d3d9-device:set-vertex-shader", table, 92u,
                reinterpret_cast<void*>(&SetVertexShaderHook),
                record.setVertexShader, ClaimSlot(record, Claim::VertexShader));
            (void)patch::InstallVtableSlot(
                policy.setVertexDeclaration,
                "d3d9-device:set-vertex-declaration", table, 87u,
                reinterpret_cast<void*>(&SetVertexDeclarationHook),
                record.setVertexDeclaration,
                ClaimSlot(record, Claim::VertexDeclaration));
            (void)patch::InstallVtableSlot(
                policy.setFvf,
                "d3d9-device:set-fvf", table, 89u,
                reinterpret_cast<void*>(&SetFvfHook), record.setFvf,
                ClaimSlot(record, Claim::Fvf));
            (void)patch::InstallVtableSlot(
                policy.setStreamSource,
                "d3d9-device:set-stream-source", table, 100u,
                reinterpret_cast<void*>(&SetStreamSourceHook),
                record.setStreamSource, ClaimSlot(record, Claim::StreamSource));
            (void)patch::InstallVtableSlot(
                policy.setStreamSourceFreq,
                "d3d9-device:set-stream-source-freq", table, 102u,
                reinterpret_cast<void*>(&SetStreamSourceFreqHook),
                record.setStreamSourceFreq,
                ClaimSlot(record, Claim::StreamSourceFreq));
            (void)patch::InstallVtableSlot(
                policy.setIndices,
                "d3d9-device:set-indices", table, 104u,
                reinterpret_cast<void*>(&SetIndicesHook),
                record.setIndices, ClaimSlot(record, Claim::Indices));
            (void)patch::InstallVtableSlot(
                policy.setIndices,
                "d3d9-device:draw-indexed-primitive-up", table, 84u,
                reinterpret_cast<void*>(&DrawIndexedPrimitiveUPHook),
                record.drawIndexedPrimitiveUP,
                ClaimSlot(record, Claim::DrawIndexedPrimitiveUp));
            createStateBlock = patch::InstallVtableSlot(
                policy.stateBlocks, "d3d9-device:create-state-block",
                table, 59u, reinterpret_cast<void*>(&CreateStateBlockHook),
                record.createStateBlock,
                ClaimSlot(record, Claim::CreateStateBlock));
            beginStateBlock = patch::InstallVtableSlot(
                policy.stateBlocks, "d3d9-device:begin-state-block",
                table, 60u, reinterpret_cast<void*>(&BeginStateBlockHook),
                record.beginStateBlock,
                ClaimSlot(record, Claim::BeginStateBlock));
            endStateBlock = patch::InstallVtableSlot(
                policy.stateBlocks, "d3d9-device:end-state-block",
                table, 61u, reinterpret_cast<void*>(&EndStateBlockHook),
                record.endStateBlock, ClaimSlot(record, Claim::EndStateBlock));
            return true;
        });

    if (installed && policy.stateBlocks &&
        (!createStateBlock || !beginStateBlock || !endStateBlock)) {
        redundant_state_filter::Configure(false);
    }
}

void Reactivate(void** table) {
    const VtableRecord* record = g_vtables.FindByTable(table);
    bool reactivated = true;
    if (record) {
        for (const patch::registry::ClaimId claim : record->claims) {
            if (claim && !patch::registry::ReactivateVtableClaim(claim)) {
                reactivated = false;
            }
        }
    }
    g_stateBlockVtables.ForEachShared([&](const StateBlockVtableRecord& sb) {
        if (sb.claim && !patch::registry::ReactivateVtableClaim(sb.claim)) {
            reactivated = false;
        }
    });
    if (!reactivated) {
        redundant_state_filter::Configure(false);
        LogError("D3D9 state-hook reactivation failed: table=%p redundant-state-filter=disabled",
                 table);
    }
}

void MarkDormant(void** table) {
    if (const VtableRecord* record = g_vtables.FindByTable(table)) {
        for (const patch::registry::ClaimId claim : record->claims) {
            if (claim) patch::registry::MarkDormant(claim);
        }
    }
    g_stateBlockVtables.ForEachShared([](const StateBlockVtableRecord& sb) {
        if (sb.claim) patch::registry::MarkDormant(sb.claim);
    });
}

} // namespace novafix::d3d9::device_state_hooks
