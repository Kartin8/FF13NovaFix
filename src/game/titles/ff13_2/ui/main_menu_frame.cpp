#include "game/titles/ff13_2/ui/main_menu_frame.h"

#include "diagnostics/log.h"
#include "display/aspect_ratio.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/titles/ff13_2/ui/gui_types.h"
#include "patch/detour32.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace novafix::game::xiii2_main_menu_frame {
namespace {

using xiii2_ui::GuiNode;
using xiii2_ui::GuiProduct;
using xiii2_ui::kNodeFlagDirty;
using xiii2_ui::RVA;
using xiii2_ui::VtableRva;

constexpr std::uint32_t kMainMenuDrawRva = 0x004424C0u;
constexpr std::array<std::byte, 17> kMainMenuDrawPrefix{
    std::byte{0x81}, std::byte{0xEC}, std::byte{0x90}, std::byte{0x00},
    std::byte{0x00}, std::byte{0x00}, std::byte{0x53}, std::byte{0x55},
    std::byte{0x56}, std::byte{0x8D}, std::byte{0x44}, std::byte{0x24},
    std::byte{0x1C}, std::byte{0x57}, std::byte{0x50}, std::byte{0x8B},
    std::byte{0xE9},
};

constexpr std::uint32_t kGuiListUpdateRva = 0x004D3E90u;
constexpr std::array<std::byte, 20> kGuiListUpdatePrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xE4}, std::byte{0xF0}, std::byte{0x83}, std::byte{0xEC},
    std::byte{0x74}, std::byte{0x53}, std::byte{0x8B}, std::byte{0xD9},
    std::byte{0x33}, std::byte{0xC9}, std::byte{0x56}, std::byte{0x57},
    std::byte{0x89}, std::byte{0x4C}, std::byte{0x24}, std::byte{0x10},
};

constexpr std::uint32_t kInventoryConstructRva = 0x004387F0u;
constexpr std::array<std::byte, 19> kInventoryConstructPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xE4}, std::byte{0xF0}, std::byte{0x83}, std::byte{0xEC},
    std::byte{0x54}, std::byte{0x53}, std::byte{0x56}, std::byte{0x57},
    std::byte{0x8B}, std::byte{0xF1}, std::byte{0xE8}, std::byte{0xED},
    std::byte{0xA6}, std::byte{0x05}, std::byte{0x00},
};

constexpr std::uint32_t kMainTopMenuVtableRva = 0x009FD4D8u;
constexpr std::uint32_t kMainTopMenuPartyVtableRva = RVA(0x00E47F40u);
constexpr std::uint32_t kFooterRightAnchorVtableRva = 0x009E8F58u;
constexpr std::size_t kChromeRootCount = 2u;
constexpr std::size_t kMaximumDirectChildren = 32u;
constexpr std::size_t kMaximumTrackedLists = 96u;
constexpr unsigned kMaximumParentDepth = 16u;
constexpr DWORD kMainMenuDrawGraceMilliseconds = 250u;
constexpr float kMinimumSafeScaleX = 0.25f;
constexpr float kAuthoredCenterX = 640.0f;
constexpr float kAuthoredCenterY = 360.0f;
constexpr float kHiddenHeaderThresholdX = -640.0f;
constexpr float kLeftListMinimumX = -512.0f;
constexpr float kLeftListMaximumX = 320.0f;
constexpr float kInventoryRightChildMinimumX = 350.0f;
constexpr float kTransformEpsilon = 0.0001f;

struct MainMenuProduct {
    void* vtable;               // +0x00
    BYTE pad_04[0x80];
    GuiProduct* activeSubproduct; // +0x84
    BYTE pad_88[0x2C];
    GuiNode* chromeContainer;   // +0xB4
};
static_assert(offsetof(MainMenuProduct, activeSubproduct) == 0x84u);
static_assert(offsetof(MainMenuProduct, chromeContainer) == 0xB4u);

struct TopMenuProduct {
    void* vtable;               // +0x00
    BYTE pad_04[0x30];
    GuiNode* root;              // +0x34
    BYTE pad_38[0x40];
    GuiNode* partyRoot;         // +0x78
    BYTE pad_7C[0x14];
    GuiNode* header;            // +0x90
};
static_assert(offsetof(TopMenuProduct, root) == 0x34u);
static_assert(offsetof(TopMenuProduct, partyRoot) == 0x78u);
static_assert(offsetof(TopMenuProduct, header) == 0x90u);

struct InventoryProduct {
    void* vtable;               // +0x00
    BYTE pad_04[0x7C];
    GuiNode* rightEdge;         // +0x80
    BYTE pad_84[0x20];
    GuiNode* partyRoot;         // +0xA4
};
static_assert(offsetof(InventoryProduct, rightEdge) == 0x80u);
static_assert(offsetof(InventoryProduct, partyRoot) == 0xA4u);

struct GuiListNode {
    GuiNode node;               // +0x00
    BYTE pad_11C[0x64C - sizeof(GuiNode)];
    float maximumTextWidth;     // +0x64C
};
static_assert(offsetof(GuiListNode, maximumTextWidth) == 0x64Cu);

using MainMenuDrawFn = int (__thiscall*)(void* product, int layer);
using GuiListUpdateFn = int (__thiscall*)(void* list, float delta);
using InventoryConstructFn = void* (__thiscall*)(void* product);

struct ChildBaseline {
    GuiNode* node{};
    float scaleX{1.0f};
    float positionX{};
    float appliedPositionX{};
    bool positionApplied{};
};

struct RootBaseline {
    GuiNode* node{};
    float scaleX{1.0f};
    float positionX{};
    float positionY{};
    std::array<ChildBaseline, kMaximumDirectChildren> children{};
    std::size_t childCount{};
    std::array<ChildBaseline, 5> headerContent{};
    bool headerContentValid{};
};

struct FrameBaseline {
    MainMenuProduct* product{};
    std::array<RootBaseline, kChromeRootCount> roots{};
    bool valid{};
};

struct ParkingBaseline {
    TopMenuProduct* product{};
    GuiNode* hiddenHeader{};
    float positionX{};
    bool valid{};
};

struct ListBaseline {
    GuiListNode* list{};
    GuiNode* parent{};
    float positionX{};
    float maximumTextWidth{};
    float appliedOverscan{};
    bool eligible{};
};

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_drawDetour;
patch::Detour32 g_listUpdateDetour;
patch::Detour32 g_inventoryConstructDetour;
MainMenuDrawFn g_originalDraw{};
GuiListUpdateFn g_originalListUpdate{};
InventoryConstructFn g_originalInventoryConstruct{};
FrameBaseline g_frameBaseline{};
ParkingBaseline g_parkingBaseline{};
std::array<ListBaseline, kMaximumTrackedLists> g_listBaselines{};
std::size_t g_nextListBaseline{};
std::uintptr_t g_imageBase{};
std::atomic<DWORD> g_lastMainMenuDrawTick{};

float WideOverscan() {
    const display::AspectRatio aspect = display::CurrentAspectRatio();
    if (!aspect.valid || aspect.safeScaleX < kMinimumSafeScaleX ||
        aspect.safeScaleX >= 1.0f) {
        return 0.0f;
    }
    return kAuthoredCenterX * ((1.0f / aspect.safeScaleX) - 1.0f);
}

float TallOverscan() {
    const display::AspectRatio aspect = display::CurrentAspectRatio();
    if (!aspect.valid || aspect.safeScaleY < kMinimumSafeScaleX ||
        aspect.safeScaleY >= 1.0f) {
        return 0.0f;
    }
    return kAuthoredCenterY * ((1.0f / aspect.safeScaleY) - 1.0f);
}

bool MainMenuWasRecentlyDrawn() {
    const DWORD last = g_lastMainMenuDrawTick.load(std::memory_order_acquire);
    return last != 0u && GetTickCount() - last <= kMainMenuDrawGraceMilliseconds;
}

void MarkTransformDirty(GuiNode* node) {
    if (node) node->flags |= kNodeFlagDirty;
}

bool WriteFloatIfChanged(float& current, float value, bool& changed) {
    if (!std::isfinite(value) || !std::isfinite(current)) return false;
    if (std::fabs(current - value) <= kTransformEpsilon) return true;
    current = value;
    changed = true;
    return true;
}

bool SetNodePositionX(GuiNode* node, float positionX) {
    if (!node) return false;
    bool changed{};
    if (!WriteFloatIfChanged(node->posX, positionX, changed)) return false;
    if (changed) MarkTransformDirty(node);
    return true;
}

bool CaptureRoot(GuiNode* root, RootBaseline& output) {
    if (!root || !std::isfinite(root->scaleX) ||
        !std::isfinite(root->posX) || !std::isfinite(root->posY) ||
        root->scaleX == 0.0f) {
        return false;
    }

    output.node = root;
    output.scaleX = root->scaleX;
    output.positionX = root->posX;
    output.positionY = root->posY;

    GuiNode* child = root->firstChild;
    while (child && output.childCount < output.children.size()) {
        if (child->parent != root || !std::isfinite(child->scaleX) ||
            !std::isfinite(child->posX)) {
            return false;
        }
        ChildBaseline snapshot{};
        snapshot.node = child;
        snapshot.scaleX = child->scaleX;
        snapshot.positionX = child->posX;
        output.children[output.childCount++] = snapshot;
        child = child->nextSibling;
    }
    if (child) return false;
    if (output.childCount < 2u) return true;

    GuiNode* const headerGroup = output.children[1].node;
    GuiNode* content = headerGroup->firstChild;
    for (ChildBaseline& entry : output.headerContent) {
        if (!content || content->parent != headerGroup ||
            !std::isfinite(content->posX)) {
            return true;
        }
        entry.node = content;
        entry.positionX = content->posX;
        content = content->nextSibling;
    }
    output.headerContentValid = content == nullptr;
    return true;
}

bool CaptureFrameBaseline(MainMenuProduct* product) {
    if (!product || !product->chromeContainer) return false;

    FrameBaseline next{};
    next.product = product;
    GuiNode* root = product->chromeContainer->firstChild;
    for (RootBaseline& snapshot : next.roots) {
        if (!CaptureRoot(root, snapshot)) return false;
        root = root->nextSibling;
    }

    next.valid = true;
    g_frameBaseline = next;
    return true;
}

bool FrameBaselineMatches(const MainMenuProduct* product) {
    if (!g_frameBaseline.valid || g_frameBaseline.product != product ||
        !product || !product->chromeContainer) {
        return false;
    }

    GuiNode* root = product->chromeContainer->firstChild;
    for (const RootBaseline& baseline : g_frameBaseline.roots) {
        if (!root || root != baseline.node) return false;
        GuiNode* child = baseline.node->firstChild;
        for (std::size_t index = 0u; index < baseline.childCount; ++index) {
            if (child != baseline.children[index].node) return false;
            child = child->nextSibling;
        }
        if (child) return false;
        if (baseline.headerContentValid) {
            GuiNode* content = baseline.children[1].node->firstChild;
            for (const ChildBaseline& item : baseline.headerContent) {
                if (content != item.node) return false;
                content = content->nextSibling;
            }
            if (content) return false;
        }
        root = root->nextSibling;
    }
    return true;
}

bool ApplyRoot(RootBaseline& root, float safeScaleX,
               float verticalOffset, bool footer) {
    const float rootScale = root.scaleX / safeScaleX;
    const float rootPosition = root.positionX - root.scaleX *
        kAuthoredCenterX * ((1.0f / safeScaleX) - 1.0f);
    bool rootChanged{};
    if (!root.node ||
        !WriteFloatIfChanged(root.node->scaleX, rootScale, rootChanged) ||
        !WriteFloatIfChanged(root.node->posX, rootPosition, rootChanged) ||
        !WriteFloatIfChanged(root.node->posY,
                             root.positionY + verticalOffset, rootChanged)) {
        return false;
    }
    if (rootChanged) MarkTransformDirty(root.node);

    for (std::size_t index = 0; index < root.childCount; ++index) {
        ChildBaseline& child = root.children[index];
        const bool backing = index == 0u;
        const float currentPosition = child.node->posX;
        if (!std::isfinite(currentPosition)) return false;
        if (footer && !backing && child.positionApplied &&
            std::fabs(currentPosition - child.appliedPositionX) >
                kTransformEpsilon) {
            child.positionX = currentPosition;
        }
        const float childScale = backing
            ? child.scaleX : child.scaleX * safeScaleX;
        float childPosition = backing
            ? child.positionX
            : kAuthoredCenterX +
                (child.positionX - kAuthoredCenterX) * safeScaleX;
        if (footer && !backing && index + 1u == root.childCount &&
            VtableRva(child.node, g_imageBase) == kFooterRightAnchorVtableRva) {
            childPosition += kAuthoredCenterX * (1.0f - safeScaleX);
        }
        bool childChanged{};
        if (!WriteFloatIfChanged(child.node->scaleX, childScale, childChanged) ||
            !WriteFloatIfChanged(child.node->posX, childPosition, childChanged)) {
            return false;
        }
        if (childChanged) MarkTransformDirty(child.node);
        child.appliedPositionX = childPosition;
        child.positionApplied = true;
    }
    if (!footer && root.headerContentValid && safeScaleX < 1.0f) {
        const float overscan = kAuthoredCenterX * ((1.0f / safeScaleX) - 1.0f);
        for (const ChildBaseline& entry : root.headerContent) {
            if (!SetNodePositionX(entry.node, entry.positionX - overscan)) {
                return false;
            }
        }
    }
    return true;
}

TopMenuProduct* ActiveTopMenu(const MainMenuProduct* mainMenu) {
    if (!mainMenu || !g_imageBase || !mainMenu->activeSubproduct) return nullptr;
    if (VtableRva(mainMenu->activeSubproduct, g_imageBase) !=
        kMainTopMenuVtableRva) {
        return nullptr;
    }
    return reinterpret_cast<TopMenuProduct*>(mainMenu->activeSubproduct);
}

bool CaptureParkingBaseline(const MainMenuProduct* mainMenu) {
    TopMenuProduct* const topMenu = ActiveTopMenu(mainMenu);
    if (!topMenu || !topMenu->header) return false;

    for (GuiNode* child = topMenu->header->firstChild;
         child; child = child->nextSibling) {
        if (child->posX <= kHiddenHeaderThresholdX) {
            g_parkingBaseline = {topMenu, child, child->posX, true};
            return true;
        }
    }
    return false;
}

bool ParkingBaselineMatches(const TopMenuProduct* topMenu, float overscan) {
    if (!g_parkingBaseline.valid || g_parkingBaseline.product != topMenu ||
        !topMenu || !g_parkingBaseline.hiddenHeader || !topMenu->header) {
        return false;
    }
    // Verify hiddenHeader is still a live direct child before dereferencing it.
    bool stillChild = false;
    for (GuiNode* child = topMenu->header->firstChild;
         child; child = child->nextSibling) {
        if (child == g_parkingBaseline.hiddenHeader) {
            stillChild = true;
            break;
        }
    }
    if (!stillChild) return false;

    const float positionX = g_parkingBaseline.hiddenHeader->posX;
    if (!std::isfinite(positionX)) return false;
    return std::fabs(positionX - g_parkingBaseline.positionX) <=
            kTransformEpsilon ||
        std::fabs(positionX -
                  (g_parkingBaseline.positionX - overscan)) <=
            kTransformEpsilon;
}

void ApplySubmenuParking(const MainMenuProduct* mainMenu, float overscan) {
    if (overscan <= 0.0f) {
        g_parkingBaseline = {};
        return;
    }

    TopMenuProduct* const topMenu = ActiveTopMenu(mainMenu);
    if (!topMenu) {
        g_parkingBaseline = {};
        return;
    }
    if (!ParkingBaselineMatches(topMenu, overscan)) {
        g_parkingBaseline = {};
        if (!CaptureParkingBaseline(mainMenu)) return;
    }

    if (!SetNodePositionX(g_parkingBaseline.hiddenHeader,
                          g_parkingBaseline.positionX - overscan)) {
        g_parkingBaseline = {};
    }
}

void ApplyMainTopMenuPartyAnchor(const MainMenuProduct* mainMenu,
                                 float verticalOverscan) {
    TopMenuProduct* const topMenu = ActiveTopMenu(mainMenu);
    if (!topMenu || !topMenu->root || !topMenu->partyRoot) return;
    if (VtableRva(topMenu->partyRoot, g_imageBase) !=
            kMainTopMenuPartyVtableRva ||
        topMenu->partyRoot->parent != topMenu->root) {
        return;
    }

    bool changed{};
    if (WriteFloatIfChanged(topMenu->partyRoot->posY,
                            verticalOverscan, changed) && changed) {
        MarkTransformDirty(topMenu->partyRoot);
    }
}

void ApplyWideFrame(MainMenuProduct* product) {
    const display::AspectRatio aspect = display::CurrentAspectRatio();
    if (!aspect.valid || !aspect.correctionRequired) {
        g_frameBaseline = {};
        g_parkingBaseline = {};
        g_listBaselines = {};
        g_nextListBaseline = 0u;
        return;
    }
    if (!FrameBaselineMatches(product)) {
        g_frameBaseline = {};
        g_parkingBaseline = {};
        g_listBaselines = {};
        g_nextListBaseline = 0u;
        if (!CaptureFrameBaseline(product)) return;
    }

    const float safeScaleX =
            aspect.safeScaleX >= kMinimumSafeScaleX &&
            aspect.safeScaleX < 1.0f
        ? aspect.safeScaleX : 1.0f;
    const float verticalOverscan = TallOverscan();
    for (std::size_t index = 0u;
         index < g_frameBaseline.roots.size(); ++index) {
        const float verticalOffset = index == 0u
            ? -verticalOverscan : verticalOverscan;
        if (!ApplyRoot(g_frameBaseline.roots[index], safeScaleX,
                       verticalOffset, index == 1u)) {
            g_frameBaseline = {};
            return;
        }
    }
    ApplySubmenuParking(product, WideOverscan());
    ApplyMainTopMenuPartyAnchor(product, verticalOverscan);
}

float ApproximateWorldX(const GuiNode* node) {
    float positionX{};
    for (unsigned depth = 0u; node && depth < kMaximumParentDepth; ++depth) {
        positionX += node->posX;
        node = node->parent;
    }
    return positionX;
}

ListBaseline* FindListBaseline(const GuiListNode* list, const GuiNode* parent) {
    for (ListBaseline& baseline : g_listBaselines) {
        if (baseline.list == list && baseline.parent == parent) return &baseline;
    }
    return nullptr;
}

bool Matches(float value, float expected) {
    return std::fabs(value - expected) <= kTransformEpsilon;
}

void CaptureListBaseline(ListBaseline& baseline, GuiListNode* list,
                         GuiNode* parent) {
    baseline = {};
    baseline.list = list;
    baseline.parent = parent;
    baseline.positionX = list->node.posX;
    baseline.maximumTextWidth = list->maximumTextWidth;
    const float worldX = ApproximateWorldX(&list->node);
    baseline.eligible = std::isfinite(baseline.positionX) &&
        std::isfinite(baseline.maximumTextWidth) &&
        baseline.maximumTextWidth > 0.0f &&
        worldX >= kLeftListMinimumX && worldX <= kLeftListMaximumX;
}

void ApplyListLayout(GuiListNode* list) {
    if (!list || !MainMenuWasRecentlyDrawn()) return;

    const float overscan = WideOverscan();
    GuiNode* const parent = list->node.parent;
    ListBaseline* baseline = FindListBaseline(list, parent);
    if (!baseline) {
        if (overscan <= 0.0f) return;
        baseline = &g_listBaselines[
            g_nextListBaseline++ % g_listBaselines.size()];
        CaptureListBaseline(*baseline, list, parent);
    } else {
        const bool knownPosition =
            Matches(list->node.posX, baseline->positionX) ||
            Matches(list->node.posX,
                    baseline->positionX - baseline->appliedOverscan);
        const bool knownWidth =
            Matches(list->maximumTextWidth, baseline->maximumTextWidth) ||
            Matches(list->maximumTextWidth,
                    baseline->maximumTextWidth + baseline->appliedOverscan);
        if (!knownPosition || !knownWidth) {
            CaptureListBaseline(*baseline, list, parent);
        }
    }
    if (!baseline->eligible) return;

    const float correctedPositionX = baseline->positionX - overscan;
    const bool positionChanged = !Matches(list->node.posX, correctedPositionX);
    list->node.posX = correctedPositionX;
    list->maximumTextWidth = baseline->maximumTextWidth + overscan;
    if (positionChanged) {
        MarkTransformDirty(&list->node);
    }
    baseline->appliedOverscan = overscan;
}

void ShiftTrustedNode(GuiNode* node, float offset) {
    if (!node || offset == 0.0f) return;
    node->posX += offset;
    MarkTransformDirty(node);
}

void ApplyInventoryRightAnchors(InventoryProduct* product) {
    const float overscan = WideOverscan();
    if (!product || overscan <= 0.0f) return;

    GuiNode* const partyRoot = product->partyRoot;
    GuiNode* child = partyRoot ? partyRoot->firstChild : nullptr;
    for (std::size_t count = 0u;
         child && count < kMaximumDirectChildren; ++count) {
        GuiNode* const next = child->nextSibling;
        if (child->parent == partyRoot &&
            child->posX >= kInventoryRightChildMinimumX) {
            ShiftTrustedNode(child, overscan);
        }
        child = next;
    }

    ShiftTrustedNode(product->rightEdge, overscan);
}

int __fastcall MainMenuDrawHook(void* product, void*, int layer) {
    g_lastMainMenuDrawTick.store(GetTickCount(), std::memory_order_release);
    ApplyWideFrame(static_cast<MainMenuProduct*>(product));
    return g_originalDraw ? g_originalDraw(product, layer) : 0;
}

int __fastcall GuiListUpdateHook(void* list, void*, float delta) {
    ApplyListLayout(static_cast<GuiListNode*>(list));
    return g_originalListUpdate ? g_originalListUpdate(list, delta) : 0;
}

void* __fastcall InventoryConstructHook(void* product, void*) {
    void* result = g_originalInventoryConstruct
        ? g_originalInventoryConstruct(product) : product;
    ApplyInventoryRightAnchors(
        static_cast<InventoryProduct*>(result ? result : product));
    return result;
}

template <std::size_t Size>
bool MatchesContract(const ImageView& image, std::uint32_t rva,
                     const std::array<std::byte, Size>& prefix) {
    const auto bytes = image.At(rva, prefix.size());
    return bytes &&
        std::memcmp(bytes->data(), prefix.data(), prefix.size()) == 0;
}

BOOL CALLBACK InitializeOnce(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::ArbitraryAspectRatio)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image ||
        !MatchesContract(*image, kMainMenuDrawRva, kMainMenuDrawPrefix) ||
        !MatchesContract(*image, kGuiListUpdateRva, kGuiListUpdatePrefix) ||
        !MatchesContract(*image, kInventoryConstructRva,
                         kInventoryConstructPrefix)) {
        LogWarning("XIII-2 main-menu wide layout disabled: executable contract mismatch");
        return TRUE;
    }
    g_imageBase = reinterpret_cast<std::uintptr_t>(image->Bytes().data());

    const auto target = [&image](std::uint32_t rva) {
        return const_cast<std::byte*>(image->At(rva, 1u)->data());
    };
    const bool drawInstalled = g_drawDetour.Install(
        "ff13-2-shared-main-menu-wide-frame", target(kMainMenuDrawRva),
        reinterpret_cast<void*>(&MainMenuDrawHook), kMainMenuDrawPrefix,
        reinterpret_cast<void**>(&g_originalDraw));
    const bool listInstalled = drawInstalled && g_listUpdateDetour.Install(
        "ff13-2-main-menu-list-layout", target(kGuiListUpdateRva),
        reinterpret_cast<void*>(&GuiListUpdateHook), kGuiListUpdatePrefix,
        reinterpret_cast<void**>(&g_originalListUpdate));
    const bool inventoryInstalled = listInstalled &&
        g_inventoryConstructDetour.Install(
            "ff13-2-inventory-right-anchors",
            target(kInventoryConstructRva),
            reinterpret_cast<void*>(&InventoryConstructHook),
            kInventoryConstructPrefix,
            reinterpret_cast<void**>(&g_originalInventoryConstruct));
    if (!inventoryInstalled) {
        g_inventoryConstructDetour.RevertAndClear(g_originalInventoryConstruct);
        g_listUpdateDetour.RevertAndClear(g_originalListUpdate);
        g_drawDetour.RevertAndClear(g_originalDraw);
        LogWarning("XIII-2 main-menu wide layout disabled: detour installation failed");
        return TRUE;
    }

    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &InitializeOnce, nullptr, nullptr);
    return g_inventoryConstructDetour.IsInstalled();
}

} // namespace novafix::game::xiii2_main_menu_frame
