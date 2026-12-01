#include "game/titles/ff13_2/resources/unwrap.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "patch/memory_access.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace novafix::game::xiii2_resource_unwrap {
namespace {

// XIII-2 Steam 2014: this helper accepts either a Crystal Tools wrapper or a
// native D3D9 COM resource and must return the underlying COM interface.
constexpr std::uint32_t kResourceUnwrapRva = 0x0082FA30u;
constexpr std::uint32_t kWrapperModeFlagRva = 0x01FA8644u;
constexpr std::size_t kResourceUnwrapPrefixSize = 7;

constexpr std::uint32_t kWrapperMarker = 0xB00BEED0u;
constexpr std::uint32_t kMaximumMarkerWords = 32u;
constexpr LONG kNativeVtableCapacity = 32;
constexpr LONG kWrapperCacheCapacity = 32;

enum class ResolutionKind : std::uint8_t {
    Wrapped,
    Native,
    Rejected,
};

struct ImageRange {
    const void* begin{};
    const void* end{};
};

struct Resolution {
    void* resource{};
    ResolutionKind kind{ResolutionKind::Rejected};
};

struct WrapperOffsetEntry {
    void* vtable;
    std::uint32_t wordOffset;
};

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_detour;
ImageRange g_gameImage{};
std::atomic_uint32_t g_rejectedCalls{0};

SRWLOCK g_cacheLock = SRWLOCK_INIT;
void* g_nativeVtables[kNativeVtableCapacity]{};
volatile LONG g_nativeVtableCount = 0;

WrapperOffsetEntry g_wrapperOffsets[kWrapperCacheCapacity]{};
volatile LONG g_wrapperOffsetCount = 0;

__forceinline bool IsInsideImage(const void* address,
                                 ImageRange image) noexcept {
    const std::uintptr_t begin = reinterpret_cast<std::uintptr_t>(image.begin);
    const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(image.end);
    const std::uintptr_t value = reinterpret_cast<std::uintptr_t>(address);
    return value >= begin && value < end;
}

__declspec(noinline) bool ValidateAndCacheNativeVtable(void* vtable) noexcept {
    if (!patch::memory::IsReadable(vtable, sizeof(void*))) return false;
    void* const firstMethod = *static_cast<void* const*>(vtable);
    if (!firstMethod || !patch::memory::IsExecutable(firstMethod, 1u)) {
        return false;
    }

    AcquireSRWLockExclusive(&g_cacheLock);
    const LONG count = g_nativeVtableCount;
    bool present = false;
    for (LONG i = 0; i < count; ++i) {
        if (g_nativeVtables[i] == vtable) {
            present = true;
            break;
        }
    }
    if (!present && count < kNativeVtableCapacity) {
        g_nativeVtables[count] = vtable;
        MemoryBarrier();
        g_nativeVtableCount = count + 1;
    }
    ReleaseSRWLockExclusive(&g_cacheLock);
    return true;
}

__forceinline bool IsPlausibleVtable(void* vtable) noexcept {
    if (!vtable) return false;
    const LONG count = g_nativeVtableCount;
    for (LONG i = 0; i < count; ++i) {
        if (g_nativeVtables[i] == vtable) return true;
    }
    return ValidateAndCacheNativeVtable(vtable);
}

__declspec(noinline) Resolution ResolveWrappedSlow(void* candidate,
                                                   void* vtable) noexcept {
    const std::uint32_t* const words = static_cast<const std::uint32_t*>(candidate);
    for (std::uint32_t index = 0; index + 1u < kMaximumMarkerWords; ++index) {
        if (words[index] != kWrapperMarker) continue;
        void* const payload =
            *reinterpret_cast<void* const*>(words + index + 1u);
        if (!payload || !patch::memory::IsReadable(payload, sizeof(void*))) {
            return {};
        }
        void* const payloadVtable = *static_cast<void* const*>(payload);
        if (!IsPlausibleVtable(payloadVtable)) return {};

        AcquireSRWLockExclusive(&g_cacheLock);
        const LONG count = g_wrapperOffsetCount;
        bool present = false;
        for (LONG i = 0; i < count; ++i) {
            if (g_wrapperOffsets[i].vtable == vtable) {
                present = true;
                break;
            }
        }
        if (!present && count < kWrapperCacheCapacity) {
            g_wrapperOffsets[count].vtable = vtable;
            g_wrapperOffsets[count].wordOffset = index;
            MemoryBarrier();
            g_wrapperOffsetCount = count + 1;
        }
        ReleaseSRWLockExclusive(&g_cacheLock);
        return {payload, ResolutionKind::Wrapped};
    }
    return {};
}

__forceinline Resolution ResolveWrappedResource(void* candidate,
                                                void* vtable) noexcept {
    const std::uint32_t* const words = static_cast<const std::uint32_t*>(candidate);
    const LONG count = g_wrapperOffsetCount;
    for (LONG i = 0; i < count; ++i) {
        if (g_wrapperOffsets[i].vtable != vtable) continue;
        const std::uint32_t wordOffset = g_wrapperOffsets[i].wordOffset;
        if (words[wordOffset] == kWrapperMarker) {
            void* const payload =
                *reinterpret_cast<void* const*>(words + wordOffset + 1u);
            if (!payload) return {};
            void* const payloadVtable = *static_cast<void* const*>(payload);
            if (!IsPlausibleVtable(payloadVtable)) return {};
            return {payload, ResolutionKind::Wrapped};
        }
        break;
    }
    return ResolveWrappedSlow(candidate, vtable);
}

Resolution ResolveResource(void* candidate, ImageRange gameImage) noexcept {
    if (!candidate) return {};

    void* const vtable = *static_cast<void* const*>(candidate);
    if (!vtable) return {};

    // Native D3D9/DXVK/proxy COM objects have vtables outside the game image.
    if (!IsInsideImage(vtable, gameImage)) {
        return IsPlausibleVtable(vtable)
                   ? Resolution{candidate, ResolutionKind::Native}
                   : Resolution{};
    }

    // Crystal Tools wrappers use a game vtable and store the real COM resource
    // right after 0xB00BEED0 at a fixed class offset.
    return ResolveWrappedResource(candidate, vtable);
}

bool HasExpectedEntryContract(const std::byte* target,
                              const void* wrapperModeFlag) noexcept {
    if (target[0] != std::byte{0x80} ||
        target[1] != std::byte{0x3D} ||
        target[6] != std::byte{0x00}) {
        return false;
    }

    std::uint32_t encodedAddress = 0;
    std::memcpy(&encodedAddress, target + 2, sizeof(encodedAddress));
    return encodedAddress == static_cast<std::uint32_t>(
                                 reinterpret_cast<std::uintptr_t>(
                                     wrapperModeFlag));
}

void* __cdecl ResourceUnwrapHook(void* resource) {
    const Resolution resolution = ResolveResource(resource, g_gameImage);
    if (resolution.kind == ResolutionKind::Rejected) {
        const std::uint32_t count =
            g_rejectedCalls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count == 1) {
            Log("XIII-2 resource unwrap rejected an invalid object at %p", resource);
        }
    }
    return resolution.resource;
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::MemorySafety)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) {
        LogWarning("XIII-2 resource unwrap disabled: main image unavailable");
        return TRUE;
    }

    const auto bytes = image->Bytes();
    g_gameImage = {bytes.data(), bytes.data() + bytes.size()};

    const auto targetRange = image->At(
        kResourceUnwrapRva, kResourceUnwrapPrefixSize);
    const auto flagRange = image->At(kWrapperModeFlagRva, sizeof(std::byte));
    if (!targetRange || !flagRange) {
        LogWarning("XIII-2 resource unwrap disabled: image is smaller than its RVA contract");
        return TRUE;
    }

    std::byte* target = const_cast<std::byte*>(targetRange->data());
    const void* wrapperModeFlag = flagRange->data();
    if (!HasExpectedEntryContract(target, wrapperModeFlag)) {
        LogWarning("XIII-2 resource unwrap disabled: byte contract mismatch at RVA 0x%X",
            kResourceUnwrapRva);
        return TRUE;
    }

    std::array<std::byte, kResourceUnwrapPrefixSize> livePrefix{};
    std::memcpy(livePrefix.data(), target, livePrefix.size());
    if (!g_detour.Install(
            "ff13-2-resource-unwrap", target,
            reinterpret_cast<void*>(&ResourceUnwrapHook),
            livePrefix, nullptr)) {
        LogWarning("XIII-2 resource unwrap disabled: detour ownership failed");
        return TRUE;
    }

    Log("XIII-2 resource unwrap: RVA=0x%X", kResourceUnwrapRva);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &Initialize, nullptr, nullptr);
    return g_detour.IsInstalled();
}

} // namespace novafix::game::xiii2_resource_unwrap
