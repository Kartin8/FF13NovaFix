#include "game/titles/ff13_2/ui/qte/qte_visual_bundles.h"

#include "diagnostics/hook_profiler.h"
#include "diagnostics/log.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::xiii2_qte_visuals {
namespace {

static_assert(sizeof(void*) == 4u);

constexpr std::uint32_t kPayloadDispatchRva = 0x003B5030u;
constexpr std::uint32_t kBuildHighFamilyRva = 0x003B39F0u;
constexpr std::uint32_t kBuildLowFamilyRva = 0x003B3BB0u;
constexpr std::uint32_t kBuildControllerTailRva = 0x003B3CF0u;
constexpr std::uint32_t kCreateResourceRva = 0x00495480u;
constexpr std::uint32_t kAppendChildRva = 0x00386F00u;
constexpr std::uint32_t kRemoveActionRva = 0x00378C70u;
constexpr std::uint32_t kSetActionFlagsRva = 0x00378D60u;
constexpr std::uint32_t kProductManagerGlobalRva = 0x04D4DE0Cu;

constexpr std::size_t kOwnerRootOffset = 0x34u;
constexpr std::size_t kOwnerStateOffset = 0x70u;
constexpr std::size_t kOwnerClosePhaseOffset = 0x74u;
constexpr std::size_t kOwnerCommandMaskOffset = 0xB4u;
constexpr std::size_t kOwnerType2OutcomeOffset = 0xE1u;
constexpr std::size_t kOwnerModeOffset = 0xF8u;
constexpr std::size_t kFactorySelectorOffset = 0x10u;
constexpr std::size_t kProductFactoryOffset = 2152u;
constexpr std::size_t kNodeParentOffset = 0x04u;
constexpr std::size_t kNodeFirstChildOffset = 0x08u;
constexpr std::size_t kNodeLastChildOffset = 0x0Cu;
constexpr std::size_t kNodePreviousOffset = 0x10u;
constexpr std::size_t kNodeNextOffset = 0x14u;
constexpr std::size_t kNodeFlagsOffset = 0xCCu;
constexpr std::uint32_t kNodeTransformDirty = 0x4u;

constexpr std::array<std::size_t, 9> kBundleFieldOffsets{
    0x80u, 0x84u, 0x88u, 0xA4u, 0xA8u,
    0xC4u, 0xC8u, 0xCCu, 0xD0u,
};

constexpr std::array<std::uint8_t, 8> kPayloadDispatchPrefix{
    0x8B, 0x44, 0x24, 0x08, 0x85, 0xC0, 0x74, 0x6C};
constexpr std::array<std::uint8_t, 8> kBuildHighFamilyPrefix{
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC};
constexpr std::array<std::uint8_t, 8> kBuildLowFamilyPrefix{
    0x51, 0x53, 0x57, 0x8B, 0xF9, 0x8B, 0x97, 0xF8};
constexpr std::array<std::uint8_t, 8> kBuildControllerTailPrefix{
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC};
constexpr std::array<std::uint8_t, 8> kCreateResourcePrefix{
    0x8B, 0x44, 0x24, 0x04, 0x50, 0x6A, 0xFF, 0xE8};
constexpr std::array<std::uint8_t, 8> kAppendChildPrefix{
    0x8B, 0x44, 0x24, 0x04, 0x85, 0xC0, 0x74, 0x0C};
constexpr std::array<std::uint8_t, 8> kRemoveActionPrefix{
    0x53, 0x8B, 0x5C, 0x24, 0x08, 0x56, 0x8B, 0xF1};
constexpr std::array<std::uint8_t, 8> kSetActionFlagsPrefix{
    0x53, 0x8B, 0x5C, 0x24, 0x08, 0x55, 0x8B, 0x6C};

using NativeMode = input::NativePromptMode;
using PayloadDispatchFn = int (__thiscall*)(void*, int, const void*);
using BuildHighFamilyFn = void (__thiscall*)(void*, int);
using BuildLowFamilyFn = void (__thiscall*)(void*, int, int);
using BuildControllerTailFn = void (__thiscall*)(void*);
using CreateResourceFn = void* (__thiscall*)(void*, int);
using AppendChildFn = int (__thiscall*)(void*, void*);
using RemoveActionFn = void (__thiscall*)(void*, int);
using SetActionFlagsFn = void (__thiscall*)(void*, int, int, int);
using SetVisibleFn = void (__thiscall*)(void*, int);
using StartActionFn = void (__thiscall*)(void*, int);

struct Bundle {
    std::array<void*, kBundleFieldOffsets.size()> nodes{};
    std::array<void*, kBundleFieldOffsets.size()> order{};
    std::array<bool, kBundleFieldOffsets.size()> visible{};
    std::size_t count{};
};

struct OwnerRecord {
    void* owner{};
    NativeMode activeMode{NativeMode::Unknown};
    Bundle controller{};
    Bundle keyboard{};
    bool buildAttempted{};
    bool switchable{};
};

constexpr std::size_t kMaximumOwners = 32u;

patch::Detour32 g_payloadDispatchDetour;
PayloadDispatchFn g_originalPayloadDispatch{};
BuildHighFamilyFn g_buildHighFamily{};
BuildLowFamilyFn g_buildLowFamily{};
BuildControllerTailFn g_buildControllerTail{};
CreateResourceFn g_createResource{};
AppendChildFn g_appendChild{};
RemoveActionFn g_removeAction{};
SetActionFlagsFn g_setActionFlags{};
void* volatile* g_productManagerGlobal{};

SRWLOCK g_ownerLock = SRWLOCK_INIT;
std::array<OwnerRecord, kMaximumOwners> g_owners{};
std::atomic_bool g_ownerRegistryFullLogged{};

template <typename T>
T ReadAt(const void* object, std::size_t offset) {
    T value{};
    if (object) {
        std::memcpy(&value, static_cast<const std::byte*>(object) + offset,
                    sizeof(value));
    }
    return value;
}

template <typename T>
void WriteAt(void* object, std::size_t offset, const T& value) {
    std::memcpy(static_cast<std::byte*>(object) + offset, &value,
                sizeof(value));
}

Bundle& BundleFor(OwnerRecord& record, NativeMode mode) {
    return mode == NativeMode::Keyboard ? record.keyboard : record.controller;
}

const Bundle& BundleFor(const OwnerRecord& record, NativeMode mode) {
    return mode == NativeMode::Keyboard ? record.keyboard : record.controller;
}

OwnerRecord* FindOwnerLocked(void* owner) {
    for (auto& record : g_owners) {
        if (record.owner == owner) return &record;
    }
    return nullptr;
}

OwnerRecord* ReserveOwnerLocked(void* owner) {
    if (OwnerRecord* existing = FindOwnerLocked(owner)) return existing;
    for (auto& record : g_owners) {
        if (!record.owner) {
            record = {};
            record.owner = owner;
            return &record;
        }
    }
    return nullptr;
}

bool CallSetVisible(void* node, bool visible) {
    if (!node) return false;
    void** const table = ReadAt<void**>(node, 0u);
    if (!table || !table[6]) return false;
    reinterpret_cast<SetVisibleFn>(table[6])(node, visible ? 1 : 0);
    return true;
}

bool HasVisibilitySlot(void* node) {
    if (!node) return false;
    void** const table = ReadAt<void**>(node, 0u);
    return table && table[6] != nullptr;
}

bool CallStartAction(void* node, int action) {
    if (!node) return false;
    void** const table = ReadAt<void**>(node, 0u);
    if (!table || !table[10]) return false;
    reinterpret_cast<StartActionFn>(table[10])(node, action);
    return true;
}

void AppendTo(void* parent, void* child) {
    g_appendChild(static_cast<std::byte*>(parent) + 4u, child);
}

void Unlink(void* node) {
    void* const parent = ReadAt<void*>(node, kNodeParentOffset);
    void* const previous = ReadAt<void*>(node, kNodePreviousOffset);
    void* const next = ReadAt<void*>(node, kNodeNextOffset);
    if (!parent) return;

    WriteAt(previous ? previous : parent,
            previous ? kNodeNextOffset : kNodeFirstChildOffset, next);
    WriteAt(next ? next : parent,
            next ? kNodePreviousOffset : kNodeLastChildOffset, previous);
    WriteAt<void*>(node, kNodeParentOffset, nullptr);
    WriteAt<void*>(node, kNodePreviousOffset, nullptr);
    WriteAt<void*>(node, kNodeNextOffset, nullptr);
}

void InsertBetween(void* parent, void* node, void* previous, void* next) {
    WriteAt(node, kNodeParentOffset, parent);
    WriteAt(node, kNodePreviousOffset, previous);
    WriteAt(node, kNodeNextOffset, next);
    WriteAt(previous ? previous : parent,
            previous ? kNodeNextOffset : kNodeFirstChildOffset, node);
    WriteAt(next ? next : parent,
            next ? kNodePreviousOffset : kNodeLastChildOffset, node);
}

Bundle CaptureBundle(void* owner) {
    Bundle bundle{};
    for (std::size_t i = 0; i < kBundleFieldOffsets.size(); ++i) {
        bundle.nodes[i] = ReadAt<void*>(owner, kBundleFieldOffsets[i]);
    }
    return bundle;
}

void WriteBundle(void* owner, const Bundle& bundle) {
    for (std::size_t i = 0; i < kBundleFieldOffsets.size(); ++i) {
        WriteAt(owner, kBundleFieldOffsets[i], bundle.nodes[i]);
    }
}

bool ContainsNode(const Bundle& bundle, void* node) {
    if (!node) return false;
    for (void* candidate : bundle.nodes) {
        if (candidate == node) return true;
    }
    return false;
}

std::size_t UniqueNodeCount(const Bundle& bundle) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < bundle.nodes.size(); ++i) {
        if (!bundle.nodes[i]) continue;
        bool duplicate = false;
        for (std::size_t prior = 0; prior < i; ++prior) {
            duplicate |= bundle.nodes[prior] == bundle.nodes[i];
        }
        if (!duplicate) ++count;
    }
    return count;
}

void HideDistinctNodes(const Bundle& bundle, const Bundle& preserve) {
    for (std::size_t i = 0; i < bundle.nodes.size(); ++i) {
        void* const node = bundle.nodes[i];
        if (!node || ContainsNode(preserve, node)) continue;
        bool duplicate = false;
        for (std::size_t prior = 0; prior < i; ++prior) {
            duplicate |= bundle.nodes[prior] == node;
        }
        if (!duplicate) CallSetVisible(node, false);
    }
}

bool ShapeMatches(const Bundle& controller, const Bundle& keyboard,
                  bool highFamily) {
    if (!controller.nodes[1] || !keyboard.nodes[1]) return false;
    if (highFamily) {
        if (!controller.nodes[0] || !controller.nodes[2] ||
            keyboard.nodes[0] || keyboard.nodes[2]) {
            return false;
        }
        for (std::size_t i = 3; i < controller.nodes.size(); ++i) {
            if (!!controller.nodes[i] != !!keyboard.nodes[i]) return false;
        }
        return true;
    }
    // Resource 118 at +0x80 exists only in the controller bundle.
    if (!controller.nodes[0] || keyboard.nodes[0]) return false;
    for (std::size_t i = 2; i < controller.nodes.size(); ++i) {
        if (!!controller.nodes[i] != !!keyboard.nodes[i]) return false;
    }
    return true;
}

int HighResourceId(std::uint32_t mask) {
    if ((mask & 0x80u) != 0u) return 0;
    if ((mask & 0x20u) != 0u) return 43;
    if ((mask & 0x10u) != 0u) return 50;
    if ((mask & 0x40u) != 0u) return 57;
    return 0;
}

bool BuildType2HighCopies(void* owner, NativeMode mode) {
    void* const productManager = g_productManagerGlobal
        ? *g_productManagerGlobal : nullptr;
    void* const factory = productManager
        ? ReadAt<void*>(productManager, kProductFactoryOffset) : nullptr;
    void* const root = ReadAt<void*>(owner, kOwnerRootOffset);
    if (!factory || !root) return false;

    // Exact native Type-2 transform vectors (34, 34, -200, 1), (0.785..), (-34, -34, -0.0, -1).
    constexpr std::uint32_t kInitialPos[4]{
        0x42080000u, 0x42080000u, 0xC3480000u, 0x3F800000u};
    constexpr std::uint32_t kSecondaryScale[4]{
        0x3F48F5C3u, 0x3F48F5C3u, 0x3F48F5C3u, 0x3F800000u};
    constexpr std::uint32_t kPivot[4]{
        0xC2080000u, 0xC2080000u, 0x80000000u, 0xBF800000u};

    const std::uint32_t previousSelector =
        ReadAt<std::uint32_t>(factory, kFactorySelectorOffset);
    const std::uint32_t selector = mode == NativeMode::Keyboard ? 1u : 0u;
    const int resource = HighResourceId(
        ReadAt<std::uint32_t>(owner, kOwnerCommandMaskOffset));
    bool complete = true;

    for (std::size_t i = 0; i < 4u; ++i) {
        WriteAt(factory, kFactorySelectorOffset, selector);
        void* const child = g_createResource(factory, resource);
        WriteAt(factory, kFactorySelectorOffset, previousSelector);
        if (!child) {
            complete = false;
            continue;
        }

        WriteAt(owner, kBundleFieldOffsets[5u + i], child);
        AppendTo(root, child);
        WriteAt(child, 0x98u, kInitialPos);
        if (i > 1u) WriteAt(child, 0x68u, kSecondaryScale);
        complete &= CallSetVisible(child, true);
        WriteAt(child, 0xA8u, kPivot);
        WriteAt(child, kNodeFlagsOffset,
                ReadAt<std::uint32_t>(child, kNodeFlagsOffset) |
                    kNodeTransformDirty);
    }
    return complete;
}

bool ApplyAlternatePostInit(void* owner, bool highFamily) {
    const std::uint32_t state = ReadAt<std::uint32_t>(owner, kOwnerStateOffset);
    bool ok = true;
    if (state == 1u) {
        for (std::size_t i = 0; i < 3u; ++i) {
            void* const child = ReadAt<void*>(owner, kBundleFieldOffsets[i]);
            if (child) ok &= CallStartAction(child, 5);
        }
    } else if (state == 3u && highFamily) {
        void* const child = ReadAt<void*>(owner, 0x88u);
        if (child) {
            g_removeAction(child, 1);
            ok &= CallStartAction(child, 86);
            g_setActionFlags(child, 86, 1, 1);
        }
    }
    return ok;
}

bool BuildAlternateBranch(void* owner, NativeMode alternateMode,
                          bool highFamily) {
    const std::uint32_t state = ReadAt<std::uint32_t>(owner, kOwnerStateOffset);
    if (highFamily) {
        g_buildHighFamily(owner, state == 2u ? 1 : 0);
        g_buildControllerTail(owner);
        if (state == 2u && !BuildType2HighCopies(owner, alternateMode)) {
            return false;
        }
    } else {
        const int activate = state == 5u ? 0 : 1;
        const int resultChildren =
            (state == 1u || state == 3u || state == 6u) ? 1 : 0;
        g_buildLowFamily(owner, activate, resultChildren);
    }
    return ApplyAlternatePostInit(owner, highFamily);
}

bool CaptureNodeRun(void* root, Bundle& bundle) {
    bundle.count = 0u;
    bundle.order = {};
    bundle.visible = {};
    bool inside = false;
    bool finished = false;

    for (void* child = ReadAt<void*>(root, kNodeFirstChildOffset); child;
         child = ReadAt<void*>(child, kNodeNextOffset)) {
        if (ContainsNode(bundle, child)) {
            if (finished || ReadAt<void*>(child, kNodeParentOffset) != root ||
                bundle.count >= bundle.order.size()) {
                return false;
            }
            inside = true;
            bundle.order[bundle.count] = child;
            bundle.visible[bundle.count] =
                (ReadAt<std::uint32_t>(child, kNodeFlagsOffset) & 0x2u) != 0u;
            ++bundle.count;
        } else if (inside) {
            finished = true;
        }
    }
    return bundle.count != 0u && bundle.count == UniqueNodeCount(bundle);
}

bool ParkBundle(Bundle& bundle) {
    if (bundle.count == 0u) return false;
    for (std::size_t i = 0; i < bundle.count; ++i) {
        if (!HasVisibilitySlot(bundle.order[i])) return false;
    }
    for (std::size_t i = 0; i < bundle.count; ++i) {
        void* const node = bundle.order[i];
        CallSetVisible(node, false);
        Unlink(node);
    }
    return true;
}

// Runs completely outside g_ownerLock so engine builder calls can never deadlock.
bool BuildAndParkOwnerBundles(void* owner, NativeMode primaryMode,
                              Bundle& outController, Bundle& outKeyboard) {
    const NativeMode alternateMode = primaryMode == NativeMode::Keyboard
        ? NativeMode::Controller : NativeMode::Keyboard;
    const std::uint32_t capturedMode =
        ReadAt<std::uint32_t>(owner, kOwnerModeOffset);
    if ((capturedMode != 0u) != (primaryMode == NativeMode::Keyboard)) {
        return false;
    }
    void* const root = ReadAt<void*>(owner, kOwnerRootOffset);
    if (!root) return false;

    Bundle primary = CaptureBundle(owner);
    const std::uint32_t commandMask =
        ReadAt<std::uint32_t>(owner, kOwnerCommandMaskOffset);
    const bool highFamily = (commandMask & 0xF0u) != 0u;

    WriteBundle(owner, Bundle{});
    WriteAt<std::uint32_t>(owner, kOwnerModeOffset,
                           alternateMode == NativeMode::Keyboard ? 1u : 0u);
    const bool built = BuildAlternateBranch(owner, alternateMode, highFamily);
    Bundle alternate = CaptureBundle(owner);
    WriteBundle(owner, primary);
    WriteAt<std::uint32_t>(owner, kOwnerModeOffset,
                           primaryMode == NativeMode::Keyboard ? 1u : 0u);

    const Bundle& controllerCheck =
        primaryMode == NativeMode::Controller ? primary : alternate;
    const Bundle& keyboardCheck =
        primaryMode == NativeMode::Keyboard ? primary : alternate;
    if (!built || !ShapeMatches(controllerCheck, keyboardCheck, highFamily) ||
        !CaptureNodeRun(root, primary) || !CaptureNodeRun(root, alternate) ||
        !ParkBundle(alternate)) {
        HideDistinctNodes(alternate, primary);
        return false;
    }

    if (primaryMode == NativeMode::Controller) {
        outController = primary;
        outKeyboard = alternate;
    } else {
        outKeyboard = primary;
        outController = alternate;
    }
    return true;
}

void CopyTransformRange(void* source, void* destination,
                        std::size_t offset, std::size_t bytes) {
    if (!source || !destination) return;
    std::memcpy(static_cast<std::byte*>(destination) + offset,
                static_cast<const std::byte*>(source) + offset, bytes);
    WriteAt(destination, kNodeFlagsOffset,
            ReadAt<std::uint32_t>(destination, kNodeFlagsOffset) |
                kNodeTransformDirty);
}

void SynchronizeDirectTransforms(void* owner, const Bundle& source,
                                 const Bundle& destination) {
    const std::uint32_t state = ReadAt<std::uint32_t>(owner, kOwnerStateOffset);
    if (state == 6u) {
        CopyTransformRange(source.nodes[1], destination.nodes[1], 0x98u, 16u);
    }
    if (state == 2u &&
        (ReadAt<std::uint32_t>(owner, kOwnerCommandMaskOffset) & 0xF0u) != 0u) {
        for (std::size_t i = 5u; i < 9u; ++i) {
            CopyTransformRange(source.nodes[i], destination.nodes[i],
                               0x88u, 16u);
        }
    }
}

bool BundleIsActive(const Bundle& bundle, void* root) {
    if (!root || bundle.count == 0u) return false;
    for (std::size_t i = 0; i < bundle.count; ++i) {
        void* const node = bundle.order[i];
        if (!HasVisibilitySlot(node) ||
            ReadAt<void*>(node, kNodeParentOffset) != root ||
            (i != 0u &&
             ReadAt<void*>(node, kNodePreviousOffset) != bundle.order[i - 1u]) ||
            (i + 1u != bundle.count &&
             ReadAt<void*>(node, kNodeNextOffset) != bundle.order[i + 1u])) {
            return false;
        }
    }
    return true;
}

bool BundleIsParked(const Bundle& bundle) {
    if (bundle.count == 0u) return false;
    for (std::size_t i = 0; i < bundle.count; ++i) {
        void* const node = bundle.order[i];
        if (!HasVisibilitySlot(node) ||
            ReadAt<void*>(node, kNodeParentOffset) ||
            ReadAt<void*>(node, kNodePreviousOffset) ||
            ReadAt<void*>(node, kNodeNextOffset)) {
            return false;
        }
    }
    return true;
}

bool OwnerFieldsMatch(const OwnerRecord& record, const Bundle& bundle) {
    for (std::size_t i = 0; i < bundle.nodes.size(); ++i) {
        if (ReadAt<void*>(record.owner, kBundleFieldOffsets[i]) !=
            bundle.nodes[i]) {
            return false;
        }
    }
    return true;
}

bool OwnerIsTerminal(const OwnerRecord& record) {
    if (ReadAt<std::uint32_t>(record.owner, kOwnerClosePhaseOffset) != 0u) {
        return true;
    }
    return ReadAt<std::uint32_t>(record.owner, kOwnerStateOffset) == 2u &&
        ReadAt<std::uint8_t>(record.owner, kOwnerType2OutcomeOffset) != 0u;
}

bool BundleIsHidden(const Bundle& bundle) {
    if (bundle.count == 0u) return false;
    for (std::size_t i = 0; i < bundle.count; ++i) {
        void* const node = bundle.order[i];
        if (!node || (ReadAt<std::uint32_t>(node, kNodeFlagsOffset) & 0x2u) != 0u) {
            return false;
        }
    }
    return true;
}

bool OwnerCanBeIgnored(const OwnerRecord& record) {
    return OwnerIsTerminal(record) &&
        BundleIsHidden(BundleFor(record, record.activeMode));
}

bool OwnerCanSwitch(const OwnerRecord& record, NativeMode target) {
    if (!record.owner || !record.buildAttempted || !record.switchable) {
        return false;
    }
    void* const root = ReadAt<void*>(record.owner, kOwnerRootOffset);
    const Bundle& active = BundleFor(record, record.activeMode);
    const Bundle& destination = BundleFor(record, target);
    if (!BundleIsActive(active, root) || !BundleIsParked(destination) ||
        !OwnerFieldsMatch(record, active) ||
        ReadAt<std::uint32_t>(record.owner, kOwnerModeOffset) !=
            (record.activeMode == NativeMode::Keyboard ? 1u : 0u)) {
        return false;
    }
    return !OwnerIsTerminal(record);
}

void SwitchOwnerUnlocked(OwnerRecord& record, NativeMode target) {
    Bundle& source = BundleFor(record, record.activeMode);
    Bundle& destination = BundleFor(record, target);
    void* const root = ReadAt<void*>(record.owner, kOwnerRootOffset);
    void* const previous = ReadAt<void*>(source.order[0], kNodePreviousOffset);
    void* const next = ReadAt<void*>(source.order[source.count - 1u],
                                     kNodeNextOffset);
    SynchronizeDirectTransforms(record.owner, source, destination);
    for (std::size_t i = 0; i < source.count; ++i) {
        source.visible[i] =
            (ReadAt<std::uint32_t>(source.order[i], kNodeFlagsOffset) & 0x2u) != 0u;
        CallSetVisible(source.order[i], false);
        Unlink(source.order[i]);
    }
    void* insertAfter = previous;
    for (std::size_t i = 0; i < destination.count; ++i) {
        void* const node = destination.order[i];
        InsertBetween(root, node, insertAfter, next);
        CallSetVisible(node, destination.visible[i]);
        insertAfter = node;
    }
    WriteBundle(record.owner, destination);
    WriteAt<std::uint32_t>(record.owner, kOwnerModeOffset,
                           target == NativeMode::Keyboard ? 1u : 0u);
    record.activeMode = target;
}

int __fastcall PayloadDispatchHook(void* owner, void*, int type,
                                   const void* payload) {
    PayloadDispatchFn original = g_originalPayloadDispatch;
    if (!original) return 0;
    const int result = original(owner, type, payload);

    static const auto buildPoint = hook_profiler::RegisterDynamicPoint(
        "hook.ff13-2.qte-direct-bundle-build");
    hook_profiler::Scope buildTiming(buildPoint);

    NativeMode primaryMode = NativeMode::Unknown;
    AcquireSRWLockExclusive(&g_ownerLock);
    if (OwnerRecord* const record = FindOwnerLocked(owner);
        record && !record->buildAttempted) {
        record->buildAttempted = true;
        primaryMode = record->activeMode;
    }
    ReleaseSRWLockExclusive(&g_ownerLock);

    if (primaryMode == NativeMode::Unknown) return result;

    Bundle controller{};
    Bundle keyboard{};
    if (!BuildAndParkOwnerBundles(owner, primaryMode, controller, keyboard)) {
        return result;
    }

    AcquireSRWLockExclusive(&g_ownerLock);
    if (OwnerRecord* const record = FindOwnerLocked(owner)) {
        record->controller = controller;
        record->keyboard = keyboard;
        record->switchable = true;
    }
    ReleaseSRWLockExclusive(&g_ownerLock);
    return result;
}

template <std::size_t Size>
bool Matches(const ImageView& image, std::uint32_t rva,
             const std::array<std::uint8_t, Size>& prefix) {
    const auto range = image.At(rva, prefix.size());
    return range && std::memcmp(range->data(), prefix.data(), prefix.size()) == 0;
}

} // namespace

bool HasExpectedContract(const ImageView& image) {
    return Matches(image, kPayloadDispatchRva, kPayloadDispatchPrefix) &&
        Matches(image, kBuildHighFamilyRva, kBuildHighFamilyPrefix) &&
        Matches(image, kBuildLowFamilyRva, kBuildLowFamilyPrefix) &&
        Matches(image, kBuildControllerTailRva, kBuildControllerTailPrefix) &&
        Matches(image, kCreateResourceRva, kCreateResourcePrefix) &&
        Matches(image, kAppendChildRva, kAppendChildPrefix) &&
        Matches(image, kRemoveActionRva, kRemoveActionPrefix) &&
        Matches(image, kSetActionFlagsRva, kSetActionFlagsPrefix) &&
        image.At(kProductManagerGlobalRva, sizeof(void*));
}

bool Install(const ImageView& image) {
    if (!HasExpectedContract(image)) return false;

    const auto address = [&image](std::uint32_t rva, std::size_t bytes) {
        const auto range = image.At(rva, bytes);
        return range ? const_cast<std::byte*>(range->data()) : nullptr;
    };
    std::byte* const dispatch = address(kPayloadDispatchRva,
                                        kPayloadDispatchPrefix.size());
    g_buildHighFamily = reinterpret_cast<BuildHighFamilyFn>(
        address(kBuildHighFamilyRva, 1u));
    g_buildLowFamily = reinterpret_cast<BuildLowFamilyFn>(
        address(kBuildLowFamilyRva, 1u));
    g_buildControllerTail = reinterpret_cast<BuildControllerTailFn>(
        address(kBuildControllerTailRva, 1u));
    g_createResource = reinterpret_cast<CreateResourceFn>(
        address(kCreateResourceRva, 1u));
    g_appendChild = reinterpret_cast<AppendChildFn>(
        address(kAppendChildRva, 1u));
    g_removeAction = reinterpret_cast<RemoveActionFn>(
        address(kRemoveActionRva, 1u));
    g_setActionFlags = reinterpret_cast<SetActionFlagsFn>(
        address(kSetActionFlagsRva, 1u));
    g_productManagerGlobal = reinterpret_cast<void* volatile*>(
        address(kProductManagerGlobalRva, sizeof(void*)));

    if (!dispatch || !g_buildHighFamily || !g_buildLowFamily ||
        !g_buildControllerTail || !g_createResource || !g_appendChild ||
        !g_removeAction || !g_setActionFlags || !g_productManagerGlobal) {
        return false;
    }

    if (g_payloadDispatchDetour.Install(
            "ff13-2-qte-direct-visual-bundles", dispatch,
            reinterpret_cast<void*>(&PayloadDispatchHook),
            std::as_bytes(std::span{kPayloadDispatchPrefix}),
            reinterpret_cast<void**>(&g_originalPayloadDispatch))) {
        return true;
    }
    g_originalPayloadDispatch = nullptr;
    return false;
}

bool Revert() {
    return g_payloadDispatchDetour.RevertAndClear(g_originalPayloadDispatch);
}

void RegisterOwner(void* owner, NativeMode mode) {
    if (!owner || mode == NativeMode::Unknown) return;
    AcquireSRWLockExclusive(&g_ownerLock);
    OwnerRecord* const record = ReserveOwnerLocked(owner);
    if (record) record->activeMode = mode;
    ReleaseSRWLockExclusive(&g_ownerLock);
    if (record) {
        g_ownerRegistryFullLogged.store(false, std::memory_order_release);
    } else if (!g_ownerRegistryFullLogged.exchange(
                   true, std::memory_order_acq_rel)) {
        LogWarning("XIII-2 QTE owner registry is full: live switching will remain frozen");
    }
}

void UnregisterOwner(void* owner) {
    OwnerRecord removed{};
    AcquireSRWLockExclusive(&g_ownerLock);
    if (OwnerRecord* const record = FindOwnerLocked(owner)) {
        removed = *record;
        *record = {};
    }
    ReleaseSRWLockExclusive(&g_ownerLock);

    if (!removed.owner || !removed.switchable) return;
    void* const root = ReadAt<void*>(removed.owner, kOwnerRootOffset);
    const Bundle& inactive = BundleFor(
        removed, removed.activeMode == NativeMode::Keyboard
            ? NativeMode::Controller : NativeMode::Keyboard);
    if (root && BundleIsParked(inactive)) {
        for (std::size_t i = 0; i < inactive.count; ++i) {
            CallSetVisible(inactive.order[i], false);
            AppendTo(root, inactive.order[i]);
        }
    }
}

SwitchResult SwitchAll(NativeMode mode) {
    if (mode == NativeMode::Unknown) return SwitchResult::Deferred;

    std::array<OwnerRecord, kMaximumOwners> toSwitch{};
    std::size_t switchCount = 0u;
    std::size_t owners = 0u;
    bool needsSwitch = false;
    bool unsupported = false;
    bool deferred = false;

    AcquireSRWLockExclusive(&g_ownerLock);
    for (const auto& record : g_owners) {
        if (!record.owner) continue;
        ++owners;
        if (record.activeMode == mode) continue;
        needsSwitch = true;
        if (!record.buildAttempted || !record.switchable) {
            unsupported = true;
            continue;
        }
        if (OwnerCanBeIgnored(record)) continue;
        if (!OwnerCanSwitch(record, mode)) {
            deferred = true;
            continue;
        }
        toSwitch[switchCount++] = record;
    }
    ReleaseSRWLockExclusive(&g_ownerLock);

    if (!owners) return SwitchResult::NoOwners;
    if (!needsSwitch) return SwitchResult::Unchanged;
    if (unsupported || deferred) {
        return unsupported ? SwitchResult::Unsupported : SwitchResult::Deferred;
    }

    static const auto switchPoint = hook_profiler::RegisterDynamicPoint(
        "hook.ff13-2.qte-live-bundle-switch");
    hook_profiler::Scope switchTiming(switchPoint);

    for (std::size_t i = 0; i < switchCount; ++i) {
        SwitchOwnerUnlocked(toSwitch[i], mode);
    }

    AcquireSRWLockExclusive(&g_ownerLock);
    for (std::size_t i = 0; i < switchCount; ++i) {
        if (OwnerRecord* const record = FindOwnerLocked(toSwitch[i].owner)) {
            record->activeMode = toSwitch[i].activeMode;
            record->controller.visible = toSwitch[i].controller.visible;
            record->keyboard.visible = toSwitch[i].keyboard.visible;
        }
    }
    ReleaseSRWLockExclusive(&g_ownerLock);

    return SwitchResult::Switched;
}

} // namespace novafix::game::xiii2_qte_visuals
