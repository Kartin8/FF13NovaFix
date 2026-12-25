#include "game/titles/lightning_returns/ui/button_guides/registry.h"
#include "game/titles/lightning_returns/ui/button_guides/snapshot_hud_guide.h"

#include "diagnostics/hook_profiler.h"
#include "game/core/image_view.h"
#include "game/titles/lightning_returns/ui/message_window.h"
#include "patch/detour32.h"
#include "patch/memory_access.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::lr_prompt_guides {
namespace {

constexpr uint32_t kTextLabelDestructorRva = 0x0003C9C0u;
constexpr uint32_t kTextLabelRebuildRva = 0x00484920u;
constexpr uint32_t kButtonGlyphMeasureRva = 0x004B4B60u;
constexpr uint32_t kSnsCameraModeConstructorRva = 0x000486C0u;
constexpr uint32_t kLayoutNodeFindRva = 0x003BEC60u;
constexpr uint32_t kLayoutCreateRva = 0x0044FF40u;
constexpr uint32_t kGuiTextLabelVtableRva = 0x009F912Cu;

constexpr size_t kMaximumCapturedSourceBytes = 2048u;
constexpr size_t kMaximumCapturedGuides = 512u;
static_assert((kMaximumCapturedGuides & (kMaximumCapturedGuides - 1u)) == 0u);
constexpr size_t kGuideIndexBuckets = 1024u;
static_assert((kGuideIndexBuckets & (kGuideIndexBuckets - 1u)) == 0u);
constexpr size_t kGuideHintBuckets = 256u;
static_assert((kGuideHintBuckets & (kGuideHintBuckets - 1u)) == 0u);

constexpr BYTE kTextLabelDestructorPrefix[5] = {
    0x55, 0x8B, 0xEC, 0x6A, 0xFF,
};
constexpr BYTE kTextLabelRebuildPrefix[16] = {
    0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x0C, 0x83, 0xEC,
    0x10, 0x56, 0x57, 0x8B, 0xF1, 0x8B, 0x4D, 0x08,
};
constexpr BYTE kButtonGlyphMeasurePrefix[6] = {
    0x55, 0x8B, 0xEC, 0x56, 0x6A, 0x00,
};
constexpr BYTE kSnsCameraModeConstructorPrefix[5] = {
    0x55, 0x8B, 0xEC, 0x6A, 0xFF,
};
constexpr BYTE kLayoutNodeFindPrefix[8] = {
    0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x85, 0xC0,
};
constexpr BYTE kLayoutCreatePrefix[9] = {
    0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x50, 0x6A, 0xFF,
};

using TextLabelDestructorFn = int (__thiscall*)(void*, int);
using TextLabelRebuildFn = int (__thiscall*)(void*, const void*, int);
using ButtonGlyphMeasureFn = int (__cdecl*)(int16_t);
using SnsCameraModeConstructorFn = int (__thiscall*)(void*, int, int);
using LayoutNodeFindFn = void* (__cdecl*)(void*, int);
using LayoutCreateFn = void* (__thiscall*)(void*, int);

enum class GuideKind : uint8_t {
    None,
    Snapshot,
    StandaloneSnapshotHud,
};

struct CapturedGuide {
    void* label;
    void* vtable;
    int preserveMode;
    uint16_t byteCount;
    GuideKind kind;
    void* alignmentContainer;
    void* alignmentReferenceLabel;
    float alignmentBaseX;
    uint32_t refreshGeneration;
    BYTE bytes[kMaximumCapturedSourceBytes];
};

struct ReplayGuide {
    void* label;
    void* vtable;
    int preserveMode;
    const void* source;
    GuideKind kind;
    void* alignmentContainer;
    void* alignmentReferenceLabel;
    float alignmentBaseX;
};

struct GuideIndexEntry {
    void* label;
    uint16_t guideIndex;
};

// Heap-allocated once on Install(): keeps every CapturedGuide::bytes buffer at
// a permanent address (GuiPrimitiveText stores layout.source) with 0 static BSS
// and 0 per-refresh heap allocations.
struct GuideStorage {
    CapturedGuide guides[kMaximumCapturedGuides];
    ReplayGuide replayScratch[kMaximumCapturedGuides];
    GuideIndexEntry index[kGuideIndexBuckets];
    uint16_t freeSlots[kMaximumCapturedGuides];
    size_t usedHighWater;
    size_t freeCount;
};

patch::Detour32 g_textLabelDestructorDetour;
patch::Detour32 g_textLabelRebuildDetour;
patch::Detour32 g_buttonGlyphMeasureDetour;
patch::Detour32 g_snsCameraModeConstructorDetour;

TextLabelDestructorFn g_originalTextLabelDestructor = nullptr;
TextLabelRebuildFn g_textLabelRebuild = nullptr;
ButtonGlyphMeasureFn g_originalButtonGlyphMeasure = nullptr;
SnsCameraModeConstructorFn g_originalSnsCameraModeConstructor = nullptr;
LayoutNodeFindFn g_layoutNodeFind = nullptr;
LayoutCreateFn g_layoutCreate = nullptr;

INIT_ONCE g_nativeLockOnce = INIT_ONCE_STATIC_INIT;
CRITICAL_SECTION g_nativeGuideLock;
SRWLOCK g_guideLock = SRWLOCK_INIT;
GuideStorage* g_storage = nullptr;
volatile LONG g_guideHints[kGuideHintBuckets] = {};
volatile LONG g_activeRefreshGeneration = 0;
PVOID volatile g_snapshotStandaloneLabel = nullptr;
PVOID volatile g_snapshotAlignmentReferenceLabel = nullptr;

thread_local bool* g_pendingContainsButton = nullptr;
thread_local bool g_inSnapshotCameraCtor = false;

BOOL CALLBACK InitNativeGuideLock(PINIT_ONCE, PVOID, PVOID*) {
    InitializeCriticalSection(&g_nativeGuideLock);
    return TRUE;
}

void EnterNativeGuideLock() {
    InitOnceExecuteOnce(
        &g_nativeLockOnce, &InitNativeGuideLock, nullptr, nullptr);
    EnterCriticalSection(&g_nativeGuideLock);
}

void LeaveNativeGuideLock() {
    LeaveCriticalSection(&g_nativeGuideLock);
}

size_t GuideBucket(void* label) {
    const auto value = reinterpret_cast<uintptr_t>(label);
    return (value >> 4u) & (kGuideIndexBuckets - 1u);
}

size_t HintBucket(void* label) {
    const auto value = reinterpret_cast<uintptr_t>(label);
    return ((value >> 4u) ^ (value >> 12u)) & (kGuideHintBuckets - 1u);
}

bool MayContain(void* label) {
    return label &&
           InterlockedCompareExchange(
               &g_guideHints[HintBucket(label)], 0, 0) > 0;
}

void InsertGuideIndexLocked(void* label, size_t guideIndex) {
    constexpr size_t mask = kGuideIndexBuckets - 1u;
    const size_t start = GuideBucket(label);
    for (size_t probe = 0u; probe < kGuideIndexBuckets; ++probe) {
        GuideIndexEntry& slot = g_storage->index[(start + probe) & mask];
        if (!slot.label) {
            slot.label = label;
            slot.guideIndex = static_cast<uint16_t>(guideIndex);
            return;
        }
    }
}

void EraseGuideIndexLocked(void* label) {
    constexpr size_t mask = kGuideIndexBuckets - 1u;
    const size_t start = GuideBucket(label);
    for (size_t probe = 0u; probe < kGuideIndexBuckets; ++probe) {
        const size_t current = (start + probe) & mask;
        if (!g_storage->index[current].label) return;
        if (g_storage->index[current].label != label) continue;

        size_t hole = current;
        size_t next = (hole + 1u) & mask;
        while (g_storage->index[next].label) {
            const size_t ideal = GuideBucket(g_storage->index[next].label);
            if (((next - ideal) & mask) >= ((next - hole) & mask)) {
                g_storage->index[hole] = g_storage->index[next];
                hole = next;
            }
            next = (next + 1u) & mask;
        }
        g_storage->index[hole] = {};
        return;
    }
}

size_t FindGuideIndexLocked(void* label) {
    if (!label || !g_storage) return kMaximumCapturedGuides;

    constexpr size_t mask = kGuideIndexBuckets - 1u;
    const size_t start = GuideBucket(label);
    for (size_t probe = 0u; probe < kGuideIndexBuckets; ++probe) {
        const GuideIndexEntry& slot = g_storage->index[(start + probe) & mask];
        if (!slot.label) return kMaximumCapturedGuides;
        if (slot.label == label && slot.guideIndex < g_storage->usedHighWater) {
            return g_storage->guides[slot.guideIndex].label == label
                ? slot.guideIndex : kMaximumCapturedGuides;
        }
    }
    return kMaximumCapturedGuides;
}

CapturedGuide* FindGuideLocked(void* label) {
    const size_t index = FindGuideIndexLocked(label);
    return (g_storage && index < g_storage->usedHighWater)
        ? &g_storage->guides[index] : nullptr;
}

CapturedGuide* ReserveGuideLocked(void* label) {
    if (!label || !g_storage) return nullptr;
    if (CapturedGuide* existing = FindGuideLocked(label)) return existing;

    size_t index = kMaximumCapturedGuides;
    if (g_storage->freeCount != 0u) {
        index = g_storage->freeSlots[--g_storage->freeCount];
    } else if (g_storage->usedHighWater < kMaximumCapturedGuides) {
        index = g_storage->usedHighWater++;
    }
    if (index >= kMaximumCapturedGuides) return nullptr;

    CapturedGuide& guide = g_storage->guides[index];
    guide.label = label;
    guide.vtable = nullptr;
    guide.preserveMode = 0;
    guide.byteCount = 0u;
    guide.kind = GuideKind::None;
    guide.alignmentContainer = nullptr;
    guide.alignmentReferenceLabel = nullptr;
    guide.alignmentBaseX = 0.0f;
    guide.refreshGeneration = 0u;
    InsertGuideIndexLocked(label, index);
    InterlockedIncrement(&g_guideHints[HintBucket(label)]);
    return &guide;
}

void ForgetGuideAtLocked(size_t index) {
    if (!g_storage || index >= g_storage->usedHighWater) return;
    CapturedGuide& guide = g_storage->guides[index];
    if (!guide.label) return;

    void* const removed = guide.label;
    EraseGuideIndexLocked(removed);
    InterlockedDecrement(&g_guideHints[HintBucket(removed)]);

    guide.label = nullptr;
    guide.vtable = nullptr;
    guide.byteCount = 0u;
    guide.kind = GuideKind::None;
    guide.alignmentContainer = nullptr;
    guide.alignmentReferenceLabel = nullptr;
    if (g_storage->freeCount < kMaximumCapturedGuides) {
        g_storage->freeSlots[g_storage->freeCount++] =
            static_cast<uint16_t>(index);
    }
}

void ForgetGuideLocked(CapturedGuide& guide) {
    const size_t index = FindGuideIndexLocked(guide.label);
    if (g_storage && index < g_storage->usedHighWater) {
        ForgetGuideAtLocked(index);
    }
}

// Walk 2-byte Crystal Tools tokens (high bit set) explicitly: a 2-byte glyph
// may contain 0x00 in its second byte, so strlen() would truncate mid-glyph.
bool CopyRawSource(const void* source, BYTE* output, size_t capacity,
                   uint16_t& byteCount) {
    byteCount = 0u;
    if (!source) return false;

    const auto* const bytes = static_cast<const BYTE*>(source);
    size_t offset = 0u;
    while (offset < capacity) {
        const BYTE first = bytes[offset];
        output[offset] = first;
        if (first == 0u) {
            byteCount = static_cast<uint16_t>(offset + 1u);
            return true;
        }
        if ((first & 0x80u) == 0u) {
            ++offset;
            continue;
        }
        if (offset + 1u >= capacity) return false;
        output[offset + 1u] = bytes[offset + 1u];
        offset += 2u;
    }
    return false;
}

int __cdecl ButtonGlyphMeasureHook(int16_t encoded) {
    if (g_pendingContainsButton) {
        *g_pendingContainsButton = true;
    }
    return g_originalButtonGlyphMeasure
        ? g_originalButtonGlyphMeasure(encoded) : 0;
}

int __fastcall TextLabelRebuildHook(void* label, void*, const void* source,
                                    int preserveMode) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        totalTiming, "hook.lr.prompt-label-rebuild-total");
    const TextLabelRebuildFn original = g_textLabelRebuild;
    if (!original) return 0;

    BYTE sourceCopy[kMaximumCapturedSourceBytes];
    uint16_t byteCount = 0u;
    bool sourceCopyReady = false;
    {
        hook_profiler::Scope profile(
            hook_profiler::Point::LrPromptCapturedSourceCopy);
        sourceCopyReady = CopyRawSource(
            source, sourceCopy, sizeof(sourceCopy), byteCount);
    }

    bool containsButton = false;
    bool* const previousPending = g_pendingContainsButton;
    g_pendingContainsButton = &containsButton;
    int result = 0;
    {
        hook_profiler::Scope profile(
            hook_profiler::Point::LrPromptLabelOriginal);
        result = original(label, source, preserveMode);
    }
    g_pendingContainsButton = previousPending;
    if (!label) return result;

    const bool captureReady = containsButton && sourceCopyReady;
    if (!captureReady && !MayContain(label)) {
        return result;
    }

    hook_profiler::Scope bookkeeping(
        hook_profiler::Point::LrPromptLabelBookkeeping);
    void* const vtable = captureReady ? *static_cast<void**>(label) : nullptr;

    AcquireSRWLockExclusive(&g_guideLock);
    CapturedGuide* captured = FindGuideLocked(label);
    if (!captureReady || !vtable) {
        if (captured) ForgetGuideLocked(*captured);
        ReleaseSRWLockExclusive(&g_guideLock);
        return result;
    }

    if (!captured) captured = ReserveGuideLocked(label);
    if (captured) {
        captured->vtable = vtable;
        captured->preserveMode = preserveMode;
        captured->byteCount = byteCount;
        if (g_inSnapshotCameraCtor && captured->kind == GuideKind::None) {
            captured->kind = GuideKind::Snapshot;
        }
        captured->refreshGeneration = static_cast<uint32_t>(
            InterlockedCompareExchange(&g_activeRefreshGeneration, 0, 0));
        memcpy(captured->bytes, sourceCopy, byteCount);
    }
    ReleaseSRWLockExclusive(&g_guideLock);
    return result;
}

void ForgetPreviousSnapshotGuides() {
    AcquireSRWLockExclusive(&g_guideLock);
    if (g_storage) {
        for (size_t i = 0u; i < g_storage->usedHighWater; ++i) {
            if (!g_storage->guides[i].label) continue;
            const GuideKind kind = g_storage->guides[i].kind;
            if (kind == GuideKind::Snapshot ||
                kind == GuideKind::StandaloneSnapshotHud) {
                ForgetGuideAtLocked(i);
            }
        }
    }
    InterlockedExchangePointer(&g_snapshotStandaloneLabel, nullptr);
    InterlockedExchangePointer(&g_snapshotAlignmentReferenceLabel, nullptr);
    ReleaseSRWLockExclusive(&g_guideLock);
}

bool CreateAndRegisterSnapshotHudGuide(void* camera) {
    AcquireSRWLockShared(&g_guideLock);
    const bool hasCaptureSlot =
        g_storage &&
        (g_storage->usedHighWater - g_storage->freeCount) <
            kMaximumCapturedGuides;
    ReleaseSRWLockShared(&g_guideLock);
    if (!hasCaptureSlot) return false;

    const snapshot_hud_guide::NativeApi api{
        g_layoutNodeFind,
        g_layoutCreate,
        g_textLabelRebuild,
    };
    snapshot_hud_guide::CreatedGuide created = {};
    if (!snapshot_hud_guide::Create(camera, api, created)) return false;

    AcquireSRWLockExclusive(&g_guideLock);
    CapturedGuide* const reserved = ReserveGuideLocked(created.label);
    if (!reserved) {
        ReleaseSRWLockExclusive(&g_guideLock);
        return false;
    }
    reserved->vtable = created.vtable;
    reserved->preserveMode = 0;
    reserved->byteCount = created.sourceByteCount;
    reserved->kind = GuideKind::StandaloneSnapshotHud;
    reserved->alignmentContainer = created.alignmentContainer;
    reserved->alignmentReferenceLabel = created.alignmentReferenceLabel;
    reserved->alignmentBaseX = created.alignmentBaseX;
    reserved->refreshGeneration = static_cast<uint32_t>(
        InterlockedCompareExchange(&g_activeRefreshGeneration, 0, 0));
    memcpy(reserved->bytes, created.source, created.sourceByteCount);
    InterlockedExchangePointer(&g_snapshotStandaloneLabel, created.label);
    InterlockedExchangePointer(
        &g_snapshotAlignmentReferenceLabel, created.alignmentReferenceLabel);
    ReleaseSRWLockExclusive(&g_guideLock);
    return true;
}

int __fastcall SnsCameraModeConstructorHook(void* camera, void*, int owner,
                                            int listener) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-camera-constructor-total");
    const SnsCameraModeConstructorFn original =
        g_originalSnsCameraModeConstructor;
    if (!original) return 0;

    EnterNativeGuideLock();
    ForgetPreviousSnapshotGuides();

    const bool previousInCtor = g_inSnapshotCameraCtor;
    g_inSnapshotCameraCtor = true;
    const int result = original(camera, owner, listener);
    g_inSnapshotCameraCtor = previousInCtor;

    (void)CreateAndRegisterSnapshotHudGuide(camera);
    LeaveNativeGuideLock();
    return result;
}

int __fastcall TextLabelDestructorHook(void* label, void*, int destroyFlags) {
    hook_profiler::Scope totalTiming(
        hook_profiler::Point::LrPromptLabelDestroyOwn);
    const TextLabelDestructorFn original = g_originalTextLabelDestructor;

    const bool possiblyTracked =
        MayContain(label) ||
        InterlockedCompareExchangePointer(
            &g_snapshotAlignmentReferenceLabel, nullptr, nullptr) == label ||
        InterlockedCompareExchangePointer(
            &g_snapshotStandaloneLabel, nullptr, nullptr) == label;
    if (!possiblyTracked) {
        hook_profiler::Scope profile(
            hook_profiler::Point::LrPromptLabelDestroyOriginal);
        return original ? original(label, destroyFlags) : 0;
    }

    // Hold the recursive lock across the native destructor so RebuildMissing
    // cannot concurrently rebuild a label mid-destruction.
    EnterNativeGuideLock();
    AcquireSRWLockExclusive(&g_guideLock);
    if (CapturedGuide* captured = FindGuideLocked(label)) {
        ForgetGuideLocked(*captured);
    }
    if (InterlockedCompareExchangePointer(
            &g_snapshotAlignmentReferenceLabel, nullptr, label) == label) {
        void* const standalone = InterlockedCompareExchangePointer(
            &g_snapshotStandaloneLabel, nullptr, nullptr);
        if (CapturedGuide* guide = FindGuideLocked(standalone)) {
            guide->alignmentReferenceLabel = nullptr;
        }
    }
    InterlockedCompareExchangePointer(
        &g_snapshotStandaloneLabel, nullptr, label);
    ReleaseSRWLockExclusive(&g_guideLock);

    int result = 0;
    {
        hook_profiler::Scope profile(
            hook_profiler::Point::LrPromptLabelDestroyOriginal);
        if (original) result = original(label, destroyFlags);
    }
    LeaveNativeGuideLock();
    return result;
}

template <size_t Size>
std::byte* MatchPrefix(const ImageView& image, uint32_t rva,
                       const BYTE (&prefix)[Size]) {
    const auto range = image.At(rva, Size);
    if (!range || memcmp(range->data(), prefix, Size) != 0) {
        return nullptr;
    }
    return const_cast<std::byte*>(range->data());
}

void InstallSnapshotHudGuidesBestEffort(
    const ImageView& image, std::byte* textLabelDestructor) {
    std::byte* const snsCameraCtor = MatchPrefix(
        image, kSnsCameraModeConstructorRva, kSnsCameraModeConstructorPrefix);
    std::byte* const layoutNodeFind = MatchPrefix(
        image, kLayoutNodeFindRva, kLayoutNodeFindPrefix);
    std::byte* const layoutCreate = MatchPrefix(
        image, kLayoutCreateRva, kLayoutCreatePrefix);
    const auto guiTextLabelVtable = image.Address32(
        kGuiTextLabelVtableRva, sizeof(void*));
    if (!snsCameraCtor || !layoutNodeFind || !layoutCreate ||
        !guiTextLabelVtable || !lr_message_window::Bind(image)) {
        return;
    }

    const auto* const vtableSlot0 = reinterpret_cast<void* const*>(
        static_cast<uintptr_t>(*guiTextLabelVtable));
    if (*vtableSlot0 != textLabelDestructor) return;

    g_layoutNodeFind = reinterpret_cast<LayoutNodeFindFn>(layoutNodeFind);
    g_layoutCreate = reinterpret_cast<LayoutCreateFn>(layoutCreate);

    if (!g_snsCameraModeConstructorDetour.Install(
            "lr-snapshot-native-hud-guide-object",
            snsCameraCtor,
            reinterpret_cast<void*>(&SnsCameraModeConstructorHook),
            {reinterpret_cast<const std::byte*>(
                 kSnsCameraModeConstructorPrefix),
             sizeof(kSnsCameraModeConstructorPrefix)},
            reinterpret_cast<void**>(&g_originalSnsCameraModeConstructor))) {
        g_layoutNodeFind = nullptr;
        g_layoutCreate = nullptr;
    }
}

} // namespace

bool Install(const ImageView& image) {
    std::byte* const textLabelDestructor = MatchPrefix(
        image, kTextLabelDestructorRva, kTextLabelDestructorPrefix);
    std::byte* const textLabelRebuild = MatchPrefix(
        image, kTextLabelRebuildRva, kTextLabelRebuildPrefix);
    std::byte* const buttonGlyphMeasure = MatchPrefix(
        image, kButtonGlyphMeasureRva, kButtonGlyphMeasurePrefix);
    if (!textLabelDestructor || !textLabelRebuild || !buttonGlyphMeasure) {
        return false;
    }

    if (!g_storage) {
        g_storage = static_cast<GuideStorage*>(
            HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                      sizeof(GuideStorage)));
        if (!g_storage) return false;
    }

    if (!g_buttonGlyphMeasureDetour.Install(
            "lr-button-glyph-observer", buttonGlyphMeasure,
            reinterpret_cast<void*>(&ButtonGlyphMeasureHook),
            {reinterpret_cast<const std::byte*>(kButtonGlyphMeasurePrefix),
             sizeof(kButtonGlyphMeasurePrefix)},
            reinterpret_cast<void**>(&g_originalButtonGlyphMeasure))) {
        Revert();
        return false;
    }

    if (!g_textLabelRebuildDetour.Install(
            "lr-button-label-lifecycle", textLabelRebuild,
            reinterpret_cast<void*>(&TextLabelRebuildHook),
            {reinterpret_cast<const std::byte*>(kTextLabelRebuildPrefix),
             sizeof(kTextLabelRebuildPrefix)},
            reinterpret_cast<void**>(&g_textLabelRebuild))) {
        Revert();
        return false;
    }

    if (!g_textLabelDestructorDetour.Install(
            "lr-button-label-lifetime", textLabelDestructor,
            reinterpret_cast<void*>(&TextLabelDestructorHook),
            {reinterpret_cast<const std::byte*>(kTextLabelDestructorPrefix),
             sizeof(kTextLabelDestructorPrefix)},
            reinterpret_cast<void**>(&g_originalTextLabelDestructor))) {
        Revert();
        return false;
    }

    InstallSnapshotHudGuidesBestEffort(image, textLabelDestructor);
    return true;
}

bool Revert() {
    EnterNativeGuideLock();
    if (!g_snsCameraModeConstructorDetour.RevertAndClear(
            g_originalSnsCameraModeConstructor) ||
        !g_textLabelDestructorDetour.RevertAndClear(
            g_originalTextLabelDestructor) ||
        !g_textLabelRebuildDetour.RevertAndClear(g_textLabelRebuild) ||
        !g_buttonGlyphMeasureDetour.RevertAndClear(
            g_originalButtonGlyphMeasure)) {
        LeaveNativeGuideLock();
        return false;
    }

    g_layoutNodeFind = nullptr;
    g_layoutCreate = nullptr;
    InterlockedExchange(&g_activeRefreshGeneration, 0);

    AcquireSRWLockExclusive(&g_guideLock);
    if (g_storage) {
        HeapFree(GetProcessHeap(), 0u, g_storage);
        g_storage = nullptr;
    }
    for (size_t i = 0u; i < kGuideHintBuckets; ++i) {
        InterlockedExchange(&g_guideHints[i], 0);
    }
    InterlockedExchangePointer(&g_snapshotStandaloneLabel, nullptr);
    InterlockedExchangePointer(&g_snapshotAlignmentReferenceLabel, nullptr);
    ReleaseSRWLockExclusive(&g_guideLock);

    LeaveNativeGuideLock();
    return true;
}

void BeginRefresh(uint32_t generation) {
    InterlockedExchange(
        &g_activeRefreshGeneration, static_cast<LONG>(generation));
}

size_t RebuildMissing(uint32_t generation) {
    hook_profiler::Scope profile(
        hook_profiler::Point::LrPromptGuideRebuild);
    const TextLabelRebuildFn rebuild = g_textLabelRebuild;
    if (!rebuild) return 0u;

    EnterNativeGuideLock();
    if (!g_storage) {
        LeaveNativeGuideLock();
        return 0u;
    }

    // Snapshot matching entries under g_guideLock and release before calling
    // rebuild() so re-entrant label updates cannot deadlock.
    size_t replayCount = 0u;
    ReplayGuide* const scratch = g_storage->replayScratch;
    AcquireSRWLockShared(&g_guideLock);
    for (size_t i = 0u; i < g_storage->usedHighWater; ++i) {
        const CapturedGuide& guide = g_storage->guides[i];
        if (guide.label && guide.byteCount != 0u &&
            guide.refreshGeneration != generation) {
            scratch[replayCount++] = {
                guide.label,
                guide.vtable,
                guide.preserveMode,
                guide.bytes,
                guide.kind,
                guide.alignmentContainer,
                guide.alignmentReferenceLabel,
                guide.alignmentBaseX,
            };
        }
    }
    ReleaseSRWLockShared(&g_guideLock);

    size_t rebuilt = 0u;
    for (size_t i = 0u; i < replayCount; ++i) {
        const ReplayGuide& captured = scratch[i];
        void* currentVtable = nullptr;
        const bool readable = patch::memory::IsReadable(
            captured.label, sizeof(currentVtable));
        if (readable) {
            memcpy(&currentVtable, captured.label, sizeof(currentVtable));
        }
        if (!readable || currentVtable != captured.vtable) {
            AcquireSRWLockExclusive(&g_guideLock);
            if (CapturedGuide* stale = FindGuideLocked(captured.label)) {
                ForgetGuideLocked(*stale);
            }
            ReleaseSRWLockExclusive(&g_guideLock);
            continue;
        }

        rebuild(captured.label, captured.source, captured.preserveMode);
        if (captured.kind == GuideKind::StandaloneSnapshotHud &&
            captured.alignmentContainer &&
            captured.alignmentReferenceLabel) {
            snapshot_hud_guide::AlignLeftOrigin(
                captured.alignmentContainer, captured.alignmentBaseX,
                captured.alignmentReferenceLabel, captured.label);
        }
        ++rebuilt;
    }

    LeaveNativeGuideLock();
    return rebuilt;
}

} // namespace novafix::game::lr_prompt_guides
