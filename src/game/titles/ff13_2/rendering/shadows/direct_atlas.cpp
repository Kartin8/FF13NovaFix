#include "game/titles/ff13_2/rendering/shadows/direct_atlas.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "patch/memory_access.h"
#include "settings/graphics_settings.h"

#include <windows.h>
#include <d3d9.h>
#include <intrin.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>

namespace novafix::game::xiii2_shadow_direct_atlas {
namespace {

// Crystal Tools shadow resource wrappers (x86 layout verified against retail FF13-2).
struct ShadowSurfaceWrapper {
    BYTE _pad0[0x0C];
    uint32_t width;
    uint32_t height;
    BYTE _pad14[0x04];
    uint32_t internalFormat;
    BYTE _pad1C[0x04];
    IDirect3DSurface9* nativeSurface;
};
static_assert(offsetof(ShadowSurfaceWrapper, width) == 0x0Cu);
static_assert(offsetof(ShadowSurfaceWrapper, height) == 0x10u);
static_assert(offsetof(ShadowSurfaceWrapper, internalFormat) == 0x18u);
static_assert(offsetof(ShadowSurfaceWrapper, nativeSurface) == 0x20u);

struct ShadowTextureWrapper {
    BYTE _pad0[0x10];
    uint32_t width;
    uint32_t height;
    BYTE _pad18[0x10];
    IDirect3DTexture9* nativeAlias;
    IDirect3DTexture9* nativeOwned;
    ShadowSurfaceWrapper* surfaceOwner;
};
static_assert(offsetof(ShadowTextureWrapper, width) == 0x10u);
static_assert(offsetof(ShadowTextureWrapper, height) == 0x14u);
static_assert(offsetof(ShadowTextureWrapper, nativeAlias) == 0x28u);
static_assert(offsetof(ShadowTextureWrapper, nativeOwned) == 0x2Cu);
static_assert(offsetof(ShadowTextureWrapper, surfaceOwner) == 0x30u);

struct ShadowScreenWrapper {
    uint32_t _vtable;
    ShadowTextureWrapper* color;
    BYTE _pad8[0x0C];
    ShadowTextureWrapper* depth;
};
static_assert(offsetof(ShadowScreenWrapper, color) == 0x04u);
static_assert(offsetof(ShadowScreenWrapper, depth) == 0x14u);

// sub_BE9A20 calls sub_74BE60 three times for the main shadow buffers:
//   RVA 0x007E9B09: atlas (W x 2W, R32F, no depth)
//   RVA 0x007E9B45: cascade0 (W x W, R32F, D24S8)
//   RVA 0x007E9B81: cascade1 (W x W, R32F, D24S8)
constexpr uint32_t kScreenFactoryRva          = 0x0034BE60u;
constexpr uint32_t kAtlasFactoryReturnRva     = 0x007E9B09u;
constexpr uint32_t kCascade0FactoryReturnRva  = 0x007E9B45u;
constexpr uint32_t kCascade1FactoryReturnRva  = 0x007E9B81u;
constexpr uint32_t kViewportRva               = 0x006418E0u;
constexpr uint32_t kClearRva                  = 0x00821330u;
constexpr uint32_t kMainShadowPassRva         = 0x008447F0u;
constexpr uint32_t kDeviceSlotRva             = 0x04D6BA88u;
constexpr uint32_t kCurrentColorOwnerSlotRva  = 0x04D6B400u;
constexpr uint32_t kCurrentDepthOwnerSlotRva  = 0x04D6B410u;
constexpr uint32_t kRendererFactoryGlobalRva  = 0x01F4E424u;
constexpr uint32_t kSceneDrawingByteRva       = 0x04D6B526u;

constexpr ptrdiff_t kRendererSplitCountOffset        = 948;
constexpr ptrdiff_t kRendererAtlasOffset             = 956;
constexpr ptrdiff_t kRendererCascade0Offset          = 964;
constexpr ptrdiff_t kRendererCascade1Offset          = 968;
constexpr ptrdiff_t kRendererFarReceiverMatrixOffset = 1060;
constexpr ptrdiff_t kRendererActiveTargetOffset      = 1832;
constexpr ptrdiff_t kRendererCascadeIndexOffset      = 2092;

constexpr uint32_t kExpectedSplitCount   = 2u;
constexpr uint32_t kInternalR32F         = 9u;
constexpr uint32_t kInternalD24S8        = 15u;
constexpr int kCascadePlaceholderDim     = 16;
constexpr float kReducedFarClipScale     = 0.5f;

constexpr std::array<std::byte, 8> kViewportPrefix{
    std::byte{0xD9}, std::byte{0x44}, std::byte{0x24}, std::byte{0x18},
    std::byte{0x8B}, std::byte{0x54}, std::byte{0x24}, std::byte{0x0C},
};
constexpr std::array<std::byte, 12> kMainShadowPassPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC},
    std::byte{0x83}, std::byte{0xE4}, std::byte{0xF0},
    std::byte{0x81}, std::byte{0xEC}, std::byte{0xD4}, std::byte{0x05},
    std::byte{0x00}, std::byte{0x00},
};

using ScreenFactoryFn = void** (__cdecl*)(
    void** output, int width, int height, int colorFormat, int depthFormat,
    int colorCount, int unknown, int flags, int trailing);
using SetViewportFn = int (__cdecl*)(
    int x, int y, int width, int height, float minZ, float maxZ);
using ClearFn = int (__cdecl*)(
    int flags, uint32_t color, float depth, int stencil);
using MainShadowPassFn = void* (__thiscall*)(void* renderer, void* view);

struct Layout {
    uint32_t cascadeWidth{};
    uint32_t cascadeHeight{};
    uint32_t atlasWidth{};
    uint32_t atlasHeight{};
};

struct Region {
    uint32_t left{};
    uint32_t top{};
    uint32_t right{};
    uint32_t bottom{};
};

struct TextureResource {
    ShadowTextureWrapper* object{};
    uint32_t logicalWidth{};
    uint32_t logicalHeight{};
    uint32_t internalFormat{};
    IDirect3DTexture9* nativeTexture{};
    ShadowSurfaceWrapper* surfaceOwner{};
    IDirect3DSurface9* nativeSurface{};
    D3DSURFACE_DESC textureDesc{};
    D3DSURFACE_DESC surfaceDesc{};
};

struct ScreenResource {
    ShadowScreenWrapper* object{};
    TextureResource color{};
    TextureResource depth{};
};

struct ResourceSnapshot {
    void* renderer{};
    IDirect3DDevice9* device{};
    ScreenResource atlas{};
    std::array<ScreenResource, 2> cascades{};
    Layout layout{};
};

struct AliasBinding {
    TextureResource* source{};
    const TextureResource* target{};
    IDirect3DTexture9* oldTexture{};
    IDirect3DSurface9* oldSurface{};
};

struct AliasTransaction {
    std::array<AliasBinding, 4> bindings{};
    bool active{};
};

struct FrameState {
    bool active{};
    bool atlasCleared{};
    DWORD clearedFlags{};
    DWORD clearedColor{};
    float clearedDepth{};
    DWORD clearedStencil{};
    void* renderer{};
    const ResourceSnapshot* snapshot{};
};

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_factoryDetour;
patch::Detour32 g_viewportDetour;
patch::Detour32 g_clearDetour;
patch::Detour32 g_shadowPassDetour;
ScreenFactoryFn g_originalFactory{};
SetViewportFn g_originalSetViewport{};
ClearFn g_originalClear{};
MainShadowPassFn g_originalShadowPass{};
std::byte* g_imageBase{};
void** g_deviceSlot{};
void** g_currentColorOwnerSlot{};
void** g_currentDepthOwnerSlot{};

std::atomic_bool g_installed{false};
std::atomic_bool g_hooksReady{false};
std::atomic_bool g_enabled{false};
std::atomic_bool g_factoryObserved{false};
std::atomic_bool g_cascadesShrunk{false};
std::atomic_bool g_failedClosed{false};
std::atomic_bool g_failClosedLogged{false};
std::atomic_bool g_validationFailureLogged{false};
std::atomic_bool g_clearFailureLogged{false};

thread_local FrameState g_frame{};
thread_local ResourceSnapshot g_cachedSnapshot{};
thread_local bool g_cacheValid{};

// --- Layout policy ---

bool IsValidLayout(const Layout& layout) {
    if (layout.cascadeWidth == 0u || layout.cascadeHeight == 0u ||
        layout.atlasWidth != layout.cascadeWidth) {
        return false;
    }
    const uint64_t expectedHeight =
        static_cast<uint64_t>(layout.cascadeHeight) * 2u;
    return expectedHeight <= (std::numeric_limits<uint32_t>::max)() &&
           layout.atlasHeight == static_cast<uint32_t>(expectedHeight) &&
           layout.atlasWidth <=
               static_cast<uint32_t>((std::numeric_limits<int32_t>::max)()) &&
           layout.atlasHeight <=
               static_cast<uint32_t>((std::numeric_limits<int32_t>::max)());
}

uint32_t FarCascadeRenderResolution(const Layout& layout) {
    if (!IsValidLayout(layout)) return 0u;
    return (layout.cascadeWidth == 8192u && layout.cascadeHeight == 8192u)
        ? 4096u : layout.cascadeWidth;
}

bool UsesReducedFarCascade(const Layout& layout) {
    const uint32_t res = FarCascadeRenderResolution(layout);
    return res != 0u && res < layout.cascadeWidth;
}

std::optional<Region> CascadeRenderRegion(const Layout& layout,
                                          uint32_t cascadeIndex) {
    if (!IsValidLayout(layout) || cascadeIndex >= 2u) return std::nullopt;
    if (cascadeIndex == 0u || !UsesReducedFarCascade(layout)) {
        const uint32_t top = layout.cascadeHeight * cascadeIndex;
        return Region{0u, top, layout.cascadeWidth, top + layout.cascadeHeight};
    }
    const uint32_t res = FarCascadeRenderResolution(layout);
    const uint32_t inset = (layout.cascadeWidth - res) / 2u;
    const uint32_t top = layout.cascadeHeight + inset;
    return Region{inset, top, inset + res, top + res};
}

DWORD ConvertClearColor(uint32_t engineColor) {
    return (engineColor & 0xFF00FF00u) |
           ((engineColor & 0x000000FFu) << 16u) |
           ((engineColor & 0x00FF0000u) >> 16u);
}

// --- Memory & COM validation ---

template <typename T>
bool ReadField(const void* object, ptrdiff_t offset, T& value) {
    if (!object) return false;
    const auto* addr = static_cast<const std::byte*>(object) + offset;
    if (!patch::memory::IsReadable(addr, sizeof(T))) return false;
    std::memcpy(&value, addr, sizeof(T));
    return true;
}

template <typename T>
T ReadTrusted(const void* object, ptrdiff_t offset) {
    T value{};
    std::memcpy(&value, static_cast<const std::byte*>(object) + offset,
                sizeof(value));
    return value;
}

bool ValidateComObject(void* object) {
    void** vtable{};
    return ReadField(object, 0, vtable) && vtable &&
           patch::memory::IsReadable(vtable, sizeof(void*) * 3u) &&
           patch::memory::IsExecutable(vtable[0], 1u) &&
           patch::memory::IsExecutable(vtable[1], 1u) &&
           patch::memory::IsExecutable(vtable[2], 1u);
}

bool ResourceBelongsToDevice(IDirect3DResource9* resource,
                             IDirect3DDevice9* expected) {
    if (!resource || !expected) return false;
    IDirect3DDevice9* owner{};
    const HRESULT result = resource->GetDevice(&owner);
    IUnknown* ownerId{};
    IUnknown* expectedId{};
    const bool matches =
        SUCCEEDED(result) && owner &&
        SUCCEEDED(owner->QueryInterface(
            IID_IUnknown, reinterpret_cast<void**>(&ownerId))) &&
        SUCCEEDED(expected->QueryInterface(
            IID_IUnknown, reinterpret_cast<void**>(&expectedId))) &&
        ownerId == expectedId;
    if (expectedId) expectedId->Release();
    if (ownerId) ownerId->Release();
    if (owner) owner->Release();
    return matches;
}

void FailClosed(const char* reason) {
    if (g_cascadesShrunk.load(std::memory_order_acquire)) {
        // Native cascades were already shrunk to 16x16 placeholders; disabling
        // aliasing permanently would leave broken 16x16 shadows for the session.
        if (!g_failClosedLogged.exchange(true, std::memory_order_acq_rel)) {
            LogWarning("XIII-2 cached direct atlas transient failure after cascade shrink: %s; keeping direct atlas armed for retry",
                       reason);
        }
        return;
    }
    g_enabled.store(false, std::memory_order_release);
    g_failedClosed.store(true, std::memory_order_release);
    if (!g_failClosedLogged.exchange(true, std::memory_order_acq_rel)) {
        LogWarning("XIII-2 cached direct atlas failed closed: %s; native shadow resources forced until restart",
                   reason);
    }
}

void LogValidationFailure(const char* reason) {
    if (!g_validationFailureLogged.exchange(true, std::memory_order_acq_rel)) {
        Log("XIII-2 direct shadow atlas validation rejected: %s; native pipeline retained",
            reason);
    }
}

void LogResourceValidationFailure(const char* role, const char* component,
                                  const char* reason) {
    if (!g_validationFailureLogged.exchange(true, std::memory_order_acq_rel)) {
        Log("XIII-2 direct shadow atlas validation rejected: %s %s %s; native pipeline retained",
            role, component, reason);
    }
}

// --- Resource snapshot validation ---

bool ReadTexture(ShadowTextureWrapper* object, IDirect3DDevice9* device,
                 TextureResource& output, const char*& failure) {
    output = {};
    failure = nullptr;
    output.object = object;
    if (!object || !patch::memory::IsReadable(object, sizeof(ShadowTextureWrapper))) {
        failure = "wrapper fields";
        return false;
    }
    output.logicalWidth = object->width;
    output.logicalHeight = object->height;
    output.surfaceOwner = object->surfaceOwner;
    if (!object->nativeAlias || object->nativeAlias != object->nativeOwned ||
        !output.surfaceOwner) {
        failure = "native ownership slots";
        return false;
    }
    if (!patch::memory::IsReadable(output.surfaceOwner,
                                   sizeof(ShadowSurfaceWrapper))) {
        failure = "surface wrapper fields";
        return false;
    }
    output.internalFormat = output.surfaceOwner->internalFormat;
    output.nativeSurface = output.surfaceOwner->nativeSurface;
    if (output.logicalWidth == 0u || output.logicalHeight == 0u ||
        !output.nativeSurface) {
        failure = "logical dimensions or native surface";
        return false;
    }
    if (!ValidateComObject(object->nativeOwned) ||
        !ValidateComObject(output.nativeSurface)) {
        failure = "COM object contract";
        return false;
    }

    output.nativeTexture = object->nativeOwned;
    if (FAILED(output.nativeTexture->GetLevelDesc(0u, &output.textureDesc)) ||
        FAILED(output.nativeSurface->GetDesc(&output.surfaceDesc))) {
        failure = "D3D9 descriptor query";
        return false;
    }
    if (output.textureDesc.Width != output.surfaceDesc.Width ||
        output.textureDesc.Height != output.surfaceDesc.Height ||
        output.textureDesc.Format != output.surfaceDesc.Format) {
        failure = "texture/surface descriptor mismatch";
        return false;
    }
    if (!ResourceBelongsToDevice(output.nativeTexture, device) ||
        !ResourceBelongsToDevice(output.nativeSurface, device)) {
        failure = "D3D9 device ownership";
        return false;
    }
    return true;
}

bool ReadScreen(ShadowScreenWrapper* object, IDirect3DDevice9* device,
                ScreenResource& output, const char* role) {
    output = {};
    output.object = object;
    if (!object || !patch::memory::IsReadable(object, sizeof(ShadowScreenWrapper))) {
        LogResourceValidationFailure(role, "screen", "wrapper fields");
        return false;
    }
    const char* failure{};
    if (!ReadTexture(object->color, device, output.color, failure)) {
        LogResourceValidationFailure(role, "color", failure);
        return false;
    }
    if (!ReadTexture(object->depth, device, output.depth, failure)) {
        LogResourceValidationFailure(role, "depth", failure);
        return false;
    }
    return true;
}

bool UsesNativeCascadeStorage(const ResourceSnapshot& snapshot) {
    for (const auto& cascade : snapshot.cascades) {
        if (cascade.color.nativeTexture == snapshot.atlas.color.nativeTexture ||
            cascade.color.nativeSurface == snapshot.atlas.color.nativeSurface ||
            cascade.depth.nativeTexture == snapshot.atlas.depth.nativeTexture ||
            cascade.depth.nativeSurface == snapshot.atlas.depth.nativeSurface ||
            cascade.color.logicalWidth != snapshot.layout.cascadeWidth ||
            cascade.color.logicalHeight != snapshot.layout.cascadeHeight ||
            cascade.depth.logicalWidth != snapshot.layout.cascadeWidth ||
            cascade.depth.logicalHeight != snapshot.layout.cascadeHeight) {
            return false;
        }
    }
    return true;
}

bool ReadSnapshot(void* renderer, ResourceSnapshot& output) {
    output = {};
    if (!renderer || !g_deviceSlot ||
        !patch::memory::IsReadable(g_deviceSlot, sizeof(void*)) ||
        !*g_deviceSlot || !ValidateComObject(*g_deviceSlot)) {
        LogValidationFailure("renderer or D3D9 device contract");
        return false;
    }

    uint32_t splitCount{};
    ShadowScreenWrapper* atlas{};
    ShadowScreenWrapper* cascade0{};
    ShadowScreenWrapper* cascade1{};
    const bool splitOk = ReadField(renderer, kRendererSplitCountOffset, splitCount);
    const bool atlasOk = ReadField(renderer, kRendererAtlasOffset, atlas);
    const bool c0Ok = ReadField(renderer, kRendererCascade0Offset, cascade0);
    const bool c1Ok = ReadField(renderer, kRendererCascade1Offset, cascade1);
    if (!splitOk || splitCount != kExpectedSplitCount ||
        !atlasOk || !atlas || !c0Ok || !cascade0 || !c1Ok || !cascade1) {
        if (!g_validationFailureLogged.exchange(true, std::memory_order_acq_rel)) {
            Log("XIII-2 direct shadow atlas validation rejected: renderer=%p split=%u readable=%d atlas=%p/%d cascade0=%p/%d cascade1=%p/%d; native pipeline retained",
                renderer, splitCount, splitOk, atlas, atlasOk,
                cascade0, c0Ok, cascade1, c1Ok);
        }
        return false;
    }

    output.renderer = renderer;
    output.device = static_cast<IDirect3DDevice9*>(*g_deviceSlot);
    if (!ReadScreen(atlas, output.device, output.atlas, "packed-atlas") ||
        !ReadScreen(cascade0, output.device, output.cascades[0], "cascade-0") ||
        !ReadScreen(cascade1, output.device, output.cascades[1], "cascade-1")) {
        return false;
    }

    const auto& first = output.cascades[0];
    const auto& second = output.cascades[1];
    output.layout = {
        first.color.logicalWidth,
        first.color.logicalHeight,
        output.atlas.color.logicalWidth,
        output.atlas.color.logicalHeight,
    };
    const bool logicalDimensionsMatch =
        first.color.logicalWidth == second.color.logicalWidth &&
        first.color.logicalHeight == second.color.logicalHeight &&
        first.depth.logicalWidth == first.color.logicalWidth &&
        first.depth.logicalHeight == first.color.logicalHeight &&
        second.depth.logicalWidth == second.color.logicalWidth &&
        second.depth.logicalHeight == second.color.logicalHeight &&
        output.atlas.depth.logicalWidth == output.atlas.color.logicalWidth &&
        output.atlas.depth.logicalHeight == output.atlas.color.logicalHeight;
    const bool formatsMatch =
        output.atlas.color.internalFormat == kInternalR32F &&
        output.atlas.depth.internalFormat == kInternalD24S8 &&
        first.color.internalFormat == kInternalR32F &&
        second.color.internalFormat == kInternalR32F &&
        first.depth.internalFormat == kInternalD24S8 &&
        second.depth.internalFormat == kInternalD24S8 &&
        output.atlas.color.textureDesc.Format == D3DFMT_R32F &&
        output.atlas.depth.textureDesc.Format == D3DFMT_D24S8;
    const bool atlasPhysicalDimensionsMatch =
        output.atlas.color.textureDesc.Width == output.layout.atlasWidth &&
        output.atlas.color.textureDesc.Height == output.layout.atlasHeight &&
        output.atlas.depth.textureDesc.Width == output.layout.atlasWidth &&
        output.atlas.depth.textureDesc.Height == output.layout.atlasHeight;
    if (!logicalDimensionsMatch || !formatsMatch ||
        !atlasPhysicalDimensionsMatch || !IsValidLayout(output.layout)) {
        LogValidationFailure("format or dimension contract");
        return false;
    }
    if (!UsesNativeCascadeStorage(output)) {
        LogValidationFailure("mixed or unexpected native storage ownership");
        return false;
    }
    return true;
}

bool TextureStillNative(const TextureResource& resource) {
    return resource.object && resource.surfaceOwner &&
           resource.object->width == resource.logicalWidth &&
           resource.object->height == resource.logicalHeight &&
           resource.object->nativeAlias == resource.nativeTexture &&
           resource.object->nativeOwned == resource.nativeTexture &&
           resource.surfaceOwner->nativeSurface == resource.nativeSurface;
}

bool CachedSnapshotMatches(void* renderer, const ResourceSnapshot& snapshot) {
    if (!renderer || renderer != snapshot.renderer || !g_deviceSlot ||
        *g_deviceSlot != snapshot.device) {
        return false;
    }
    if (ReadTrusted<void*>(renderer, kRendererAtlasOffset) != snapshot.atlas.object ||
        ReadTrusted<void*>(renderer, kRendererCascade0Offset) != snapshot.cascades[0].object ||
        ReadTrusted<void*>(renderer, kRendererCascade1Offset) != snapshot.cascades[1].object) {
        return false;
    }
    if (!TextureStillNative(snapshot.atlas.color) ||
        !TextureStillNative(snapshot.atlas.depth)) {
        return false;
    }
    for (const auto& cascade : snapshot.cascades) {
        if (!TextureStillNative(cascade.color) ||
            !TextureStillNative(cascade.depth)) {
            return false;
        }
    }
    return true;
}

// --- Alias transaction ---

bool AliasFieldsWritable(const ResourceSnapshot& snapshot) {
    for (const auto& cascade : snapshot.cascades) {
        const TextureResource* resources[2]{&cascade.color, &cascade.depth};
        for (const TextureResource* res : resources) {
            if (!patch::memory::IsWritable(&res->object->nativeAlias,
                                           sizeof(void*) * 2u) ||
                !patch::memory::IsWritable(&res->surfaceOwner->nativeSurface,
                                           sizeof(void*))) {
                return false;
            }
        }
    }
    return true;
}

void BeginCascadeAlias(ResourceSnapshot& snapshot,
                       AliasTransaction& transaction) {
    transaction.bindings = {{
        {&snapshot.cascades[0].color, &snapshot.atlas.color},
        {&snapshot.cascades[0].depth, &snapshot.atlas.depth},
        {&snapshot.cascades[1].color, &snapshot.atlas.color},
        {&snapshot.cascades[1].depth, &snapshot.atlas.depth},
    }};
    for (auto& binding : transaction.bindings) {
        binding.oldTexture = binding.source->nativeTexture;
        binding.oldSurface = binding.source->nativeSurface;
        binding.source->object->nativeAlias = binding.target->nativeTexture;
        binding.source->object->nativeOwned = binding.target->nativeTexture;
        binding.source->surfaceOwner->nativeSurface =
            binding.target->nativeSurface;
    }
    transaction.active = true;
}

void RestoreCascadeStorage(AliasTransaction& transaction) {
    if (!transaction.active) return;
    for (const auto& binding : transaction.bindings) {
        binding.source->object->nativeAlias = binding.oldTexture;
        binding.source->object->nativeOwned = binding.oldTexture;
        binding.source->surfaceOwner->nativeSurface = binding.oldSurface;
    }
    transaction.active = false;
}

// --- Frame runtime ---

bool PrepareFrame(void* renderer, ResourceSnapshot& snapshot,
                  AliasTransaction& transaction) {
    if (!g_hooksReady.load(std::memory_order_acquire) ||
        !g_enabled.load(std::memory_order_acquire)) {
        return false;
    }
    if (!g_cacheValid || !CachedSnapshotMatches(renderer, g_cachedSnapshot)) {
        ResourceSnapshot refreshed{};
        if (!ReadSnapshot(renderer, refreshed) ||
            !AliasFieldsWritable(refreshed)) {
            g_cacheValid = false;
            FailClosed("shadow owner/device validation failed");
            return false;
        }
        if (UsesReducedFarCascade(refreshed.layout) &&
            !patch::memory::IsWritable(
                static_cast<std::byte*>(renderer) +
                    kRendererFarReceiverMatrixOffset,
                sizeof(float) * 16u)) {
            g_cacheValid = false;
            FailClosed("far receiver matrix is not writable");
            return false;
        }
        g_cachedSnapshot = refreshed;
        g_cacheValid = true;
    }
    snapshot = g_cachedSnapshot;
    BeginCascadeAlias(snapshot, transaction);
    return true;
}

std::optional<uint32_t> ActiveCascade() {
    const ResourceSnapshot* snapshot = g_frame.snapshot;
    if (!g_frame.active || !g_frame.renderer || !snapshot ||
        !g_currentColorOwnerSlot || !g_currentDepthOwnerSlot) {
        return std::nullopt;
    }
    const uint32_t index = ReadTrusted<uint32_t>(
        g_frame.renderer, kRendererCascadeIndexOffset);
    const void* activeTarget = ReadTrusted<void*>(
        g_frame.renderer, kRendererActiveTargetOffset);
    if (index >= snapshot->cascades.size() ||
        activeTarget != snapshot->cascades[index].object ||
        *g_currentColorOwnerSlot != snapshot->cascades[index].color.surfaceOwner ||
        *g_currentDepthOwnerSlot != snapshot->cascades[index].depth.surfaceOwner) {
        return std::nullopt;
    }
    return index;
}

void PatchLogicalDimensions(void* screenObj, uint32_t logicalW,
                            uint32_t logicalH) {
    auto* screen = static_cast<ShadowScreenWrapper*>(screenObj);
    if (!screen) return;
    ShadowTextureWrapper* textures[2] = {screen->color, screen->depth};
    for (ShadowTextureWrapper* tex : textures) {
        if (!tex) continue;
        tex->width = logicalW;
        tex->height = logicalH;
        if (tex->surfaceOwner) {
            tex->surfaceOwner->width = logicalW;
            tex->surfaceOwner->height = logicalH;
        }
    }
}

// --- Native hooks ---

void** __cdecl ScreenFactoryHook(
    void** output, int width, int height, int colorFormat, int depthFormat,
    int colorCount, int unknown, int flags, int trailing) {
    ScreenFactoryFn original = g_originalFactory;
    if (!original) return output;

    const bool optimizeShadows =
        settings::Active().xiii2OptimizeShadowPipeline &&
        g_hooksReady.load(std::memory_order_acquire) &&
        !g_failedClosed.load(std::memory_order_acquire) &&
        g_imageBase != nullptr;
    if (!optimizeShadows) {
        return original(output, width, height, colorFormat, depthFormat,
                        colorCount, unknown, flags, trailing);
    }

    const auto* returnAddress =
        reinterpret_cast<const std::byte*>(_ReturnAddress());
    const bool atlasCall =
        returnAddress == g_imageBase + kAtlasFactoryReturnRva &&
        width > 0 && height == width * 2 &&
        colorFormat == static_cast<int>(kInternalR32F) &&
        depthFormat == 0 && colorCount == 1 && flags == 16;
    if (atlasCall) {
        void** result = original(
            output, width, height, colorFormat,
            static_cast<int>(kInternalD24S8),
            colorCount, unknown, flags, trailing);
        if (!result || !output || !*output) {
            FailClosed("D24S8 atlas attachment was rejected");
            return original(
                output, width, height, colorFormat, depthFormat,
                colorCount, unknown, flags, trailing);
        }
        g_factoryObserved.store(true, std::memory_order_release);
        // Activate direct atlas immediately so cascades never render into
        // placeholder surfaces before the opaque shadow shader is first seen.
        g_enabled.store(true, std::memory_order_release);
        return result;
    }

    const bool cascadeCall =
        g_factoryObserved.load(std::memory_order_acquire) &&
        (returnAddress == g_imageBase + kCascade0FactoryReturnRva ||
         returnAddress == g_imageBase + kCascade1FactoryReturnRva) &&
        width > kCascadePlaceholderDim && width == height &&
        colorFormat == static_cast<int>(kInternalR32F) &&
        depthFormat == static_cast<int>(kInternalD24S8) &&
        colorCount == 1 && flags == 16;
    if (cascadeCall) {
        void** result = original(
            output, kCascadePlaceholderDim, kCascadePlaceholderDim,
            colorFormat, depthFormat, colorCount, unknown, flags, trailing);
        if (result && output && *output) {
            g_cascadesShrunk.store(true, std::memory_order_release);
            PatchLogicalDimensions(*output, static_cast<uint32_t>(width),
                                   static_cast<uint32_t>(height));
            if (returnAddress == g_imageBase + kCascade0FactoryReturnRva) {
                const uint32_t savedMb = static_cast<uint32_t>(
                    (static_cast<uint64_t>(width) * height * 8ull * 2ull) /
                    (1024ull * 1024ull));
                Log("XIII-2 unused shadow cascades shrunk to %dx%d placeholders (logical %dx%d): saved ~%u MB VRAM",
                    kCascadePlaceholderDim, kCascadePlaceholderDim,
                    width, height, savedMb);
            }
            return result;
        }
    }

    return original(output, width, height, colorFormat, depthFormat,
                    colorCount, unknown, flags, trailing);
}

int __cdecl SetViewportHook(
    int x, int y, int width, int height, float minZ, float maxZ) {
    const auto cascade = ActiveCascade();
    const ResourceSnapshot* snapshot = g_frame.snapshot;
    if (cascade &&
        width == static_cast<int>(snapshot->layout.cascadeWidth) &&
        height == static_cast<int>(snapshot->layout.cascadeHeight)) {
        const auto region = CascadeRenderRegion(snapshot->layout, *cascade);
        if (region && *cascade == 1u && UsesReducedFarCascade(snapshot->layout)) {
            x = static_cast<int>(region->left);
            y = static_cast<int>(region->top);
            width = static_cast<int>(region->right - region->left);
            height = static_cast<int>(region->bottom - region->top);
        } else if (region && y >= 0 &&
                   static_cast<uint32_t>(y) <= snapshot->layout.cascadeHeight) {
            y += static_cast<int>(region->top);
        }
    }
    return g_originalSetViewport
        ? g_originalSetViewport(x, y, width, height, minZ, maxZ) : 0;
}

int __cdecl ClearHook(int flags, uint32_t color, float depth, int stencil) {
    const auto cascade = ActiveCascade();
    const ResourceSnapshot* snapshot = g_frame.snapshot;
    if (!cascade || !snapshot || !snapshot->device) {
        return g_originalClear
            ? g_originalClear(flags, color, depth, stencil)
            : D3DERR_INVALIDCALL;
    }

    DWORD clearFlags = 0u;
    if ((flags & 1) != 0) clearFlags |= D3DCLEAR_TARGET;
    if ((flags & 2) != 0) clearFlags |= D3DCLEAR_ZBUFFER;
    if ((flags & 4) != 0) clearFlags |= D3DCLEAR_STENCIL;
    const DWORD clearColor = ConvertClearColor(color);
    const DWORD clearStencil = static_cast<DWORD>(stencil);

    // Cascade 0 performs one full-atlas Clear(0, nullptr) with full viewport so
    // the GPU uses Hardware Fast Clear and preserves Hi-Z compression.
    // Cascade 1 skips its redundant clear since cascade 0 is viewport-clipped.
    if (g_frame.atlasCleared &&
        g_frame.clearedFlags == clearFlags &&
        g_frame.clearedColor == clearColor &&
        g_frame.clearedDepth == depth &&
        g_frame.clearedStencil == clearStencil) {
        return D3D_OK;
    }

    IDirect3DDevice9* const device = snapshot->device;
    D3DVIEWPORT9 savedViewport{};
    const bool hasSavedViewport = SUCCEEDED(device->GetViewport(&savedViewport));
    DWORD savedScissor = FALSE;
    const bool hadScissor =
        SUCCEEDED(device->GetRenderState(D3DRS_SCISSORTESTENABLE, &savedScissor)) &&
        savedScissor != FALSE;

    if (hadScissor) {
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    }
    const D3DVIEWPORT9 fullAtlasViewport{
        0u, 0u,
        snapshot->layout.atlasWidth,
        snapshot->layout.atlasHeight,
        0.0f, 1.0f,
    };
    device->SetViewport(&fullAtlasViewport);
    const HRESULT result = device->Clear(
        0u, nullptr, clearFlags, clearColor, depth, clearStencil);
    if (hasSavedViewport) {
        device->SetViewport(&savedViewport);
    }
    if (hadScissor) {
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, savedScissor);
    }

    if (SUCCEEDED(result)) {
        g_frame.atlasCleared = true;
        g_frame.clearedFlags = clearFlags;
        g_frame.clearedColor = clearColor;
        g_frame.clearedDepth = depth;
        g_frame.clearedStencil = clearStencil;
    } else {
        if (!g_clearFailureLogged.exchange(true, std::memory_order_acq_rel)) {
            Log("XIII-2 cached direct atlas fast clear result=0x%08lX",
                static_cast<unsigned long>(result));
        }
        if (g_cascadesShrunk.load(std::memory_order_acquire)) {
            return g_originalClear
                ? g_originalClear(flags, color, depth, stencil) : result;
        }
        FailClosed("full-atlas D3D9 fast clear failed");
    }
    return result;
}

void* __fastcall MainShadowPassHook(void* renderer, void*, void* view) {
    MainShadowPassFn original = g_originalShadowPass;
    if (!original) return nullptr;

    ResourceSnapshot snapshot{};
    AliasTransaction transaction{};
    const FrameState previous = g_frame;
    g_frame = {};
    g_frame.active = PrepareFrame(renderer, snapshot, transaction);
    g_frame.renderer = renderer;
    g_frame.snapshot = &snapshot;

    void* result = original(renderer, view);

    if (g_frame.active && UsesReducedFarCascade(snapshot.layout)) {
        auto* matrix = reinterpret_cast<float*>(
            static_cast<std::byte*>(renderer) +
            kRendererFarReceiverMatrixOffset);
        constexpr std::size_t kClipXYElements[]{0u, 1u, 4u, 5u, 8u, 9u, 12u, 13u};
        for (const std::size_t index : kClipXYElements) {
            matrix[index] *= kReducedFarClipScale;
        }
    }
    RestoreCascadeStorage(transaction);
    g_frame = previous;
    return result;
}

void RevertHooks() {
    g_hooksReady.store(false, std::memory_order_release);
    g_factoryDetour.RevertAndClear(g_originalFactory);
    g_shadowPassDetour.RevertAndClear(g_originalShadowPass);
    g_clearDetour.RevertAndClear(g_originalClear);
    g_viewportDetour.RevertAndClear(g_originalSetViewport);
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::ShaderCorrection)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) {
        LogWarning("XIII-2 direct shadow atlas unavailable: image contract missing");
        return TRUE;
    }
    const auto factoryRange = image->At(kScreenFactoryRva, 8u);
    const auto viewportRange = image->At(kViewportRva, kViewportPrefix.size());
    const auto clearRange = image->At(kClearRva, 8u);
    const auto shadowPassRange = image->At(
        kMainShadowPassRva, kMainShadowPassPrefix.size());
    const auto deviceSlotRange = image->At(kDeviceSlotRva, sizeof(void*));
    const auto colorOwnerRange = image->At(kCurrentColorOwnerSlotRva, sizeof(void*));
    const auto depthOwnerRange = image->At(kCurrentDepthOwnerSlotRva, sizeof(void*));
    const auto atlasReturnRange = image->At(kAtlasFactoryReturnRva, 1u);
    const auto rendererFactoryAddress = image->Address32(
        kRendererFactoryGlobalRva, sizeof(void*));
    const auto sceneDrawingAddress = image->Address32(kSceneDrawingByteRva, 1u);
    if (!factoryRange || !viewportRange || !clearRange || !shadowPassRange ||
        !deviceSlotRange || !colorOwnerRange || !depthOwnerRange ||
        !atlasReturnRange || !rendererFactoryAddress || !sceneDrawingAddress) {
        LogWarning("XIII-2 direct shadow atlas unavailable: RVA contract outside image or x86 address space");
        return TRUE;
    }

    g_imageBase = const_cast<std::byte*>(image->Bytes().data());
    g_deviceSlot = reinterpret_cast<void**>(
        const_cast<std::byte*>(deviceSlotRange->data()));
    g_currentColorOwnerSlot = reinterpret_cast<void**>(
        const_cast<std::byte*>(colorOwnerRange->data()));
    g_currentDepthOwnerSlot = reinterpret_cast<void**>(
        const_cast<std::byte*>(depthOwnerRange->data()));

    std::array<std::byte, 8> factoryPrefix{
        std::byte{0x83}, std::byte{0xEC}, std::byte{0x0C}, std::byte{0xA1},
        std::byte{}, std::byte{}, std::byte{}, std::byte{},
    };
    std::memcpy(factoryPrefix.data() + 4u, &*rendererFactoryAddress, 4u);

    std::array<std::byte, 8> clearPrefix{
        std::byte{0x51}, std::byte{0x80}, std::byte{0x3D},
        std::byte{}, std::byte{}, std::byte{}, std::byte{}, std::byte{0x00},
    };
    std::memcpy(clearPrefix.data() + 3u, &*sceneDrawingAddress, 4u);

    auto* factory = const_cast<std::byte*>(factoryRange->data());
    auto* viewport = const_cast<std::byte*>(viewportRange->data());
    auto* clear = const_cast<std::byte*>(clearRange->data());
    auto* shadowPass = const_cast<std::byte*>(shadowPassRange->data());
    if (std::memcmp(factory, factoryPrefix.data(), factoryPrefix.size()) != 0 ||
        std::memcmp(viewport, kViewportPrefix.data(), kViewportPrefix.size()) != 0 ||
        std::memcmp(clear, clearPrefix.data(), clearPrefix.size()) != 0 ||
        std::memcmp(shadowPass, kMainShadowPassPrefix.data(),
                    kMainShadowPassPrefix.size()) != 0) {
        LogWarning("XIII-2 direct shadow atlas unavailable: executable contract mismatch");
        return TRUE;
    }

    const bool ok =
        g_viewportDetour.Install(
            "xiii2-shadow-atlas-viewport", viewport,
            reinterpret_cast<void*>(&SetViewportHook), kViewportPrefix,
            reinterpret_cast<void**>(&g_originalSetViewport)) &&
        g_clearDetour.Install(
            "xiii2-shadow-atlas-clear", clear,
            reinterpret_cast<void*>(&ClearHook), clearPrefix,
            reinterpret_cast<void**>(&g_originalClear)) &&
        g_shadowPassDetour.Install(
            "xiii2-shadow-atlas-main-pass", shadowPass,
            reinterpret_cast<void*>(&MainShadowPassHook), kMainShadowPassPrefix,
            reinterpret_cast<void**>(&g_originalShadowPass)) &&
        g_factoryDetour.Install(
            "xiii2-shadow-atlas-factory", factory,
            reinterpret_cast<void*>(&ScreenFactoryHook), factoryPrefix,
            reinterpret_cast<void**>(&g_originalFactory));
    if (!ok) {
        RevertHooks();
        LogWarning("XIII-2 direct shadow atlas unavailable: atomic hook ownership rejected; native pipeline retained");
        return TRUE;
    }

    g_hooksReady.store(true, std::memory_order_release);
    g_installed.store(true, std::memory_order_release);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &Initialize, nullptr, nullptr);
    return g_installed.load(std::memory_order_acquire);
}

bool Enable() {
    const bool installed = g_installed.load(std::memory_order_acquire);
    const bool factoryObserved = g_factoryObserved.load(std::memory_order_acquire);
    const bool failedClosed = g_failedClosed.load(std::memory_order_acquire);
    if (!installed || !factoryObserved || failedClosed) {
        Log("XIII-2 cached direct atlas enable rejected: installed=%d factory=%d failed-closed=%d",
            installed, factoryObserved, failedClosed);
        return false;
    }
    g_enabled.store(true, std::memory_order_release);
    return true;
}

Status Snapshot() {
    return Status{
        g_installed.load(std::memory_order_acquire),
        g_enabled.load(std::memory_order_acquire),
        g_factoryObserved.load(std::memory_order_acquire),
        g_failedClosed.load(std::memory_order_acquire),
    };
}

bool SuppressNativePacking(void* source, void* destination) {
    if (!g_frame.active || !source || !destination || !g_frame.snapshot ||
        !g_enabled.load(std::memory_order_acquire)) {
        return false;
    }
    const auto* srcSurface =
        static_cast<const ShadowSurfaceWrapper*>(source)->nativeSurface;
    const auto* dstSurface =
        static_cast<const ShadowSurfaceWrapper*>(destination)->nativeSurface;
    return srcSurface && srcSurface == dstSurface &&
           dstSurface == g_frame.snapshot->atlas.color.nativeSurface;
}

} // namespace novafix::game::xiii2_shadow_direct_atlas
