#include "game/titles/lightning_returns/ui/button_guides/registry.h"
#include "game/titles/lightning_returns/ui/button_guides/snapshot_hud_guide.h"

#include "diagnostics/log.h"
#include "diagnostics/hook_profiler.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "patch/memory_access.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"

#include <windows.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace novafix::game::lr_prompt_guides {
namespace {

constexpr std::uint32_t kTextLabelDestructorRva = 0x0003C9C0u;
constexpr std::uint32_t kTextLabelRebuildRva = 0x00484920u;
constexpr std::uint32_t kTextLabelWrapperRva = 0x004849C0u;
constexpr std::uint32_t kButtonGlyphMeasureRva = 0x004B4B60u;
constexpr std::uint32_t kSnsCameraModeConstructorRva = 0x000486C0u;
constexpr std::uint32_t kLayoutNodeFindRva = 0x003BEC60u;
constexpr std::uint32_t kGameAllocateRva = 0x00392DB0u;
constexpr std::uint32_t kTextLabelBaseConstructorRva = 0x00484440u;
constexpr std::uint32_t kTextLabelTailConstructorRva = 0x003BAEC0u;
constexpr std::uint32_t kTextLabelInitializeRva = 0x004849E0u;
constexpr std::uint32_t kTextLabelGeometryRva = 0x004844E0u;
constexpr std::uint32_t kGuiComponentConstructorRva = 0x0047F960u;
constexpr std::uint32_t kGuiTextLabelVtableRva = 0x009F912Cu;
constexpr std::uint32_t kGameLanguageRva = 0x00353E00u;
constexpr std::uint32_t kGameWideToTextRva = 0x003BE2C0u;
constexpr std::size_t kMaximumCapturedSourceBytes = 2048u;
constexpr std::size_t kMaximumCapturedGuides = 512u;
static_assert((kMaximumCapturedGuides & (kMaximumCapturedGuides - 1u)) == 0u);
constexpr std::size_t kGuideIndexBuckets = 1024u;
static_assert((kGuideIndexBuckets & (kGuideIndexBuckets - 1u)) == 0u);
constexpr std::size_t kGuideHintBuckets = 256u;
static_assert((kGuideHintBuckets & (kGuideHintBuckets - 1u)) == 0u);

struct GuideAssignCallSite {
    std::uint32_t rva;
    std::array<std::uint8_t, 5> expected;
};

constexpr GuideAssignCallSite kSaveLoadGuideAssignCall{
    0x0008DD96u, {0xE8, 0x25, 0x6C, 0x3F, 0x00},
};
constexpr std::array<GuideAssignCallSite, 2> kSnapshotGuideAssignCalls{{
    {0x00048BE1u, {0xE8, 0xDA, 0xBD, 0x43, 0x00}},
    {0x00048C9Bu, {0xE8, 0x20, 0xBD, 0x43, 0x00}},
}};

constexpr std::array<std::uint8_t, 5> kTextLabelDestructorPrefix{
    0x55, 0x8B, 0xEC, 0x6A, 0xFF,
};
constexpr std::array<std::uint8_t, 16> kTextLabelRebuildPrefix{
    0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x0C, 0x83, 0xEC,
    0x10, 0x56, 0x57, 0x8B, 0xF1, 0x8B, 0x4D, 0x08,
};
constexpr std::array<std::uint8_t, 5> kTextLabelWrapperPrefix{
    0x55, 0x8B, 0xEC, 0x8B, 0x45,
};
constexpr std::array<std::uint8_t, 6> kButtonGlyphMeasurePrefix{
    0x55, 0x8B, 0xEC, 0x56, 0x6A, 0x00,
};
constexpr std::array<std::uint8_t, 5> kSnsCameraModeConstructorPrefix{
    0x55, 0x8B, 0xEC, 0x6A, 0xFF,
};
constexpr std::array<std::uint8_t, 8> kLayoutNodeFindPrefix{
    0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x85, 0xC0,
};
constexpr std::array<std::uint8_t, 5> kGameAllocatePrefix{
    0x55, 0x8B, 0xEC, 0x5D, 0xE9,
};
constexpr std::array<std::uint8_t, 5> kTextLabelBaseConstructorPrefix{
    0x55, 0x8B, 0xEC, 0x6A, 0xFF,
};
constexpr std::array<std::uint8_t, 6> kTextLabelTailConstructorPrefix{
    0x8B, 0xC1, 0x33, 0xC9, 0xC7, 0x40,
};
constexpr std::array<std::uint8_t, 6> kTextLabelInitializePrefix{
    0x55, 0x8B, 0xEC, 0x53, 0x56, 0x57,
};
constexpr std::array<std::uint8_t, 6> kTextLabelGeometryPrefix{
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10,
};
constexpr std::array<std::uint8_t, 3> kGuiComponentConstructorPrefix{
    0x56, 0x8B, 0xF1,
};
constexpr std::array<std::uint8_t, 8> kGameLanguagePrefix{
    0xE8, 0x7B, 0xFE, 0xFF, 0xFF, 0x85, 0xC0, 0xA1,
};
constexpr std::array<std::uint8_t, 8> kGameWideToTextPrefix{
    0x55, 0x8B, 0xEC, 0xE8, 0x38, 0x5B, 0xF9, 0xFF,
};
using TextLabelDestructorFn = int (__thiscall*)(void*, int);
using TextLabelRebuildFn = int (__thiscall*)(void*, const void*, int);
using TextLabelWrapperFn = void (__thiscall*)(void*, const void*);
using ButtonGlyphMeasureFn = int (__cdecl*)(std::int16_t);
using SnsCameraModeConstructorFn = int (__thiscall*)(void*, int, int);
using LayoutNodeFindFn = void* (__cdecl*)(void*, int);
using GameAllocateFn = void* (__cdecl*)(std::size_t);
using TextLabelBaseConstructorFn = void* (__thiscall*)(void*);
using TextLabelTailConstructorFn = void (__thiscall*)(void*);
using TextLabelInitializeFn = int (__thiscall*)(
    void*, void*, short, short, int, int, const void*);
using TextLabelGeometryFn = void (__thiscall*)(void*, int, int, int);
using GuiComponentConstructorFn = void* (__thiscall*)(void*);
using GameLanguageFn = int (__cdecl*)();
using GameWideToTextFn = int (__cdecl*)(char*, const wchar_t*, short);

struct CapturedGuide {
    enum class Kind : std::uint8_t {
        None,
        SaveLoad,
        Snapshot,
        StandaloneSnapshotHud,
    };

    void* label{};
    void* vtable{};
    int preserveMode{};
    std::uint16_t byteCount{};
    Kind kind{Kind::None};
    void* alignmentContainer{};
    void* alignmentReferenceLabel{};
    float alignmentBaseX{};
    float alignmentRowStepX{};
    std::uint64_t refreshGeneration{};
    std::array<std::byte, kMaximumCapturedSourceBytes> bytes{};
};

struct GuideIndexEntry {
    void* label{};
    std::uint16_t guideIndex{};
};

patch::Detour32 g_textLabelDestructorDetour;
patch::Detour32 g_textLabelRebuildDetour;
patch::Detour32 g_buttonGlyphMeasureDetour;
patch::Detour32 g_snsCameraModeConstructorDetour;
std::unique_ptr<patch::Transaction> g_saveLoadGuidePatch;
std::unique_ptr<patch::Transaction> g_snapshotGuidePatch;
TextLabelDestructorFn g_originalTextLabelDestructor{};
TextLabelRebuildFn g_textLabelRebuild{};
TextLabelWrapperFn g_textLabelWrapper{};
ButtonGlyphMeasureFn g_originalButtonGlyphMeasure{};
SnsCameraModeConstructorFn g_originalSnsCameraModeConstructor{};
LayoutNodeFindFn g_layoutNodeFind{};
GameAllocateFn g_gameAllocate{};
TextLabelBaseConstructorFn g_textLabelBaseConstructor{};
TextLabelTailConstructorFn g_textLabelTailConstructor{};
TextLabelInitializeFn g_textLabelInitialize{};
TextLabelGeometryFn g_textLabelGeometry{};
GuiComponentConstructorFn g_guiComponentConstructor{};
void* g_guiTextLabelVtable{};
GameLanguageFn g_gameLanguage{};
GameWideToTextFn g_gameWideToText{};
SRWLOCK g_guideLock = SRWLOCK_INIT;
// std::deque keeps every CapturedGuide::bytes buffer at a permanent, fixed
// address while avoiding megabytes of static BSS at startup.
std::deque<CapturedGuide> g_guides;
std::array<std::uint16_t, kMaximumCapturedGuides> g_freeGuideSlots{};
std::size_t g_freeGuideCount{};
std::array<GuideIndexEntry, kGuideIndexBuckets> g_guideIndex{};
std::array<std::atomic<std::uint32_t>, kGuideHintBuckets> g_guideHints{};
std::recursive_mutex g_nativeGuideMutex;
std::atomic_uint64_t g_activeRefreshGeneration{};
std::atomic<void*> g_snapshotStandaloneLabel{};
std::atomic<void*> g_snapshotAlignmentReferenceLabel{};

struct PendingLabelCapture {
    bool containsButton{};
};

thread_local PendingLabelCapture* g_pendingLabelCapture{};

std::size_t GuideBucket(void* label) {
    const auto value = reinterpret_cast<std::uintptr_t>(label);
    return (value >> 4u) & (g_guideIndex.size() - 1u);
}

std::size_t HintBucket(void* label) {
    const auto value = reinterpret_cast<std::uintptr_t>(label);
    return ((value >> 4u) ^ (value >> 12u)) & (kGuideHintBuckets - 1u);
}

bool MayContain(void* label) {
    return label &&
        g_guideHints[HintBucket(label)].load(std::memory_order_acquire) != 0u;
}

void InsertGuideIndexLocked(void* label, std::size_t guideIndex) {
    const std::size_t mask = g_guideIndex.size() - 1u;
    const std::size_t start = GuideBucket(label);
    for (std::size_t probe = 0u; probe < g_guideIndex.size(); ++probe) {
        GuideIndexEntry& candidate = g_guideIndex[(start + probe) & mask];
        if (!candidate.label) {
            candidate.label = label;
            candidate.guideIndex = static_cast<std::uint16_t>(guideIndex);
            return;
        }
    }
}

void EraseGuideIndexLocked(void* label) {
    const std::size_t mask = g_guideIndex.size() - 1u;
    const std::size_t start = GuideBucket(label);
    for (std::size_t probe = 0u; probe < g_guideIndex.size(); ++probe) {
        const std::size_t current = (start + probe) & mask;
        if (!g_guideIndex[current].label) return;
        if (g_guideIndex[current].label != label) continue;

        std::size_t hole = current;
        std::size_t next = (hole + 1u) & mask;
        while (g_guideIndex[next].label) {
            const std::size_t ideal = GuideBucket(g_guideIndex[next].label);
            if (((next - ideal) & mask) >= ((next - hole) & mask)) {
                g_guideIndex[hole] = g_guideIndex[next];
                hole = next;
            }
            next = (next + 1u) & mask;
        }
        g_guideIndex[hole] = {};
        return;
    }
}

std::size_t FindGuideIndexLocked(void* label) {
    if (!label) return kMaximumCapturedGuides;

    const std::size_t mask = g_guideIndex.size() - 1u;
    const std::size_t start = GuideBucket(label);
    for (std::size_t probe = 0u; probe < g_guideIndex.size(); ++probe) {
        const GuideIndexEntry& candidate = g_guideIndex[(start + probe) & mask];
        if (!candidate.label) return kMaximumCapturedGuides;
        if (candidate.label == label &&
            candidate.guideIndex < g_guides.size()) {
            const CapturedGuide& guide = g_guides[candidate.guideIndex];
            return guide.label == label ? candidate.guideIndex
                                        : kMaximumCapturedGuides;
        }
    }
    return kMaximumCapturedGuides;
}

CapturedGuide* FindGuideLocked(void* label) {
    const std::size_t index = FindGuideIndexLocked(label);
    return index < g_guides.size() ? &g_guides[index] : nullptr;
}

CapturedGuide* ReserveGuideLocked(void* label) {
    if (!label) return nullptr;
    if (CapturedGuide* existing = FindGuideLocked(label)) return existing;

    std::size_t index = kMaximumCapturedGuides;
    if (g_freeGuideCount != 0u) {
        index = g_freeGuideSlots[--g_freeGuideCount];
    } else if (g_guides.size() < kMaximumCapturedGuides) {
        index = g_guides.size();
        g_guides.emplace_back();
    }
    if (index >= kMaximumCapturedGuides) return nullptr;

    CapturedGuide& guide = g_guides[index];
    guide.label = label;
    guide.vtable = nullptr;
    guide.preserveMode = 0;
    guide.byteCount = 0u;
    guide.kind = CapturedGuide::Kind::None;
    guide.alignmentContainer = nullptr;
    guide.alignmentReferenceLabel = nullptr;
    guide.alignmentBaseX = 0.0f;
    guide.alignmentRowStepX = 0.0f;
    guide.refreshGeneration = 0u;
    InsertGuideIndexLocked(label, index);
    g_guideHints[HintBucket(label)].fetch_add(1u, std::memory_order_release);
    return &guide;
}

void ForgetGuideAtLocked(std::size_t index) {
    if (index >= g_guides.size()) return;
    CapturedGuide& guide = g_guides[index];
    if (!guide.label) return;

    void* const removedLabel = guide.label;
    EraseGuideIndexLocked(removedLabel);
    g_guideHints[HintBucket(removedLabel)].fetch_sub(
        1u, std::memory_order_release);

    guide.label = nullptr;
    guide.vtable = nullptr;
    guide.byteCount = 0u;
    guide.kind = CapturedGuide::Kind::None;
    guide.alignmentContainer = nullptr;
    guide.alignmentReferenceLabel = nullptr;
    if (g_freeGuideCount < g_freeGuideSlots.size()) {
        g_freeGuideSlots[g_freeGuideCount++] =
            static_cast<std::uint16_t>(index);
    }
}

void ForgetGuideLocked(CapturedGuide& guide) {
    const std::size_t index = FindGuideIndexLocked(guide.label);
    if (index < g_guides.size()) {
        ForgetGuideAtLocked(index);
    }
}

bool CopyRawSource(
    const void* source,
    std::byte* output,
    std::size_t capacity,
    std::uint16_t& byteCount) {
    byteCount = 0u;
    if (!source) return false;

    const auto* const bytes = static_cast<const std::byte*>(source);
    std::size_t offset = 0u;
    while (offset < capacity) {
        const auto first = std::to_integer<unsigned char>(bytes[offset]);
        output[offset] = bytes[offset];
        if (first == 0u) {
            byteCount = static_cast<std::uint16_t>(offset + 1u);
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

int __cdecl ButtonGlyphMeasureHook(std::int16_t encoded) {
    if (g_pendingLabelCapture) {
        g_pendingLabelCapture->containsButton = true;
    }
    const ButtonGlyphMeasureFn original = g_originalButtonGlyphMeasure;
    return original ? original(encoded) : 0;
}

int __fastcall TextLabelRebuildHook(void* label, void*, const void* source,
                                    int preserveMode) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        totalTiming, "hook.lr.prompt-label-rebuild-total");
    TextLabelRebuildFn original = g_textLabelRebuild;
    if (!original) return 0;

    // Capture inline controls before the native parser consumes them.
    // Intentionally uninitialized: CopyRawSource writes 0..byteCount-1.
    std::byte sourceCopy[kMaximumCapturedSourceBytes];
    std::uint16_t byteCount{};
    bool sourceCopyReady = false;
    {
        hook_profiler::Scope profile(
            hook_profiler::Point::LrPromptCapturedSourceCopy);
        sourceCopyReady = CopyRawSource(
            source, sourceCopy, sizeof(sourceCopy), byteCount);
    }

    PendingLabelCapture pending{};
    PendingLabelCapture* const previousPending = g_pendingLabelCapture;
    g_pendingLabelCapture = &pending;
    int result{};
    {
        hook_profiler::Scope profile(
            hook_profiler::Point::LrPromptLabelOriginal);
        result = original(label, source, preserveMode);
    }
    g_pendingLabelCapture = previousPending;
    if (!label) return result;

    const bool captureReady = pending.containsButton && sourceCopyReady;
    if (!captureReady && !MayContain(label)) {
        return result;
    }

    hook_profiler::Scope bookkeeping(
        hook_profiler::Point::LrPromptLabelBookkeeping);
    void* vtable{};
    if (captureReady) {
        std::memcpy(&vtable, label, sizeof(vtable));
    }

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
        captured->refreshGeneration =
            g_activeRefreshGeneration.load(std::memory_order_acquire);
        std::memcpy(captured->bytes.data(), sourceCopy, byteCount);
    }
    ReleaseSRWLockExclusive(&g_guideLock);
    return result;
}

void ForgetPreviousSnapshotGuides() {
    AcquireSRWLockExclusive(&g_guideLock);
    for (std::size_t index = 0u; index < g_guides.size(); ++index) {
        if (!g_guides[index].label) continue;
        const CapturedGuide::Kind kind = g_guides[index].kind;
        if (kind == CapturedGuide::Kind::Snapshot ||
            kind == CapturedGuide::Kind::StandaloneSnapshotHud) {
            ForgetGuideAtLocked(index);
        }
    }
    g_snapshotStandaloneLabel.store(nullptr, std::memory_order_release);
    g_snapshotAlignmentReferenceLabel.store(nullptr, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_guideLock);
}

void AssignAndCaptureGuide(void* label, const void* stringObject,
                           CapturedGuide::Kind kind) {
    TextLabelWrapperFn original = g_textLabelWrapper;
    if (!original) return;

    original(label, stringObject);

    if (!MayContain(label)) return;
    AcquireSRWLockExclusive(&g_guideLock);
    if (CapturedGuide* captured = FindGuideLocked(label)) {
        captured->kind = kind;
    }
    ReleaseSRWLockExclusive(&g_guideLock);
}

void __fastcall SaveLoadGuideAssignHook(void* label, void*,
                                        const void* stringObject) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.save-load-guide-assign-total");
    AssignAndCaptureGuide(
        label, stringObject, CapturedGuide::Kind::SaveLoad);
}

void __fastcall SnapshotGuideAssignHook(void* label, void*,
                                        const void* stringObject) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-guide-assign-total");
    AssignAndCaptureGuide(
        label, stringObject, CapturedGuide::Kind::Snapshot);
}

bool CreateAndRegisterSnapshotHudGuide(void* camera) {
    AcquireSRWLockShared(&g_guideLock);
    const bool hasCaptureSlot =
        (g_guides.size() - g_freeGuideCount) < kMaximumCapturedGuides;
    ReleaseSRWLockShared(&g_guideLock);
    if (!hasCaptureSlot) {
        LogWarning("LR standalone Snapshot HUD guide rejected: persistent-guide registry is full");
        return false;
    }

    const snapshot_hud_guide::NativeApi api{
        g_layoutNodeFind,
        g_gameAllocate,
        g_textLabelBaseConstructor,
        g_textLabelTailConstructor,
        g_textLabelInitialize,
        g_textLabelRebuild,
        g_textLabelGeometry,
        g_guiComponentConstructor,
        g_guiTextLabelVtable,
        g_gameLanguage,
        g_gameWideToText,
    };
    snapshot_hud_guide::CreatedGuide created;
    if (!snapshot_hud_guide::Create(camera, api, created)) return false;

    AcquireSRWLockExclusive(&g_guideLock);
    CapturedGuide* const reserved = ReserveGuideLocked(created.label);
    if (!reserved) {
        ReleaseSRWLockExclusive(&g_guideLock);
        LogWarning("LR standalone Snapshot HUD guide rejected: persistent-guide registry is full");
        return false;
    }
    reserved->vtable = created.vtable;
    reserved->preserveMode = 0;
    reserved->byteCount = created.sourceByteCount;
    reserved->kind = CapturedGuide::Kind::StandaloneSnapshotHud;
    reserved->alignmentContainer = created.alignmentContainer;
    reserved->alignmentReferenceLabel = created.alignmentReferenceLabel;
    reserved->alignmentBaseX = created.alignmentBaseX;
    reserved->alignmentRowStepX = created.alignmentRowStepX;
    reserved->refreshGeneration =
        g_activeRefreshGeneration.load(std::memory_order_acquire);
    std::memcpy(reserved->bytes.data(), created.source.data(),
                created.sourceByteCount);
    g_snapshotStandaloneLabel.store(created.label, std::memory_order_release);
    g_snapshotAlignmentReferenceLabel.store(
        created.alignmentReferenceLabel, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_guideLock);
    return true;
}

int __fastcall SnsCameraModeConstructorHook(void* camera, void*, int owner,
                                            int listener) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-camera-constructor-total");
    SnsCameraModeConstructorFn original = g_originalSnsCameraModeConstructor;
    if (!original) return 0;

    std::scoped_lock nativeLock(g_nativeGuideMutex);
    ForgetPreviousSnapshotGuides();

    const int result = original(camera, owner, listener);
    (void)CreateAndRegisterSnapshotHudGuide(camera);
    return result;
}

int __fastcall TextLabelDestructorHook(void* label, void*, int destroyFlags) {
    hook_profiler::Scope totalTiming(
        hook_profiler::Point::LrPromptLabelDestroyOwn);
    TextLabelDestructorFn original = g_originalTextLabelDestructor;

    const bool possiblyTracked = MayContain(label) ||
        g_snapshotAlignmentReferenceLabel.load(std::memory_order_acquire) == label ||
        g_snapshotStandaloneLabel.load(std::memory_order_acquire) == label;
    if (!possiblyTracked) {
        hook_profiler::Scope profile(
            hook_profiler::Point::LrPromptLabelDestroyOriginal);
        return original ? original(label, destroyFlags) : 0;
    }

    // The recursive lock covers the native destructor call so RebuildMissing
    // cannot concurrently rebuild a label mid-destruction.
    std::scoped_lock nativeLock(g_nativeGuideMutex);
    AcquireSRWLockExclusive(&g_guideLock);
    if (CapturedGuide* captured = FindGuideLocked(label)) {
        ForgetGuideLocked(*captured);
    }
    if (g_snapshotAlignmentReferenceLabel.load(std::memory_order_relaxed) == label) {
        void* const standaloneLabel =
            g_snapshotStandaloneLabel.load(std::memory_order_relaxed);
        if (CapturedGuide* standalone = FindGuideLocked(standaloneLabel)) {
            standalone->alignmentReferenceLabel = nullptr;
        }
        g_snapshotAlignmentReferenceLabel.store(
            nullptr, std::memory_order_release);
    }
    if (g_snapshotStandaloneLabel.load(std::memory_order_relaxed) == label) {
        g_snapshotStandaloneLabel.store(nullptr, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_guideLock);

    hook_profiler::Scope profile(
        hook_profiler::Point::LrPromptLabelDestroyOriginal);
    return original ? original(label, destroyFlags) : 0;
}

bool ValidateCallSite(const ImageView& image, const GuideAssignCallSite& site) {
    const auto range = image.At(site.rva, site.expected.size());
    return range && std::memcmp(range->data(), site.expected.data(),
                                site.expected.size()) == 0;
}

template <std::size_t Size>
std::byte* MatchPrefix(const ImageView& image, std::uint32_t rva,
                       const std::array<std::uint8_t, Size>& prefix) {
    const auto range = image.At(rva, prefix.size());
    if (!range || std::memcmp(range->data(), prefix.data(), prefix.size()) != 0) {
        return nullptr;
    }
    return const_cast<std::byte*>(range->data());
}

void InstallSnapshotHudGuidesBestEffort(
    const ImageView& image, std::byte* textLabelDestructor) {
    std::byte* const snsCameraModeConstructor = MatchPrefix(
        image, kSnsCameraModeConstructorRva, kSnsCameraModeConstructorPrefix);
    std::byte* const layoutNodeFind = MatchPrefix(
        image, kLayoutNodeFindRva, kLayoutNodeFindPrefix);
    std::byte* const gameAllocate = MatchPrefix(
        image, kGameAllocateRva, kGameAllocatePrefix);
    std::byte* const textLabelBaseConstructor = MatchPrefix(
        image, kTextLabelBaseConstructorRva, kTextLabelBaseConstructorPrefix);
    std::byte* const textLabelTailConstructor = MatchPrefix(
        image, kTextLabelTailConstructorRva, kTextLabelTailConstructorPrefix);
    std::byte* const textLabelInitialize = MatchPrefix(
        image, kTextLabelInitializeRva, kTextLabelInitializePrefix);
    std::byte* const textLabelGeometry = MatchPrefix(
        image, kTextLabelGeometryRva, kTextLabelGeometryPrefix);
    std::byte* const guiComponentConstructor = MatchPrefix(
        image, kGuiComponentConstructorRva, kGuiComponentConstructorPrefix);
    const auto guiTextLabelVtable = image.Address32(
        kGuiTextLabelVtableRva, sizeof(void*));
    std::byte* const gameLanguage = MatchPrefix(
        image, kGameLanguageRva, kGameLanguagePrefix);
    std::byte* const gameWideToText = MatchPrefix(
        image, kGameWideToTextRva, kGameWideToTextPrefix);

    bool callSitesMatch = true;
    for (const GuideAssignCallSite& site : kSnapshotGuideAssignCalls) {
        if (!ValidateCallSite(image, site)) {
            callSitesMatch = false;
            break;
        }
    }
    if (!callSitesMatch || !snsCameraModeConstructor || !layoutNodeFind ||
        !gameAllocate || !textLabelBaseConstructor ||
        !textLabelTailConstructor || !textLabelInitialize ||
        !textLabelGeometry || !guiComponentConstructor ||
        !guiTextLabelVtable || !gameLanguage || !gameWideToText) {
        LogWarning("LR Snapshot HUD button guide disabled (executable conflict); core dynamic prompts remain active");
        return;
    }

    void* const guiTextLabelVtableAddress = reinterpret_cast<void*>(
        static_cast<std::uintptr_t>(*guiTextLabelVtable));
    void* guiTextLabelDestructor{};
    std::memcpy(&guiTextLabelDestructor, guiTextLabelVtableAddress,
                sizeof(guiTextLabelDestructor));
    if (guiTextLabelDestructor != textLabelDestructor) {
        LogWarning("LR Snapshot HUD button guide disabled (vtable mismatch); core dynamic prompts remain active");
        return;
    }

    g_layoutNodeFind = reinterpret_cast<LayoutNodeFindFn>(layoutNodeFind);
    g_gameAllocate = reinterpret_cast<GameAllocateFn>(gameAllocate);
    g_textLabelBaseConstructor =
        reinterpret_cast<TextLabelBaseConstructorFn>(textLabelBaseConstructor);
    g_textLabelTailConstructor =
        reinterpret_cast<TextLabelTailConstructorFn>(textLabelTailConstructor);
    g_textLabelInitialize =
        reinterpret_cast<TextLabelInitializeFn>(textLabelInitialize);
    g_textLabelGeometry =
        reinterpret_cast<TextLabelGeometryFn>(textLabelGeometry);
    g_guiComponentConstructor =
        reinterpret_cast<GuiComponentConstructorFn>(guiComponentConstructor);
    g_guiTextLabelVtable = guiTextLabelVtableAddress;
    g_gameLanguage = reinterpret_cast<GameLanguageFn>(gameLanguage);
    g_gameWideToText = reinterpret_cast<GameWideToTextFn>(gameWideToText);

    const auto imageBytes = image.Bytes();
    auto snapshotPatch = std::make_unique<patch::Transaction>(
        "lr-snapshot-guide-assignments",
        std::span<std::byte>(const_cast<std::byte*>(imageBytes.data()),
                             imageBytes.size()),
        patch::registry::Kind::Detour);
    bool callsDefined = true;
    for (const GuideAssignCallSite& site : kSnapshotGuideAssignCalls) {
        const auto call = image.At(site.rva, site.expected.size());
        const auto replacement = call
            ? patch::EncodeRelativeCall32(
                  reinterpret_cast<std::uintptr_t>(call->data()),
                  reinterpret_cast<std::uintptr_t>(&SnapshotGuideAssignHook))
            : std::nullopt;
        if (!replacement ||
            !snapshotPatch->Add(
                site.rva, std::as_bytes(std::span{site.expected}),
                *replacement)) {
            callsDefined = false;
            break;
        }
    }
    if (!callsDefined ||
        snapshotPatch->Apply() != patch::ApplyStatus::Applied) {
        LogWarning("LR Snapshot HUD button guide call-site patch skipped; core dynamic prompts remain active");
        return;
    }

    if (!g_snsCameraModeConstructorDetour.Install(
            "lr-snapshot-native-hud-guide-object",
            snsCameraModeConstructor,
            reinterpret_cast<void*>(&SnsCameraModeConstructorHook),
            std::as_bytes(std::span{kSnsCameraModeConstructorPrefix}),
            reinterpret_cast<void**>(&g_originalSnsCameraModeConstructor))) {
        (void)snapshotPatch->Revert();
        LogWarning("LR Snapshot HUD button guide constructor hook skipped; core dynamic prompts remain active");
        return;
    }

    g_snapshotGuidePatch = std::move(snapshotPatch);
}

} // namespace

bool Install(const ImageView& image) {
    std::byte* const textLabelDestructor = MatchPrefix(
        image, kTextLabelDestructorRva, kTextLabelDestructorPrefix);
    std::byte* const textLabelRebuild = MatchPrefix(
        image, kTextLabelRebuildRva, kTextLabelRebuildPrefix);
    std::byte* const textLabelWrapper = MatchPrefix(
        image, kTextLabelWrapperRva, kTextLabelWrapperPrefix);
    std::byte* const buttonGlyphMeasure = MatchPrefix(
        image, kButtonGlyphMeasureRva, kButtonGlyphMeasurePrefix);
    if (!textLabelDestructor || !textLabelRebuild || !textLabelWrapper ||
        !buttonGlyphMeasure || !ValidateCallSite(image, kSaveLoadGuideAssignCall)) {
        LogWarning("LR dynamic prompts disabled: core button-guide executable contract mismatch");
        return false;
    }

    g_textLabelWrapper = reinterpret_cast<TextLabelWrapperFn>(textLabelWrapper);

    if (!g_buttonGlyphMeasureDetour.Install(
            "lr-button-glyph-observer", buttonGlyphMeasure,
            reinterpret_cast<void*>(&ButtonGlyphMeasureHook),
            std::as_bytes(std::span{kButtonGlyphMeasurePrefix}),
            reinterpret_cast<void**>(&g_originalButtonGlyphMeasure))) {
        Revert();
        LogWarning("LR dynamic prompts disabled: button-glyph observer hook failed");
        return false;
    }

    if (!g_textLabelRebuildDetour.Install(
            "lr-button-label-lifecycle", textLabelRebuild,
            reinterpret_cast<void*>(&TextLabelRebuildHook),
            std::as_bytes(std::span{kTextLabelRebuildPrefix}),
            reinterpret_cast<void**>(&g_textLabelRebuild))) {
        Revert();
        LogWarning("LR dynamic prompts disabled: button-label lifecycle hook failed");
        return false;
    }

    if (!g_textLabelDestructorDetour.Install(
            "lr-button-label-lifetime", textLabelDestructor,
            reinterpret_cast<void*>(&TextLabelDestructorHook),
            std::as_bytes(std::span{kTextLabelDestructorPrefix}),
            reinterpret_cast<void**>(&g_originalTextLabelDestructor))) {
        Revert();
        LogWarning("LR dynamic prompts disabled: persistent guide label lifetime hook failed");
        return false;
    }

    const auto imageBytes = image.Bytes();
    auto saveLoadPatch = std::make_unique<patch::Transaction>(
        "lr-saveload-guide-assignment",
        std::span<std::byte>(const_cast<std::byte*>(imageBytes.data()),
                             imageBytes.size()),
        patch::registry::Kind::Detour);
    const auto saveLoadCall = image.At(
        kSaveLoadGuideAssignCall.rva, kSaveLoadGuideAssignCall.expected.size());
    const auto saveLoadReplacement = saveLoadCall
        ? patch::EncodeRelativeCall32(
              reinterpret_cast<std::uintptr_t>(saveLoadCall->data()),
              reinterpret_cast<std::uintptr_t>(&SaveLoadGuideAssignHook))
        : std::nullopt;
    if (!saveLoadReplacement ||
        !saveLoadPatch->Add(
            kSaveLoadGuideAssignCall.rva,
            std::as_bytes(std::span{kSaveLoadGuideAssignCall.expected}),
            *saveLoadReplacement) ||
        saveLoadPatch->Apply() != patch::ApplyStatus::Applied) {
        Revert();
        LogWarning("LR dynamic prompts disabled: SaveLoad guide call-site hook failed");
        return false;
    }
    g_saveLoadGuidePatch = std::move(saveLoadPatch);

    // Best-effort: isolate Snapshot HUD guide hooks so a mod touching Snapshot
    // (e.g. Savior's Patch) never disables core LR dynamic prompts or notifications.
    InstallSnapshotHudGuidesBestEffort(image, textLabelDestructor);
    return true;
}

bool Revert() {
    std::scoped_lock nativeLock(g_nativeGuideMutex);
    if (g_snapshotGuidePatch) {
        if (!g_snapshotGuidePatch->Revert()) {
            LogError("LR Snapshot guide call-site rollback refused: live bindings retained");
            return false;
        }
        g_snapshotGuidePatch.reset();
    }
    if (g_saveLoadGuidePatch) {
        if (!g_saveLoadGuidePatch->Revert()) {
            LogError("LR SaveLoad guide call-site rollback refused: live bindings retained");
            return false;
        }
        g_saveLoadGuidePatch.reset();
    }
    if (!g_snsCameraModeConstructorDetour.RevertAndClear(
            g_originalSnsCameraModeConstructor)) {
        LogError("LR Snapshot guide constructor rollback refused: live bindings retained");
        return false;
    }
    if (!g_textLabelDestructorDetour.RevertAndClear(
            g_originalTextLabelDestructor)) {
        LogError("LR persistent guide lifetime rollback refused: live bindings retained");
        return false;
    }
    if (!g_textLabelRebuildDetour.RevertAndClear(g_textLabelRebuild)) {
        LogError("LR button-label lifecycle rollback refused: live binding retained");
        return false;
    }
    if (!g_buttonGlyphMeasureDetour.RevertAndClear(
            g_originalButtonGlyphMeasure)) {
        LogError("LR button-glyph observer rollback refused: live binding retained");
        return false;
    }

    g_textLabelWrapper = nullptr;
    g_layoutNodeFind = nullptr;
    g_gameAllocate = nullptr;
    g_textLabelBaseConstructor = nullptr;
    g_textLabelTailConstructor = nullptr;
    g_textLabelInitialize = nullptr;
    g_textLabelGeometry = nullptr;
    g_guiComponentConstructor = nullptr;
    g_guiTextLabelVtable = nullptr;
    g_gameLanguage = nullptr;
    g_gameWideToText = nullptr;
    g_activeRefreshGeneration.store(0u, std::memory_order_release);
    AcquireSRWLockExclusive(&g_guideLock);
    g_guides.clear();
    g_freeGuideSlots = {};
    g_freeGuideCount = 0u;
    g_guideIndex = {};
    for (auto& hint : g_guideHints) {
        hint.store(0u, std::memory_order_release);
    }
    g_snapshotStandaloneLabel.store(nullptr, std::memory_order_release);
    g_snapshotAlignmentReferenceLabel.store(nullptr, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_guideLock);
    return true;
}

void BeginRefresh(std::uint64_t generation) {
    g_activeRefreshGeneration.store(generation, std::memory_order_release);
}

std::size_t RebuildMissing(std::uint64_t generation) {
    hook_profiler::Scope profile(
        hook_profiler::Point::LrPromptGuideRebuild);
    TextLabelRebuildFn rebuild = g_textLabelRebuild;
    if (!rebuild) return 0u;

    std::scoped_lock nativeLock(g_nativeGuideMutex);

    // Snapshot lightweight metadata + permanent pinned buffer pointers under
    // lock, then release before invoking rebuild() so re-entrant hooks cannot
    // deadlock while the native label retains a valid source pointer.
    struct ReplayGuide {
        void* label{};
        void* vtable{};
        int preserveMode{};
        const void* source{};
        CapturedGuide::Kind kind{CapturedGuide::Kind::None};
        void* alignmentContainer{};
        void* alignmentReferenceLabel{};
        float alignmentBaseX{};
        float alignmentRowStepX{};
    };
    std::vector<ReplayGuide> snapshot;
    AcquireSRWLockShared(&g_guideLock);
    snapshot.reserve(g_guides.size());
    for (const CapturedGuide& guide : g_guides) {
        if (guide.label && guide.byteCount != 0u &&
            guide.refreshGeneration != generation) {
            snapshot.push_back({
                guide.label,
                guide.vtable,
                guide.preserveMode,
                guide.bytes.data(),
                guide.kind,
                guide.alignmentContainer,
                guide.alignmentReferenceLabel,
                guide.alignmentBaseX,
                guide.alignmentRowStepX,
            });
        }
    }
    ReleaseSRWLockShared(&g_guideLock);

    std::size_t rebuilt = 0u;
    for (const ReplayGuide& captured : snapshot) {
        auto* const labelBytes = static_cast<std::byte*>(captured.label);
        void* currentVtable{};
        const bool readable = patch::memory::IsReadable(
            labelBytes, sizeof(currentVtable));
        if (readable) {
            std::memcpy(&currentVtable, labelBytes, sizeof(currentVtable));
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
        if (captured.kind == CapturedGuide::Kind::StandaloneSnapshotHud &&
            captured.alignmentContainer &&
            captured.alignmentReferenceLabel) {
            snapshot_hud_guide::AlignLeftOrigin(
                captured.alignmentContainer, captured.alignmentBaseX,
                captured.alignmentReferenceLabel, captured.label,
                captured.alignmentRowStepX);
        }
        ++rebuilt;
    }
    return rebuilt;
}

} // namespace novafix::game::lr_prompt_guides
