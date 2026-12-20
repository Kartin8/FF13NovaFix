#include "game/titles/ff13/rendering/shadows/hw_pcf.h"

#include "d3d9/device/redundant_state_filter.h"
#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/titles/ff13/rendering/shadows/hw_pcf_kernel.h"
#include "game/titles/ff13/rendering/shadows/hw_pcf_shader.h"
#include "patch/vtable_cache.h"
#include "settings/graphics_settings.h"

#include <cstdint>

namespace novafix::game::ff13_hw_shadow_pcf {

volatile LONG g_activeFast = 0;

namespace {

using CreateTextureFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
    IDirect3DTexture9**, HANDLE*);
using SetRenderTargetFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
using SetDepthStencilSurfaceFn = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DSurface9*);

struct VtableRecord {
    void** vtable{};
    CreateTextureFn createTexture{};
    SetRenderTargetFn setRenderTarget{};
    SetDepthStencilSurfaceFn setDepthStencilSurface{};
    patch::registry::ClaimId claims[3]{};
};

struct ShadowSlot {
    IDirect3DDevice9* device{};
    IDirect3DTexture9* r32fTex{};
    IDirect3DSurface9* rtSurfKey{}; // non-owning raw pointer for fast RT0 match
    IDirect3DTexture9* hwTex{};
    IDirect3DSurface9* hwSurf{};
    UINT width{};
    UINT height{};
};

constexpr UINT kMaxShadowSlots = 4u;
constexpr UINT kShaderMapCapacity = 8192u; // power of 2
constexpr UINT kShaderMapMask = kShaderMapCapacity - 1u;

struct ShaderEntry {
    IDirect3DPixelShader9* orig{};
    IDirect3DPixelShader9* hwPcf{};
};

patch::VtableCache<VtableRecord> g_vtables;
SRWLOCK g_lock = SRWLOCK_INIT;

volatile LONG g_installed = 0;
volatile LONG g_supported = 0;
volatile LONG g_runtimeEnabled = 0;

ShadowSlot g_slots[kMaxShadowSlots]{};
UINT g_slotCount = 0u;
int g_activeShadowSlot = -1;
IDirect3DSurface9* g_lastGameDS = nullptr;
uint32_t g_hwShadowStageMask = 0u;
int g_boundShadowSlot[16]{
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
};
bool g_currentPsPatched = false;
bool g_syncingStage = false;

ShaderEntry g_shaderMap[kShaderMapCapacity]{};
UINT g_patchedShaderCount = 0u;
UINT g_expandedShaderCount = 0u;
UINT g_patchFailCount = 0u;
UINT g_ctabSeenCount = 0u;
UINT g_shadowCtabSeenCount = 0u;
UINT g_maxPs30Slots = 0u;

void UpdateActiveFast() noexcept {
    const bool active =
        g_installed != 0 && g_supported != 0 &&
        g_runtimeEnabled != 0 && g_slotCount > 0u;
    InterlockedExchange(&g_activeFast, active ? 1 : 0);
}

uint32_t HashPtr(const void* p) noexcept {
    uint32_t x = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p));
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

void StoreShaderVariant(IDirect3DPixelShader9* orig,
                        IDirect3DPixelShader9* hwPcf) noexcept {
    uint32_t idx = HashPtr(orig) & kShaderMapMask;
    int firstFree = -1;
    for (UINT probe = 0u; probe < kShaderMapCapacity; ++probe) {
        ShaderEntry& e = g_shaderMap[idx];
        if (!e.orig) {
            const UINT target = (firstFree >= 0) ? static_cast<UINT>(firstFree) : idx;
            g_shaderMap[target].orig = orig;
            g_shaderMap[target].hwPcf = hwPcf;
            return;
        }
        if (e.orig == orig) {
            if (e.hwPcf && e.hwPcf != hwPcf) {
                e.hwPcf->Release();
            }
            e.hwPcf = hwPcf;
            return;
        }
        if (!e.hwPcf && firstFree < 0) {
            firstFree = static_cast<int>(idx);
        }
        idx = (idx + 1u) & kShaderMapMask;
    }
    if (firstFree >= 0) {
        g_shaderMap[firstFree].orig = orig;
        g_shaderMap[firstFree].hwPcf = hwPcf;
        return;
    }
    if (hwPcf) hwPcf->Release();
}

void EraseShaderVariant(IDirect3DPixelShader9* orig) noexcept {
    uint32_t idx = HashPtr(orig) & kShaderMapMask;
    for (UINT probe = 0u; probe < kShaderMapCapacity; ++probe) {
        ShaderEntry& e = g_shaderMap[idx];
        if (!e.orig) return;
        if (e.orig == orig) {
            if (e.hwPcf) {
                e.hwPcf->Release();
                e.hwPcf = nullptr;
            }
            return;
        }
        idx = (idx + 1u) & kShaderMapMask;
    }
}

IDirect3DPixelShader9* LookupShaderVariantLocked(
    IDirect3DPixelShader9* orig) noexcept {
    uint32_t idx = HashPtr(orig) & kShaderMapMask;
    for (UINT probe = 0u; probe < kShaderMapCapacity; ++probe) {
        const ShaderEntry& e = g_shaderMap[idx];
        if (!e.orig) return nullptr;
        if (e.orig == orig) return e.hwPcf;
        idx = (idx + 1u) & kShaderMapMask;
    }
    return nullptr;
}

void ReleaseShadowSlotsLocked() noexcept {
    for (UINT i = 0u; i < g_slotCount; ++i) {
        if (g_slots[i].hwSurf) g_slots[i].hwSurf->Release();
        if (g_slots[i].hwTex) g_slots[i].hwTex->Release();
        g_slots[i] = {};
    }
    g_slotCount = 0u;
    g_activeShadowSlot = -1;
    g_lastGameDS = nullptr;
    g_hwShadowStageMask = 0u;
    g_currentPsPatched = false;
    for (UINT s = 0u; s < 16u; ++s) g_boundShadowSlot[s] = -1;
    UpdateActiveFast();
}

bool CheckD24X8TextureSupport(IDirect3DDevice9* device) noexcept {
    if (!device) return false;
    IDirect3D9* d3d = nullptr;
    if (FAILED(device->GetDirect3D(&d3d)) || !d3d) return false;
    D3DDEVICE_CREATION_PARAMETERS params{};
    UINT adapter = D3DADAPTER_DEFAULT;
    D3DDEVTYPE devType = D3DDEVTYPE_HAL;
    if (SUCCEEDED(device->GetCreationParameters(&params))) {
        adapter = params.AdapterOrdinal;
        devType = params.DeviceType;
    }
    const HRESULT hr = d3d->CheckDeviceFormat(
        adapter, devType, D3DFMT_X8R8G8B8, D3DUSAGE_DEPTHSTENCIL,
        D3DRTYPE_TEXTURE, D3DFMT_D24X8);
    d3d->Release();
    return SUCCEEDED(hr);
}

HRESULT STDMETHODCALLTYPE CreateTextureHook(
    IDirect3DDevice9* self, UINT width, UINT height, UINT levels, DWORD usage,
    D3DFORMAT format, D3DPOOL pool, IDirect3DTexture9** texture,
    HANDLE* sharedHandle) {
    const VtableRecord* fns = g_vtables.Find(self);
    if (!fns || !fns->createTexture) return D3DERR_INVALIDCALL;

    const HRESULT hr = fns->createTexture(
        self, width, height, levels, usage, format, pool, texture, sharedHandle);
    if (FAILED(hr) || !texture || !*texture) return hr;

    // Pair only square shadow cascades (skip 1920x1080 scene depth / bloom R32F).
    if (g_supported != 0 &&
        (usage & D3DUSAGE_RENDERTARGET) != 0u && format == D3DFMT_R32F &&
        pool == D3DPOOL_DEFAULT &&
        width == height && width >= 512u && width <= 8192u) {
        AcquireSRWLockShared(&g_lock);
        bool alreadyPaired = false;
        for (UINT i = 0u; i < g_slotCount; ++i) {
            if (g_slots[i].r32fTex == *texture) {
                alreadyPaired = true;
                break;
            }
        }
        ReleaseSRWLockShared(&g_lock);
        if (alreadyPaired) return hr;

        IDirect3DTexture9* hwTex = nullptr;
        const HRESULT hwHr = fns->createTexture(
            self, width, height, 1u, D3DUSAGE_DEPTHSTENCIL, D3DFMT_D24X8,
            D3DPOOL_DEFAULT, &hwTex, nullptr);
        if (SUCCEEDED(hwHr) && hwTex) {
            IDirect3DSurface9* hwSurf = nullptr;
            IDirect3DSurface9* rtSurf = nullptr;
            if (SUCCEEDED(hwTex->GetSurfaceLevel(0u, &hwSurf)) && hwSurf &&
                SUCCEEDED((*texture)->GetSurfaceLevel(0u, &rtSurf)) && rtSurf) {
                IDirect3DSurface9* const rtKey = rtSurf;
                rtSurf->Release();

                AcquireSRWLockExclusive(&g_lock);
                if (g_slotCount < kMaxShadowSlots) {
                    g_slots[g_slotCount++] = {
                        self, *texture, rtKey, hwTex, hwSurf, width, height
                    };
                    UpdateActiveFast();
                    ReleaseSRWLockExclusive(&g_lock);
                    LogDebug("FF13 hardware shadow PCF: paired %ux%u R32F=%p -> D24X8=%p (dev=%p)",
                             width, height, static_cast<const void*>(*texture),
                             static_cast<const void*>(hwTex),
                             static_cast<const void*>(self));
                } else {
                    ReleaseSRWLockExclusive(&g_lock);
                    hwSurf->Release();
                    hwTex->Release();
                }
            } else {
                if (rtSurf) rtSurf->Release();
                if (hwSurf) hwSurf->Release();
                hwTex->Release();
            }
        } else {
            LogWarning("FF13 hardware shadow PCF: D24X8 %ux%u creation failed (hr=0x%08lX)",
                       width, height, static_cast<unsigned long>(hwHr));
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE SetRenderTargetHook(
    IDirect3DDevice9* self, DWORD rtIndex, IDirect3DSurface9* surface) {
    const VtableRecord* fns = g_vtables.Find(self);
    if (!fns || !fns->setRenderTarget) return D3DERR_INVALIDCALL;

    const HRESULT hr = fns->setRenderTarget(self, rtIndex, surface);
    if (FAILED(hr) || rtIndex != 0u || g_slotCount == 0u) {
        return hr;
    }

    int matchedSlot = -1;
    for (UINT i = 0u; i < g_slotCount; ++i) {
        if (g_slots[i].rtSurfKey == surface) {
            matchedSlot = static_cast<int>(i);
            break;
        }
    }

    if (matchedSlot >= 0) {
        if (g_hwShadowStageMask != 0u) {
            uint32_t mask = g_hwShadowStageMask;
            g_hwShadowStageMask = 0u;
            g_syncingStage = true;
            for (DWORD st = 0u; mask != 0u && st < 16u; ++st, mask >>= 1) {
                if ((mask & 1u) != 0u) {
                    g_boundShadowSlot[st] = -1;
                    (void)self->SetTexture(st, nullptr);
                }
            }
            g_syncingStage = false;
        }
        g_activeShadowSlot = matchedSlot;
        if (fns->setDepthStencilSurface && g_slots[matchedSlot].hwSurf) {
            (void)fns->setDepthStencilSurface(self, g_slots[matchedSlot].hwSurf);
        }
    } else if (g_activeShadowSlot >= 0) {
        g_activeShadowSlot = -1;
        if (fns->setDepthStencilSurface && g_lastGameDS) {
            (void)fns->setDepthStencilSurface(self, g_lastGameDS);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE SetDepthStencilSurfaceHook(
    IDirect3DDevice9* self, IDirect3DSurface9* dsSurface) {
    const VtableRecord* fns = g_vtables.Find(self);
    if (!fns || !fns->setDepthStencilSurface) return D3DERR_INVALIDCALL;

    g_lastGameDS = dsSurface;
    if (g_activeShadowSlot >= 0 && dsSurface != nullptr &&
        g_slots[g_activeShadowSlot].hwSurf != nullptr) {
        return fns->setDepthStencilSurface(
            self, g_slots[g_activeShadowSlot].hwSurf);
    }
    return fns->setDepthStencilSurface(self, dsSurface);
}

} // namespace

UINT ActiveShadowWidth() noexcept {
    if (g_slotCount > 0u && g_slots[0].width >= 512u && g_slots[0].width <= 8192u) {
        return g_slots[0].width;
    }
    const UINT cfg = settings::Active().shadowResolution;
    if (cfg >= 512u && cfg <= 8192u) return cfg;
    return 1024u;
}

void Configure(bool enabled) {
    const LONG prev = InterlockedExchange(&g_runtimeEnabled, enabled ? 1 : 0);
    UpdateActiveFast();
    if (prev != (enabled ? 1 : 0) && g_installed != 0) {
        g_hwShadowStageMask = 0u;
        g_currentPsPatched = false;
        for (UINT s = 0u; s < 16u; ++s) g_boundShadowSlot[s] = -1;
        d3d9::redundant_state_filter::Invalidate();
    }
}

void InstallDeviceHooks(IDirect3DDevice9* device) {
    if (!device) return;
    if (CurrentProfile().title != Title::FinalFantasyXIII) return;
    const bool wantEnabled = settings::Active().ff13HardwareShadowPcf;
    InterlockedExchange(&g_runtimeEnabled, wantEnabled ? 1 : 0);
    if (!wantEnabled) return;

    void** table = *reinterpret_cast<void***>(device);
    if (!table) return;

    if (g_supported == 0) {
        if (!CheckD24X8TextureSupport(device)) {
            LogWarning("FF13 hardware shadow PCF: D3DFMT_D24X8 depth texture not supported on this GPU/driver");
            UpdateActiveFast();
            return;
        }
        D3DCAPS9 caps{};
        if (SUCCEEDED(device->GetDeviceCaps(&caps))) {
            g_maxPs30Slots = caps.MaxPixelShader30InstructionSlots;
        }
        InterlockedExchange(&g_supported, 1);
    }

    InstallApplyParamHookOnce();

    bool newlyRegistered = false;
    (void)g_vtables.RegisterIfAbsent(table, [&](VtableRecord& record) {
        record.vtable = table;
        const bool ok =
            patch::InstallVtableSlot(
                true, "ff13-hw-shadow-pcf:create-texture", table, 23u,
                reinterpret_cast<void*>(&CreateTextureHook),
                record.createTexture, &record.claims[0]) &&
            patch::InstallVtableSlot(
                true, "ff13-hw-shadow-pcf:set-render-target", table, 37u,
                reinterpret_cast<void*>(&SetRenderTargetHook),
                record.setRenderTarget, &record.claims[1]) &&
            patch::InstallVtableSlot(
                true, "ff13-hw-shadow-pcf:set-depth-stencil", table, 39u,
                reinterpret_cast<void*>(&SetDepthStencilSurfaceHook),
                record.setDepthStencilSurface, &record.claims[2]);
        newlyRegistered = ok;
        return ok;
    });

    if (newlyRegistered) {
        InterlockedExchange(&g_installed, 1);
        UpdateActiveFast();
        LogDebug("FF13 hardware shadow PCF (experimental): hooks installed on table=%p (dev=%p ps30Slots=%u)",
                 static_cast<const void*>(table),
                 static_cast<const void*>(device), g_maxPs30Slots);
    }
}

void OnBeforeReset(IDirect3DDevice9* /*device*/) {
    if (g_installed == 0) return;
    AcquireSRWLockExclusive(&g_lock);
    ReleaseShadowSlotsLocked();
    ReleaseSRWLockExclusive(&g_lock);
}

void OnStateBlockApply() noexcept {
    if (g_installed == 0) return;
    g_hwShadowStageMask = 0u;
    g_currentPsPatched = false;
    for (UINT s = 0u; s < 16u; ++s) g_boundShadowSlot[s] = -1;
}

bool IsInstalled() noexcept {
    return g_installed != 0;
}

IDirect3DBaseTexture9* ResolveTexture(IDirect3DDevice9* /*device*/, DWORD stage,
                                      IDirect3DBaseTexture9* texture,
                                      bool& swappedOut) noexcept {
    swappedOut = false;
    // Shadow cascades never bind on stage 0 (diffuse/UI).
    if (g_activeFast == 0 || g_syncingStage || stage == 0u || stage >= 16u) {
        return texture;
    }
    const uint32_t bit = 1u << stage;
    int matchedSlot = -1;
    if (texture) {
        for (UINT i = 0u; i < g_slotCount; ++i) {
            if (static_cast<IDirect3DBaseTexture9*>(g_slots[i].r32fTex) == texture) {
                matchedSlot = static_cast<int>(i);
                break;
            }
        }
    }
    g_boundShadowSlot[stage] = matchedSlot;
    if (matchedSlot >= 0 && g_currentPsPatched) {
        g_hwShadowStageMask |= bit;
        swappedOut = true;
        return g_slots[matchedSlot].hwTex;
    }
    g_hwShadowStageMask &= ~bit;
    return texture;
}

bool OverrideSamplerState(DWORD stage, D3DSAMPLERSTATETYPE type,
                          DWORD& value) noexcept {
    if (g_activeFast == 0 || stage >= 16u) return false;
    if ((g_hwShadowStageMask & (1u << stage)) == 0u) return false;
    if (type == D3DSAMP_MINFILTER || type == D3DSAMP_MAGFILTER) {
        value = D3DTEXF_LINEAR;
        return true;
    }
    if (type == D3DSAMP_MIPFILTER) {
        value = D3DTEXF_NONE;
        return true;
    }
    return false;
}

void OnCreatePixelShader(IDirect3DDevice9* device, const DWORD* bytecode,
                         IDirect3DPixelShader9* origShader,
                         CreatePixelShaderFn origCreate) {
    if (g_installed == 0 || !origShader || !bytecode || !origCreate) {
        return;
    }

    // Drop stale entry if the heap reused a released shader pointer.
    AcquireSRWLockExclusive(&g_lock);
    EraseShaderVariant(origShader);
    ReleaseSRWLockExclusive(&g_lock);

    DWORD patched[8192];
    ShaderPatchStats stats{};
    const UINT patchedLen = PatchShadowReceiverBytecode(
        bytecode, ActiveShadowWidth(), g_maxPs30Slots, patched,
        static_cast<UINT>(sizeof(patched) / sizeof(patched[0])), stats);
    if (stats.sawCtab) ++g_ctabSeenCount;
    if (stats.sawShadowCtab) ++g_shadowCtabSeenCount;
    if (patchedLen == 0u) return;

    IDirect3DPixelShader9* hwPcfPs = nullptr;
    const HRESULT hr = origCreate(device, patched, &hwPcfPs);
    if (SUCCEEDED(hr) && hwPcfPs) {
        AcquireSRWLockExclusive(&g_lock);
        StoreShaderVariant(origShader, hwPcfPs);
        ++g_patchedShaderCount;
        if (stats.expanded16Tap) ++g_expandedShaderCount;
        const UINT count = g_patchedShaderCount;
        const UINT expCount = g_expandedShaderCount;
        ReleaseSRWLockExclusive(&g_lock);
        if (count == 1u || (count % 100u) == 0u) {
            Log("FF13 hardware shadow PCF: patched %u receiver pixel shaders (16tap=%u ctab=%u shadowCtab=%u)",
                count, expCount, g_ctabSeenCount, g_shadowCtabSeenCount);
        }
    } else {
        AcquireSRWLockExclusive(&g_lock);
        ++g_patchFailCount;
        const UINT fails = g_patchFailCount;
        ReleaseSRWLockExclusive(&g_lock);
        if (fails <= 3u) {
            LogWarning("FF13 hardware shadow PCF: CreatePixelShader failed for patched shader (hr=0x%08lX expanded=%d)",
                       static_cast<unsigned long>(hr), stats.expanded16Tap ? 1 : 0);
        }
    }
}

IDirect3DPixelShader9* ResolvePixelShader(
    IDirect3DDevice9* device, IDirect3DPixelShader9* shader) noexcept {
    if (g_activeFast == 0) return shader;
    IDirect3DPixelShader9* variant = nullptr;
    if (shader) {
        AcquireSRWLockShared(&g_lock);
        variant = LookupShaderVariantLocked(shader);
        ReleaseSRWLockShared(&g_lock);
    }
    const bool nextPatched = (variant != nullptr);
    if (nextPatched != g_currentPsPatched && device) {
        g_currentPsPatched = nextPatched;
        g_syncingStage = true;
        for (DWORD st = 1u; st < 16u; ++st) {
            const int slot = g_boundShadowSlot[st];
            if (slot < 0 || static_cast<UINT>(slot) >= g_slotCount) continue;
            const uint32_t bit = 1u << st;
            if (nextPatched) {
                if ((g_hwShadowStageMask & bit) == 0u) {
                    g_hwShadowStageMask |= bit;
                    (void)device->SetTexture(st, g_slots[slot].hwTex);
                    (void)device->SetSamplerState(st, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
                    (void)device->SetSamplerState(st, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                    (void)device->SetSamplerState(st, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
                }
            } else if ((g_hwShadowStageMask & bit) != 0u) {
                g_hwShadowStageMask &= ~bit;
                (void)device->SetTexture(st, g_slots[slot].r32fTex);
                (void)device->SetSamplerState(st, D3DSAMP_MINFILTER, D3DTEXF_POINT);
                (void)device->SetSamplerState(st, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            }
        }
        g_syncingStage = false;
    }
    return variant ? variant : shader;
}

} // namespace novafix::game::ff13_hw_shadow_pcf
