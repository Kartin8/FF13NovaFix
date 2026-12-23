#include "game/titles/lightning_returns/naming/chocobo_name.h"

#include "diagnostics/hook_profiler.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/titles/lightning_returns/ui/text_editor/editor.h"
#include "patch/detour32.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::lr_chocobo_rename {
namespace {

// Restore the missing interaction row/branch in memory. PC retains
// ChocoboRenameMenu, save storage, and live field-name refresh.
constexpr uint32_t kShowChoiceWindowVmRva = 0x005DA4C0u;
constexpr uint32_t kGetSelectedItemVmRva = 0x005DAD20u;
constexpr uint32_t kIsWindowClosedVmRva = 0x005DB940u;
constexpr uint32_t kOpenChocoboRenameRva = 0x00398CD0u;
constexpr uint32_t kGetChocoboRenameResultRva = 0x00398D00u;
constexpr uint32_t kSetUpGameNameRva = 0x0018EA00u;

constexpr BYTE kShowChoiceWindowVmPrefix[6] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x48};
constexpr BYTE kGetSelectedItemVmPrefix[6] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x14};
constexpr BYTE kIsWindowClosedVmPrefix[6] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x14};
constexpr BYTE kOpenChocoboRenameStablePrefix[2] = {0x6A, 0x01};
constexpr BYTE kGetChocoboRenameResultStablePrefix[3] = {0x56, 0x33, 0xF6};
constexpr BYTE kSetUpGameNamePrefix[6] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x48};

constexpr unsigned kVmArrayLengthShift = 18u;
constexpr uint32_t kVmArrayTypeMask = (1u << kVmArrayLengthShift) - 1u;
constexpr ULONGLONG kChoiceLifetimeMs = 300000u;

constexpr char kChoiceWindowName[] = "$tw020qad030b8c";
constexpr char kRenameChoice[] = "$tw020qad330b8c";

struct VmCell {
    uint32_t tag;
    uint32_t value;
};
static_assert(sizeof(VmCell) == 8u);

struct VmContext {
    BYTE pad_00[48];
    uint32_t resumeState; // +48
    BYTE pad_34[2340];
    VmCell* stack;        // +2392
};
static_assert(offsetof(VmContext, resumeState) == 48u);
static_assert(offsetof(VmContext, stack) == 2392u);

struct InlineGameString {
    char value[16];
};
static_assert(sizeof(InlineGameString) == 16u);

enum RenameSession : LONG {
    kSessionIdle = 0,
    kSessionWaitingForChoiceClose = 1,
    kSessionNativeMenuOpen = 2,
};

using VmHandlerFn = int (__cdecl*)(VmContext*);
using OpenChocoboRenameFn = void (__cdecl*)();
using GetChocoboRenameResultFn = int (__cdecl*)();
using SetUpGameNameFn = int (__cdecl*)(InlineGameString);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_showChoiceWindowDetour;
patch::Detour32 g_getSelectedItemDetour;
patch::Detour32 g_isWindowClosedDetour;
VmHandlerFn g_originalShowChoiceWindow = nullptr;
VmHandlerFn g_originalGetSelectedItem = nullptr;
VmHandlerFn g_originalIsWindowClosed = nullptr;
OpenChocoboRenameFn g_openChocoboRename = nullptr;
GetChocoboRenameResultFn g_getChocoboRenameResult = nullptr;
SetUpGameNameFn g_setUpGameName = nullptr;

volatile LONG g_choiceActive = 0;
int g_renameChoiceIndex = -1;
int g_originalCancelIndex = -1;
int g_injectedCancelIndex = -1;
int g_choiceWindowHandle = -1;
volatile LONGLONG g_choiceDeadline = 0;
volatile LONG g_session = kSessionIdle;
VmContext* g_waitingVm = nullptr;

template <size_t Size>
bool MatchesAt(const ImageView& image, uint32_t rva,
               const BYTE (&expected)[Size]) {
    const auto bytes = image.At(rva, Size);
    return bytes && memcmp(bytes->data(), expected, Size) == 0;
}

const char* CellText(const VmCell& cell) {
    return reinterpret_cast<const char*>(static_cast<uintptr_t>(cell.value));
}

const char* const* CellTextArray(const VmCell& cell) {
    return reinterpret_cast<const char* const*>(
        static_cast<uintptr_t>(cell.value));
}

bool IsChocoboChoiceWindow(const VmCell& cell) {
    const char* const text = CellText(cell);
    return text && strcmp(text, kChoiceWindowName) == 0;
}

InlineGameString InlineName(const char* name) {
    InlineGameString result = {};
    for (size_t i = 0u; i < sizeof(result.value) - 1u && name[i]; ++i) {
        result.value[i] = name[i];
    }
    return result;
}

void RefreshFieldNames() {
    g_setUpGameName(InlineName("en_npc_1283"));
    g_setUpGameName(InlineName("en_npc_1998"));
    g_setUpGameName(InlineName("en_npc_1999"));
}

int __cdecl ShowChoiceWindowHook(VmContext* vm) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        timing, "hook.lr.chocobo-choice-create-total");
    if (!vm || vm->resumeState != 0u || !vm->stack ||
        !IsChocoboChoiceWindow(vm->stack[10]) ||
        InterlockedCompareExchange(&g_session, 0, 0) != kSessionIdle) {
        return g_originalShowChoiceWindow(vm);
    }

    VmCell* const stack = vm->stack;
    const int count = static_cast<int>(stack[1].value);
    const int cancelIndex = static_cast<int>(stack[2].value);
    const int encodedCount =
        static_cast<int>(stack[6].tag >> kVmArrayLengthShift);
    const char* const* const items = CellTextArray(stack[6]);
    if (!items || (count != 2 && count != 3) ||
        count != encodedCount || cancelIndex != count - 1) {
        return g_originalShowChoiceWindow(vm);
    }

    const char* restoredItems[4] = {};
    const int renameIndex = count - 1;
    for (int i = 0; i < renameIndex; ++i) {
        restoredItems[i] = items[i];
    }
    restoredItems[renameIndex] = kRenameChoice;
    restoredItems[renameIndex + 1] = items[count - 1];
    const int restoredCount = count + 1;

    const VmCell savedCount = stack[1];
    const VmCell savedCancel = stack[2];
    const VmCell savedArray = stack[6];
    stack[1].value = static_cast<uint32_t>(restoredCount);
    stack[2].value = static_cast<uint32_t>(restoredCount - 1);
    stack[6].tag = (stack[6].tag & kVmArrayTypeMask) |
                   (static_cast<uint32_t>(restoredCount) <<
                    kVmArrayLengthShift);
    stack[6].value =
        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(restoredItems));

    int result = 0;
    {
        NOVAFIX_PROFILE_NAMED_SCOPE(
            originalTiming, "hook.lr.chocobo-choice-create-original");
        result = g_originalShowChoiceWindow(vm);
    }

    stack[1] = savedCount;
    stack[2] = savedCancel;
    stack[6] = savedArray;

    g_renameChoiceIndex = renameIndex;
    g_originalCancelIndex = cancelIndex;
    g_injectedCancelIndex = restoredCount - 1;
    g_choiceWindowHandle = vm->stack ? static_cast<int>(vm->stack[0].value) : -1;
    InterlockedExchange64(
        &g_choiceDeadline,
        static_cast<LONGLONG>(GetTickCount64() + kChoiceLifetimeMs));
    InterlockedExchange(&g_choiceActive, 1);
    return result;
}

int __cdecl GetSelectedItemHook(VmContext* vm) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        timing, "hook.lr.chocobo-choice-result-total");
    const bool chocoboChoice = vm && vm->stack &&
        InterlockedCompareExchange(&g_choiceActive, 0, 0) != 0 &&
        IsChocoboChoiceWindow(vm->stack[0]);

    int result = 0;
    {
        NOVAFIX_PROFILE_NAMED_SCOPE(
            originalTiming, "hook.lr.chocobo-choice-result-original");
        result = g_originalGetSelectedItem(vm);
    }
    if (!chocoboChoice) return result;

    InterlockedExchange(&g_choiceActive, 0);
    if (!vm->stack) return result;

    const int selected = static_cast<int>(vm->stack[0].value);
    int mapped = selected;
    if (selected == g_renameChoiceIndex) {
        mapped = g_originalCancelIndex;
        InterlockedExchange(&g_session, kSessionWaitingForChoiceClose);
    } else if (selected == g_injectedCancelIndex) {
        mapped = g_originalCancelIndex;
    }
    vm->stack[0].value = static_cast<uint32_t>(mapped);
    return mapped;
}

int __cdecl IsWindowClosedHook(VmContext* vm) {
    const int handle = (vm && vm->stack)
        ? static_cast<int>(vm->stack[1].value) : -1;
    const bool byName = vm && vm->stack && vm->stack[2].value != 0u;
    const int result = g_originalIsWindowClosed(vm);

    const LONG session = InterlockedCompareExchange(&g_session, 0, 0);
    if (session == kSessionWaitingForChoiceClose) {
        if (byName || handle != g_choiceWindowHandle || result == 0) {
            return result;
        }
        if (lr_text_editor::IsOpen()) {
            InterlockedExchange(&g_session, kSessionIdle);
            return result;
        }

        g_openChocoboRename();
        if (!lr_text_editor::IsOpen() || g_getChocoboRenameResult() >= 0) {
            InterlockedExchange(&g_session, kSessionIdle);
            return result;
        }
        g_waitingVm = vm;
        InterlockedExchange(&g_session, kSessionNativeMenuOpen);
        if (vm->stack) vm->stack[0].value = 0u;
        return 0;
    }

    if (session != kSessionNativeMenuOpen || vm != g_waitingVm) {
        return result;
    }

    const int renameResult = g_getChocoboRenameResult();
    if (renameResult < 0) {
        if (vm->stack) vm->stack[0].value = 0u;
        return 0;
    }

    if (renameResult > 0) RefreshFieldNames();
    g_waitingVm = nullptr;
    InterlockedExchange(&g_session, kSessionIdle);
    if (vm->stack) vm->stack[0].value = 1u;
    return 1;
}

BOOL CALLBACK InitializeFeature(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::ChocoboRename) ||
        !lr_text_editor::Initialize()) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    if (!MatchesAt(*image, kShowChoiceWindowVmRva, kShowChoiceWindowVmPrefix) ||
        !MatchesAt(*image, kGetSelectedItemVmRva, kGetSelectedItemVmPrefix) ||
        !MatchesAt(*image, kIsWindowClosedVmRva, kIsWindowClosedVmPrefix) ||
        !MatchesAt(*image, kOpenChocoboRenameRva + 6u,
                   kOpenChocoboRenameStablePrefix) ||
        !MatchesAt(*image, kGetChocoboRenameResultRva + 6u,
                   kGetChocoboRenameResultStablePrefix) ||
        !MatchesAt(*image, kSetUpGameNameRva, kSetUpGameNamePrefix)) {
        return TRUE;
    }

    const auto showChoice = image->At(
        kShowChoiceWindowVmRva, sizeof(kShowChoiceWindowVmPrefix));
    const auto getSelected = image->At(
        kGetSelectedItemVmRva, sizeof(kGetSelectedItemVmPrefix));
    const auto isWindowClosed = image->At(
        kIsWindowClosedVmRva, sizeof(kIsWindowClosedVmPrefix));
    const auto openRename = image->At(kOpenChocoboRenameRva, 1u);
    const auto getRenameResult = image->At(kGetChocoboRenameResultRva, 1u);
    const auto setUpName = image->At(kSetUpGameNameRva, 1u);
    if (!showChoice || !getSelected || !isWindowClosed ||
        !openRename || !getRenameResult || !setUpName) {
        return TRUE;
    }

    g_openChocoboRename = reinterpret_cast<OpenChocoboRenameFn>(
        const_cast<std::byte*>(openRename->data()));
    g_getChocoboRenameResult = reinterpret_cast<GetChocoboRenameResultFn>(
        const_cast<std::byte*>(getRenameResult->data()));
    g_setUpGameName = reinterpret_cast<SetUpGameNameFn>(
        const_cast<std::byte*>(setUpName->data()));

    if (!g_showChoiceWindowDetour.Install(
            "lr-chocobo-choice-create",
            const_cast<std::byte*>(showChoice->data()),
            reinterpret_cast<void*>(&ShowChoiceWindowHook),
            {reinterpret_cast<const std::byte*>(kShowChoiceWindowVmPrefix),
             sizeof(kShowChoiceWindowVmPrefix)},
            reinterpret_cast<void**>(&g_originalShowChoiceWindow)) ||
        !g_getSelectedItemDetour.Install(
            "lr-chocobo-choice-result",
            const_cast<std::byte*>(getSelected->data()),
            reinterpret_cast<void*>(&GetSelectedItemHook),
            {reinterpret_cast<const std::byte*>(kGetSelectedItemVmPrefix),
             sizeof(kGetSelectedItemVmPrefix)},
            reinterpret_cast<void**>(&g_originalGetSelectedItem)) ||
        !g_isWindowClosedDetour.Install(
            "lr-chocobo-conversation-wait",
            const_cast<std::byte*>(isWindowClosed->data()),
            reinterpret_cast<void*>(&IsWindowClosedHook),
            {reinterpret_cast<const std::byte*>(kIsWindowClosedVmPrefix),
             sizeof(kIsWindowClosedVmPrefix)},
            reinterpret_cast<void**>(&g_originalIsWindowClosed))) {
        g_isWindowClosedDetour.RevertAndClear(g_originalIsWindowClosed);
        g_getSelectedItemDetour.RevertAndClear(g_originalGetSelectedItem);
        g_showChoiceWindowDetour.RevertAndClear(g_originalShowChoiceWindow);
        g_openChocoboRename = nullptr;
        g_getChocoboRenameResult = nullptr;
        g_setUpGameName = nullptr;
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(
        &g_initializeOnce, &InitializeFeature, nullptr, nullptr);
    return g_isWindowClosedDetour.IsInstalled();
}

void Pump() {
    if (InterlockedCompareExchange(&g_choiceActive, 0, 0) != 0 &&
        InterlockedCompareExchange(&g_session, 0, 0) == kSessionIdle) {
        const ULONGLONG deadline = static_cast<ULONGLONG>(
            InterlockedCompareExchange64(&g_choiceDeadline, 0, 0));
        if (GetTickCount64() >= deadline) {
            InterlockedExchange(&g_choiceActive, 0);
        }
    }
}

} // namespace novafix::game::lr_chocobo_rename
