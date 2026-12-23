#include "game/titles/lightning_returns/naming/schemata_name.h"

#include "diagnostics/hook_profiler.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/titles/lightning_returns/ui/text_editor/editor.h"
#include "patch/detour32.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::lr_schemata_rename {
namespace {

// StyleMenu retains native confirmation (state 5 -> case 5 -> Osk) and update
// (state 11 -> SetStyleName + RefreshStyleMenu). Only navigation into state 5
// was bypassed on PC.
constexpr uint32_t kStyleMenuNavigateRva = 0x00470C00u;
constexpr uint32_t kSetListSelectionRva = 0x00492700u;
constexpr uint32_t kRefreshItemSelectionRva = 0x0046FC70u;
constexpr uint32_t kPlayGuiSoundRva = 0x003A6D50u;
constexpr uint32_t kGuiManagerSlotRva = 0x04CF19F4u;

constexpr BYTE kStyleMenuNavigatePrefix[14] = {
    0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1, 0x8B,
    0x8E, 0x60, 0x02, 0x00, 0x00, 0x85, 0xC9};
constexpr BYTE kSetListSelectionPrefix[10] = {
    0x55, 0x8B, 0xEC, 0x83, 0xB9, 0x5C, 0x04, 0x00, 0x00, 0x02};
constexpr BYTE kRefreshItemSelectionPrefix[6] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x14};
constexpr BYTE kPlayGuiSoundPrefix[6] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x2C};

constexpr int kNameFieldState = 5;
constexpr int kSchemaEditorState = 7;
constexpr int kFirstEquipmentSlot = 0;
constexpr int kLastEquipmentSlot = 9;
constexpr int kNoEquipmentSelection = 10;

struct GuiMainEquipList {
    BYTE pad_00[1384];
    int selection; // +1384
    BYTE pad_56C[108];
    BYTE focused;  // +1496
};
static_assert(offsetof(GuiMainEquipList, selection) == 1384u);
static_assert(offsetof(GuiMainEquipList, focused) == 1496u);

struct StyleMenu {
    BYTE pad_00[344];
    int state;                       // +344
    BYTE pad_15C[56];
    void* nameWidget;                // +404
    BYTE pad_198[4];
    void* optionalBottomWidget;      // +412
    BYTE pad_1A0[192];
    GuiMainEquipList* equipmentList; // +608
};
static_assert(offsetof(StyleMenu, state) == 344u);
static_assert(offsetof(StyleMenu, nameWidget) == 404u);
static_assert(offsetof(StyleMenu, optionalBottomWidget) == 412u);
static_assert(offsetof(StyleMenu, equipmentList) == 608u);

using StyleMenuNavigateFn = void (__thiscall*)(StyleMenu*, char, char);
using SetListSelectionFn = int (__thiscall*)(void*, int);
using RefreshItemSelectionFn = void (__thiscall*)(StyleMenu*, int);
using PlayGuiSoundFn = int (__thiscall*)(void*, int);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_styleMenuNavigateDetour;
StyleMenuNavigateFn g_originalStyleMenuNavigate = nullptr;
SetListSelectionFn g_setListSelection = nullptr;
RefreshItemSelectionFn g_refreshItemSelection = nullptr;
PlayGuiSoundFn g_playGuiSound = nullptr;
void** g_guiManagerSlot = nullptr;

template <size_t Size>
bool MatchesAt(const ImageView& image, uint32_t rva,
               const BYTE (&expected)[Size]) {
    const auto bytes = image.At(rva, Size);
    return bytes && memcmp(bytes->data(), expected, Size) == 0;
}

bool SelectNameField(StyleMenu* menu, GuiMainEquipList* list, char guideInput) {
    if (!menu->nameWidget) return false;
    list->focused = 0u;
    g_setListSelection(menu->nameWidget, 0);
    g_refreshItemSelection(menu, kNoEquipmentSelection);
    menu->state = kNameFieldState;
    void* const manager = g_guiManagerSlot ? *g_guiManagerSlot : nullptr;
    if (manager) g_playGuiSound(manager, guideInput ? 29 : 5);
    return true;
}

void __fastcall StyleMenuNavigateHook(
    StyleMenu* menu, void*, char direction, char guideInput) {
    hook_profiler::Scope totalTiming(
        hook_profiler::Point::LrSchemataNavigateOwn);
    if (menu && menu->state == kSchemaEditorState && menu->equipmentList) {
        GuiMainEquipList* const list = menu->equipmentList;
        const bool movingUpFromTop =
            !direction && list->selection == kFirstEquipmentSlot;
        const bool movingDownFromBottom =
            direction && list->selection == kLastEquipmentSlot &&
            !menu->optionalBottomWidget;
        if ((movingUpFromTop || movingDownFromBottom) &&
            SelectNameField(menu, list, guideInput)) {
            return;
        }
    }
    hook_profiler::Scope originalTiming(
        hook_profiler::Point::LrSchemataNavigateOriginal);
    g_originalStyleMenuNavigate(menu, direction, guideInput);
}

BOOL CALLBACK InitializeFeature(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::SchemataRename) ||
        !lr_text_editor::Initialize()) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    if (!MatchesAt(*image, kStyleMenuNavigateRva, kStyleMenuNavigatePrefix) ||
        !MatchesAt(*image, kSetListSelectionRva, kSetListSelectionPrefix) ||
        !MatchesAt(*image, kRefreshItemSelectionRva,
                   kRefreshItemSelectionPrefix) ||
        !MatchesAt(*image, kPlayGuiSoundRva, kPlayGuiSoundPrefix)) {
        return TRUE;
    }

    const auto navigate = image->At(
        kStyleMenuNavigateRva, sizeof(kStyleMenuNavigatePrefix));
    const auto setListSelection = image->At(kSetListSelectionRva, 1u);
    const auto refreshItem = image->At(kRefreshItemSelectionRva, 1u);
    const auto playSound = image->At(kPlayGuiSoundRva, 1u);
    const auto guiManagerSlot = image->Address32(
        kGuiManagerSlotRva, sizeof(void*));
    if (!navigate || !setListSelection || !refreshItem || !playSound ||
        !guiManagerSlot) {
        return TRUE;
    }

    g_setListSelection = reinterpret_cast<SetListSelectionFn>(
        const_cast<std::byte*>(setListSelection->data()));
    g_refreshItemSelection = reinterpret_cast<RefreshItemSelectionFn>(
        const_cast<std::byte*>(refreshItem->data()));
    g_playGuiSound = reinterpret_cast<PlayGuiSoundFn>(
        const_cast<std::byte*>(playSound->data()));
    g_guiManagerSlot = reinterpret_cast<void**>(*guiManagerSlot);

    g_styleMenuNavigateDetour.Install(
        "lr-native-schemata-name-focus",
        const_cast<std::byte*>(navigate->data()),
        reinterpret_cast<void*>(&StyleMenuNavigateHook),
        {reinterpret_cast<const std::byte*>(kStyleMenuNavigatePrefix),
         sizeof(kStyleMenuNavigatePrefix)},
        reinterpret_cast<void**>(&g_originalStyleMenuNavigate));
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(
        &g_initializeOnce, &InitializeFeature, nullptr, nullptr);
    return g_styleMenuNavigateDetour.IsInstalled();
}

} // namespace novafix::game::lr_schemata_rename
