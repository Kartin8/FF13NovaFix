#include "game/titles/lightning_returns/naming/map_marker_name.h"

#include "diagnostics/hook_profiler.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/titles/lightning_returns/ui/text_editor/editor.h"
#include "patch/detour32.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::lr_map_marker_rename {
namespace {

// GuiMainWholeMapMenu::Update (+0xB8) and ~GuiMainWholeMapMenu already poll,
// commit (SetMarkerName + RefreshMapProduct), lock stick pan/zoom, hide bottom
// guides, and free an active Osk*. Restore only the missing command-list row.
constexpr uint32_t kCreateSelectionWindowRva = 0x003A55E0u;
constexpr uint32_t kMarkerCommandListCallRva = 0x0043B81Eu;
constexpr uint32_t kMarkerCommandListenerRva = 0x0043DA30u;
constexpr uint32_t kResolveSelectionInputRva = 0x0043B130u;
constexpr uint32_t kOpenIconSelectionRva = 0x0043C3D0u;
constexpr uint32_t kOpenMarkerActionRva = 0x0043D990u;
constexpr uint32_t kDeleteMarkerRva = 0x0043B6F0u;
constexpr uint32_t kSetCommandHelpRva = 0x0043EA30u;
constexpr uint32_t kMarkerRecordByIndexRva = 0x000376C0u;
constexpr uint32_t kCloseGuiProductRva = 0x003AE780u;
constexpr uint32_t kGameMallocRva = 0x0035DBC0u;
constexpr uint32_t kGameFreeRva = 0x0035DC40u;
constexpr uint32_t kOskCtorRva = 0x00352760u;
constexpr uint32_t kOskOpenRva = 0x00352820u;
constexpr uint32_t kOskDtorRva = 0x00352990u;
constexpr uint32_t kMarkerStorageSlotRva = 0x01F509A8u;
constexpr uint32_t kGuiManagerSlotRva = 0x04CF19F4u;

constexpr BYTE kCreateSelectionWindowPrefix[8] = {
    0x55, 0x8B, 0xEC, 0x6A, 0xFF, 0x68, 0x8B, 0x44};
constexpr BYTE kMarkerCommandListenerPrefix[12] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C,
    0x53, 0x56, 0x8B, 0x75, 0x0C, 0x57};
constexpr BYTE kResolveSelectionInputPrefix[12] = {
    0x8B, 0x01, 0x8B, 0x50, 0x04, 0x56,
    0xFF, 0xD2, 0x8B, 0xF0, 0x85, 0xF6};
constexpr BYTE kOpenIconSelectionPrefix[8] = {
    0x55, 0x8B, 0xEC, 0x6A, 0xFF, 0x68, 0x2E, 0x1B};
constexpr BYTE kOpenMarkerActionPrefix[12] = {
    0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1,
    0x8B, 0x8E, 0x90, 0x00, 0x00, 0x00};
constexpr BYTE kDeleteMarkerPrefix[10] = {
    0x56, 0x8B, 0xF1, 0x8B, 0x8E, 0x90, 0x00, 0x00, 0x00, 0x85};
constexpr BYTE kMarkerRecordByIndexPrefix[10] = {
    0x55, 0x8B, 0xEC, 0x56, 0x8B, 0x75, 0x08, 0x69, 0xF6, 0xF0};
constexpr BYTE kMarkerCommandListCall[5] = {
    0xE8, 0xBD, 0x9D, 0xF6, 0xFF};

constexpr size_t kNativeOskSize = 0x14u;
constexpr int kMaximumMarkerNameCharacters = 20;
constexpr char kRenameCommandLabel[] = "Rename marker";

struct GuiProductHeader {
    BYTE pad_00[68];
    int handle; // +68
};
static_assert(offsetof(GuiProductHeader, handle) == 68u);

struct SelectionProduct {
    BYTE pad_00[144];
    int selectedIndex; // +144
};
static_assert(offsetof(SelectionProduct, selectedIndex) == 144u);

struct MapProduct {
    BYTE pad_00[384];
    int group; // +384
};
static_assert(offsetof(MapProduct, group) == 384u);

struct MarkerRecord {
    BYTE pad_00[160];
    int active;    // +160
    BYTE pad_A4[8];
    char name[64]; // +172
};
static_assert(offsetof(MarkerRecord, active) == 160u);
static_assert(offsetof(MarkerRecord, name) == 172u);

struct GuiMainWholeMapMenu {
    BYTE pad_00[144];
    MapProduct* mapProduct;          // +144 (0x90)
    BYTE pad_94[4];
    int selectedMarker;              // +152 (0x98)
    BYTE pad_9C[24];
    GuiProductHeader* commandWindow; // +180 (0xB4)
    void* osk;                       // +184 (0xB8)
};
static_assert(offsetof(GuiMainWholeMapMenu, mapProduct) == 144u);
static_assert(offsetof(GuiMainWholeMapMenu, selectedMarker) == 152u);
static_assert(offsetof(GuiMainWholeMapMenu, commandWindow) == 180u);
static_assert(offsetof(GuiMainWholeMapMenu, osk) == 184u);

struct MarkerCommandListener {
    void* vtable;
    GuiMainWholeMapMenu* menu; // +4
};
static_assert(offsetof(MarkerCommandListener, menu) == 4u);

using CreateSelectionWindowFn = int (__thiscall*)(
    void*, int, int, const char*, const char* const*, int, int, int, int,
    int, int, int, int, int);
using MarkerCommandListenerFn = void (__thiscall*)(
    MarkerCommandListener*, void*, void*);
using ResolveSelectionInputFn = int (__cdecl*)();
using OpenIconSelectionFn = void (__thiscall*)(GuiMainWholeMapMenu*, int);
using OpenMarkerActionFn = void (__thiscall*)(GuiMainWholeMapMenu*, int);
using DeleteMarkerFn = void (__thiscall*)(GuiMainWholeMapMenu*);
using SetCommandHelpFn = void (__thiscall*)(SelectionProduct*, const char*);
using MarkerRecordByIndexFn = MarkerRecord* (__thiscall*)(void*, int);
using CloseGuiProductFn = void (__thiscall*)(void*, int, int);
using ProductObjectFn = SelectionProduct* (__thiscall*)(void*);
using GameMallocFn = void* (__cdecl*)(size_t);
using GameFreeFn = void (__cdecl*)(void*);
using OskCtorFn = void* (__thiscall*)(void*, const char*, int);
using OskOpenFn = int (__thiscall*)(void*, const char*);
using OskDtorFn = void (__thiscall*)(void*);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_markerCommandListenerDetour;
CreateSelectionWindowFn g_originalCreateSelectionWindow = nullptr;
MarkerCommandListenerFn g_originalMarkerCommandListener = nullptr;
ResolveSelectionInputFn g_resolveSelectionInput = nullptr;
OpenIconSelectionFn g_openIconSelection = nullptr;
OpenMarkerActionFn g_openMarkerAction = nullptr;
DeleteMarkerFn g_deleteMarker = nullptr;
SetCommandHelpFn g_setCommandHelp = nullptr;
MarkerRecordByIndexFn g_markerRecordByIndex = nullptr;
CloseGuiProductFn g_closeGuiProduct = nullptr;
GameMallocFn g_gameMalloc = nullptr;
GameFreeFn g_gameFree = nullptr;
OskCtorFn g_oskCtor = nullptr;
OskOpenFn g_oskOpen = nullptr;
OskDtorFn g_oskDtor = nullptr;
void** g_markerStorageSlot = nullptr;
void** g_guiManagerSlot = nullptr;

template <size_t Size>
bool MatchesAt(const ImageView& image, uint32_t rva,
               const BYTE (&expected)[Size]) {
    const auto bytes = image.At(rva, Size);
    return bytes && memcmp(bytes->data(), expected, Size) == 0;
}

SelectionProduct* SelectionObject(void* selectionEvent) {
    if (!selectionEvent) return nullptr;
    void** const vtable = *static_cast<void***>(selectionEvent);
    if (!vtable || !vtable[1]) return nullptr;
    return reinterpret_cast<ProductObjectFn>(vtable[1])(selectionEvent);
}

int ResolveSelectionInput(void* selectionEvent, void* input) {
    int result = -1;
    ResolveSelectionInputFn function = g_resolveSelectionInput;
    __asm {
        push edi
        mov ecx, selectionEvent
        mov edi, input
        call dword ptr [function]
        mov result, eax
        pop edi
    }
    return result;
}

void CloseCommandWindow(GuiMainWholeMapMenu* menu) {
    GuiProductHeader* const window = menu->commandWindow;
    void* const manager = g_guiManagerSlot ? *g_guiManagerSlot : nullptr;
    if (!window || !manager) return;
    // Leave +0xB4 non-null so GuiMainWholeMapMenu::Update's state-3 teardown
    // restores cursor/selection cleanly on the next tick.
    g_closeGuiProduct(manager, window->handle, 0);
}

void BeginRename(GuiMainWholeMapMenu* menu) {
    if (!menu || menu->osk || lr_text_editor::IsOpen()) return;
    MapProduct* const map = menu->mapProduct;
    void* const storage =
        g_markerStorageSlot ? *g_markerStorageSlot : nullptr;
    if (!map || !storage) return;
    if (menu->selectedMarker < 0 || menu->selectedMarker >= 10 ||
        map->group < 0 || map->group >= 32) {
        return;
    }

    MarkerRecord* const record = g_markerRecordByIndex(
        storage, map->group * 10 + menu->selectedMarker);
    if (!record || record->active == -1) return;

    char currentName[64] = {};
    for (size_t i = 0u; i < sizeof(currentName) - 1u && record->name[i]; ++i) {
        currentName[i] = record->name[i];
    }

    void* const raw = g_gameMalloc(kNativeOskSize);
    if (!raw) return;
    void* const osk = g_oskCtor(raw, "", kMaximumMarkerNameCharacters);
    if (!osk || !g_oskOpen(osk, currentName)) {
        if (osk) g_oskDtor(osk);
        g_gameFree(raw);
        return;
    }

    menu->osk = osk;
    CloseCommandWindow(menu);
}

int __fastcall CreateSelectionWindowHook(
    void* manager, void*, int a2, int a3, const char* title,
    const char* const* items, int count, int a7, int a8, int a9,
    int a10, int a11, int a12, int a13, int a14) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        timing, "hook.lr.map-marker-command-list-total");
    if (items && count == 3) {
        const char* const restoredItems[4] = {
            kRenameCommandLabel, items[0], items[1], items[2],
        };
        return g_originalCreateSelectionWindow(
            manager, a2, a3, title, restoredItems, 4,
            a7, a8, a9, a10, a11, a12, a13, a14);
    }
    return g_originalCreateSelectionWindow(
        manager, a2, a3, title, items, count,
        a7, a8, a9, a10, a11, a12, a13, a14);
}

void UpdateCommandHelp(void* selectionEvent) {
    SelectionProduct* const selection = SelectionObject(selectionEvent);
    if (!selection) return;
    constexpr const char* kHelpKeys[4] = {
        "$m_res_fl_wmh06", "$m_res_fl_wmh06",
        "$m_res_fl_wmh07", "$m_res_fl_wmh08",
    };
    const int index = selection->selectedIndex;
    if (index >= 0 && index < 4) {
        g_setCommandHelp(selection, kHelpKeys[index]);
    }
}

void __fastcall MarkerCommandListenerHook(
    MarkerCommandListener* listener, void*, void* input,
    void* selectionEvent) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        timing, "hook.lr.map-marker-command-listener-total");
    if (!listener || !listener->menu || !input || !selectionEvent) {
        g_originalMarkerCommandListener(listener, input, selectionEvent);
        return;
    }

    const int action = ResolveSelectionInput(selectionEvent, input);
    if (action == -1) {
        UpdateCommandHelp(selectionEvent);
        return;
    }
    switch (action) {
    case 0:
        BeginRename(listener->menu);
        return;
    case 1:
        g_openIconSelection(listener->menu, 1);
        return;
    case 2:
        g_openMarkerAction(listener->menu, 1);
        return;
    case 3:
        g_deleteMarker(listener->menu);
        return;
    default:
        return;
    }
}

BOOL CALLBACK InitializeFeature(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::MapMarkerRename) ||
        !lr_text_editor::Initialize()) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    if (!MatchesAt(*image, kCreateSelectionWindowRva,
                   kCreateSelectionWindowPrefix) ||
        !MatchesAt(*image, kMarkerCommandListenerRva,
                   kMarkerCommandListenerPrefix) ||
        !MatchesAt(*image, kResolveSelectionInputRva,
                   kResolveSelectionInputPrefix) ||
        !MatchesAt(*image, kOpenIconSelectionRva, kOpenIconSelectionPrefix) ||
        !MatchesAt(*image, kOpenMarkerActionRva, kOpenMarkerActionPrefix) ||
        !MatchesAt(*image, kDeleteMarkerRva, kDeleteMarkerPrefix) ||
        !MatchesAt(*image, kMarkerRecordByIndexRva,
                   kMarkerRecordByIndexPrefix) ||
        !MatchesAt(*image, kMarkerCommandListCallRva,
                   kMarkerCommandListCall)) {
        return TRUE;
    }

    const auto createSelection = image->At(kCreateSelectionWindowRva, 1u);
    const auto commandListener = image->At(
        kMarkerCommandListenerRva, sizeof(kMarkerCommandListenerPrefix));
    const auto resolveInput = image->At(kResolveSelectionInputRva, 1u);
    const auto openIcons = image->At(kOpenIconSelectionRva, 1u);
    const auto openAction = image->At(kOpenMarkerActionRva, 1u);
    const auto deleteMarker = image->At(kDeleteMarkerRva, 1u);
    const auto setHelp = image->At(kSetCommandHelpRva, 1u);
    const auto recordByIndex = image->At(kMarkerRecordByIndexRva, 1u);
    const auto closeProduct = image->At(kCloseGuiProductRva, 1u);
    const auto gameMalloc = image->At(kGameMallocRva, 1u);
    const auto gameFree = image->At(kGameFreeRva, 1u);
    const auto oskCtor = image->At(kOskCtorRva, 1u);
    const auto oskOpen = image->At(kOskOpenRva, 1u);
    const auto oskDtor = image->At(kOskDtorRva, 1u);
    const auto listCall = image->At(
        kMarkerCommandListCallRva, sizeof(kMarkerCommandListCall));
    const auto markerStorageSlot = image->Address32(
        kMarkerStorageSlotRva, sizeof(void*));
    const auto guiManagerSlot = image->Address32(
        kGuiManagerSlotRva, sizeof(void*));
    if (!createSelection || !commandListener || !resolveInput ||
        !openIcons || !openAction || !deleteMarker || !setHelp ||
        !recordByIndex || !closeProduct || !gameMalloc || !gameFree ||
        !oskCtor || !oskOpen || !oskDtor || !listCall ||
        !markerStorageSlot || !guiManagerSlot) {
        return TRUE;
    }

    g_originalCreateSelectionWindow =
        reinterpret_cast<CreateSelectionWindowFn>(
            const_cast<std::byte*>(createSelection->data()));
    g_resolveSelectionInput = reinterpret_cast<ResolveSelectionInputFn>(
        const_cast<std::byte*>(resolveInput->data()));
    g_openIconSelection = reinterpret_cast<OpenIconSelectionFn>(
        const_cast<std::byte*>(openIcons->data()));
    g_openMarkerAction = reinterpret_cast<OpenMarkerActionFn>(
        const_cast<std::byte*>(openAction->data()));
    g_deleteMarker = reinterpret_cast<DeleteMarkerFn>(
        const_cast<std::byte*>(deleteMarker->data()));
    g_setCommandHelp = reinterpret_cast<SetCommandHelpFn>(
        const_cast<std::byte*>(setHelp->data()));
    g_markerRecordByIndex = reinterpret_cast<MarkerRecordByIndexFn>(
        const_cast<std::byte*>(recordByIndex->data()));
    g_closeGuiProduct = reinterpret_cast<CloseGuiProductFn>(
        const_cast<std::byte*>(closeProduct->data()));
    g_gameMalloc = reinterpret_cast<GameMallocFn>(
        const_cast<std::byte*>(gameMalloc->data()));
    g_gameFree = reinterpret_cast<GameFreeFn>(
        const_cast<std::byte*>(gameFree->data()));
    g_oskCtor = reinterpret_cast<OskCtorFn>(
        const_cast<std::byte*>(oskCtor->data()));
    g_oskOpen = reinterpret_cast<OskOpenFn>(
        const_cast<std::byte*>(oskOpen->data()));
    g_oskDtor = reinterpret_cast<OskDtorFn>(
        const_cast<std::byte*>(oskDtor->data()));
    g_markerStorageSlot = reinterpret_cast<void**>(*markerStorageSlot);
    g_guiManagerSlot = reinterpret_cast<void**>(*guiManagerSlot);

    std::byte* const callAddress = const_cast<std::byte*>(listCall->data());
    const auto replacementCall = patch::EncodeRelativeCall32(
        reinterpret_cast<uintptr_t>(callAddress),
        reinterpret_cast<uintptr_t>(&CreateSelectionWindowHook));
    patch::Transaction callPatch(
        "lr-map-marker-command-list-call",
        {callAddress, sizeof(kMarkerCommandListCall)},
        patch::registry::Kind::Detour);
    const bool callInstalled = replacementCall &&
        callPatch.Add(
            0u,
            {reinterpret_cast<const std::byte*>(kMarkerCommandListCall),
             sizeof(kMarkerCommandListCall)},
            *replacementCall) &&
        callPatch.Apply() == patch::ApplyStatus::Applied;
    if (!callInstalled ||
        !g_markerCommandListenerDetour.Install(
            "lr-map-marker-command-listener",
            const_cast<std::byte*>(commandListener->data()),
            reinterpret_cast<void*>(&MarkerCommandListenerHook),
            {reinterpret_cast<const std::byte*>(kMarkerCommandListenerPrefix),
             sizeof(kMarkerCommandListenerPrefix)},
            reinterpret_cast<void**>(&g_originalMarkerCommandListener))) {
        if (callInstalled) callPatch.Revert();
        g_originalCreateSelectionWindow = nullptr;
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(
        &g_initializeOnce, &InitializeFeature, nullptr, nullptr);
    return g_markerCommandListenerDetour.IsInstalled();
}

} // namespace novafix::game::lr_map_marker_rename
