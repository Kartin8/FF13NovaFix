#include "game/titles/ff13_2/rendering/stream_binding_opt.h"

#include "d3d9/device/redundant_state_filter.h"
#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "settings/performance_settings.h"

#include <windows.h>
#include <d3d9.h>
#include <emmintrin.h>
#include <intrin.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <memory>
#include <span>

namespace novafix::game::xiii2_stream_binding_opt {
namespace {

#if !defined(_MSC_VER)
__forceinline LONG ReadAcquire(const volatile LONG* src) noexcept {
    return __atomic_load_n(src, __ATOMIC_ACQUIRE);
}
__forceinline void WriteRelease(volatile LONG* dst, LONG value) noexcept {
    __atomic_store_n(dst, value, __ATOMIC_RELEASE);
}
#endif

constexpr uintptr_t kBindStreamsRva              = 0x0081D710u;
constexpr uintptr_t kGpuTimestampSyncRva         = 0x0081D890u;
constexpr uintptr_t kQixBarrierRva               = 0x006B0680u;
constexpr uintptr_t kUploadSkinningPaletteRva    = 0x008626F0u;
constexpr uintptr_t kApplyMaterialParamsRva      = 0x008615B0u;
constexpr uintptr_t kMaterialVsSetterRva         = 0x00861BA0u;
constexpr uintptr_t kMaterialPsSetterRva         = 0x00861C20u;
constexpr uintptr_t kWrapperRegisterRva          = 0x00830AF0u;
constexpr uintptr_t kWrapperUnregisterRva        = 0x00830B50u;
constexpr uintptr_t kDeviceProxySetStreamSrcRva  = 0x008310E0u;
constexpr uintptr_t kDeviceProxySetTextureRva    = 0x00832B20u;
constexpr uintptr_t kWrapperMagicEnabledRva      = 0x01FA8644u;
constexpr uintptr_t kWrapperTableRva             = 0x04D732A8u;
constexpr uintptr_t kWrapperCountRva             = 0x04D932A8u;
constexpr uintptr_t kWrapperDirtyRva             = 0x04D932ACu;
constexpr uintptr_t kWrapperStateFlagsRva        = 0x04D932B0u;
constexpr uintptr_t kWrapperStreamsRva           = 0x04D932C0u;
constexpr uintptr_t kWrapperTexturesRva          = 0x04D93300u;
constexpr uintptr_t kWrapperVtxTexturesRva       = 0x04D93340u;
constexpr uintptr_t kWrapperCsRva                = 0x04D93368u;
constexpr uintptr_t kCurPixelShaderRva           = 0x04D93E8Cu;
constexpr uintptr_t kStreamSlotsRva          = 0x04D6B41Cu;
constexpr uintptr_t kFrameIndexRva           = 0x04D6BA9Cu;
constexpr uintptr_t kDeviceRva               = 0x04D6BA88u;
constexpr uintptr_t kRiCoreRva               = 0x04D6BAA0u;
constexpr uintptr_t kRiCoreStream7VbOffset    = 0x184u;
constexpr uintptr_t kRiCoreProfWriteIdxOffset = 0x5C0u;
constexpr uintptr_t kRiCoreProfReadIdxOffset  = 0x5C4u;

constexpr uint32_t kBarrierSpinPauseCount = 512u;
constexpr uint32_t kWrapperTableCap       = 0x8000u;
constexpr uint32_t kWrapperHashCap        = 0x10000u;
constexpr uint32_t kWrapperHashMask       = kWrapperHashCap - 1u;

struct VertexBufferObj {
    BYTE _pad0[0x10];
    IDirect3DVertexBuffer9* buffers[1];
};
static_assert(offsetof(VertexBufferObj, buffers) == 0x10u);

struct StreamSlot {
    VertexBufferObj* vbObj;
    UINT offset;
    UINT stride;
    uint32_t _padC;
};
static_assert(sizeof(StreamSlot) == 0x10u);
static_assert(offsetof(StreamSlot, offset) == 0x04u);
static_assert(offsetof(StreamSlot, stride) == 0x08u);

struct VertexDeclWrapper {
    uint32_t _pad0;
    IDirect3DVertexDeclaration9* d3dDecl;
};
static_assert(offsetof(VertexDeclWrapper, d3dDecl) == 0x04u);

using GpuTimestampSyncFn = int (__cdecl*)();
using ApplyMaterialParamsFn = void (__thiscall*)(
    const BYTE* self, const BYTE* shader, const BYTE* matData);
using DeviceProxySetTextureFn = HRESULT (STDMETHODCALLTYPE*)(
    BYTE* proxyDevice, DWORD stage, void* wrappedTex);
using DeviceProxySetStreamSourceFn = HRESULT (STDMETHODCALLTYPE*)(
    BYTE* proxyDevice, UINT stream, void* wrappedVb, UINT offset, UINT stride);

constexpr BYTE kExpectedBindPrologue[5] = {0x53, 0x56, 0x57, 0x33, 0xF6};
constexpr BYTE kExpectedSyncMovEcx[6]   = {0x8B, 0x88, 0xD8, 0x05, 0x00, 0x00};
constexpr BYTE kExpectedQixBarrierPrefix[12] = {
    0x53, 0x56, 0x8B, 0xF1, 0x57, 0x8D, 0x7E, 0x20, 0x8D, 0x5E, 0x24, 0x83,
};
constexpr BYTE kExpectedApplyMaterialParamsPrefix[16] = {
    0x56, 0x57, 0x8B, 0xF1, 0x33, 0xC0, 0x33, 0xFF,
    0x66, 0x3B, 0x46, 0x10, 0x73, 0x4F, 0x53, 0x8B,
};
constexpr BYTE kExpectedDeviceSetTexturePrefix[12] = {
    0x56, 0x57, 0x8B, 0x7C, 0x24, 0x14, 0x85, 0xFF, 0x74, 0x33, 0x80, 0x3D,
};
constexpr BYTE kExpectedDeviceSetStreamPrefix[8] = {
    0x8B, 0x4C, 0x24, 0x0C, 0x8B, 0x54, 0x24, 0x08,
};
constexpr BYTE kExpectedUploadSkinningBytes[56] = {
    0x53, 0x55, 0x8B, 0xE9, 0x8B, 0x5D, 0x0C, 0x56,
    0x33, 0xF6, 0x85, 0xDB, 0x76, 0x26, 0x57, 0x8D,
    0x7E, 0x15, 0x8B, 0x45, 0x10, 0x8B, 0x04, 0xB0,
    0x85, 0xC0, 0x74, 0x0F, 0x6A, 0x03, 0x83, 0xC0,
    0x40, 0x50, 0x57, 0xE8, 0x48, 0x83, 0xFB, 0xFF,
    0x83, 0xC4, 0x0C, 0x46, 0x83, 0xC7, 0x03, 0x3B,
    0xF3, 0x72, 0xDF, 0x5F, 0x5E, 0x5D, 0x5B, 0xC3,
};

constexpr uint32_t kWrapperMagicMarker = 0xB00BEED0u;
constexpr uint32_t kMaxMagicHints      = 16u;

struct MagicHintEntry {
    void* vtable;
    uint32_t wordIdx;
};

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_bindDetour;
patch::Detour32 g_syncDetour;
patch::Detour32 g_qixBarrierDetour;
patch::Detour32 g_uploadSkinningDetour;
patch::Detour32 g_applyMaterialParamsDetour;
patch::Detour32 g_wrapperRegDetour;
patch::Detour32 g_wrapperUnregDetour;
patch::Detour32 g_deviceSetStreamDetour;
patch::Detour32 g_deviceSetTextureDetour;
GpuTimestampSyncFn g_originalSync = nullptr;
ApplyMaterialParamsFn g_originalApplyMaterialParams = nullptr;
DeviceProxySetStreamSourceFn g_originalDeviceSetStream = nullptr;
DeviceProxySetTextureFn g_originalDeviceSetTexture = nullptr;

const StreamSlot* g_streamSlots = nullptr;
const uint32_t* g_frameIndex = nullptr;
IDirect3DDevice9* const* g_devicePtr = nullptr;
BYTE* const* g_riCorePtr = nullptr;
const BYTE* const* g_curPixelShaderPtr = nullptr;
const void* g_materialVsSetter = nullptr;
const void* g_materialPsSetter = nullptr;
const BYTE* g_wrapperMagicEnabled = nullptr;
void** g_wrapperStreams = nullptr;
void** g_wrapperTextures = nullptr;
void** g_wrapperVtxTextures = nullptr;
uint32_t* g_wrapperStateFlags = nullptr;
volatile LONG g_wrapperReuseEpoch = 1;

struct MagicHintTable {
    SRWLOCK lock;
    volatile LONG count;
    MagicHintEntry entries[kMaxMagicHints];
};

MagicHintTable g_texMagicHints{SRWLOCK_INIT, 0, {}};
MagicHintTable g_vbMagicHints{SRWLOCK_INIT, 0, {}};

__declspec(noinline)
void* UnwrapMagicSlow(MagicHintTable& table,
                      const uint32_t* words, void* vtable) noexcept {
    for (uint32_t i = 0u; i < 32u; ++i) {
        if (words[i] != kWrapperMagicMarker) continue;
        void* const payload = *reinterpret_cast<void* const*>(words + i + 1u);
        AcquireSRWLockExclusive(&table.lock);
        const LONG count = table.count;
        bool exists = false;
        for (LONG k = 0; k < count; ++k) {
            if (table.entries[k].vtable == vtable) {
                table.entries[k].wordIdx = i;
                exists = true;
                break;
            }
        }
        if (!exists && count < static_cast<LONG>(kMaxMagicHints)) {
            table.entries[count].vtable = vtable;
            table.entries[count].wordIdx = i;
            WriteRelease(&table.count, count + 1);
        }
        ReleaseSRWLockExclusive(&table.lock);
        return payload;
    }
    return nullptr;
}

__forceinline void* UnwrapMagicFast(MagicHintTable& table,
                                    void* wrapped) noexcept {
    const uint32_t* const words = static_cast<const uint32_t*>(wrapped);
    void* const vtable = *reinterpret_cast<void* const*>(words);
    const LONG count = ReadAcquire(&table.count);
    if (count > 0 && table.entries[0].vtable == vtable) {
        const uint32_t idx = table.entries[0].wordIdx;
        if (words[idx] == kWrapperMagicMarker) {
            return *reinterpret_cast<void* const*>(words + idx + 1u);
        }
        return UnwrapMagicSlow(table, words, vtable);
    }
    for (LONG k = 1; k < count; ++k) {
        if (table.entries[k].vtable == vtable) {
            const uint32_t idx = table.entries[k].wordIdx;
            if (words[idx] == kWrapperMagicMarker) {
                return *reinterpret_cast<void* const*>(words + idx + 1u);
            }
            break;
        }
    }
    return UnwrapMagicSlow(table, words, vtable);
}

struct WrapperHashEntry {
    void* key;
    uint32_t slot;
};

void** g_wrapperTable = nullptr;
uint32_t* g_wrapperCount = nullptr;
BYTE* g_wrapperDirty = nullptr;
CRITICAL_SECTION* g_wrapperCs = nullptr;
WrapperHashEntry* g_wrapperHash = nullptr;
bool g_wrapperIndexReady = false;

__forceinline uint32_t HashWrapperPtr(void* p) noexcept {
    uint32_t x = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p));
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    return x & kWrapperHashMask;
}

__forceinline bool WrapperHashInsert(void* key, uint32_t slot) noexcept {
    uint32_t i = HashWrapperPtr(key);
    for (;;) {
        if (g_wrapperHash[i].key == nullptr) {
            g_wrapperHash[i].key = key;
            g_wrapperHash[i].slot = slot;
            return true;
        }
        if (g_wrapperHash[i].key == key) {
            g_wrapperHash[i].slot = slot;
            return false;
        }
        i = (i + 1u) & kWrapperHashMask;
    }
}

__forceinline bool WrapperHashFind(void* key, uint32_t* outSlot) noexcept {
    uint32_t i = HashWrapperPtr(key);
    while (g_wrapperHash[i].key != nullptr) {
        if (g_wrapperHash[i].key == key) {
            *outSlot = g_wrapperHash[i].slot;
            return true;
        }
        i = (i + 1u) & kWrapperHashMask;
    }
    return false;
}

__forceinline void WrapperHashUpdate(void* key, uint32_t newSlot) noexcept {
    uint32_t i = HashWrapperPtr(key);
    while (g_wrapperHash[i].key != nullptr) {
        if (g_wrapperHash[i].key == key) {
            g_wrapperHash[i].slot = newSlot;
            return;
        }
        i = (i + 1u) & kWrapperHashMask;
    }
}

__forceinline void WrapperHashDelete(void* key) noexcept {
    uint32_t i = HashWrapperPtr(key);
    while (g_wrapperHash[i].key != nullptr) {
        if (g_wrapperHash[i].key == key) {
            uint32_t hole = i;
            uint32_t cur = (hole + 1u) & kWrapperHashMask;
            while (g_wrapperHash[cur].key != nullptr) {
                const uint32_t home = HashWrapperPtr(g_wrapperHash[cur].key);
                if (((cur - home) & kWrapperHashMask) >=
                    ((cur - hole) & kWrapperHashMask)) {
                    g_wrapperHash[hole] = g_wrapperHash[cur];
                    hole = cur;
                }
                cur = (cur + 1u) & kWrapperHashMask;
            }
            g_wrapperHash[hole].key = nullptr;
            g_wrapperHash[hole].slot = 0u;
            return;
        }
        i = (i + 1u) & kWrapperHashMask;
    }
}

__declspec(noinline) void EnsureWrapperIndexLocked() noexcept {
    if (g_wrapperIndexReady) return;
    memset(g_wrapperHash, 0, sizeof(WrapperHashEntry) * kWrapperHashCap);
    uint32_t compacted = 0u;
    for (uint32_t i = 0u; i < kWrapperTableCap; ++i) {
        void* const obj = g_wrapperTable[i];
        if (!obj) continue;
        g_wrapperTable[i] = nullptr;
        if (WrapperHashInsert(obj, compacted)) {
            g_wrapperTable[compacted] = obj;
            ++compacted;
        }
    }
    *g_wrapperCount = compacted;
    *g_wrapperDirty = 0u;
    g_wrapperIndexReady = true;
}

// Keeps dword_51732A8 packed for Reset (sub_C2FCE0) and avoids the Present qsort (byte_51932AC).
void __fastcall RegisterWrapperHook(void* obj, void*) {
    if (!obj) return;
    EnterCriticalSection(g_wrapperCs);
    if (!g_wrapperIndexReady) EnsureWrapperIndexLocked();
    uint32_t existing = 0u;
    if (!WrapperHashFind(obj, &existing)) {
        const uint32_t count = *g_wrapperCount;
        if (count < kWrapperTableCap) {
            g_wrapperTable[count] = obj;
            WrapperHashInsert(obj, count);
            *g_wrapperCount = count + 1u;
        }
    }
    LeaveCriticalSection(g_wrapperCs);
}

void __fastcall UnregisterWrapperHook(void* obj, void*) {
    if (!obj) return;
    EnterCriticalSection(g_wrapperCs);
    if (!g_wrapperIndexReady) EnsureWrapperIndexLocked();
    uint32_t slot = 0u;
    if (WrapperHashFind(obj, &slot)) {
        const uint32_t last = *g_wrapperCount - 1u;
        void* const tailObj = g_wrapperTable[last];
        g_wrapperTable[last] = nullptr;
        *g_wrapperCount = last;
        WrapperHashDelete(obj);
        if (slot != last && tailObj) {
            g_wrapperTable[slot] = tailObj;
            WrapperHashUpdate(tailObj, slot);
        }
        InterlockedIncrement(&g_wrapperReuseEpoch);
    }
    LeaveCriticalSection(g_wrapperCs);
}

struct WrappedTextureCache {
    BYTE* proxyDevice;
    LONG generation;
    uint32_t textureEpoch;
    LONG reuseEpoch;
    uint32_t frameIdx;
    uint32_t validMask;
    void* wrapped[20];
};

WrappedTextureCache g_wrappedTexCache{};
volatile LONG g_directRawTex0 = 0;
volatile LONG g_directRawTex1 = 0;

HRESULT STDMETHODCALLTYPE DeviceProxySetTextureHook(
    BYTE* proxyDevice, DWORD stage, void* wrappedTex) {
    if (!d3d9::redundant_state_filter::IsEnabledFast()) {
        return g_originalDeviceSetTexture(proxyDevice, stage, wrappedTex);
    }
    uint32_t slot = 20u;
    if (stage < 16u) {
        slot = stage;
    } else if (stage >= 0x101u && stage < 0x105u) {
        slot = 16u + (stage - 0x101u);
    }
    if (slot >= 20u || !proxyDevice) {
        return g_originalDeviceSetTexture(proxyDevice, stage, wrappedTex);
    }

    IDirect3DDevice9* const realDev =
        *reinterpret_cast<IDirect3DDevice9* const*>(proxyDevice + 8u);
    if (!realDev) {
        return g_originalDeviceSetTexture(proxyDevice, stage, wrappedTex);
    }

    // Use TrackedDevice() rather than realDev so the cache stays active when
    // add-ons (e.g. HD HUD, ReShade, Special K) wrap IDirect3DDevice9.
    IDirect3DDevice9* const trackedDev = d3d9::redundant_state_filter::TrackedDevice();
    LONG gen = 0;
    uint32_t texEpoch = 0u;
    const bool hasEpoch = trackedDev &&
        d3d9::redundant_state_filter::ReadTextureEpoch(trackedDev, &gen, &texEpoch);

    const LONG reuseEpoch = hasEpoch ? ReadAcquire(&g_wrapperReuseEpoch) : 0;
    const uint32_t bit = 1u << slot;
    WrappedTextureCache& tc = g_wrappedTexCache;
    if (hasEpoch) {
        const uint32_t frameIdx = *g_frameIndex;
        if (tc.proxyDevice != proxyDevice || tc.generation != gen ||
            tc.textureEpoch != texEpoch || tc.reuseEpoch != reuseEpoch ||
            tc.frameIdx != frameIdx) {
            tc.proxyDevice = proxyDevice;
            tc.generation = gen;
            tc.textureEpoch = texEpoch;
            tc.reuseEpoch = reuseEpoch;
            tc.frameIdx = frameIdx;
            tc.validMask = 0u;
        }

        if ((tc.validMask & bit) != 0u && tc.wrapped[slot] == wrappedTex) {
            const bool shadowMatches = (slot < 16u)
                ? (g_wrapperTextures[slot] == wrappedTex &&
                   (*g_wrapperStateFlags & 1u) != 0u)
                : (g_wrapperVtxTextures[slot - 16u] == wrappedTex &&
                   (*g_wrapperStateFlags & 2u) != 0u);
            if (shadowMatches) {
                return D3D_OK;
            }
        }
    }

    void* rawTex = wrappedTex;
    if (wrappedTex && *g_wrapperMagicEnabled != 0u) {
        rawTex = UnwrapMagicFast(g_texMagicHints, wrappedTex);
    }
    IDirect3DDevice9* targetDev = realDev;
    if (trackedDev && trackedDev != realDev && rawTex) {
        const uintptr_t rawAddr = reinterpret_cast<uintptr_t>(rawTex);
        const uintptr_t bypass0 =
            static_cast<uintptr_t>(static_cast<uint32_t>(ReadAcquire(&g_directRawTex0)));
        const uintptr_t bypass1 =
            static_cast<uintptr_t>(static_cast<uint32_t>(ReadAcquire(&g_directRawTex1)));
        if (rawAddr == bypass0 || rawAddr == bypass1) {
            targetDev = trackedDev;
        }
    }
    const HRESULT hr = targetDev->SetTexture(
        stage, static_cast<IDirect3DBaseTexture9*>(rawTex));
    if (SUCCEEDED(hr)) {
        if (slot < 16u) {
            g_wrapperTextures[slot] = wrappedTex;
            *g_wrapperStateFlags |= 1u;
        } else {
            g_wrapperVtxTextures[slot - 16u] = wrappedTex;
            *g_wrapperStateFlags |= 2u;
        }
        if (hasEpoch) {
            LONG genAfter = 0;
            uint32_t texEpochAfter = 0u;
            if (d3d9::redundant_state_filter::ReadTextureEpoch(
                    trackedDev, &genAfter, &texEpochAfter)) {
                const LONG reuseAfter = ReadAcquire(&g_wrapperReuseEpoch);
                if (genAfter == gen && reuseAfter == reuseEpoch &&
                    (texEpochAfter == texEpoch || texEpochAfter == texEpoch + 1u)) {
                    tc.textureEpoch = texEpochAfter;
                    tc.wrapped[slot] = wrappedTex;
                    tc.validMask |= bit;
                } else {
                    tc.generation = genAfter;
                    tc.textureEpoch = texEpochAfter;
                    tc.reuseEpoch = reuseAfter;
                    tc.wrapped[slot] = wrappedTex;
                    tc.validMask = bit;
                }
            } else {
                tc.validMask = 0u;
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxySetStreamSourceHook(
    BYTE* proxyDevice, UINT stream, void* wrappedVb, UINT offset, UINT stride) {
    if (!proxyDevice || stream >= 16u) {
        return g_originalDeviceSetStream(
            proxyDevice, stream, wrappedVb, offset, stride);
    }
    IDirect3DDevice9* const realDev =
        *reinterpret_cast<IDirect3DDevice9* const*>(proxyDevice + 8u);
    if (!realDev) {
        return g_originalDeviceSetStream(
            proxyDevice, stream, wrappedVb, offset, stride);
    }

    g_wrapperStreams[stream] = wrappedVb;
    *g_wrapperStateFlags |= 4u;

    void* rawVb = wrappedVb;
    if (wrappedVb && *g_wrapperMagicEnabled != 0u) {
        rawVb = UnwrapMagicFast(g_vbMagicHints, wrappedVb);
    }
    return realDev->SetStreamSource(
        stream, static_cast<IDirect3DVertexBuffer9*>(rawVb), offset, stride);
}

void __fastcall UploadSkinningPaletteHook(const BYTE* self, void*) {
    const uint32_t count = *reinterpret_cast<const uint32_t*>(self + 0x0Cu);
    if (count == 0u) return;
    const BYTE* const* const bones =
        *reinterpret_cast<const BYTE* const* const*>(self + 0x10u);
    IDirect3DDevice9* const dev = *g_devicePtr;
    if (!bones || !dev) return;

    constexpr uint32_t kBaseReg = 21u;
    constexpr uint32_t kMaxChunkBones = 78u; // 78 * 3 = 234 regs (21..254)
    alignas(16) float packed[kMaxChunkBones * 12u];

    uint32_t i = 0u;
    while (i < count) {
        while (i < count && !bones[i]) ++i;
        if (i >= count) break;
        const uint32_t runStart = i;
        uint32_t runLen = 0u;
        while (i < count && bones[i] && runLen < kMaxChunkBones) {
            const float* const src =
                reinterpret_cast<const float*>(bones[i] + 0x40u);
            float* const dst = packed + runLen * 12u;
            _mm_store_ps(dst + 0u, _mm_loadu_ps(src + 0u));
            _mm_store_ps(dst + 4u, _mm_loadu_ps(src + 4u));
            _mm_store_ps(dst + 8u, _mm_loadu_ps(src + 8u));
            ++runLen;
            ++i;
        }
        dev->SetVertexShaderConstantF(
            kBaseReg + runStart * 3u, packed, runLen * 3u);
    }
}

void __fastcall ApplyMaterialParamsHook(
    const BYTE* self, void*, const BYTE* shader, const BYTE* matData) {
    const int16_t rawCount = *reinterpret_cast<const int16_t*>(self + 0x10u);
    if (rawCount == 0) return;
    if (rawCount < 0) {
        g_originalApplyMaterialParams(self, shader, matData);
        return;
    }

    const void* const vfn = (*reinterpret_cast<const void* const* const*>(self))[2];
    const bool isVs = (vfn == g_materialVsSetter);
    const bool isPs = !isVs && (vfn == g_materialPsSetter);
    if (!isVs && !isPs) {
        g_originalApplyMaterialParams(self, shader, matData);
        return;
    }

    IDirect3DDevice9* const dev = *g_devicePtr;
    const BYTE* const tableOwner = isPs ? *g_curPixelShaderPtr : shader;
    if (!dev || !tableOwner) {
        g_originalApplyMaterialParams(self, shader, matData);
        return;
    }
    const BYTE* const shaderTable =
        *reinterpret_cast<const BYTE* const*>(tableOwner + 8u);
    if (!shaderTable) {
        g_originalApplyMaterialParams(self, shader, matData);
        return;
    }

    const uint16_t* const paramIds =
        *reinterpret_cast<const uint16_t* const*>(self + 0x0Cu);
    const uint32_t* const offsets = reinterpret_cast<const uint32_t*>(
        matData + *reinterpret_cast<const uint32_t*>(matData + 0x0Cu));

    // 240 * 16 = 3840 bytes (< 4KB page, avoids _chkstk on x86); covers all
    // 224 PS registers and VS registers 0..239. Any higher VS reg falls through.
    constexpr uint32_t kBatchRegs = 240u;
    constexpr uint32_t kMaskWords = (kBatchRegs + 31u) / 32u;
    const uint32_t maxBatchRegs = isPs ? 224u : kBatchRegs;

    alignas(16) float regs[kBatchRegs * 4u];
    uint32_t dirtyMask[kMaskWords]{};
    uint32_t activeWords = 0u;

    const uint32_t count = static_cast<uint32_t>(rawCount);
    for (uint32_t i = 0u; i < count; ++i) {
        const uint16_t paramId = paramIds[i];
        if (paramId == 0u || paramId == 0xFFFFu) continue;
        const uint16_t reg = *reinterpret_cast<const uint16_t*>(
            shaderTable + static_cast<size_t>(paramId) * 8u - 4u);
        if (reg == 0xFFFFu) continue;
        const float* const val =
            reinterpret_cast<const float*>(matData + offsets[i] + 0x10u);
        if (reg < maxBatchRegs) {
            _mm_store_ps(regs + static_cast<size_t>(reg) * 4u, _mm_loadu_ps(val));
            const uint32_t w = reg >> 5;
            dirtyMask[w] |= (1u << (reg & 31u));
            activeWords |= (1u << w);
        } else {
            if (isPs) {
                dev->SetPixelShaderConstantF(reg, val, 1u);
            } else {
                dev->SetVertexShaderConstantF(reg, val, 1u);
            }
        }
    }

    if (activeWords == 0u) return;

    unsigned long firstWord = 0u;
    _BitScanForward(&firstWord, activeWords);
    uint32_t r = static_cast<uint32_t>(firstWord) << 5;
    while (activeWords != 0u) {
        const uint32_t w = r >> 5;
        if (w >= kMaskWords) break;
        const uint32_t wordBit = 1u << w;
        if ((activeWords & wordBit) == 0u) {
            unsigned long nextWord = 0u;
            _BitScanForward(&nextWord, activeWords);
            r = static_cast<uint32_t>(nextWord) << 5;
            continue;
        }
        const uint32_t bits = dirtyMask[w] >> (r & 31u);
        if (bits == 0u) {
            activeWords &= ~wordBit;
            r = (w + 1u) << 5;
            continue;
        }
        unsigned long tz = 0u;
        _BitScanForward(&tz, bits);
        const uint32_t runStart = r + static_cast<uint32_t>(tz);
        uint32_t runEnd = runStart + 1u;
        while (runEnd < maxBatchRegs &&
               (dirtyMask[runEnd >> 5] & (1u << (runEnd & 31u))) != 0u) {
            ++runEnd;
        }
        if (isPs) {
            dev->SetPixelShaderConstantF(
                runStart, regs + static_cast<size_t>(runStart) * 4u,
                runEnd - runStart);
        } else {
            dev->SetVertexShaderConstantF(
                runStart, regs + static_cast<size_t>(runStart) * 4u,
                runEnd - runStart);
        }
        for (uint32_t cw = runStart >> 5; cw < (runEnd >> 5); ++cw) {
            activeWords &= ~(1u << cw);
        }
        r = runEnd;
    }
}

struct WrappedStreamSlot {
    IDirect3DVertexBuffer9* vb;
    UINT offset;
    UINT stride;
};

struct WrappedStreamCache {
    LONG generation;
    uint32_t streamEpoch;
    uint32_t declEpoch;
    LONG reuseEpoch;
    uint16_t validMask;
    BYTE declValid;
    IDirect3DVertexDeclaration9* decl;
    WrappedStreamSlot slots[16];
};

WrappedStreamCache g_wrappedCache{};

HRESULT __cdecl BindStreamsAndDeclHook(const VertexDeclWrapper* decl) {
    IDirect3DDevice9* const dev = *g_devicePtr;
    IDirect3DDevice9* const realDev = d3d9::redundant_state_filter::TrackedDevice();
    const uint32_t frameIdx = *g_frameIndex;
    const StreamSlot* const slots = g_streamSlots;

    d3d9::redundant_state_filter::StreamSnapshot snap{};
    const bool hasSnap = d3d9::redundant_state_filter::IsEnabledFast() &&
        realDev &&
        d3d9::redundant_state_filter::CaptureStreamSnapshot(realDev, &snap);

    const LONG reuseEpoch = ReadAcquire(&g_wrapperReuseEpoch);
    WrappedStreamCache& wc = g_wrappedCache;
    if (hasSnap) {
        if (wc.generation != snap.generation || wc.reuseEpoch != reuseEpoch) {
            wc.reuseEpoch = reuseEpoch;
            wc.validMask = 0u;
            wc.declValid = 0u;
        } else {
            if (wc.streamEpoch != snap.streamEpoch) {
                wc.validMask = 0u;
            }
            if (wc.declEpoch != snap.declEpoch) {
                wc.declValid = 0u;
            }
        }
    }

    const uint16_t nullMask = hasSnap ? snap.nullStreamMask : 0u;
    const uint16_t unitMask = hasSnap ? snap.unitFreqMask : 0u;
    uint16_t validMask = hasSnap ? wc.validMask : 0u;

    {
        const StreamSlot& s0 = slots[0];
        IDirect3DVertexBuffer9* const vb0 = s0.vbObj ? s0.vbObj->buffers[frameIdx] : nullptr;
        const bool stream0Matches = hasSnap && (validMask & 1u) != 0u &&
            wc.slots[0].vb == vb0 && wc.slots[0].offset == s0.offset &&
            wc.slots[0].stride == s0.stride &&
            g_wrapperStreams[0] == vb0 && (*g_wrapperStateFlags & 4u) != 0u;
        if (!stream0Matches) {
            const HRESULT hr = dev->SetStreamSource(0u, vb0, s0.offset, s0.stride);
            if (hasSnap) {
                if (SUCCEEDED(hr)) {
                    wc.slots[0] = {vb0, s0.offset, s0.stride};
                    validMask |= 1u;
                } else {
                    validMask &= static_cast<uint16_t>(~1u);
                }
            }
        }
        if (!hasSnap || (unitMask & 1u) == 0u) {
            dev->SetStreamSourceFreq(0u, 1u);
        }
    }

    for (uint32_t i = 1u; i < 16u; ++i) {
        if (i == 7u) continue;
        const uint16_t bit = static_cast<uint16_t>(1u << i);
        const StreamSlot& s = slots[i];
        IDirect3DVertexBuffer9* const vb = s.vbObj ? s.vbObj->buffers[frameIdx] : nullptr;
        if (hasSnap) {
            if ((validMask & bit) != 0u) {
                const WrappedStreamSlot& prev = wc.slots[i];
                if (prev.vb == vb && prev.offset == s.offset && prev.stride == s.stride) {
                    if ((unitMask & bit) == 0u) {
                        dev->SetStreamSourceFreq(i, 1u);
                    }
                    continue;
                }
            } else if (vb == nullptr && s.offset == 0u && s.stride == 0u &&
                       (nullMask & bit) != 0u) {
                wc.slots[i] = {nullptr, 0u, 0u};
                validMask |= bit;
                if ((unitMask & bit) == 0u) {
                    dev->SetStreamSourceFreq(i, 1u);
                }
                continue;
            }
        }
        const HRESULT hr = dev->SetStreamSource(i, vb, s.offset, s.stride);
        if (hasSnap) {
            if (SUCCEEDED(hr)) {
                wc.slots[i] = {vb, s.offset, s.stride};
                validMask |= bit;
            } else {
                validMask &= static_cast<uint16_t>(~bit);
            }
        }
        if ((unitMask & bit) == 0u) {
            dev->SetStreamSourceFreq(i, 1u);
        }
    }

    BYTE* const riCore = *g_riCorePtr;
    IDirect3DVertexBuffer9* const stream7Vb =
        *reinterpret_cast<IDirect3DVertexBuffer9* const*>(riCore + kRiCoreStream7VbOffset);
    constexpr uint16_t kStream7Bit = static_cast<uint16_t>(1u << 7u);
    const bool stream7Matches = hasSnap && (validMask & kStream7Bit) != 0u &&
        wc.slots[7].vb == stream7Vb && wc.slots[7].offset == 0u &&
        wc.slots[7].stride == 4u;
    if (!stream7Matches) {
        const HRESULT hr = dev->SetStreamSource(7u, stream7Vb, 0u, 4u);
        if (hasSnap) {
            if (SUCCEEDED(hr)) {
                wc.slots[7] = {stream7Vb, 0u, 4u};
                validMask |= kStream7Bit;
            } else {
                validMask &= static_cast<uint16_t>(~kStream7Bit);
            }
        }
    }
    if (!hasSnap || !snap.stream7FreqValid || snap.stream7Freq != 0x10000u) {
        dev->SetStreamSourceFreq(7u, 0x10000u);
    }

    HRESULT result = D3D_OK;
    if (decl) {
        IDirect3DVertexDeclaration9* const d3dDecl = decl->d3dDecl;
        if (!hasSnap || !wc.declValid || wc.decl != d3dDecl) {
            result = dev->SetVertexDeclaration(d3dDecl);
            if (hasSnap) {
                if (SUCCEEDED(result)) {
                    wc.decl = d3dDecl;
                    wc.declValid = 1u;
                } else {
                    wc.declValid = 0u;
                }
            }
        }
    } else {
        if (hasSnap) wc.declValid = 0u;
        result = dev->SetFVF(0u);
    }

    if (hasSnap) {
        wc.validMask = validMask;
        d3d9::redundant_state_filter::ReadStreamEpochs(
            realDev, &wc.generation, &wc.streamEpoch, &wc.declEpoch);
    }
    return result;
}

int __cdecl GpuTimestampSyncHook() {
    BYTE* const riCore = *g_riCorePtr;
    if (riCore) {
        const uint32_t writeIdx = *reinterpret_cast<const uint32_t*>(riCore + kRiCoreProfWriteIdxOffset);
        const uint32_t readIdx  = *reinterpret_cast<const uint32_t*>(riCore + kRiCoreProfReadIdxOffset);
        if (readIdx == writeIdx) {
            return 0;
        }
    }
    return g_originalSync ? g_originalSync() : 0;
}

void __fastcall QixBarrierHook(BYTE* barrier, void*, int threadCount) {
    volatile LONG* const arrive = reinterpret_cast<volatile LONG*>(barrier + 0x20u);
    volatile LONG* const depart = reinterpret_cast<volatile LONG*>(barrier + 0x24u);
    if (InterlockedExchangeAdd(arrive, -1) == 1) {
        InterlockedExchangeAdd(depart, threadCount - 1);
        uint32_t spins = 0u;
        while (*depart != 0) {
            if (spins < kBarrierSpinPauseCount) {
                _mm_pause();
                ++spins;
            } else {
                Sleep(0);
            }
        }
        *reinterpret_cast<volatile LONG*>(barrier + 0x30u) = 0;
    } else {
        uint32_t spins = 0u;
        while (*arrive != 0) {
            if (spins < kBarrierSpinPauseCount) {
                _mm_pause();
                ++spins;
            } else {
                Sleep(0);
            }
        }
        InterlockedExchangeAdd(depart, -1);
    }
}

void InstallBindStreamsOpt(const ImageView& image, uintptr_t base) {
    const auto range = image.At(kBindStreamsRva, 10u);
    if (!range) return;
    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(range->data()));
    const uint32_t expectedSlotsAddr = static_cast<uint32_t>(base + kStreamSlotsRva);

    if (memcmp(target, kExpectedBindPrologue, sizeof(kExpectedBindPrologue)) != 0 ||
        target[5] != 0xBFu) {
        LogWarning("XIII-2 stream binding opt skipped: prologue mismatch at RVA 0x%X",
                   static_cast<unsigned>(kBindStreamsRva));
        return;
    }

    uint32_t encodedSlotsAddr = 0u;
    memcpy(&encodedSlotsAddr, target + 6, sizeof(encodedSlotsAddr));
    if (encodedSlotsAddr != expectedSlotsAddr) {
        LogWarning("XIII-2 stream binding opt skipped: slots addr mismatch at RVA 0x%X",
                   static_cast<unsigned>(kBindStreamsRva));
        return;
    }

    const std::span<const std::byte> prefix(
        reinterpret_cast<const std::byte*>(kExpectedBindPrologue),
        sizeof(kExpectedBindPrologue));
    if (!g_bindDetour.Install(
            "ff13-2-stream-binding-opt", target,
            reinterpret_cast<void*>(&BindStreamsAndDeclHook),
            prefix, nullptr)) {
        LogWarning("XIII-2 stream binding opt skipped: detour install failed");
        return;
    }

    Log("XIII-2 stream binding opt installed: RVA=0x%X",
        static_cast<unsigned>(kBindStreamsRva));
}

void InstallGpuTimestampSyncOpt(const ImageView& image, uintptr_t base) {
    const auto range = image.At(
        kGpuTimestampSyncRva, 5u + sizeof(kExpectedSyncMovEcx));
    if (!range) return;
    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(range->data()));
    const uint32_t expectedRiCoreAddr = static_cast<uint32_t>(base + kRiCoreRva);

    uint32_t encodedRiCoreAddr = 0u;
    memcpy(&encodedRiCoreAddr, target + 1, sizeof(encodedRiCoreAddr));
    if (target[0] != 0xA1u ||
        encodedRiCoreAddr != expectedRiCoreAddr ||
        memcmp(target + 5, kExpectedSyncMovEcx, sizeof(kExpectedSyncMovEcx)) != 0) {
        LogWarning("XIII-2 debug GPU timestamp flush bypass skipped: byte contract mismatch at RVA 0x%X",
                   static_cast<unsigned>(kGpuTimestampSyncRva));
        return;
    }

    BYTE livePrefix[5];
    memcpy(livePrefix, target, sizeof(livePrefix));
    const std::span<const std::byte> prefix(
        reinterpret_cast<const std::byte*>(livePrefix), sizeof(livePrefix));
    if (!g_syncDetour.Install(
            "ff13-2-gpu-timestamp-flush-bypass", target,
            reinterpret_cast<void*>(&GpuTimestampSyncHook),
            prefix, reinterpret_cast<void**>(&g_originalSync))) {
        LogWarning("XIII-2 debug GPU timestamp flush bypass skipped: detour install failed");
        return;
    }

    Log("XIII-2 debug GPU timestamp flush bypass installed: RVA=0x%X",
        static_cast<unsigned>(kGpuTimestampSyncRva));
}

void InstallQixBarrierOpt(const ImageView& image) {
    const auto range = image.At(
        kQixBarrierRva, sizeof(kExpectedQixBarrierPrefix));
    if (!range) return;
    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(range->data()));
    if (memcmp(target, kExpectedQixBarrierPrefix,
               sizeof(kExpectedQixBarrierPrefix)) != 0) {
        LogWarning("XIII-2 Qix barrier spin opt skipped: byte contract mismatch at RVA 0x%X",
                   static_cast<unsigned>(kQixBarrierRva));
        return;
    }

    const std::span<const std::byte> prefix(
        reinterpret_cast<const std::byte*>(kExpectedQixBarrierPrefix),
        sizeof(kExpectedQixBarrierPrefix));
    if (!g_qixBarrierDetour.Install(
            "ff13-2-qix-barrier-spin-opt", target,
            reinterpret_cast<void*>(&QixBarrierHook),
            prefix, nullptr)) {
        LogWarning("XIII-2 Qix barrier spin opt skipped: detour install failed");
        return;
    }

    Log("XIII-2 Qix barrier spin opt installed: RVA=0x%X",
        static_cast<unsigned>(kQixBarrierRva));
}

bool InstallWrapperRegistryOpt(const ImageView& image, uintptr_t base) {
    const auto regRange = image.At(kWrapperRegisterRva, 8u);
    const auto unregRange = image.At(kWrapperUnregisterRva, 8u);
    if (!regRange || !unregRange ||
        !image.At(kWrapperTableRva, sizeof(void*) * kWrapperTableCap) ||
        !image.At(kWrapperCountRva, sizeof(uint32_t)) ||
        !image.At(kWrapperDirtyRva, sizeof(BYTE)) ||
        !image.At(kWrapperCsRva, sizeof(CRITICAL_SECTION))) {
        return false;
    }
    BYTE* const regTarget =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(regRange->data()));
    BYTE* const unregTarget =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(unregRange->data()));
    const uint32_t expectedCsAddr = static_cast<uint32_t>(base + kWrapperCsRva);

    auto matchesPrologue = [expectedCsAddr](const BYTE* fn) {
        if (fn[0] != 0x56u || fn[1] != 0x68u || fn[6] != 0x8Bu || fn[7] != 0xF1u) {
            return false;
        }
        uint32_t csAddr = 0u;
        memcpy(&csAddr, fn + 2, sizeof(csAddr));
        return csAddr == expectedCsAddr;
    };

    if (!matchesPrologue(regTarget) || !matchesPrologue(unregTarget)) {
        LogWarning("XIII-2 D3D9 wrapper registry O(1) opt skipped: prologue mismatch");
        return false;
    }

    if (!g_wrapperHash) {
        g_wrapperHash = static_cast<WrapperHashEntry*>(
            HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                      sizeof(WrapperHashEntry) * kWrapperHashCap));
        if (!g_wrapperHash) return false;
    }

    g_wrapperTable = reinterpret_cast<void**>(base + kWrapperTableRva);
    g_wrapperCount = reinterpret_cast<uint32_t*>(base + kWrapperCountRva);
    g_wrapperDirty = reinterpret_cast<BYTE*>(base + kWrapperDirtyRva);
    g_wrapperCs    = reinterpret_cast<CRITICAL_SECTION*>(base + kWrapperCsRva);

    BYTE regPrefix[8];
    BYTE unregPrefix[8];
    memcpy(regPrefix, regTarget, sizeof(regPrefix));
    memcpy(unregPrefix, unregTarget, sizeof(unregPrefix));

    const bool ok =
        g_wrapperRegDetour.Install(
            "ff13-2-wrapper-registry-add", regTarget,
            reinterpret_cast<void*>(&RegisterWrapperHook),
            std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(regPrefix), sizeof(regPrefix)),
            nullptr) &&
        g_wrapperUnregDetour.Install(
            "ff13-2-wrapper-registry-remove", unregTarget,
            reinterpret_cast<void*>(&UnregisterWrapperHook),
            std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(unregPrefix), sizeof(unregPrefix)),
            nullptr);
    if (!ok) {
        g_wrapperUnregDetour.Revert();
        g_wrapperRegDetour.Revert();
        LogWarning("XIII-2 D3D9 wrapper registry O(1) opt skipped: detour install failed");
        return false;
    }

    Log("XIII-2 D3D9 wrapper registry O(1) + Present qsort bypass installed");
    return true;
}

void InstallDeviceSetTextureOpt(const ImageView& image, uintptr_t base) {
    const auto range = image.At(
        kDeviceProxySetTextureRva, sizeof(kExpectedDeviceSetTexturePrefix) + 4u);
    if (!range) return;
    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(range->data()));
    const uint32_t expectedMagicAddr =
        static_cast<uint32_t>(base + kWrapperMagicEnabledRva);
    uint32_t encodedMagicAddr = 0u;
    memcpy(&encodedMagicAddr, target + 12, sizeof(encodedMagicAddr));
    if (memcmp(target, kExpectedDeviceSetTexturePrefix,
               sizeof(kExpectedDeviceSetTexturePrefix)) != 0 ||
        encodedMagicAddr != expectedMagicAddr) {
        LogWarning("XIII-2 DeviceProxy::SetTexture cache skipped: byte contract mismatch at RVA 0x%X",
                   static_cast<unsigned>(kDeviceProxySetTextureRva));
        return;
    }

    const std::span<const std::byte> prefix(
        reinterpret_cast<const std::byte*>(kExpectedDeviceSetTexturePrefix),
        sizeof(kExpectedDeviceSetTexturePrefix));
    if (!g_deviceSetTextureDetour.Install(
            "ff13-2-device-proxy-set-texture-cache", target,
            reinterpret_cast<void*>(&DeviceProxySetTextureHook),
            prefix, reinterpret_cast<void**>(&g_originalDeviceSetTexture))) {
        LogWarning("XIII-2 DeviceProxy::SetTexture cache skipped: detour install failed");
        return;
    }

    Log("XIII-2 DeviceProxy::SetTexture cache installed: RVA=0x%X",
        static_cast<unsigned>(kDeviceProxySetTextureRva));
}

void InstallDeviceSetStreamOpt(const ImageView& image, uintptr_t base) {
    const auto range = image.At(kDeviceProxySetStreamSrcRva, 0x1Du);
    if (!range) return;
    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(range->data()));

    uint32_t encodedStreamsAddr = 0u;
    uint32_t encodedFlagsAddr = 0u;
    uint32_t encodedMagicAddr = 0u;
    memcpy(&encodedStreamsAddr, target + 0x0Bu, sizeof(encodedStreamsAddr));
    memcpy(&encodedFlagsAddr, target + 0x11u, sizeof(encodedFlagsAddr));
    memcpy(&encodedMagicAddr, target + 0x18u, sizeof(encodedMagicAddr));

    if (memcmp(target, kExpectedDeviceSetStreamPrefix,
               sizeof(kExpectedDeviceSetStreamPrefix)) != 0 ||
        target[0x08u] != 0x89u || target[0x09u] != 0x0Cu || target[0x0Au] != 0x95u ||
        encodedStreamsAddr != static_cast<uint32_t>(base + kWrapperStreamsRva) ||
        target[0x0Fu] != 0x83u || target[0x10u] != 0x0Du ||
        encodedFlagsAddr != static_cast<uint32_t>(base + kWrapperStateFlagsRva) ||
        target[0x15u] != 0x04u || target[0x16u] != 0x80u || target[0x17u] != 0x3Du ||
        encodedMagicAddr != static_cast<uint32_t>(base + kWrapperMagicEnabledRva) ||
        target[0x1Cu] != 0x00u) {
        LogWarning("XIII-2 DeviceProxy::SetStreamSource O(1) unwrap skipped: byte contract mismatch at RVA 0x%X",
                   static_cast<unsigned>(kDeviceProxySetStreamSrcRva));
        return;
    }

    const std::span<const std::byte> prefix(
        reinterpret_cast<const std::byte*>(kExpectedDeviceSetStreamPrefix),
        sizeof(kExpectedDeviceSetStreamPrefix));
    if (!g_deviceSetStreamDetour.Install(
            "ff13-2-device-proxy-set-stream-unwrap", target,
            reinterpret_cast<void*>(&DeviceProxySetStreamSourceHook),
            prefix, reinterpret_cast<void**>(&g_originalDeviceSetStream))) {
        LogWarning("XIII-2 DeviceProxy::SetStreamSource O(1) unwrap skipped: detour install failed");
        return;
    }

    Log("XIII-2 DeviceProxy::SetStreamSource O(1) unwrap installed: RVA=0x%X",
        static_cast<unsigned>(kDeviceProxySetStreamSrcRva));
}

void InstallUploadSkinningOpt(const ImageView& image) {
    const auto range = image.At(
        kUploadSkinningPaletteRva, sizeof(kExpectedUploadSkinningBytes));
    if (!range) return;
    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(range->data()));
    if (memcmp(target, kExpectedUploadSkinningBytes,
               sizeof(kExpectedUploadSkinningBytes)) != 0) {
        LogWarning("XIII-2 batched skinning palette upload skipped: byte contract mismatch at RVA 0x%X",
                   static_cast<unsigned>(kUploadSkinningPaletteRva));
        return;
    }

    const std::span<const std::byte> prefix(
        reinterpret_cast<const std::byte*>(kExpectedUploadSkinningBytes), 7u);
    if (!g_uploadSkinningDetour.Install(
            "ff13-2-batched-skinning-upload", target,
            reinterpret_cast<void*>(&UploadSkinningPaletteHook),
            prefix, nullptr)) {
        LogWarning("XIII-2 batched skinning palette upload skipped: detour install failed");
        return;
    }

    Log("XIII-2 batched skinning palette upload installed: RVA=0x%X",
        static_cast<unsigned>(kUploadSkinningPaletteRva));
}

void InstallApplyMaterialParamsOpt(const ImageView& image, uintptr_t base) {
    const auto applyRange = image.At(
        kApplyMaterialParamsRva, sizeof(kExpectedApplyMaterialParamsPrefix));
    const auto vsSetterRange = image.At(kMaterialVsSetterRva, 0x55u);
    const auto psSetterRange = image.At(kMaterialPsSetterRva, 0x57u);
    if (!applyRange || !vsSetterRange || !psSetterRange ||
        !image.At(kCurPixelShaderRva, sizeof(BYTE*))) {
        return;
    }

    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(applyRange->data()));
    const BYTE* const vsBytes =
        reinterpret_cast<const BYTE*>(vsSetterRange->data());
    const BYTE* const psBytes =
        reinterpret_cast<const BYTE*>(psSetterRange->data());

    uint32_t vsDevAddr = 0u;
    uint32_t psCurAddr = 0u;
    uint32_t psDevAddr = 0u;
    memcpy(&vsDevAddr, vsBytes + 0x51u, sizeof(vsDevAddr));
    memcpy(&psCurAddr, psBytes + 0x3Bu, sizeof(psCurAddr));
    memcpy(&psDevAddr, psBytes + 0x53u, sizeof(psDevAddr));

    const uint32_t expectedDevAddr = static_cast<uint32_t>(base + kDeviceRva);
    const uint32_t expectedPsAddr  = static_cast<uint32_t>(base + kCurPixelShaderRva);

    if (memcmp(target, kExpectedApplyMaterialParamsPrefix,
               sizeof(kExpectedApplyMaterialParamsPrefix)) != 0 ||
        vsBytes[0x4Fu] != 0x8Bu || vsBytes[0x50u] != 0x0Du ||
        vsDevAddr != expectedDevAddr ||
        psBytes[0x39u] != 0x8Bu || psBytes[0x3Au] != 0x0Du ||
        psCurAddr != expectedPsAddr ||
        psBytes[0x51u] != 0x8Bu || psBytes[0x52u] != 0x0Du ||
        psDevAddr != expectedDevAddr) {
        LogWarning("XIII-2 batched material constant apply skipped: byte contract mismatch at RVA 0x%X",
                   static_cast<unsigned>(kApplyMaterialParamsRva));
        return;
    }

    g_curPixelShaderPtr = reinterpret_cast<const BYTE* const*>(base + kCurPixelShaderRva);
    g_materialVsSetter  = reinterpret_cast<const void*>(base + kMaterialVsSetterRva);
    g_materialPsSetter  = reinterpret_cast<const void*>(base + kMaterialPsSetterRva);

    const std::span<const std::byte> prefix(
        reinterpret_cast<const std::byte*>(kExpectedApplyMaterialParamsPrefix),
        sizeof(kExpectedApplyMaterialParamsPrefix));
    if (!g_applyMaterialParamsDetour.Install(
            "ff13-2-batched-material-params", target,
            reinterpret_cast<void*>(&ApplyMaterialParamsHook),
            prefix, reinterpret_cast<void**>(&g_originalApplyMaterialParams))) {
        LogWarning("XIII-2 batched material constant apply skipped: detour install failed");
        return;
    }

    Log("XIII-2 batched material constant apply installed: RVA=0x%X",
        static_cast<unsigned>(kApplyMaterialParamsRva));
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::PerformanceOptimization) ||
        !settings::ActivePerformance().xiii2OptimizeStateSubmission) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;
    if (!image->At(kStreamSlotsRva, sizeof(StreamSlot) * 16u) ||
        !image->At(kFrameIndexRva, sizeof(uint32_t)) ||
        !image->At(kDeviceRva, sizeof(IDirect3DDevice9*)) ||
        !image->At(kRiCoreRva, sizeof(BYTE*)) ||
        !image->At(kWrapperMagicEnabledRva, sizeof(BYTE)) ||
        !image->At(kWrapperStreamsRva, sizeof(void*) * 16u) ||
        !image->At(kWrapperTexturesRva, sizeof(void*) * 16u) ||
        !image->At(kWrapperVtxTexturesRva, sizeof(void*) * 4u) ||
        !image->At(kWrapperStateFlagsRva, sizeof(uint32_t))) {
        LogWarning("XIII-2 stream binding opt skipped: globals outside image");
        return TRUE;
    }

    const uintptr_t base  = reinterpret_cast<uintptr_t>(image->Bytes().data());
    g_streamSlots         = reinterpret_cast<const StreamSlot*>(base + kStreamSlotsRva);
    g_frameIndex          = reinterpret_cast<const uint32_t*>(base + kFrameIndexRva);
    g_devicePtr           = reinterpret_cast<IDirect3DDevice9* const*>(base + kDeviceRva);
    g_riCorePtr           = reinterpret_cast<BYTE* const*>(base + kRiCoreRva);
    g_wrapperMagicEnabled = reinterpret_cast<const BYTE*>(base + kWrapperMagicEnabledRva);
    g_wrapperStreams      = reinterpret_cast<void**>(base + kWrapperStreamsRva);
    g_wrapperTextures     = reinterpret_cast<void**>(base + kWrapperTexturesRva);
    g_wrapperVtxTextures  = reinterpret_cast<void**>(base + kWrapperVtxTexturesRva);
    g_wrapperStateFlags   = reinterpret_cast<uint32_t*>(base + kWrapperStateFlagsRva);

    InstallBindStreamsOpt(*image, base);
    InstallGpuTimestampSyncOpt(*image, base);
    InstallQixBarrierOpt(*image);
    InstallUploadSkinningOpt(*image);
    InstallApplyMaterialParamsOpt(*image, base);
    InstallDeviceSetStreamOpt(*image, base);
    if (InstallWrapperRegistryOpt(*image, base)) {
        InstallDeviceSetTextureOpt(*image, base);
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &Initialize, nullptr, nullptr);
    return g_bindDetour.IsInstalled() || g_syncDetour.IsInstalled() ||
           g_qixBarrierDetour.IsInstalled() ||
           g_uploadSkinningDetour.IsInstalled() ||
           g_applyMaterialParamsDetour.IsInstalled() ||
           g_deviceSetStreamDetour.IsInstalled() ||
           g_deviceSetTextureDetour.IsInstalled();
}

void SetDirectRawTextures(void* tex0, void* tex1) noexcept {
    static_assert(sizeof(void*) == sizeof(LONG));
    WriteRelease(&g_directRawTex0,
                 static_cast<LONG>(reinterpret_cast<uintptr_t>(tex0)));
    WriteRelease(&g_directRawTex1,
                 static_cast<LONG>(reinterpret_cast<uintptr_t>(tex1)));
}

} // namespace novafix::game::xiii2_stream_binding_opt
