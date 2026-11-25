#include "game/shared/timing/cutscene_terminal_frame_runtime.h"

#include "game/shared/timing/cutscene_terminal_frame.h"

#include "diagnostics/hook_profiler.h"
#include "diagnostics/log.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "performance/frame_metrics.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace novafix::game::cutscene_terminal_frame::runtime {
namespace {

constexpr std::size_t kMaximumSchedulerListNodes = 256u;
constexpr std::size_t kMaximumTrackedBlends = 128u;
constexpr std::uint32_t kMinimumShotSchedulerClipCount = 4u;
constexpr ULONGLONG kMaximumTerminalFrameHoldMilliseconds = 45u;

struct CutsceneListNode {
    const CutsceneListNode* prev; // +0x00
    const CutsceneListNode* next; // +0x04
};
static_assert(offsetof(CutsceneListNode, next) == 0x04u);

struct CutsceneClipData {
    BYTE pad_00[0x04];
    std::int32_t start;           // +0x04
    BYTE pad_08[0x08];
    std::int32_t cameraEnd;       // +0x10
    BYTE pad_14[0x04];
    std::int32_t motionEnd;       // +0x18
};
static_assert(offsetof(CutsceneClipData, start) == 0x04u);
static_assert(offsetof(CutsceneClipData, cameraEnd) == 0x10u);
static_assert(offsetof(CutsceneClipData, motionEnd) == 0x18u);

struct CutsceneClip {
    void* vtable;                 // +0x00
    BYTE pad_04[0x04];
    CutsceneListNode listNode;    // +0x08
    BYTE pad_10[0x04];
    const CutsceneClipData* data; // +0x14
    BYTE pad_18[0x04];
    std::int32_t state;           // +0x1C
    BYTE pad_20[0x08];
    std::int32_t current;         // +0x28
    std::int32_t step;            // +0x2C
};
static_assert(offsetof(CutsceneClip, listNode) == 0x08u);
static_assert(offsetof(CutsceneClip, data) == 0x14u);
static_assert(offsetof(CutsceneClip, state) == 0x1Cu);
static_assert(offsetof(CutsceneClip, current) == 0x28u);
static_assert(offsetof(CutsceneClip, step) == 0x2Cu);

struct CutsceneScheduler {
    BYTE pad_00[0x3C];
    const CutsceneListNode* primaryList;   // +0x3C
    BYTE pad_40[0x08];
    const CutsceneListNode* secondaryList; // +0x48
};
static_assert(offsetof(CutsceneScheduler, primaryList) == 0x3Cu);
static_assert(offsetof(CutsceneScheduler, secondaryList) == 0x48u);

const CutsceneClip* ClipFromListNode(const CutsceneListNode* node) {
    return reinterpret_cast<const CutsceneClip*>(
        reinterpret_cast<const std::byte*>(node) -
        offsetof(CutsceneClip, listNode));
}

using ClipCallbackFn = std::uintptr_t(__thiscall*)(void*, void*);
using SchedulerCleanupFn = std::uintptr_t(__thiscall*)(void*);
using SchedulerEnterFn = std::uintptr_t(__thiscall*)(void*, int);

patch::Detour32 g_crossFadeEnterDetour;
patch::Detour32 g_clipEndDetour;
patch::Detour32 g_schedulerCleanupDetour;
patch::Detour32 g_schedulerEnterDetour;
patch::Detour32 g_commonClipEnterDetour;
patch::Detour32 g_screenEnvBlendEnterDetour;
patch::Detour32 g_whiteFadeEnterDetour;
patch::Detour32 g_whiteAllClipFadeEnterDetour;
patch::Detour32 g_fadeScreenEnterDetour;
patch::Detour32 g_captureEnterDetour;
ClipCallbackFn g_originalCrossFadeEnter{};
ClipCallbackFn g_originalClipEnd{};
SchedulerCleanupFn g_originalSchedulerCleanup{};
SchedulerEnterFn g_originalSchedulerEnter{};
ClipCallbackFn g_originalCommonClipEnter{};
ClipCallbackFn g_originalScreenEnvBlendEnter{};
ClipCallbackFn g_originalWhiteFadeEnter{};
ClipCallbackFn g_originalWhiteAllClipFadeEnter{};
ClipCallbackFn g_originalFadeScreenEnter{};
ClipCallbackFn g_originalCaptureEnter{};
std::uintptr_t g_imageBase{};
Contract g_contract;
const std::int32_t* g_liveReferenceStep{};
std::array<void*, kMaximumTrackedBlends> g_activeBlends{};
SRWLOCK g_blendLock = SRWLOCK_INIT;
std::atomic_uint32_t g_activeBlendCount{};
SRWLOCK g_holdLock = SRWLOCK_INIT;
std::atomic_bool g_holdActive{};
std::uintptr_t g_holdScheduler{};
ULONGLONG g_holdDeadlineMilliseconds{};
bool g_holdCameraEnded{};
std::atomic_uintptr_t g_cinematicScheduler{};
thread_local void* g_currentCleanupScheduler{};
thread_local void* g_currentEnterScheduler{};

// Walks an intrusive scheduler list, invoking visitor(const CutsceneClip*).
// Stops early if visitor returns false; returns false on cycle or overflow.
template <typename Visitor>
bool ForEachClip(const CutsceneListNode* head, Visitor&& visitor) {
    const CutsceneListNode* node = head;
    for (std::size_t index = 0u; node; ++index) {
        if (index >= kMaximumSchedulerListNodes) return false;
        const CutsceneListNode* const next = node->next;
        if (!visitor(ClipFromListNode(node))) return true;
        if (next == node) return false;
        node = next;
    }
    return true;
}

struct SchedulerListSummary {
    std::uint32_t count{};
    bool complete{true};
};

struct SchedulerSummary {
    SchedulerListSummary primary;
    SchedulerListSummary secondary;
    bool readable{};
};

SchedulerListSummary SummarizeSchedulerList(const CutsceneListNode* head) {
    SchedulerListSummary summary;
    summary.complete = ForEachClip(head, [&](const CutsceneClip*) {
        ++summary.count;
        return true;
    });
    return summary;
}

SchedulerSummary SummarizeScheduler(const void* schedulerPtr) {
    SchedulerSummary summary;
    if (!schedulerPtr) return summary;
    const auto* scheduler = static_cast<const CutsceneScheduler*>(schedulerPtr);
    summary.primary = SummarizeSchedulerList(scheduler->primaryList);
    summary.secondary = SummarizeSchedulerList(scheduler->secondaryList);
    summary.readable = summary.primary.complete && summary.secondary.complete;
    return summary;
}

bool SchedulerListContainsVtable(const CutsceneListNode* head,
                                 std::uintptr_t targetVtable) {
    if (!targetVtable) return false;
    bool found = false;
    ForEachClip(head, [&](const CutsceneClip* clip) {
        if (reinterpret_cast<std::uintptr_t>(clip->vtable) == targetVtable) {
            found = true;
            return false;
        }
        return true;
    });
    return found;
}

bool SchedulerContainsCameraClip(const void* schedulerPtr) {
    if (!schedulerPtr) return false;
    const auto* scheduler = static_cast<const CutsceneScheduler*>(schedulerPtr);
    for (const std::uint32_t rva : g_contract.cameraClipVtableRvas) {
        if (!rva) continue;
        const std::uintptr_t cameraVtable = g_imageBase + rva;
        if (SchedulerListContainsVtable(scheduler->primaryList, cameraVtable) ||
            SchedulerListContainsVtable(scheduler->secondaryList, cameraVtable)) {
            return true;
        }
    }
    return false;
}

void SetTrackedBlend(void* clip, bool active) {
    if (!clip) return;
    if (!active && g_activeBlendCount.load(std::memory_order_acquire) == 0u) {
        return;
    }
    AcquireSRWLockExclusive(&g_blendLock);
    std::uint32_t count = g_activeBlendCount.load(std::memory_order_relaxed);
    if (active) {
        bool present = false;
        void** freeSlot = nullptr;
        for (void*& value : g_activeBlends) {
            if (value == clip) {
                present = true;
                break;
            }
            if (!value && !freeSlot) freeSlot = &value;
        }
        if (!present && freeSlot) {
            *freeSlot = clip;
            ++count;
        }
    } else {
        for (void*& value : g_activeBlends) {
            if (value == clip) {
                value = nullptr;
                if (count != 0u) --count;
            }
        }
    }
    g_activeBlendCount.store(count, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_blendLock);
}

std::uint32_t ActiveAuthoredBlendCount() {
    return g_activeBlendCount.load(std::memory_order_acquire);
}

bool ContainsVtableRva(std::span<const std::uint32_t> candidates,
                       std::uintptr_t vtableRva) {
    for (const std::uint32_t candidate : candidates) {
        if (candidate && candidate == vtableRva) return true;
    }
    return false;
}

bool IsAuthoredVisualBlend(std::uintptr_t vtableRva) {
    return ContainsVtableRva(g_contract.authoredBlendVtableRvas, vtableRva);
}

bool IsCameraClip(std::uintptr_t vtableRva) {
    return ContainsVtableRva(g_contract.cameraClipVtableRvas, vtableRva);
}

bool IsMotionClip(std::uintptr_t vtableRva) {
    return ContainsVtableRva(g_contract.motionClipVtableRvas, vtableRva);
}

std::uintptr_t VtableRva(const void* clipPtr) {
    if (!clipPtr) return 0u;
    const auto* clip = static_cast<const CutsceneClip*>(clipPtr);
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(clip->vtable);
    return g_imageBase && address >= g_imageBase ? address - g_imageBase : 0u;
}

void ClearTrackedBlends() {
    AcquireSRWLockExclusive(&g_blendLock);
    g_activeBlends.fill(nullptr);
    g_activeBlendCount.store(0u, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_blendLock);
}

void ResetHoldStateLocked() {
    g_holdScheduler = 0u;
    g_holdDeadlineMilliseconds = 0u;
    g_holdCameraEnded = false;
    g_holdActive.store(false, std::memory_order_release);
}

void ClearAnyHold() {
    if (!g_holdActive.load(std::memory_order_acquire)) return;
    AcquireSRWLockExclusive(&g_holdLock);
    ResetHoldStateLocked();
    ReleaseSRWLockExclusive(&g_holdLock);
}

void ArmTerminalFrameHold(void* scheduler) {
    if (!scheduler || ActiveAuthoredBlendCount() != 0u) return;
    const SchedulerSummary summary = SummarizeScheduler(scheduler);
    if (!summary.readable ||
        summary.primary.count < kMinimumShotSchedulerClipCount ||
        !SchedulerContainsCameraClip(scheduler)) {
        return;
    }

    const std::uintptr_t candidate = reinterpret_cast<std::uintptr_t>(scheduler);
    const ULONGLONG deadline =
        GetTickCount64() + kMaximumTerminalFrameHoldMilliseconds;
    AcquireSRWLockExclusive(&g_holdLock);
    if (g_holdScheduler == 0u || g_holdScheduler == candidate) {
        if (g_holdScheduler == 0u) {
            g_holdCameraEnded = false;
        }
        g_holdScheduler = candidate;
        g_holdDeadlineMilliseconds = deadline;
        g_holdActive.store(true, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_holdLock);
}

void ReleaseAfterNextPresent(void* scheduler) {
    const std::uintptr_t target = reinterpret_cast<std::uintptr_t>(scheduler);
    if (!target || !g_holdActive.load(std::memory_order_acquire)) return;
    AcquireSRWLockExclusive(&g_holdLock);
    if (g_holdScheduler == target) {
        g_holdCameraEnded = true;
    }
    ReleaseSRWLockExclusive(&g_holdLock);
}

EndpointSample SampleEndpoint(
    const CutsceneClip* clip, std::uintptr_t vtableRva,
    std::int32_t referenceStep) {
    EndpointSample sample;
    if (!clip || !clip->data || clip->state != 2 || clip->step <= 0) {
        return sample;
    }

    const std::int32_t start = clip->data->start;
    std::int32_t end{};
    if (IsCameraClip(vtableRva)) {
        end = clip->data->cameraEnd;
    } else if (IsMotionClip(vtableRva)) {
        end = g_contract.endpointPolicy.adjustMotionEnd(
            start, clip->data->motionEnd);
    } else {
        return sample;
    }

    const std::int64_t remaining =
        static_cast<std::int64_t>(end) - start - clip->current;
    if (!g_contract.endpointPolicy.endpointInLookahead(
            remaining, referenceStep)) {
        return sample;
    }
    sample.remaining = static_cast<std::int32_t>(remaining);
    sample.step = clip->step;
    sample.approaching = true;
    return sample;
}

void KeepClosestEndpoint(EndpointSample sample, EndpointSample& closest) {
    if (sample.approaching &&
        (!closest.approaching || sample.remaining < closest.remaining)) {
        closest = sample;
    }
}

void ScanEndpointList(
    const CutsceneListNode* head,
    std::int32_t referenceStep,
    EndpointSample& camera, EndpointSample& motion) {
    ForEachClip(head, [&](const CutsceneClip* clip) {
        const std::uintptr_t vtableRva = VtableRva(clip);
        const EndpointSample sample =
            SampleEndpoint(clip, vtableRva, referenceStep);
        if (IsCameraClip(vtableRva)) KeepClosestEndpoint(sample, camera);
        if (IsMotionClip(vtableRva)) KeepClosestEndpoint(sample, motion);
        return true;
    });
}

std::int32_t ReferenceStep() {
    return g_liveReferenceStep ? *g_liveReferenceStep
                               : g_contract.fixedReferenceStep;
}

void ArmUpcomingTerminalCut(void* schedulerPtr) {
    if (!schedulerPtr || ActiveAuthoredBlendCount() != 0u ||
        g_cinematicScheduler.load(std::memory_order_acquire) !=
            reinterpret_cast<std::uintptr_t>(schedulerPtr)) {
        return;
    }
    const float frameMilliseconds = performance::CurrentFrameMilliseconds();
    const std::int32_t referenceStep = ReferenceStep();
    if (!g_contract.endpointPolicy.highRefresh(
            frameMilliseconds, referenceStep)) {
        return;
    }

    const auto* scheduler = static_cast<const CutsceneScheduler*>(schedulerPtr);
    EndpointSample camera;
    EndpointSample motion;
    ScanEndpointList(scheduler->primaryList, referenceStep, camera, motion);
    ScanEndpointList(scheduler->secondaryList, referenceStep, camera, motion);
    if (!camera.approaching || !motion.approaching) return;

    if (g_contract.endpointPolicy.crossesTerminal(
            camera, motion, referenceStep)) {
        ArmTerminalFrameHold(schedulerPtr);
    }
}

std::uintptr_t __fastcall CommonClipEnterHook(
    void* clip, void*, void* context) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.cutscene.common-clip-enter-total");
    if (!g_originalCommonClipEnter) return 0u;
    if (g_currentEnterScheduler &&
        IsCameraClip(VtableRva(clip))) {
        g_cinematicScheduler.store(
            reinterpret_cast<std::uintptr_t>(g_currentEnterScheduler),
            std::memory_order_release);
    }
    return g_originalCommonClipEnter(clip, context);
}

std::uintptr_t __fastcall SchedulerEnterHook(
    void* scheduler, void*, int cutTime) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.cutscene.scheduler-enter-total");
    if (!g_originalSchedulerEnter) return 0u;
    void* previous = g_currentEnterScheduler;
    g_currentEnterScheduler = scheduler;
    const std::uintptr_t result =
        g_originalSchedulerEnter(scheduler, cutTime);
    g_currentEnterScheduler = previous;
    return result;
}

std::uintptr_t __fastcall CrossFadeEnterHook(
    void* clip, void*, void* context) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.cutscene.cross-fade-enter-total");
    if (!g_originalCrossFadeEnter) return 0u;
    const std::uintptr_t result = g_originalCrossFadeEnter(clip, context);
    SetTrackedBlend(clip, true);
    ClearAnyHold();
    return result;
}

std::uintptr_t __fastcall ScreenEnvBlendEnterHook(
    void* clip, void*, void* context) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.cutscene.visual-blend-enter-total");
    if (!g_originalScreenEnvBlendEnter) return 0u;
    const bool authored = !g_contract.screenEnvBlendChecksVtable ||
        IsAuthoredVisualBlend(VtableRva(clip));
    const std::uintptr_t result =
        g_originalScreenEnvBlendEnter(clip, context);
    if (authored) {
        SetTrackedBlend(clip, true);
        ClearAnyHold();
    }
    return result;
}

std::uintptr_t EnterTrackedBlend(ClipCallbackFn original,
                                 void* clip, void* context) {
    if (!original) return 0u;
    const std::uintptr_t result = original(clip, context);
    SetTrackedBlend(clip, true);
    ClearAnyHold();
    return result;
}

std::uintptr_t __fastcall WhiteFadeEnterHook(
    void* clip, void*, void* context) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.cutscene.white-fade-enter-total");
    return EnterTrackedBlend(g_originalWhiteFadeEnter, clip, context);
}

std::uintptr_t __fastcall WhiteAllClipFadeEnterHook(
    void* clip, void*, void* context) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.cutscene.all-fade-enter-total");
    return EnterTrackedBlend(g_originalWhiteAllClipFadeEnter, clip, context);
}

std::uintptr_t __fastcall FadeScreenEnterHook(
    void* clip, void*, void* context) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.cutscene.fade-screen-enter-total");
    return EnterTrackedBlend(g_originalFadeScreenEnter, clip, context);
}

std::uintptr_t __fastcall CaptureEnterHook(
    void* clip, void*, void* context) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.cutscene.capture-enter-total");
    return EnterTrackedBlend(g_originalCaptureEnter, clip, context);
}

std::uintptr_t __fastcall ClipEndHook(
    void* clip, void*, void* context) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.cutscene.clip-end-total");
    if (!g_originalClipEnd) return 0u;
    if (g_currentCleanupScheduler) {
        const std::uintptr_t vtableRva = VtableRva(clip);
        if (g_contract.effectClipFallback &&
            vtableRva == g_contract.effectClipVtableRva) {
            ArmTerminalFrameHold(g_currentCleanupScheduler);
        } else if (IsCameraClip(vtableRva)) {
            ReleaseAfterNextPresent(g_currentCleanupScheduler);
        }
    }

    const std::uintptr_t result = g_originalClipEnd(clip, context);
    SetTrackedBlend(clip, false);
    return result;
}

std::uintptr_t __fastcall SchedulerCleanupHook(void* scheduler, void*) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.cutscene.scheduler-cleanup-total");
    if (!g_originalSchedulerCleanup) return 0u;
    if (g_cinematicScheduler.load(std::memory_order_acquire) !=
        reinterpret_cast<std::uintptr_t>(scheduler)) {
        return g_originalSchedulerCleanup(scheduler);
    }
    ArmUpcomingTerminalCut(scheduler);
    void* previous = g_currentCleanupScheduler;
    g_currentCleanupScheduler = scheduler;
    const std::uintptr_t result = g_originalSchedulerCleanup(scheduler);
    g_currentCleanupScheduler = previous;
    return result;
}

void RevertCoreHooks() {
    g_commonClipEnterDetour.RevertAndClear(g_originalCommonClipEnter);
    g_schedulerEnterDetour.RevertAndClear(g_originalSchedulerEnter);
    g_schedulerCleanupDetour.RevertAndClear(g_originalSchedulerCleanup);
    g_clipEndDetour.RevertAndClear(g_originalClipEnd);
    g_crossFadeEnterDetour.RevertAndClear(g_originalCrossFadeEnter);
}

bool InstallCoreHooks(const ImageView& image) {
    const auto crossFade = image.At(
        g_contract.crossFadeEnter.rva,
        g_contract.crossFadeEnter.expected.size());
    const auto end = image.At(
        g_contract.clipEnd.rva, g_contract.clipEnd.expected.size());
    const auto cleanup = image.At(
        g_contract.schedulerCleanup.rva,
        g_contract.schedulerCleanup.expected.size());
    const auto crossFadeVtable = image.Address32(
        g_contract.crossFadeVtableRva, sizeof(void*));
    if (!crossFade || !end || !cleanup || !crossFadeVtable) return false;

    const bool crossFadeInstalled = g_crossFadeEnterDetour.Install(
        "cutscene-terminal-frame-crossfade-fix",
        const_cast<std::byte*>(crossFade->data()),
        reinterpret_cast<void*>(&CrossFadeEnterHook),
        g_contract.crossFadeEnter.expected,
        reinterpret_cast<void**>(&g_originalCrossFadeEnter));
    const bool endInstalled = crossFadeInstalled && g_clipEndDetour.Install(
        "cutscene-terminal-frame-end-fix",
        const_cast<std::byte*>(end->data()),
        reinterpret_cast<void*>(&ClipEndHook),
        g_contract.clipEnd.expected,
        reinterpret_cast<void**>(&g_originalClipEnd));
    const bool cleanupInstalled = endInstalled &&
        g_schedulerCleanupDetour.Install(
            "cutscene-terminal-frame-cleanup-fix",
            const_cast<std::byte*>(cleanup->data()),
            reinterpret_cast<void*>(&SchedulerCleanupHook),
            g_contract.schedulerCleanup.expected,
            reinterpret_cast<void**>(&g_originalSchedulerCleanup));
    if (!cleanupInstalled) {
        RevertCoreHooks();
        return false;
    }
    return true;
}

bool InstallEndpointHooks(const ImageView& image) {
    const auto enter = image.At(
        g_contract.schedulerEnter.rva,
        g_contract.schedulerEnter.expected.size());
    const auto commonEnter = image.At(
        g_contract.commonClipEnter.rva,
        g_contract.commonClipEnter.expected.size());
    if (!enter || !commonEnter) return false;

    const bool enterInstalled = g_schedulerEnterDetour.Install(
        "cutscene-terminal-frame-enter-fix",
        const_cast<std::byte*>(enter->data()),
        reinterpret_cast<void*>(&SchedulerEnterHook),
        g_contract.schedulerEnter.expected,
        reinterpret_cast<void**>(&g_originalSchedulerEnter));
    const bool commonEnterInstalled = enterInstalled &&
        g_commonClipEnterDetour.Install(
            "cutscene-terminal-frame-camera-identification",
            const_cast<std::byte*>(commonEnter->data()),
            reinterpret_cast<void*>(&CommonClipEnterHook),
            g_contract.commonClipEnter.expected,
            reinterpret_cast<void**>(&g_originalCommonClipEnter));
    if (!commonEnterInstalled) {
        g_commonClipEnterDetour.RevertAndClear(g_originalCommonClipEnter);
        g_schedulerEnterDetour.RevertAndClear(g_originalSchedulerEnter);
        return false;
    }
    return true;
}

void RevertBlendHooks() {
    g_captureEnterDetour.RevertAndClear(g_originalCaptureEnter);
    g_fadeScreenEnterDetour.RevertAndClear(g_originalFadeScreenEnter);
    g_whiteAllClipFadeEnterDetour.RevertAndClear(
        g_originalWhiteAllClipFadeEnter);
    g_whiteFadeEnterDetour.RevertAndClear(g_originalWhiteFadeEnter);
    g_screenEnvBlendEnterDetour.RevertAndClear(
        g_originalScreenEnvBlendEnter);
}

bool ValidateRuntimeVtables(const ImageView& image) {
    if (!image.Address32(g_contract.effectClipVtableRva, sizeof(void*))) {
        return false;
    }
    for (const std::uint32_t rva : g_contract.cameraClipVtableRvas) {
        if (rva && !image.Address32(rva, sizeof(void*))) return false;
    }
    for (const std::uint32_t rva : g_contract.motionClipVtableRvas) {
        if (rva && !image.Address32(rva, sizeof(void*))) return false;
    }
    for (const std::uint32_t rva : g_contract.authoredBlendVtableRvas) {
        if (!image.Address32(rva, sizeof(void*))) return false;
    }
    return true;
}

bool InstallBlendHooks(const ImageView& image) {
    const auto screenEnv = image.At(
        g_contract.screenEnvBlendEnter.rva,
        g_contract.screenEnvBlendEnter.expected.size());
    const auto whiteFade = image.At(
        g_contract.whiteFadeEnter.rva,
        g_contract.whiteFadeEnter.expected.size());
    const auto whiteAll = image.At(
        g_contract.whiteAllClipFadeEnter.rva,
        g_contract.whiteAllClipFadeEnter.expected.size());
    const auto fadeScreen = image.At(
        g_contract.fadeScreenEnter.rva,
        g_contract.fadeScreenEnter.expected.size());
    if (!screenEnv || !whiteFade || !whiteAll || !fadeScreen) {
        return false;
    }

    std::vector<std::byte> whiteFadeExpected(
        g_contract.whiteFadeEnter.expected.begin(),
        g_contract.whiteFadeEnter.expected.end());
    if (g_contract.whiteFadeAbsoluteTargetRva != 0u) {
        const std::size_t operand =
            g_contract.whiteFadeAbsoluteOperandOffset;
        if (operand + sizeof(std::uint32_t) > whiteFadeExpected.size()) {
            return false;
        }
        const auto absoluteTarget = image.Address32(
            g_contract.whiteFadeAbsoluteTargetRva);
        if (!absoluteTarget) return false;
        std::memcpy(
            whiteFadeExpected.data() + operand, &*absoluteTarget,
            sizeof(*absoluteTarget));
    }

    const bool screenEnvInstalled = g_screenEnvBlendEnterDetour.Install(
        "cutscene-screen-env-blend-guard",
        const_cast<std::byte*>(screenEnv->data()),
        reinterpret_cast<void*>(&ScreenEnvBlendEnterHook),
        g_contract.screenEnvBlendEnter.expected,
        reinterpret_cast<void**>(&g_originalScreenEnvBlendEnter));
    const bool whiteFadeInstalled = screenEnvInstalled &&
        g_whiteFadeEnterDetour.Install(
            "cutscene-white-fade-guard",
            const_cast<std::byte*>(whiteFade->data()),
            reinterpret_cast<void*>(&WhiteFadeEnterHook),
            whiteFadeExpected,
            reinterpret_cast<void**>(&g_originalWhiteFadeEnter));
    const bool whiteAllInstalled = whiteFadeInstalled &&
        g_whiteAllClipFadeEnterDetour.Install(
            "cutscene-white-all-clip-fade-guard",
            const_cast<std::byte*>(whiteAll->data()),
            reinterpret_cast<void*>(&WhiteAllClipFadeEnterHook),
            g_contract.whiteAllClipFadeEnter.expected,
            reinterpret_cast<void**>(&g_originalWhiteAllClipFadeEnter));
    const bool fadeScreenInstalled = whiteAllInstalled &&
        g_fadeScreenEnterDetour.Install(
            "cutscene-fade-screen-guard",
            const_cast<std::byte*>(fadeScreen->data()),
            reinterpret_cast<void*>(&FadeScreenEnterHook),
            g_contract.fadeScreenEnter.expected,
            reinterpret_cast<void**>(&g_originalFadeScreenEnter));
    bool captureInstalled = fadeScreenInstalled;
    if (captureInstalled && g_contract.captureEnter) {
        const auto capture = image.At(
            g_contract.captureEnter.rva,
            g_contract.captureEnter.expected.size());
        captureInstalled = capture && g_captureEnterDetour.Install(
            "cutscene-capture-guard",
            const_cast<std::byte*>(capture->data()),
            reinterpret_cast<void*>(&CaptureEnterHook),
            g_contract.captureEnter.expected,
            reinterpret_cast<void**>(&g_originalCaptureEnter));
    }
    if (!captureInstalled) {
        RevertBlendHooks();
        return false;
    }
    return true;
}

bool ValidateContract(const Contract& contract) {
    return contract.crossFadeEnter && contract.clipEnd &&
        contract.schedulerCleanup &&
        contract.schedulerEnter && contract.commonClipEnter &&
        contract.crossFadeVtableRva != 0u &&
        contract.effectClipVtableRva != 0u &&
        !contract.cameraClipVtableRvas.empty() &&
        !contract.motionClipVtableRvas.empty() &&
        !contract.authoredBlendVtableRvas.empty() &&
        contract.screenEnvBlendEnter && contract.whiteFadeEnter &&
        contract.whiteAllClipFadeEnter && contract.fadeScreenEnter &&
        (contract.fixedReferenceStep > 0 ||
         contract.liveReferenceStepRva != 0u) &&
        contract.endpointPolicy.adjustMotionEnd &&
        contract.endpointPolicy.endpointInLookahead &&
        contract.endpointPolicy.highRefresh &&
        contract.endpointPolicy.crossesTerminal;
}

} // namespace

bool Install(const Contract& contract) {
    if (!ValidateContract(contract)) {
        LogWarning("Cutscene terminal-frame fix disabled: invalid contract");
        return false;
    }

    const HMODULE executable = GetModuleHandleW(nullptr);
    const auto image = ImageView::FromModule(executable);
    if (!image) {
        LogWarning("Cutscene terminal-frame fix unavailable: main image missing");
        return false;
    }

    g_contract = contract;
    g_imageBase = reinterpret_cast<std::uintptr_t>(executable);
    if (g_contract.liveReferenceStepRva != 0u) {
        const auto referenceStep = image->Address32(
            g_contract.liveReferenceStepRva, sizeof(std::int32_t));
        if (!referenceStep) {
            LogWarning(
                "Cutscene terminal-frame fix unavailable: cut clock rejected");
            return false;
        }
        g_liveReferenceStep = reinterpret_cast<const std::int32_t*>(
            static_cast<std::uintptr_t>(*referenceStep));
    }
    if (!ValidateRuntimeVtables(*image)) {
        LogWarning(
            "Cutscene terminal-frame fix unavailable: vtable contract rejected");
        return false;
    }

    const bool coreInstalled = InstallCoreHooks(*image);
    const bool endpointInstalled =
        coreInstalled && InstallEndpointHooks(*image);
    const bool blendGuardsInstalled =
        endpointInstalled && InstallBlendHooks(*image);
    if (!blendGuardsInstalled) {
        if (coreInstalled) RevertCoreHooks();
        LogWarning(
            "Cutscene terminal-frame fix disabled: contract/install failure");
        return false;
    }

    return true;
}

bool ShouldSuppressPresent() {
    if (!g_holdActive.load(std::memory_order_acquire)) return false;
    const ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_holdLock);
    if (!g_holdScheduler) {
        ReleaseSRWLockExclusive(&g_holdLock);
        return false;
    }
    if (!g_holdDeadlineMilliseconds || now > g_holdDeadlineMilliseconds) {
        ResetHoldStateLocked();
        ReleaseSRWLockExclusive(&g_holdLock);
        return false;
    }
    if (ActiveAuthoredBlendCount() != 0u) {
        ResetHoldStateLocked();
        ReleaseSRWLockExclusive(&g_holdLock);
        return false;
    }
    if (g_holdCameraEnded) {
        ResetHoldStateLocked();
    }
    ReleaseSRWLockExclusive(&g_holdLock);
    return true;
}

void BeforeDeviceReset() {
    ClearAnyHold();
    ClearTrackedBlends();
}

} // namespace novafix::game::cutscene_terminal_frame::runtime

namespace novafix::game::cutscene_terminal_frame {

bool ShouldSuppressPresent() {
    return runtime::ShouldSuppressPresent();
}

void BeforeDeviceReset() {
    runtime::BeforeDeviceReset();
}

} // namespace novafix::game::cutscene_terminal_frame
