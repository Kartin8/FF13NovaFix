#include "game/titles/ff13_2/ui/crystarium_list.h"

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

namespace novafix::game::xiii2_crystarium_list {
namespace {

using xiii2_ui::GuiNode;
using xiii2_ui::GuiProduct;
using xiii2_ui::kNodeFlagDirty;
using xiii2_ui::VtableRva;

constexpr std::uint32_t kCrystariumUpdateRva = 0x0041A3A0u;
constexpr std::array<std::byte, 7> kCrystariumUpdatePrefix{
    std::byte{0x81}, std::byte{0xEC}, std::byte{0x64}, std::byte{0x01},
    std::byte{0x00}, std::byte{0x00}, std::byte{0xA1},
};
constexpr std::uint32_t kCrystariumVtableRva = 0x009F1DE8u;
constexpr std::uint32_t kListVtableRva = 0x00A49D88u;
constexpr std::uint32_t kListAnchorVtableRva = 0x00A48828u;
constexpr std::uint32_t kRightPanelVtableRva = 0x00A49B08u;
constexpr std::uint32_t kCapacityVtableRva = 0x009F9EB0u;
constexpr std::uint32_t kCapacityNodeId = 1576u;
constexpr std::uint32_t kListAnchorId = 740u;
constexpr std::uint32_t kCharacterListVtableRva = 0x009F1B58u;
constexpr std::uint32_t kCharacterListRootVtableRva = 0x00A47B88u;
constexpr std::uint32_t kCharacterListBodyVtableRva = 0x009F2B58u;
constexpr std::uint32_t kCharacterListBackdropId = 927u;
constexpr std::uint32_t kMonsterTraitsNodeVtableRva = 0x009EFA20u;

constexpr float kAuthoredAnchorX = 404.0f;
constexpr float kAuthoredListX = -862.0f;
constexpr float kAuthoredRightPanelX = 959.0f;
constexpr float kAuthoredCapacityX = 882.0f;
constexpr float kCenterX = 640.0f;
constexpr float kMinimumSafeScaleX = 0.25f;
constexpr float kEpsilon = 0.0001f;
constexpr DWORD kActiveGraceMs = 250u;

constexpr int kScissorTop = 271;
constexpr int kScissorMaximumRight = 612;
constexpr int kScissorBottom = 634;
constexpr int kInnerScissorRight = 374;
constexpr int kInnerScissorBottom = 255;
constexpr int kReferenceHeight = 720;

struct CrystariumProduct {
    void* vtable;               // +0x00
    BYTE pad_04[0x30];
    GuiNode* root;              // +0x34
    BYTE pad_38[0x4C];
    GuiProduct* characterList;  // +0x84
    GuiNode* list;              // +0x88
    BYTE pad_8C[0xC8];
    GuiProduct* monsterTraits;  // +0x154
    BYTE pad_158[0x9C];
    GuiProduct* capacity;       // +0x1F4
};
static_assert(offsetof(CrystariumProduct, root) == 0x34u);
static_assert(offsetof(CrystariumProduct, characterList) == 0x84u);
static_assert(offsetof(CrystariumProduct, list) == 0x88u);
static_assert(offsetof(CrystariumProduct, monsterTraits) == 0x154u);
static_assert(offsetof(CrystariumProduct, capacity) == 0x1F4u);

using CrystariumUpdateFn = char (__thiscall*)(void* product, float delta);

struct ListBaseline {
    CrystariumProduct* product{};
    GuiNode* root{};
    GuiNode* list{};
    GuiNode* anchor{};
    GuiNode* rightPanel{};
    GuiProduct* capacity{};
    GuiNode* capacityRoot{};
    GuiNode* capacityNode{};
    bool usesMonsterTraits{};
    GuiProduct* characterList{};
    GuiNode* characterListRoot{};
    GuiNode* characterListWrapper{};
    GuiNode* characterHeader{};
    GuiNode* characterBackdrop{};
    GuiNode* characterBody{};
};

INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_updateDetour;
CrystariumUpdateFn g_originalUpdate{};
std::uintptr_t g_imageBase{};
ListBaseline g_baseline{};
std::atomic<DWORD> g_lastUpdateTick{};

void SetPosition(GuiNode* node, float target) {
    if (std::fabs(node->posX - target) <= kEpsilon) return;
    node->posX = target;
    node->flags |= kNodeFlagDirty;
}

void ApplyPositions(const ListBaseline& nodes,
                    const display::AspectRatio& aspect) {
    const float overscan = kCenterX * ((1.0f / aspect.safeScaleX) - 1.0f);
    SetPosition(nodes.list, kAuthoredListX - overscan);
    SetPosition(nodes.anchor, kAuthoredAnchorX - overscan);
    SetPosition(nodes.rightPanel, kAuthoredRightPanelX + overscan);
    if (nodes.usesMonsterTraits) {
        SetPosition(nodes.capacityRoot, overscan);
    } else {
        SetPosition(nodes.capacityNode, kAuthoredCapacityX + overscan);
    }
    SetPosition(nodes.characterListWrapper, 0.0f);
    SetPosition(nodes.characterHeader, kAuthoredAnchorX - overscan);
    SetPosition(nodes.characterBackdrop, kAuthoredListX - overscan);
    SetPosition(nodes.characterBody, kAuthoredListX - overscan);
}

bool BaselineMatches(const CrystariumProduct* product) {
    const auto& b = g_baseline;
    if (product != b.product || !b.root) return false;
    if (b.usesMonsterTraits && product->capacity != nullptr) return false;
    GuiProduct* const activeCapacity =
        b.usesMonsterTraits ? product->monsterTraits : product->capacity;
    return VtableRva(product, g_imageBase) == kCrystariumVtableRva &&
        product->root == b.root &&
        product->list == b.list &&
        activeCapacity == b.capacity &&
        b.capacity->root == b.capacityRoot &&
        b.capacityRoot->firstChild == b.capacityNode &&
        b.list->nextSibling == b.rightPanel &&
        product->characterList == b.characterList &&
        b.root->firstChild == b.anchor &&
        b.characterList->root == b.characterListRoot &&
        b.characterListRoot->firstChild == b.characterListWrapper &&
        b.characterListWrapper->firstChild == b.characterHeader &&
        b.characterHeader->nextSibling == b.characterBackdrop &&
        b.characterBackdrop->nextSibling == b.characterBody;
}

bool ResolveBaseline(CrystariumProduct* product, ListBaseline& out) {
    if (!product || !g_imageBase ||
        VtableRva(product, g_imageBase) != kCrystariumVtableRva) {
        return false;
    }

    GuiNode* const root = product->root;
    GuiNode* const list = product->list;
    if (!root || !list ||
        VtableRva(list, g_imageBase) != kListVtableRva ||
        list->parent != root) {
        return false;
    }

    GuiNode* const anchor = root->firstChild;
    GuiNode* const rightPanel = list->nextSibling;
    if (!anchor || !rightPanel ||
        VtableRva(anchor, g_imageBase) != kListAnchorVtableRva ||
        anchor->nodeId != kListAnchorId ||
        VtableRva(rightPanel, g_imageBase) != kRightPanelVtableRva ||
        rightPanel->parent != root) {
        return false;
    }

    const bool usesMonsterTraits = product->capacity == nullptr;
    GuiProduct* const capacity =
        usesMonsterTraits ? product->monsterTraits : product->capacity;
    if (!capacity ||
        VtableRva(capacity, g_imageBase) != kCapacityVtableRva ||
        !capacity->root || !capacity->root->firstChild) {
        return false;
    }
    GuiNode* const capacityRoot = capacity->root;
    GuiNode* const capacityNode = capacityRoot->firstChild;
    const bool validCapacityNode = usesMonsterTraits
        ? VtableRva(capacityNode, g_imageBase) == kMonsterTraitsNodeVtableRva
        : capacityNode->nodeId == kCapacityNodeId;
    if (!validCapacityNode) return false;

    GuiProduct* const characterList = product->characterList;
    if (!characterList ||
        VtableRva(characterList, g_imageBase) != kCharacterListVtableRva) {
        return false;
    }
    GuiNode* const characterListRoot = characterList->root;
    if (!characterListRoot ||
        VtableRva(characterListRoot, g_imageBase) != kCharacterListRootVtableRva) {
        return false;
    }
    GuiNode* const wrapper = characterListRoot->firstChild;
    GuiNode* const characterHeader = wrapper ? wrapper->firstChild : nullptr;
    GuiNode* const characterBackdrop =
        characterHeader ? characterHeader->nextSibling : nullptr;
    GuiNode* const characterBody =
        characterBackdrop ? characterBackdrop->nextSibling : nullptr;
    if (!characterBackdrop || !characterBody ||
        characterBackdrop->nodeId != kCharacterListBackdropId ||
        VtableRva(characterBody, g_imageBase) != kCharacterListBodyVtableRva) {
        return false;
    }

    for (const GuiNode* node : {list, anchor, rightPanel, capacityRoot,
                                capacityNode, wrapper, characterHeader,
                                characterBackdrop, characterBody}) {
        if (!std::isfinite(node->posX)) return false;
    }

    out = {
        product, root, list, anchor, rightPanel,
        capacity, capacityRoot, capacityNode, usesMonsterTraits,
        characterList, characterListRoot, wrapper,
        characterHeader, characterBackdrop, characterBody,
    };
    return true;
}

bool ApplyList(void* productPtr, const display::AspectRatio& aspect) {
    auto* const product = static_cast<CrystariumProduct*>(productPtr);
    if (BaselineMatches(product)) {
        ApplyPositions(g_baseline, aspect);
        return true;
    }

    ListBaseline next{};
    if (!ResolveBaseline(product, next)) return false;
    g_baseline = next;
    ApplyPositions(g_baseline, aspect);
    return true;
}

char __fastcall CrystariumUpdateHook(void* product, void*, float delta) {
    const auto aspect = display::CurrentAspectRatio();
    if (aspect.valid && aspect.safeScaleX >= kMinimumSafeScaleX &&
        aspect.safeScaleX < 1.0f) {
        g_lastUpdateTick.store(GetTickCount(), std::memory_order_release);
        ApplyList(product, aspect);
    }
    return g_originalUpdate ? g_originalUpdate(product, delta) : 0;
}

BOOL CALLBACK InitializeOnce(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::ArbitraryAspectRatio)) {
        return TRUE;
    }
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;
    const auto target = image->At(kCrystariumUpdateRva,
                                  kCrystariumUpdatePrefix.size());
    if (!target || std::memcmp(target->data(),
                               kCrystariumUpdatePrefix.data(),
                               kCrystariumUpdatePrefix.size()) != 0) {
        return TRUE;
    }
    g_imageBase = reinterpret_cast<std::uintptr_t>(image->Bytes().data());
    g_updateDetour.Install(
        "ff13-2-crystarium-character-list",
        const_cast<std::byte*>(target->data()),
        reinterpret_cast<void*>(&CrystariumUpdateHook),
        kCrystariumUpdatePrefix,
        reinterpret_cast<void**>(&g_originalUpdate));
    return TRUE;
}

} // namespace

display::ScissorRect CorrectScissor(
    display::ScissorRect source, display::ScissorRect corrected,
    const display::AspectRatio& aspect) {
    if (!aspect.valid || aspect.safeScaleX >= 1.0f ||
        source.left != 0) {
        return corrected;
    }
    const DWORD last = g_lastUpdateTick.load(std::memory_order_acquire);
    if (!last || GetTickCount() - last > kActiveGraceMs) return corrected;

    const double scale = static_cast<double>(aspect.height) /
        kReferenceHeight;
    const auto matches = [scale](int value, int authored) {
        return std::fabs(value - authored * scale) <= 1.5;
    };
    const bool listClip = matches(source.top, kScissorTop) &&
        matches(source.bottom, kScissorBottom) &&
        source.right > 0 &&
        source.right <= kScissorMaximumRight * scale + 1.5;
    const bool innerClip = source.top == 0 &&
        matches(source.right, kInnerScissorRight) &&
        matches(source.bottom, kInnerScissorBottom);
    if (!listClip && !innerClip) {
        return corrected;
    }
    corrected.left = 0;
    return corrected;
}

bool Initialize() {
    InitOnceExecuteOnce(&g_once, &InitializeOnce, nullptr, nullptr);
    return g_updateDetour.IsInstalled();
}

} // namespace novafix::game::xiii2_crystarium_list
