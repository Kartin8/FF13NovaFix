#include "d3d9/device/device_shader_hooks.h"

#include "diagnostics/hook_profiler.h"
#include "diagnostics/log.h"
#include "d3d9/shaders/alpha_shadow_variants.h"
#include "d3d9/device/device_registry.h"
#include "d3d9/device/mip_lod_bias_controller.h"
#include "d3d9/device/redundant_state_filter.h"
#include "d3d9/shaders/shader_corrections.h"
#include "game/titles/ff13/rendering/shadows/hw_pcf.h"
#include "patch/vtable_cache.h"

#include <windows.h>
#include <d3d9.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace novafix::d3d9::device_shader_hooks {
namespace {

using SetSamplerStateFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);
using CreatePixelShaderFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**);
using SetPixelShaderFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DPixelShader9*);
using SetPixelShaderConstantFFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, const float*, UINT);

enum class Claim : std::uint8_t {
    SamplerState,
    CreatePixelShader,
    PixelShader,
    PixelShaderConstantF,
    Count,
};

constexpr std::size_t kClaimCount = static_cast<std::size_t>(Claim::Count);

struct VtableRecord {
    void** vtable{};
    SetSamplerStateFn setSamplerState{};
    CreatePixelShaderFn createPixelShader{};
    SetPixelShaderFn setPixelShader{};
    SetPixelShaderConstantFFn setPixelShaderConstantF{};
    std::array<patch::registry::ClaimId, kClaimCount> claims{};
};

patch::VtableCache<VtableRecord> g_vtables;

patch::registry::ClaimId* ClaimSlot(VtableRecord& record, Claim claim) {
    return &record.claims[static_cast<std::size_t>(claim)];
}

__forceinline const VtableRecord* FindVtable(IDirect3DDevice9* device) {
    return g_vtables.Find(device);
}

HRESULT STDMETHODCALLTYPE SetSamplerStateHook(
    IDirect3DDevice9* self, DWORD sampler, D3DSAMPLERSTATETYPE type,
    DWORD value) {
    const LONG policyVersion = mip_lod_bias::PolicyVersionFast();
    const bool applyingPending = mip_lod_bias::IsApplyingPendingFast();
    const bool filterActive = redundant_state_filter::IsEnabledFast();
    DWORD adjusted = value;
    const bool hwShadowOverride =
        game::ff13_hw_shadow_pcf::IsActiveFast() &&
        game::ff13_hw_shadow_pcf::OverrideSamplerState(sampler, type, adjusted);
    if (!hwShadowOverride && filterActive && !applyingPending &&
        redundant_state_filter::IsRedundantRawSamplerState(
            self, sampler, type, value, policyVersion)) {
        return D3D_OK;
    }
    if (!hwShadowOverride && !applyingPending &&
        mip_lod_bias::IsAdjustEnabledFast() &&
        type >= D3DSAMP_MINFILTER && type <= D3DSAMP_MAXANISOTROPY &&
        type != D3DSAMP_MAXMIPLEVEL) {
        adjusted = mip_lod_bias::AdjustSamplerState(
            sampler, static_cast<std::uint32_t>(type), value);
    }
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setSamplerState) return D3DERR_INVALIDCALL;
    if (!filterActive) {
        return functions->setSamplerState(self, sampler, type, adjusted);
    }
    return redundant_state_filter::FilterSamplerStateWithRaw(
        self, functions->setSamplerState, sampler, type, value, adjusted,
        policyVersion, !applyingPending && !hwShadowOverride);
}

HRESULT STDMETHODCALLTYPE CreatePixelShaderHook(
    IDirect3DDevice9* self, const DWORD* function,
    IDirect3DPixelShader9** output) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.d3d9.create-pixel-shader-total");
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->createPixelShader) {
        return D3DERR_INVALIDCALL;
    }
    const shader_corrections::Resolution resolution =
        shader_corrections::ResolveBytecode(function);
    if (output) *output = nullptr;
    HRESULT result = functions->createPixelShader(
        self, resolution.bytecode, output);
    IDirect3DPixelShader9* created =
        SUCCEEDED(result) && output ? *output : nullptr;
    shader_corrections::RecordCreation(resolution, created, result);
    if (created && alpha_shadow_variants::NeedsVariant(resolution)) {
        IDirect3DPixelShader9* variant{};
        const HRESULT variantResult = functions->createPixelShader(
            self, alpha_shadow_variants::FixedDepthBytecode(),
            &variant);
        alpha_shadow_variants::RecordVariant(
            self, created, variant, variantResult);
    }
    if (resolution.replaced && FAILED(result)) {
        if (output && *output) {
            (*output)->Release();
            *output = nullptr;
        }
        result = functions->createPixelShader(self, function, output);
        created = SUCCEEDED(result) && output ? *output : nullptr;
    }
    if (created && shader_corrections::NeedsOpaqueShadowVariant(resolution)) {
        constexpr auto mode =
            shader_corrections::OpaqueShadowMode::FixedFunctionDepth;
        IDirect3DPixelShader9* variant{};
        const HRESULT variantResult = functions->createPixelShader(
            self, shader_corrections::OpaqueShadowBytecode(mode), &variant);
        shader_corrections::RecordOpaqueShadowVariant(
            self, created, mode, variant, variantResult);
    }
    if (created && game::ff13_hw_shadow_pcf::IsInstalled()) {
        game::ff13_hw_shadow_pcf::OnCreatePixelShader(
            self, resolution.bytecode, created, functions->createPixelShader);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE SetPixelShaderHook(
    IDirect3DDevice9* self, IDirect3DPixelShader9* shader) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setPixelShader) return D3DERR_INVALIDCALL;
    if (redundant_state_filter::IsRecordingStateBlock(self)) {
        return functions->setPixelShader(self, shader);
    }
    IDirect3DPixelShader9* resolved =
        shader_corrections::ResolveOpaqueShadowFast(shader);
    resolved = alpha_shadow_variants::ResolveFixedDepthFast(resolved);
    if (game::ff13_hw_shadow_pcf::IsActiveFast() &&
        !redundant_state_filter::IsRecordingStateBlock(self)) {
        resolved = game::ff13_hw_shadow_pcf::ResolvePixelShader(self, resolved);
    }
    if (!redundant_state_filter::IsEnabledFast()) {
        return functions->setPixelShader(self, resolved);
    }
    return redundant_state_filter::FilterPixelShader(
        self, functions->setPixelShader, resolved);
}

HRESULT STDMETHODCALLTYPE SetPixelShaderConstantFHook(
    IDirect3DDevice9* self, UINT startRegister, const float* values,
    UINT vectorCount) {
    const VtableRecord* functions = FindVtable(self);
    if (!functions || !functions->setPixelShaderConstantF) {
        return D3DERR_INVALIDCALL;
    }
    const HRESULT result = redundant_state_filter::IsEnabledFast()
        ? redundant_state_filter::FilterPixelShaderConstantF(
              self, functions->setPixelShaderConstantF,
              startRegister, values, vectorCount)
        : functions->setPixelShaderConstantF(
              self, startRegister, values, vectorCount);
    if (SUCCEEDED(result) && shader_corrections::IsOpaqueShadowProducerBound()) {
        shader_corrections::ObserveOpaqueShadowConstants(
            startRegister, values, vectorCount);
    }
    return result;
}

} // namespace

void Install(void** table, const DeviceHookPolicy& policy) {
    (void)g_vtables.RegisterIfAbsent(table, [&](VtableRecord& record) {
        (void)patch::InstallVtableSlot(
            policy.setSamplerState, "d3d9-device:set-sampler-state", table, 69u,
            reinterpret_cast<void*>(&SetSamplerStateHook), record.setSamplerState,
            ClaimSlot(record, Claim::SamplerState));
        (void)patch::InstallVtableSlot(
            policy.createPixelShader, "d3d9-device:create-pixel-shader", table,
            106u, reinterpret_cast<void*>(&CreatePixelShaderHook),
            record.createPixelShader, ClaimSlot(record, Claim::CreatePixelShader));
        (void)patch::InstallVtableSlot(
            policy.setPixelShader, "d3d9-device:set-pixel-shader", table, 107u,
            reinterpret_cast<void*>(&SetPixelShaderHook), record.setPixelShader,
            ClaimSlot(record, Claim::PixelShader));
        (void)patch::InstallVtableSlot(
            policy.setPixelShaderConstantF,
            "d3d9-device:set-pixel-shader-constant-f", table, 109u,
            reinterpret_cast<void*>(&SetPixelShaderConstantFHook),
            record.setPixelShaderConstantF,
            ClaimSlot(record, Claim::PixelShaderConstantF));
        return true;
    });
}

void Reactivate(void** table) {
    const VtableRecord* record = g_vtables.FindByTable(table);
    if (!record) return;
    bool reactivated = true;
    for (const patch::registry::ClaimId claim : record->claims) {
        if (claim && !patch::registry::ReactivateVtableClaim(claim)) {
            reactivated = false;
        }
    }
    if (!reactivated) {
        redundant_state_filter::Configure(false);
        LogError("IDirect3DDevice9 shader-hook reactivation failed: table=%p redundant-state-filter=disabled",
                 table);
    }
}

void MarkDormant(void** table) {
    const VtableRecord* record = g_vtables.FindByTable(table);
    if (!record) return;
    for (const patch::registry::ClaimId claim : record->claims) {
        if (claim) patch::registry::MarkDormant(claim);
    }
}

} // namespace novafix::d3d9::device_shader_hooks
