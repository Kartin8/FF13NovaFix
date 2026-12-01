#include "game/titles/ff13/ui/menu/menu_layout.h"

#include "display/aspect_ratio.h"
#include "game/core/image_view.h"
#include "game/titles/ff13/ui/battle_hud_layout.h"
#include "game/titles/ff13/ui/ff13_gui.h"
#include "game/titles/ff13/ui/menu/menu_chrome.h"
#include "game/titles/ff13/ui/minimap_layout.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"
#include "settings/graphics_settings.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace novafix::game::ff13_ui::menu_layout {
namespace {

constexpr std::uint32_t kMinimapProductVtableRva          = Rva(0x11569D0u);
constexpr std::uint32_t kFieldMapProductVtableRva         = Rva(0x11550D0u);
constexpr std::uint32_t kFieldMapLegendVtableRva          = Rva(0x119ED78u);
constexpr std::uint32_t kMissionRowVtableRva              = Rva(0x11528A8u);
constexpr std::uint32_t kMissionScrollbarVtableRva        = Rva(0x119DE00u);
constexpr std::uint32_t kDatalogArticleProductVtableRva   = Rva(0x11990E8u);
constexpr std::uint32_t kSettingsProductVtableRva         = Rva(0x114D4D0u);
constexpr std::uint32_t kSettingsChoiceProductVtableRva   = Rva(0x114D000u);
constexpr std::uint32_t kParadigmDeckProductVtableRva     = Rva(0x1153138u);
constexpr std::uint32_t kParadigmRolesProductVtableRva    = Rva(0x1153568u);
constexpr std::uint32_t kParadigmSelectionEffectVtableRva = Rva(0x119F9E0u);
constexpr std::uint32_t kSaveLoadProductVtableRva         = Rva(0x11984C8u);
constexpr std::uint32_t kHelpProductVtableRva             = Rva(0x114A190u);
constexpr std::uint32_t kLoadingScreenProductVtableRva    = Rva(0x1198AB0u);
constexpr std::uint32_t kNowLoadingProductVtableRva       = Rva(0x11570F8u);
constexpr std::uint32_t kPauseGuideProductVtableRva       = Rva(0x114A438u);
constexpr std::uint32_t kSubLocationProductVtableRva      = Rva(0x1198D40u);
constexpr std::uint32_t kLowHpFilterProductVtableRva      = Rva(0x11438C8u);
constexpr std::uint32_t kShopSelectionProductVtableRva    = Rva(0x1153D90u);
constexpr std::uint32_t kShopItemsProductVtableRva        = Rva(0x1153920u);
constexpr std::uint32_t kShopChromeProductVtableRva       = Rva(0x1151E00u);
constexpr std::uint32_t kSettingsHeaderTextVtableRva      = Rva(0x119C2E8u);
constexpr std::uint32_t kTitleLogoVtableRva               = Rva(0x11997B0u);
constexpr std::uint32_t kTitleMenuVtableRva               = Rva(0x1199A20u);

constexpr std::uint32_t kProductUpdateDispatchRva         = Rva(0x8EB0BBu);
constexpr std::uint32_t kNodeTransformRva                 = Rva(0x8D6990u);
constexpr std::uint32_t kNodeTransformCallRva             = Rva(0x8D86E3u);

constexpr std::size_t kPartyStatusRootOffset   = 0x90u;
constexpr std::size_t kFieldMapLegendOffset    = 0x138u;
constexpr std::size_t kMissionScrollbarOffset  = 0x9Cu;
constexpr std::size_t kProductUpdateVtableSlot = 0xF8u / sizeof(void*);
static_assert(kProductUpdateVtableSlot * sizeof(void*) == 0xF8u);

constexpr int kLowHpFilterResourceId = 1401;
constexpr int kSharedOverlayResourceId = 1031;
constexpr float kParadigmSelectionEffectWidth = 420.0f;
constexpr std::array<int, 3> kPartyStatusBackingIds{{902, 903, 906}};
constexpr std::array<std::byte, 5> kNodeTransformCall{
    std::byte{0xE8}, std::byte{0xA8}, std::byte{0xE2}, std::byte{0xFF},
    std::byte{0xFF}};

using MainMenuUpdateFn = int (__thiscall*)(void*, float);
using NodeTransformFn = void* (__thiscall*)(void*, float);

enum class ColumnSelector { Field, Root, RootChildContaining, RootChildResource };

struct ColumnRule {
    ColumnSelector selector{};
    std::size_t value{};
    ColumnSide side{};
};

struct MenuColumnProfile {
    std::uint32_t vtableRva{};
    std::array<ColumnRule, 4> rules{};
};

constexpr std::array<MenuColumnProfile, 15> kMenuColumnProfiles{{
    {Rva(0x1153D90u), {{{ColumnSelector::Field, 0x80, ColumnSide::Left},
                        {ColumnSelector::Field, 0x90, ColumnSide::Left}}}},
    {Rva(0x1153920u), {{{ColumnSelector::Root, 0, ColumnSide::Right}}}},
    {Rva(0x11549A8u), {{{ColumnSelector::RootChildContaining, 0x80, ColumnSide::Left}}}},
    {Rva(0x1152578u), {{{ColumnSelector::Field, 0x70, ColumnSide::Left}}}},
    {Rva(0x11544F0u), {{{ColumnSelector::Field, 0xF8, ColumnSide::Left},
                        {ColumnSelector::Field, 0xFC, ColumnSide::Right}}}},
    {Rva(0x114AF78u), {{{ColumnSelector::Field, 0x70, ColumnSide::Left},
                        {ColumnSelector::Field, 0x74, ColumnSide::Right}}}},
    {Rva(0x11509E8u), {{{ColumnSelector::Field, 0x94, ColumnSide::Left},
                        {ColumnSelector::Field, 0x98, ColumnSide::Right}}}},
    {Rva(0x114FCB0u), {{{ColumnSelector::Field, 0x7C, ColumnSide::Left}}}},
    {Rva(0x11515C0u), {{{ColumnSelector::Field, 0x70, ColumnSide::Left},
                        {ColumnSelector::Field, 0x74, ColumnSide::Right}}}},
    {Rva(0x114BA60u), {{{ColumnSelector::Field, 0x7C, ColumnSide::Left}}}},
    {Rva(0x114B618u), {{{ColumnSelector::Root, 0, ColumnSide::Right}}}},
    {Rva(0x114BFD0u), {{{ColumnSelector::Root, 0, ColumnSide::Left}}}},
    {Rva(0x114C158u), {{{ColumnSelector::Root, 0, ColumnSide::Left}}}},
    {Rva(0x114C2D8u), {{{ColumnSelector::Root, 0, ColumnSide::Left}}}},
    {Rva(0x114E730u), {{{ColumnSelector::Field, 4405u * 4u, ColumnSide::Left},
                        {ColumnSelector::Field, 4418u * 4u, ColumnSide::Left},
                        {ColumnSelector::Field, 4402u * 4u, ColumnSide::Left},
                        {ColumnSelector::RootChildResource, 740, ColumnSide::Left}}}},
}};

const MenuColumnProfile* FindMenuColumnProfile(std::uintptr_t rva) {
    for (const auto& profile : kMenuColumnProfiles) {
        if (profile.vtableRva == rva) return &profile;
    }
    return nullptr;
}

ColumnSide NodeColumnSide(const MenuColumnProfile& profile,
                          GuiProduct* product,
                          const GuiNode* node) {
    GuiNode* const root = product->root;
    if (!root || !node) return ColumnSide::Center;
    for (const auto& rule : profile.rules) {
        if (rule.side == ColumnSide::Center) continue;
        const GuiNode* target = nullptr;
        switch (rule.selector) {
        case ColumnSelector::Field:
            target = Field<GuiNode*>(product, rule.value);
            if (target && target->parent != root) target = nullptr;
            break;
        case ColumnSelector::Root:
            target = root;
            break;
        case ColumnSelector::RootChildContaining:
            target = Field<GuiNode*>(product, rule.value);
            for (unsigned depth = 0; target && target != root && depth != 64; ++depth) {
                if (target->parent == root) break;
                target = target->parent;
            }
            if (!target || target == root || target->parent != root) {
                target = nullptr;
            }
            break;
        case ColumnSelector::RootChildResource:
            if (node->parent == root &&
                node->resourceId == static_cast<int>(rule.value)) {
                target = node;
            }
            break;
        }
        if (target == node) return rule.side;
    }
    return ColumnSide::Center;
}

ColumnSide InheritedColumnSide(const MenuColumnProfile& profile,
                               GuiProduct* product,
                               const GuiNode* node) {
    for (unsigned depth = 0; node && depth != 64; ++depth) {
        const auto side = NodeColumnSide(profile, product, node);
        if (side != ColumnSide::Center) return side;
        node = node->parent;
    }
    return ColumnSide::Center;
}

struct MenuColumnUpdateContext {
    GuiProduct* product{};
    const MenuColumnProfile* profile{};
    display::AspectRatio aspect{};
    GuiNode* titleLogoModel{};
    GuiNode* titleCopyrightGroup{};
    float titleCopyrightBottomOffset{};
    GuiNode* partyStatusRoot{};
    float partyStatusBottomOffset{};
    std::array<GuiNode*, 3> partyStatusBackings{};
    float partyWidthScale{1.0f};
    GuiNode* fieldMapBacking{};
    std::array<GuiNode*, 2> fieldMapFilterBackings{};
    std::array<GuiNode*, 2> fieldMapLeftGroups{};
    float fieldMapWidthScale{1.0f};
    float fieldMapHeightScale{1.0f};
    float fieldMapLeftOffset{};
    GuiNode* missionList{};
    GuiNode* missionHeader{};
    GuiNode* missionScrollbar{};
    std::array<GuiNode*, 4> missionHeaderTexts{};
    float missionGutter{};
    float missionExpansion{};
    float articleGutter{};
    float settingsGutter{};
    float settingsChoiceGutter{};
    float paradigmDeckGutter{};
    float paradigmRolesGutter{};
    GuiNode* saveLoadHeader{};
    std::array<GuiNode*, 2> saveLoadFooter{};
    float saveLoadVerticalGutter{};
    bool loadingScreen{};
    GuiNode* loadingIndicatorRoot{};
    GuiNode* pauseGuideRoot{};
    float pauseGuideBottomOffset{};
    GuiNode* subLocationRoot{};
    float subLocationRightOffset{};
    float subLocationBottomOffset{};
    GuiNode* lowHpFilterRoot{};
    GuiNode* shopDescription{};
    GuiNode* shopHelpRoot{};
    bool shopChrome{};
    GuiNode* shopTheme{};
    GuiNode* shopVisuals{};
    bool shopLandscapeTheme{};
    int shopIndex{-1};
    bool hasProductRules{};
};

struct MissionListCache {
    GuiProduct* product{};
    GuiNode* root{};
    GuiNode* list{};
    GuiNode* header{};
    GuiNode* scrollbar{};
    std::array<GuiNode*, 4> labels{};
};

NodeTransformFn g_nodeTransform{};
void* g_backdropVtable{};
std::uintptr_t g_imageBase{};
GuiManager** g_guiManagerPointer{};
thread_local MenuColumnUpdateContext g_menuColumnUpdate{};
thread_local MissionListCache g_missionListCache{};

enum class PanelEdge {
    None, Both, LeftFill, RightFill, LeftCap, RightCap
};

PanelEdge ArticlePanelRole(int resourceId) {
    // Article templates share these strip IDs across Datalog categories.
    switch (resourceId) {
    case 929: case 930: case 932:
    case 1266: case 1267: case 1282: case 1286: case 1288: case 1289:
    case 1293: case 1297: case 1302:
        return PanelEdge::Both;
    case 1272: case 1273: case 1276:
        return PanelEdge::LeftFill;
    case 1280:
        return PanelEdge::RightFill;
    case 1269: case 1271: case 1274: case 1275:
    case 1292: case 1295: case 1303:
        return PanelEdge::LeftCap;
    case 1304: case 1306: case 1307:
        return PanelEdge::RightCap;
    default:
        return PanelEdge::None;
    }
}

PanelEdge SettingsOrDeckPanelRole(int resourceId, bool includeRightFill) {
    switch (resourceId) {
    case 929: case 930: case 932:
    case 883: case 884: case 897:
        return PanelEdge::Both;
    case 888: case 889: case 892:
        return PanelEdge::LeftFill;
    case 885: case 887: case 890: case 891:
        return PanelEdge::LeftCap;
    case 896:
        return includeRightFill ? PanelEdge::RightFill : PanelEdge::None;
    default:
        return PanelEdge::None;
    }
}

bool SettingsChoiceBacking(int resourceId) {
    return resourceId == 1420 || resourceId == 1421 || resourceId == 1422;
}

PanelEdge ParadigmRolesPanelRole(int resourceId) {
    switch (resourceId) {
    case 929: case 930: case 932:
    case 1243: case 1244: case 1258:
        return PanelEdge::Both;
    case 1248: case 1250: case 1253:
        return PanelEdge::LeftFill;
    case 1247: case 1249: case 1254:
        return PanelEdge::LeftCap;
    case 1252:
        return PanelEdge::RightFill;
    default:
        return PanelEdge::None;
    }
}

void ExtendPanelNode(GuiNode* node, PanelEdge edge, float gutter) {
    if (edge == PanelEdge::None || gutter <= 0.0f) return;
    if (edge == PanelEdge::LeftCap) {
        node->WorldX() -= gutter;
        return;
    }
    if (edge == PanelEdge::RightCap) {
        node->WorldX() += gutter;
        return;
    }
    const float width = node->worldMatrix[0];
    if (!std::isfinite(width) || width <= 0.0f) return;
    const float extension = edge == PanelEdge::Both ? 2.0f * gutter : gutter;
    const float scale = (width + extension) / width;
    if (!std::isfinite(scale)) return;
    node->worldMatrix[0] *= scale;
    node->worldMatrix[4] *= scale;
    node->worldMatrix[8] *= scale;
    if (edge != PanelEdge::RightFill) node->WorldX() -= gutter;
}

const MenuColumnProfile* ColumnProfile(const void* product) {
    const std::uintptr_t rva = VtableRva(product, g_imageBase);
    return rva ? FindMenuColumnProfile(rva) : nullptr;
}

bool BelongsToProduct(const GuiNode* node, const GuiProduct* product) {
    if (!product) return false;
    const GuiNode* const root = product->root;
    for (unsigned depth = 0; node && depth != 64; ++depth) {
        if (node == root) return true;
        node = node->parent;
    }
    return false;
}

template <std::size_t N>
bool ContainsNode(const std::array<GuiNode*, N>& nodes, const GuiNode* node) {
    return std::find(nodes.begin(), nodes.end(), node) != nodes.end();
}

void CapturePartyStatus(GuiProduct* product, MenuColumnUpdateContext& context) {
    GuiNode* const root = product->root;
    GuiNode* const statusRoot = Field<GuiNode*>(product, kPartyStatusRootOffset);
    if (!root || !statusRoot || statusRoot->parent != root) {
        return;
    }

    const float gutterY = VerticalGutter(context.aspect);
    if (gutterY > 0.0f) {
        context.partyStatusRoot = statusRoot;
        context.partyStatusBottomOffset = gutterY;
    }
    if (context.aspect.safeScaleX >= 1.0f) return;

    GuiNode* statusGroup = nullptr;
    GuiNode* child = statusRoot->firstChild;
    for (unsigned index = 0; child && index < 8; ++index) {
        if (child->parent != statusRoot) return;
        if (child->resourceId == 900 &&
            VtableRva(child, g_imageBase) == kNodeGroupVtableRva) {
            statusGroup = child;
            break;
        }
        child = child->nextSibling;
    }
    if (!statusGroup) return;

    std::array<GuiNode*, 3> backings{};
    child = statusGroup->firstChild;
    for (std::size_t index = 0; index < backings.size(); ++index) {
        if (!child || child->parent != statusGroup ||
            child->resourceId != kPartyStatusBackingIds[index] ||
            VtableRva(child, g_imageBase) != kNodeBackingVtableRva) {
            return;
        }
        backings[index] = child;
        child = child->nextSibling;
    }

    context.partyStatusBackings = backings;
    context.partyWidthScale = 1.0f / context.aspect.safeScaleX;
}

void CaptureFieldMapLayout(GuiProduct* product, MenuColumnUpdateContext& context) {
    GuiNode* const root = product->root;
    if (!root || VtableRva(root, g_imageBase) != kNodeGroupVtableRva) {
        return;
    }

    GuiNode* background = nullptr;
    GuiNode* sidebar = nullptr;
    GuiNode* group = root->firstChild;
    for (unsigned index = 0; group && index < 32; ++index) {
        if (group->parent != root) return;
        if (group->resourceId == 1054 || group->resourceId == 1380) {
            GuiNode* const backing = group->firstChild;
            const int expectedId = group->resourceId == 1054 ? 1055 : 1056;
            if (!backing || backing->parent != group ||
                backing->resourceId != expectedId ||
                VtableRva(backing, g_imageBase) != kNodeBackingVtableRva) {
                return;
            }
            if (group->resourceId == 1054) background = backing;
            else sidebar = group;
        }
        group = group->nextSibling;
    }
    if (!background || !sidebar) return;

    context.fieldMapBacking = background;
    context.fieldMapWidthScale = 1.0f / context.aspect.safeScaleX;
    context.fieldMapHeightScale = 1.0f / context.aspect.safeScaleY;
    if (context.aspect.safeScaleY < 1.0f) {
        // The map's tint/fog is split into two texture strips under the
        // sidebar group. Stretch those strips, never the legend or map mesh.
        GuiNode* strip = sidebar->firstChild;
        for (unsigned count = 0; strip && count < 8u; ++count) {
            if (strip->parent != sidebar) break;
            if ((strip->resourceId == 1056 || strip->resourceId == 1399) &&
                VtableRva(strip, g_imageBase) == kNodeBackingVtableRva) {
                context.fieldMapFilterBackings[
                    strip->resourceId == 1056 ? 0u : 1u] = strip;
            }
            strip = strip->nextSibling;
        }
    }
    if (context.aspect.safeScaleX >= 1.0f) return;

    GuiNode* const legend = Field<GuiNode*>(product, kFieldMapLegendOffset);
    if (!legend || legend->parent != root ||
        VtableRva(legend, g_imageBase) != kFieldMapLegendVtableRva) {
        return;
    }
    context.fieldMapLeftGroups = {sidebar, legend};
    context.fieldMapLeftOffset = HorizontalColumnOffset(
        context.aspect, ColumnSide::Left);
}

void CaptureMissionListLayout(GuiProduct* product,
                              MenuColumnUpdateContext& context) {
    GuiNode* const root = product->root;
    GuiNode* const list = Field<GuiNode*>(product, kMissionListOffset);
    if (!root || !list) return;

    if (VtableRva(root, g_imageBase) != kMissionRowVtableRva ||
        VtableRva(list, g_imageBase) != kMissionListVtableRva ||
        list->parent != root) {
        return;
    }

    GuiNode* const header = root->firstChild;
    if (!header || header->parent != root || header->resourceId != 927 ||
        VtableRva(header, g_imageBase) != kNodeGroupVtableRva) {
        return;
    }

    GuiNode* const scrollbar = Field<GuiNode*>(product, kMissionScrollbarOffset);
    const bool cacheValid = g_missionListCache.product == product &&
        g_missionListCache.root == root &&
        g_missionListCache.list == list &&
        g_missionListCache.header == header &&
        g_missionListCache.scrollbar == scrollbar;
    if (!cacheValid) {
        std::array<GuiNode*, 4> labels{};
        std::size_t labelCount = 0;
        GuiNode* child = header->firstChild;
        for (unsigned index = 0; child && index < 16; ++index) {
            if (child->parent != header) return;
            if (VtableRva(child, g_imageBase) == kSettingsHeaderTextVtableRva &&
                labelCount < labels.size()) {
                labels[labelCount++] = child;
            }
            child = child->nextSibling;
        }
        if (labelCount != labels.size()) return;
        if (!scrollbar || scrollbar->parent != list ||
            VtableRva(scrollbar, g_imageBase) != kMissionScrollbarVtableRva) {
            return;
        }
        g_missionListCache = {product, root, list, header, scrollbar, labels};
    }

    const int width = Field<int>(list, kMissionListWidthOffset);
    if (width < kMissionCollapsedWidth || width > kMissionExpandedWidth) return;

    context.missionList = list;
    context.missionHeader = header;
    context.missionHeaderTexts = g_missionListCache.labels;
    context.missionGutter = HorizontalGutter(context.aspect);
    context.missionExpansion =
        static_cast<float>(width - kMissionCollapsedWidth) /
        static_cast<float>(kMissionExpandedWidth - kMissionCollapsedWidth);
    context.missionScrollbar = g_missionListCache.scrollbar;
}

void CaptureShopSelection(GuiProduct* product, MenuColumnUpdateContext& context) {
    context.shopDescription = Field<GuiNode*>(product, 0x90u);
    context.shopVisuals = Field<GuiNode*>(product, 0x94u);
    context.shopTheme = Field<GuiNode*>(product, 0x98u);
    void* const shopList = Field<void*>(product, 0x84u);
    if (shopList) {
        const int selected = Field<int>(shopList, 0x224u);
        if (selected >= 0 && selected < 13) context.shopIndex = selected;
    }

    // Creature Comforts uses 27 for the landscape, not its logo.
    // Identify the template by all three distinct sibling roots.
    unsigned themeSignature = 0u;
    GuiNode* const theme = context.shopTheme;
    GuiNode* child = theme ? theme->firstChild : nullptr;
    for (unsigned count = 0; child && count < 32u; ++count) {
        if (child->parent == theme &&
            VtableRva(child, g_imageBase) == kNodeGroupVtableRva) {
            if (child->resourceId == 11) themeSignature |= 1u;
            if (child->resourceId == 13) themeSignature |= 2u;
            if (child->resourceId == 37) themeSignature |= 4u;
        }
        child = child->nextSibling;
    }
    context.shopLandscapeTheme = themeSignature == 7u;
}

void CaptureSaveLoadLayout(GuiProduct* product, float gutterY,
                           MenuColumnUpdateContext& context) {
    GuiNode* const root = product->root;
    GuiNode* node = root ? root->firstChild : nullptr;
    for (unsigned count = 0; node && count < 16; ++count) {
        if (node->resourceId == 740) context.saveLoadHeader = node;
        if (node->resourceId == 60) context.saveLoadFooter[0] = node;
        if (VtableRva(node, g_imageBase) == kPartyStatusValueVtableRva &&
            std::fabs(node->posY - 642.0f) < 0.001f) {
            context.saveLoadFooter[1] = node;
        }
        node = node->nextSibling;
    }
    context.saveLoadVerticalGutter = gutterY;
}

void CaptureTitleMenu(GuiProduct* product, float gutterY,
                      MenuColumnUpdateContext& context) {
    GuiNode* const root = product->root;
    GuiNode* child = root ? root->firstChild : nullptr;
    for (unsigned count = 0; child && count < 64u; ++count) {
        // Authored copyright block: move the group, not its text strips,
        // so language-specific rows and the menu keep their own layout.
        if (child->resourceId == 94 &&
            VtableRva(child, g_imageBase) == kNodeGroupVtableRva &&
            child->parent == root) {
            context.titleCopyrightGroup = child;
            context.titleCopyrightBottomOffset = gutterY;
            break;
        }
        child = child->nextSibling;
    }
}

void CaptureTitleLogo(GuiProduct* product, MenuColumnUpdateContext& context) {
    const int mode = Field<int>(product, 0x184u);
    GuiNode* const root = product->root;
    if ((mode != 2 && mode != 4 && mode != 5) || !root ||
        VtableRva(root, g_imageBase) != kNodeGroupVtableRva) {
        return;
    }
    // The title art is the root's 3D child; menu rows are a separate
    // product. A69B40 publishes this child's world matrix to VFX.
    GuiNode* const model = root->firstChild;
    if (model && model->vtable == g_backdropVtable && model->parent == root) {
        context.titleLogoModel = model;
    }
}

int __fastcall MenuProductUpdateHook(void* productPtr, void*, float delta) {
    struct RestoreContext {
        MenuColumnUpdateContext previous{g_menuColumnUpdate};
        ~RestoreContext() { g_menuColumnUpdate = previous; }
    } restore;

    auto* const product = static_cast<GuiProduct*>(productPtr);
    const auto aspect = display::CurrentAspectRatio();
    GuiManager* const guiManager = g_guiManagerPointer ? *g_guiManagerPointer : nullptr;
    const battle_hud_layout::ScopedProduct battleHudLayout(
        product, aspect, g_imageBase,
        guiManager ? guiManager->battleResource : nullptr);

    const std::uintptr_t vtableRva = VtableRva(product, g_imageBase);
    g_menuColumnUpdate = {product, FindMenuColumnProfile(vtableRva), aspect};

    if (product && aspect.valid && aspect.correctionRequired && vtableRva != 0u) {
        const GuiProduct* const active = guiManager ? guiManager->focusedProduct : nullptr;
        const std::uintptr_t activeRva = VtableRva(active, g_imageBase);
        const bool shopScreen =
            activeRva == kShopSelectionProductVtableRva ||
            activeRva == kShopItemsProductVtableRva;
        const float gutterX = HorizontalGutter(aspect);
        const float gutterY = VerticalGutter(aspect);
        bool matchedProduct = true;

        switch (vtableRva) {
        case kLowHpFilterProductVtableRva:
            // 91D5F0 enables this product when a party member is critical or KO.
            // 91DA80 creates resource 1401: the upper/lower red gradient strips.
            if (guiManager && product->resource &&
                product->resource == guiManager->battleResource) {
                GuiNode* const root = product->root;
                if (root && !root->parent &&
                    VtableRva(root, g_imageBase) == kSharedOverlayVtableRva &&
                    root->resourceId == kLowHpFilterResourceId) {
                    g_menuColumnUpdate.lowHpFilterRoot = root;
                }
            }
            break;

        case kSubLocationProductVtableRva:
            // A18D60 instantiates gr_sublocation from this resource slot.
            // Anchor the common root; its line and localized labels inherit it.
            if (guiManager && product->resource &&
                product->resource == guiManager->subLocationResource) {
                GuiNode* const root = product->root;
                if (root && !root->parent &&
                    VtableRva(root, g_imageBase) == kNodeGroupVtableRva) {
                    g_menuColumnUpdate.subLocationRoot = root;
                    g_menuColumnUpdate.subLocationRightOffset = gutterX;
                    g_menuColumnUpdate.subLocationBottomOffset = gutterY;
                }
            }
            break;

        case kShopChromeProductVtableRva:
            g_menuColumnUpdate.shopChrome = shopScreen;
            break;

        case kShopSelectionProductVtableRva:
            if (shopScreen) CaptureShopSelection(product, g_menuColumnUpdate);
            break;

        case kHelpProductVtableRva:
            if (shopScreen) {
                g_menuColumnUpdate.shopHelpRoot = product->root;
            }
            if (gutterY > 0.0f && activeRva == kSaveLoadProductVtableRva) {
                g_menuColumnUpdate.saveLoadHeader = product->root;
                g_menuColumnUpdate.saveLoadVerticalGutter = gutterY;
            }
            break;

        case kLoadingScreenProductVtableRva:
            g_menuColumnUpdate.loadingScreen = true;
            break;

        case kNowLoadingProductVtableRva:
            if (Field<int>(product, 0x70u) == 0 &&
                activeRva == kLoadingScreenProductVtableRva) {
                g_menuColumnUpdate.loadingIndicatorRoot = product->root;
            }
            break;

        case kPauseGuideProductVtableRva:
            // Retry/Resume share this root (9460B0); the PAUSED filter is separate.
            if (gutterY > 0.0f) {
                GuiNode* const root = product->root;
                if (root && VtableRva(root, g_imageBase) == kNodeGroupVtableRva) {
                    g_menuColumnUpdate.pauseGuideRoot = root;
                    g_menuColumnUpdate.pauseGuideBottomOffset = gutterY;
                }
            }
            break;

        case kSaveLoadProductVtableRva:
            if (gutterY > 0.0f) {
                CaptureSaveLoadLayout(product, gutterY, g_menuColumnUpdate);
            }
            break;

        case kMainMenuProductVtableRva:
            CapturePartyStatus(product, g_menuColumnUpdate);
            break;

        case kFieldMapProductVtableRva:
            CaptureFieldMapLayout(product, g_menuColumnUpdate);
            break;

        case kMissionListProductVtableRva:
            if (gutterX > 0.0f) {
                CaptureMissionListLayout(product, g_menuColumnUpdate);
            }
            break;

        case kDatalogArticleProductVtableRva:
            if (gutterX > 0.0f) g_menuColumnUpdate.articleGutter = gutterX;
            break;

        case kSettingsProductVtableRva:
            if (gutterX > 0.0f) g_menuColumnUpdate.settingsGutter = gutterX;
            break;

        case kSettingsChoiceProductVtableRva:
            if (gutterX > 0.0f) g_menuColumnUpdate.settingsChoiceGutter = gutterX;
            break;

        case kParadigmDeckProductVtableRva:
            if (gutterX > 0.0f) g_menuColumnUpdate.paradigmDeckGutter = gutterX;
            break;

        case kParadigmRolesProductVtableRva:
            if (gutterX > 0.0f) g_menuColumnUpdate.paradigmRolesGutter = gutterX;
            break;

        case kTitleMenuVtableRva:
            if (gutterY > 0.0f) {
                CaptureTitleMenu(product, gutterY, g_menuColumnUpdate);
            }
            break;

        case kTitleLogoVtableRva:
            CaptureTitleLogo(product, g_menuColumnUpdate);
            break;

        default:
            matchedProduct = false;
            break;
        }
        g_menuColumnUpdate.hasProductRules =
            g_menuColumnUpdate.profile != nullptr || matchedProduct;
    }

    const auto update = reinterpret_cast<MainMenuUpdateFn>(
        product->vtable[kProductUpdateVtableSlot]);
    const bool roundMinimap =
        vtableRva == kMinimapProductVtableRva && settings::RoundMinimapEnabled();
    const ScopedMinimapTilt tilt(product, roundMinimap);
    return update(product, delta);
}

float NodeColumnOffset(const GuiNode* node) {
    const auto& context = g_menuColumnUpdate;
    if (!node || !context.profile || context.aspect.safeScaleX >= 1.0f) {
        return 0.0f;
    }
    return HorizontalColumnOffset(
        context.aspect,
        NodeColumnSide(*context.profile, context.product, node));
}

void CorrectLocalCursorImpl(void* widgetPtr, float* position) {
    if (!widgetPtr || !position || position[3] == 0.0f) return;
    const auto aspect = display::CurrentAspectRatio();
    if (!aspect.valid || aspect.safeScaleX >= 1.0f) return;

    const auto* const widget = static_cast<const GuiNode*>(widgetPtr);
    auto* product = static_cast<GuiProduct*>(widget->owner);
    if (!ColumnProfile(product) || !BelongsToProduct(widget, product)) {
        product = g_menuColumnUpdate.product;
        if (!ColumnProfile(product) || !BelongsToProduct(widget, product)) {
            GuiManager* const manager =
                g_guiManagerPointer ? *g_guiManagerPointer : nullptr;
            product = manager ? manager->focusedProduct : nullptr;
        }
    }
    const auto* const profile = ColumnProfile(product);
    if (!profile || !BelongsToProduct(widget, product)) return;

    position[0] += HorizontalColumnOffset(
        aspect, InheritedColumnSide(*profile, product, widget));
}

// Loaded gr_shop separates background art from logos/characters. Cover
// these layers uniformly; never scale the common theme owner. IDs depend
// on the template: landscape 27 is distinct from the logo 27 elsewhere.
bool IsShopThemeBackground(const GuiNode* node, std::uintptr_t vtableRva,
                           const MenuColumnUpdateContext& ctx) {
    if (!ctx.shopTheme) return false;

    const int id = node->resourceId;
    if (node->parent == ctx.shopTheme) {
        if (vtableRva == kNodeGroupVtableRva) {
            if (id == 1 || id == 108 || id == 111 || id == 172) return true;
            if (ctx.shopLandscapeTheme && (id == 11 || id == 27 || id == 37)) {
                return true;
            }
            switch (ctx.shopIndex) {
            case 1:
            case 2:
            case 3:  return id == 194;
            case 4:  return id == 170 || id == 171;
            case 8:  return id == 242;
            case 11: return id == 11 || id == 12;
            case 12: return id == 27;
            default: return false;
            }
        }
        if (vtableRva == kSharedOverlayVtableRva) {
            if (id == 164) return true;
            switch (ctx.shopIndex) {
            case 3:  return id == 220;
            case 4:  return id == 1;
            case 8:  return id == 194;
            default: return false;
            }
        }
        return false;
    }

    if ((ctx.shopIndex == 0 || ctx.shopIndex == 3) &&
        vtableRva == kNodeBackingVtableRva) {
        const int expectedId = ctx.shopIndex == 0 ? 42 : 229;
        const GuiNode* const parent = node->parent;
        return id == expectedId && parent &&
            parent->parent == ctx.shopTheme &&
            VtableRva(parent, g_imageBase) == kNodeGroupVtableRva &&
            parent->resourceId == 27;
    }
    return false;
}

float ResolveVerticalOffset(const GuiNode* node,
                            const MenuColumnUpdateContext& ctx,
                            const menu_chrome::Context& chrome,
                            bool loadingIndicator, bool loadingStart,
                            bool shopHeader, bool shopFooter,
                            float loadingVerticalOffset) {
    if (node == chrome.header) return -chrome.offset;
    if (node == chrome.footer) return chrome.offset;
    if (node == ctx.saveLoadHeader) return -ctx.saveLoadVerticalGutter;
    if (ContainsNode(ctx.saveLoadFooter, node)) return ctx.saveLoadVerticalGutter;
    if (loadingIndicator || loadingStart) return loadingVerticalOffset;
    if (node == ctx.pauseGuideRoot) return ctx.pauseGuideBottomOffset;
    if (shopHeader || node == ctx.shopHelpRoot) return -loadingVerticalOffset;
    if (shopFooter || node == ctx.shopDescription) return loadingVerticalOffset;
    if (node == ctx.titleCopyrightGroup) return ctx.titleCopyrightBottomOffset;
    if (node == ctx.subLocationRoot) return ctx.subLocationBottomOffset;
    if (node == ctx.partyStatusRoot) return ctx.partyStatusBottomOffset;
    return 0.0f;
}

float ResolveMissionTextOffset(const GuiNode* node,
                               const MenuColumnUpdateContext& ctx,
                               bool missionRatingGroup) {
    const auto headerText = std::find(
        ctx.missionHeaderTexts.begin(), ctx.missionHeaderTexts.end(), node);
    if (headerText != ctx.missionHeaderTexts.end()) {
        return (headerText - ctx.missionHeaderTexts.begin() < 2)
            ? -ctx.missionGutter
            : ctx.missionGutter * ctx.missionExpansion;
    }
    if (missionRatingGroup || node == ctx.missionScrollbar) {
        return 2.0f * ctx.missionGutter * ctx.missionExpansion;
    }
    return 0.0f;
}

void* __fastcall NodeTransformHook(void* nodePtr, void*, float delta) {
    auto* const node = static_cast<GuiNode*>(nodePtr);
    if (!node || (node->dirtyFlags & kNodeFlagSkip) != 0u) {
        return g_nodeTransform(nodePtr, delta);
    }

    const auto& ctx = g_menuColumnUpdate;
    const auto& aspect = ctx.aspect;
    const auto& chrome = menu_chrome::Current();
    const bool battleHudNode = battle_hud_layout::Affects(node);
    if ((!aspect.valid || !aspect.correctionRequired) &&
        !chrome.header && !battleHudNode) {
        return g_nodeTransform(nodePtr, delta);
    }
    if (!ctx.hasProductRules && !chrome.header && !battleHudNode) {
        if (node->resourceId != kSharedOverlayResourceId ||
            VtableRva(node, g_imageBase) != kSharedOverlayVtableRva ||
            !BelongsToProduct(node, ctx.product)) {
            return g_nodeTransform(nodePtr, delta);
        }
    }

    const std::uintptr_t vtableRva = VtableRva(node, g_imageBase);
    const int nodeId = node->resourceId;
    const bool isBacking = vtableRva == kNodeBackingVtableRva;
    const bool isGroup = vtableRva == kNodeGroupVtableRva;
    const bool isSharedOverlay = vtableRva == kSharedOverlayVtableRva;
    const float loadingVerticalOffset = VerticalGutter(aspect);

    // Loading screen layers.
    const bool loadingNode = ctx.loadingScreen && BelongsToProduct(node, ctx.product);
    const bool loadingImage = loadingNode && isSharedOverlay &&
        (nodeId == 41 || nodeId == 60);
    const bool loadingGrid = loadingNode && isGroup && nodeId == 0;
    // The upper/lower dimming rectangles are separate from the grid and text.
    const bool loadingDimming = loadingNode && isGroup &&
        (nodeId == 1 || nodeId == 2);
    const bool loadingLowerDimmingStrip = loadingNode && isBacking &&
        nodeId == 21 && aspect.safeScaleY < 1.0f;
    const bool loadingIndicator = node == ctx.loadingIndicatorRoot;
    const bool loadingStart = loadingNode &&
        vtableRva == kPartyStatusValueVtableRva &&
        std::fabs(node->posY - 641.0f) < 0.001f;

    // Shop layers.
    const bool shopChromeNode = ctx.shopChrome && BelongsToProduct(node, ctx.product);
    const bool shopBackground = shopChromeNode && isGroup && nodeId == 1369;
    const bool shopHeader = shopChromeNode && isGroup && nodeId == 60;
    const bool shopThemeBackground = IsShopThemeBackground(node, vtableRva, ctx);
    const bool shopSelectionBackground = ctx.shopVisuals &&
        node->parent == ctx.shopVisuals && isGroup &&
        (nodeId == 1599 || nodeId == 1463);
    const bool shopFill = shopBackground || shopSelectionBackground;
    const bool shopFooterLine = shopChromeNode && isSharedOverlay && nodeId == 1477;
    const bool shopHelpLine = (ctx.shopHelpRoot || shopChromeNode) &&
        isBacking && nodeId == 61 && BelongsToProduct(node, ctx.product);
    const bool shopFooter = shopChromeNode &&
        ((isGroup && nodeId == 1473) ||
         (vtableRva == kPartyStatusValueVtableRva &&
          std::fabs(node->posY - 641.0f) < 0.001f));

    // Party status, field map, and mission list layers.
    const bool partyStatusBacking = ContainsNode(ctx.partyStatusBackings, node);
    const bool fieldMapBacking = node == ctx.fieldMapBacking;
    const bool fieldMapFilterBacking =
        ContainsNode(ctx.fieldMapFilterBackings, node);
    const bool fieldMapLeftGroup = ContainsNode(ctx.fieldMapLeftGroups, node);

    const bool missionNode = ctx.missionList != nullptr;
    const bool missionHeaderPanel = missionNode &&
        node->parent == ctx.missionHeader && isBacking &&
        (nodeId == 929 || nodeId == 930 || nodeId == 932);
    const bool missionRowBacking = missionNode && node->parent &&
        ctx.missionExpansion > 0.0f && isBacking &&
        (nodeId == 883 || nodeId == 884 || nodeId == 897) &&
        node->parent->resourceId == 879;
    const bool missionRatingGroup = missionNode && node->parent &&
        vtableRva == kMissionRowVtableRva && node->parent->resourceId == 878;

    // Overlays, backdrops, and extensible menu panels.
    const bool sharedOverlay = aspect.valid && aspect.correctionRequired &&
        isSharedOverlay &&
        ((nodeId == kSharedOverlayResourceId &&
          BelongsToProduct(node, ctx.product)) ||
         node == ctx.lowHpFilterRoot);
    const bool backdrop =
        node == chrome.backdrop || sharedOverlay || loadingGrid || shopFill;
    const bool titleLogoModel = node == ctx.titleLogoModel;

    const bool ownedByProduct = node->owner == ctx.product;
    const PanelEdge articlePanel =
        ctx.articleGutter > 0.0f && ownedByProduct && isBacking
            ? ArticlePanelRole(nodeId) : PanelEdge::None;
    const PanelEdge settingsPanel =
        ctx.settingsGutter > 0.0f && ownedByProduct && isBacking
            ? SettingsOrDeckPanelRole(nodeId, false) : PanelEdge::None;
    const bool settingsChoicePanel =
        ctx.settingsChoiceGutter > 0.0f && ownedByProduct && isBacking &&
        SettingsChoiceBacking(nodeId);
    const PanelEdge paradigmDeckPanel =
        ctx.paradigmDeckGutter > 0.0f && isBacking &&
        BelongsToProduct(node, ctx.product)
            ? SettingsOrDeckPanelRole(nodeId, true) : PanelEdge::None;
    const PanelEdge paradigmRolesPanel =
        ctx.paradigmRolesGutter > 0.0f && isBacking &&
        BelongsToProduct(node, ctx.product)
            ? ParadigmRolesPanelRole(nodeId) : PanelEdge::None;
    const bool paradigmSelectionEffect =
        ctx.paradigmDeckGutter > 0.0f &&
        vtableRva == kParadigmSelectionEffectVtableRva &&
        BelongsToProduct(node, ctx.product);

    const bool widen =
        node == chrome.headerBacking || node == chrome.footerBacking ||
        partyStatusBacking || fieldMapBacking || sharedOverlay ||
        loadingGrid || loadingDimming || shopFill ||
        shopFooterLine || shopHelpLine;

    const float offset = ResolveVerticalOffset(
        node, ctx, chrome, loadingIndicator, loadingStart,
        shopHeader, shopFooter, loadingVerticalOffset);
    const float footerValueOffset =
        (node == chrome.footerTime || node == chrome.footerGil)
            ? chrome.footerValueOffset : 0.0f;
    const float footerGuideOffset =
        node == chrome.footerGuide ? chrome.footerGuideOffset : 0.0f;
    const float columnOffset =
        NodeColumnOffset(node) + footerValueOffset + footerGuideOffset +
        (fieldMapLeftGroup ? ctx.fieldMapLeftOffset : 0.0f) +
        (node == ctx.subLocationRoot ? ctx.subLocationRightOffset : 0.0f) +
        ResolveMissionTextOffset(node, ctx, missionRatingGroup);

    const bool needsAdjustment =
        offset != 0.0f || columnOffset != 0.0f || battleHudNode ||
        widen || backdrop || titleLogoModel || fieldMapFilterBacking ||
        loadingLowerDimmingStrip || shopThemeBackground ||
        paradigmSelectionEffect || loadingImage || loadingIndicator ||
        articlePanel != PanelEdge::None || settingsPanel != PanelEdge::None ||
        settingsChoicePanel || paradigmDeckPanel != PanelEdge::None ||
        paradigmRolesPanel != PanelEdge::None ||
        missionHeaderPanel || missionRowBacking;
    if (!needsAdjustment) {
        return g_nodeTransform(nodePtr, delta);
    }

    node->dirtyFlags |= kNodeFlagDirty;
    void* const result = g_nodeTransform(nodePtr, delta);
    node->WorldY() += offset;

    if (loadingLowerDimmingStrip) {
        // Keep the animated top edge unchanged; extend the authored 600-high
        // rectangle down by the extra viewport height to hide its lower edge.
        const float heightScale = 1.0f + 2.0f * loadingVerticalOffset / 600.0f;
        node->worldMatrix[1] *= heightScale;
        node->worldMatrix[5] *= heightScale;
        node->worldMatrix[9] *= heightScale;
    }
    if (loadingImage || shopThemeBackground) {
        const float cover = std::max(1.0f / aspect.safeScaleX,
                                     1.0f / aspect.safeScaleY);
        ScaleNodeXY(node, cover, cover);
    }
    if (widen || backdrop) {
        const float widthScale = partyStatusBacking
            ? ctx.partyWidthScale
            : fieldMapBacking ? ctx.fieldMapWidthScale
            : (sharedOverlay || loadingGrid || loadingDimming ||
               shopFill || shopFooterLine || shopHelpLine)
                ? 1.0f / aspect.safeScaleX
            : chrome.widthScale;
        ScaleNodeX(node, widthScale);
    }
    if (backdrop) {
        const float heightScale = (sharedOverlay || loadingGrid || shopFill)
            ? 1.0f / aspect.safeScaleY
            : chrome.heightScale;
        ScaleNodeY(node, heightScale);
    }
    if (fieldMapBacking || fieldMapFilterBacking) {
        ScaleNodeY(node, ctx.fieldMapHeightScale);
    }
    if (titleLogoModel) {
        ScaleNodeXY(node, aspect.safeScaleX, aspect.safeScaleY);
    }

    ExtendPanelNode(node, articlePanel, ctx.articleGutter);
    ExtendPanelNode(node, settingsPanel, ctx.settingsGutter);
    if (missionHeaderPanel) {
        ExtendPanelNode(node, PanelEdge::Both, ctx.missionGutter);
    }
    if (missionRowBacking) {
        ExtendPanelNode(node, PanelEdge::RightFill,
                        2.0f * ctx.missionGutter * ctx.missionExpansion);
    }
    if (settingsChoicePanel) {
        ExtendPanelNode(node, PanelEdge::Both, ctx.settingsChoiceGutter);
    }
    if (paradigmSelectionEffect) {
        const float gutter = ctx.paradigmDeckGutter;
        const float scale = 1.0f + gutter / kParadigmSelectionEffectWidth;
        node->worldMatrix[0] *= scale;
        node->worldMatrix[4] *= scale;
        node->worldMatrix[8] *= scale;
        node->WorldX() -= gutter;
    }
    ExtendPanelNode(node, paradigmDeckPanel, ctx.paradigmDeckGutter);
    ExtendPanelNode(node, paradigmRolesPanel, ctx.paradigmRolesGutter);

    node->WorldX() += columnOffset;
    if (battleHudNode) battle_hud_layout::Apply(node);
    node->dirtyFlags |= kNodeFlagPropagate;
    return result;
}

} // namespace

bool RegisterProductUpdatePatch(patch::Transaction& calls,
                                const ImageView&) {
    static_assert(sizeof(std::uintptr_t) == 4u);
    constexpr std::array<std::byte, 6> updateDispatch{
        std::byte{0x8B}, std::byte{0x90}, std::byte{0xF8},
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}};
    std::array<std::byte, 6> updateReplacement{};
    updateReplacement[0] = std::byte{0xBA};
    updateReplacement[5] = std::byte{0x90};
    const auto updateHook =
        reinterpret_cast<std::uintptr_t>(&MenuProductUpdateHook);
    std::memcpy(updateReplacement.data() + 1, &updateHook,
                sizeof(updateHook));
    return calls.Add(kProductUpdateDispatchRva, updateDispatch,
                     updateReplacement);
}

bool RegisterNodeTransformCall(patch::Transaction& calls,
                               const ImageView& image) {
    const auto replacement = patch::EncodeRelativeCall32(
        reinterpret_cast<std::uintptr_t>(Target(image, kNodeTransformCallRva)),
        reinterpret_cast<std::uintptr_t>(&NodeTransformHook));
    return replacement && calls.Add(kNodeTransformCallRva,
                                    kNodeTransformCall, *replacement);
}

void Prepare(const ImageView& image) {
    g_nodeTransform =
        reinterpret_cast<NodeTransformFn>(Target(image, kNodeTransformRva));
    g_backdropVtable = Target(image, kBackdropVtableRva);
    g_imageBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    g_guiManagerPointer = reinterpret_cast<GuiManager**>(
        Target(image, kGuiManagerPointerRva));
}

void CorrectLocalCursor(void* widget, float* position) {
    CorrectLocalCursorImpl(widget, position);
}

bool HasColumnProfile(void* product) {
    return ColumnProfile(product) != nullptr;
}

} // namespace novafix::game::ff13_ui::menu_layout
