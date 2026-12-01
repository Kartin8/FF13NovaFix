#include "game/titles/ff13/ui/menu/menu_aspect.h"

#include "display/aspect_ratio.h"
#include "game/core/image_view.h"
#include "game/titles/ff13/ui/battle_hud_layout.h"
#include "game/titles/ff13/ui/ff13_gui.h"
#include "game/titles/ff13/ui/menu/menu_chrome.h"
#include "game/titles/ff13/ui/menu/menu_layout.h"
#include "game/titles/ff13/ui/menu/menu_list_clip.h"
#include "patch/detour32.h"

#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace novafix::game::ff13_ui::menu_aspect {
namespace {

constexpr std::uint32_t kPartyStatusStripDrawRva = Rva(0xA637D0u);
constexpr std::uint32_t kListCursorRva           = Rva(0xA53AC0u);
constexpr std::uint32_t kEquipmentCursorRva      = Rva(0xA49DE0u);
constexpr std::uint32_t kAccessoryCursorRva      = Rva(0xA4EA40u);
constexpr std::uint32_t kEnemyCategoryCursorRva  = Rva(0xA509E0u);
constexpr std::uint32_t kArticleCursorRva        = Rva(0x95ACA0u);
constexpr std::size_t kPartyStatusRootOffset     = 0x90u;
constexpr std::array<std::byte, 12> kPartyStatusStripDrawPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xE4}, std::byte{0xF0}, std::byte{0x81}, std::byte{0xEC},
    std::byte{0xF0}, std::byte{0x04}, std::byte{0x00}, std::byte{0x00}};
constexpr std::array<std::byte, 9> kListCursorPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xEC}, std::byte{0x2C}, std::byte{0x89}, std::byte{0x4D},
    std::byte{0xD8}};
constexpr std::array<std::byte, 9> kEquipmentCursorPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x81},
    std::byte{0xEC}, std::byte{0x30}, std::byte{0x01}, std::byte{0x00},
    std::byte{0x00}};
constexpr std::array<std::byte, 9> kAccessoryCursorPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x81},
    std::byte{0xEC}, std::byte{0x88}, std::byte{0x00}, std::byte{0x00},
    std::byte{0x00}};
constexpr std::array<std::byte, 9> kEnemyCategoryCursorPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xEC}, std::byte{0x34}, std::byte{0x89}, std::byte{0x4D},
    std::byte{0xD0}};
constexpr std::array<std::byte, 9> kArticleCursorPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x81},
    std::byte{0xEC}, std::byte{0x38}, std::byte{0x02}, std::byte{0x00},
    std::byte{0x00}};

using CursorPositionFn = void* (__thiscall*)(void*, float*);
using PartyStatusStripDrawFn = void (__thiscall*)(void*, const float*);

patch::Detour32 g_listCursorDetour;
patch::Detour32 g_equipmentCursorDetour;
patch::Detour32 g_accessoryCursorDetour;
patch::Detour32 g_enemyCategoryCursorDetour;
patch::Detour32 g_articleCursorDetour;
patch::Detour32 g_partyStatusStripDrawDetour;
CursorPositionFn g_listCursor{};
CursorPositionFn g_equipmentCursor{};
CursorPositionFn g_accessoryCursor{};
CursorPositionFn g_enemyCategoryCursor{};
CursorPositionFn g_articleCursor{};
PartyStatusStripDrawFn g_partyStatusStripDraw{};
std::uintptr_t g_imageBase{};

template <CursorPositionFn* Original>
void* __fastcall LocalCursorHook(void* widget, void*, float* position) {
    void* result = (*Original)(widget, position);
    menu_layout::CorrectLocalCursor(widget, position);
    return result;
}

void* __fastcall ArticleCursorHook(void* productPtr, void*, float* position) {
    void* result = g_articleCursor(productPtr, position);
    const auto* const product = static_cast<const GuiProduct*>(productPtr);
    if (product && position && position[3] != 0.0f &&
        product->state != 5u && menu_layout::HasColumnProfile(productPtr)) {
        position[0] += HorizontalColumnOffset(
            display::CurrentAspectRatio(), ColumnSide::Right);
    }
    return result;
}

void __fastcall PartyStatusStripDrawHook(
    void* nodePtr, void*, const float* matrix) {
    const auto aspect = display::CurrentAspectRatio();
    const auto* const node = static_cast<const GuiNode*>(nodePtr);
    if (!aspect.valid || aspect.safeScaleX >= 1.0f || !node || matrix ||
        node->resourceId != 907 ||
        VtableRva(node, g_imageBase) != kSharedOverlayVtableRva) {
        g_partyStatusStripDraw(nodePtr, matrix);
        return;
    }
    void* const owner = node->owner;
    if (!owner || VtableRva(owner, g_imageBase) != kMainMenuProductVtableRva ||
        node->parent != Field<GuiNode*>(owner, kPartyStatusRootOffset)) {
        g_partyStatusStripDraw(nodePtr, matrix);
        return;
    }
    // A637D0 treats a non-null override as two adjacent 4x4 blocks:
    // worldMatrix (+0x18) and secondaryMatrix (+0x58). Preserve the second block.
    std::array<float, 32> widened{};
    std::memcpy(widened.data(), node->worldMatrix, sizeof(widened));
    const float widthScale = 1.0f / aspect.safeScaleX;
    for (const std::size_t index : {0u, 4u, 8u}) {
        widened[index] *= widthScale;
    }
    widened[12] = 640.0f + (widened[12] - 640.0f) * widthScale;
    g_partyStatusStripDraw(nodePtr, widened.data());
}

} // namespace

bool RegisterProductUpdatePatch(patch::Transaction& calls,
                                const ImageView& image) {
    return menu_layout::RegisterProductUpdatePatch(calls, image);
}

bool RegisterNodeTransformCall(patch::Transaction& calls,
                               const ImageView& image) {
    return menu_layout::RegisterNodeTransformCall(calls, image);
}

bool RegisterListScissorCalls(patch::Transaction& calls,
                              const ImageView& image) {
    return menu_list_clip::RegisterCalls(calls, image);
}

void Prepare(const ImageView& image) {
    g_imageBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    menu_chrome::Prepare(image);
    menu_layout::Prepare(image);
    battle_hud_layout::Prepare(image);
    menu_list_clip::Prepare(image);
}

bool InstallDetours(const ImageView& image) {
    return menu_chrome::InstallDetour(image) &&
        battle_hud_layout::InstallDetour(image) &&
        g_listCursorDetour.Install(
            "ff13-list-cursor-anchor", Target(image, kListCursorRva),
            reinterpret_cast<void*>(&LocalCursorHook<&g_listCursor>),
            kListCursorPrefix,
            reinterpret_cast<void**>(&g_listCursor)) &&
        g_equipmentCursorDetour.Install(
            "ff13-equipment-cursor-anchor", Target(image, kEquipmentCursorRva),
            reinterpret_cast<void*>(&LocalCursorHook<&g_equipmentCursor>),
            kEquipmentCursorPrefix,
            reinterpret_cast<void**>(&g_equipmentCursor)) &&
        g_accessoryCursorDetour.Install(
            "ff13-accessory-cursor-anchor", Target(image, kAccessoryCursorRva),
            reinterpret_cast<void*>(&LocalCursorHook<&g_accessoryCursor>),
            kAccessoryCursorPrefix,
            reinterpret_cast<void**>(&g_accessoryCursor)) &&
        g_enemyCategoryCursorDetour.Install(
            "ff13-enemy-category-cursor-anchor",
            Target(image, kEnemyCategoryCursorRva),
            reinterpret_cast<void*>(&LocalCursorHook<&g_enemyCategoryCursor>),
            kEnemyCategoryCursorPrefix,
            reinterpret_cast<void**>(&g_enemyCategoryCursor)) &&
        g_articleCursorDetour.Install(
            "ff13-article-entry-cursor-anchor", Target(image, kArticleCursorRva),
            reinterpret_cast<void*>(&ArticleCursorHook), kArticleCursorPrefix,
            reinterpret_cast<void**>(&g_articleCursor)) &&
        g_partyStatusStripDrawDetour.Install(
            "ff13-party-status-strip-aspect",
            Target(image, kPartyStatusStripDrawRva),
            reinterpret_cast<void*>(&PartyStatusStripDrawHook),
            kPartyStatusStripDrawPrefix,
            reinterpret_cast<void**>(&g_partyStatusStripDraw)) &&
        menu_list_clip::InstallDetours(image);
}

void Revert() {
    battle_hud_layout::Revert();
    menu_list_clip::Revert();
    g_partyStatusStripDrawDetour.RevertAndClear(g_partyStatusStripDraw);
    g_articleCursorDetour.RevertAndClear(g_articleCursor);
    g_enemyCategoryCursorDetour.RevertAndClear(g_enemyCategoryCursor);
    g_accessoryCursorDetour.RevertAndClear(g_accessoryCursor);
    g_equipmentCursorDetour.RevertAndClear(g_equipmentCursor);
    g_listCursorDetour.RevertAndClear(g_listCursor);
    menu_chrome::Revert();
}

bool ActiveGuiListScissorRect(const display::ScissorRect& source,
                             display::ScissorRect& output) {
    return menu_list_clip::ActiveRect(source, output);
}

} // namespace novafix::game::ff13_ui::menu_aspect
