#include "game/titles/lightning_returns/ui/button_guides/snapshot_hud_guide.h"

#include "game/shared/crystal_language.h"
#include "game/titles/lightning_returns/ui/message_window.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::lr_prompt_guides::snapshot_hud_guide {
namespace {

constexpr int kCameraLayoutPrefabId = 3033;
constexpr int kLightningRowNodeId = 3044;
constexpr int kLightningGuideNodeId = 3046;
constexpr int kTakeRowNodeId = 3091;
constexpr unsigned int kButtonYCode = 0xF143u;

struct GuiNode {
    void** vtable;            // +0x00
    GuiNode* parent;          // +0x04
    GuiNode* firstChild;      // +0x08
    GuiNode* lastChild;       // +0x0C
    GuiNode* prevSibling;     // +0x10
    GuiNode* nextSibling;     // +0x14
    BYTE pad_18[0x40];
    float posX;               // +0x58 (start of 0x40-byte transform block)
    float posY;               // +0x5C
    BYTE transformTail[0x38]; // +0x60..0x97
    BYTE pad_98[4];
    int32_t nodeId;           // +0x9C
    BYTE pad_A0[4];
    uint32_t dirtyFlags;      // +0xA4
};
static_assert(offsetof(GuiNode, parent) == 0x04u);
static_assert(offsetof(GuiNode, firstChild) == 0x08u);
static_assert(offsetof(GuiNode, lastChild) == 0x0Cu);
static_assert(offsetof(GuiNode, prevSibling) == 0x10u);
static_assert(offsetof(GuiNode, nextSibling) == 0x14u);
static_assert(offsetof(GuiNode, posX) == 0x58u);
static_assert(offsetof(GuiNode, posY) == 0x5Cu);
static_assert(offsetof(GuiNode, nodeId) == 0x9Cu);
static_assert(offsetof(GuiNode, dirtyFlags) == 0xA4u);
static_assert(sizeof(GuiNode) == 0xA8u);

struct GuiLabelNode {
    GuiNode node;             // +0x00..0xA7
    BYTE pad_A8[0x74];
    float innerPosX;          // +0x11C
};
static_assert(offsetof(GuiLabelNode, innerPosX) == 0x11Cu);

struct SnsCameraLayout {
    BYTE pad_00[0x58];
    void* layoutFactory;      // +0x58
    BYTE pad_5C[0x40];
    GuiNode* hudPrefab;       // +0x9C
};
static_assert(offsetof(SnsCameraLayout, layoutFactory) == 0x58u);
static_assert(offsetof(SnsCameraLayout, hudPrefab) == 0x9Cu);

// Ordered by settings::InterfaceLanguage (English at index 0).
constexpr const wchar_t* kLocalizedTexts[8] = {
    L" Show/hide HUD",                             // English
    L" HUD\x306E\x8868\x793A/\x975E\x8868\x793A", // Japanese
    L" HUD ein-/ausblenden",                       // German
    L" Afficher/masquer l'ATH",                    // French
    L" Mostra/nascondi HUD",                       // Italian
    L" Mostrar/ocultar HUD",                       // Spanish
    L" HUD \xD45C\xC2DC/\xC228\xAE30\xAE30",       // Korean
    L" \x986F\x793A/\x96B1\x85CF HUD",             // Traditional Chinese
};

using VirtualNoArgFn = void* (__thiscall*)(void*);
using VirtualDestructorFn = int (__thiscall*)(void*, int);

void* CallVirtualNoArg(void* object, size_t byteOffset) {
    if (!object) return nullptr;
    void** const vtable = *static_cast<void***>(object);
    if (!vtable) return nullptr;
    const auto method = reinterpret_cast<VirtualNoArgFn>(
        vtable[byteOffset / sizeof(void*)]);
    return method ? method(object) : nullptr;
}

void DestroyUnattachedNode(GuiNode* node) {
    if (!node || !node->vtable) return;
    const auto dtor = reinterpret_cast<VirtualDestructorFn>(node->vtable[0]);
    if (dtor) dtor(node, 1);
}

void DetachOwnedChild(GuiNode* parent, GuiNode* child) {
    if (!parent || !child) return;

    GuiNode* const prev = child->prevSibling;
    GuiNode* const next = child->nextSibling;
    if (prev) {
        prev->nextSibling = next;
    } else {
        parent->firstChild = next;
    }
    if (next) {
        next->prevSibling = prev;
    } else {
        parent->lastChild = prev;
    }

    child->parent = nullptr;
    child->prevSibling = nullptr;
    child->nextSibling = nullptr;
}

bool AttachOwnedChild(GuiNode* parent, GuiNode* child) {
    if (!parent || !child) return false;

    GuiNode* const prev = parent->lastChild;
    child->prevSibling = prev;
    child->nextSibling = nullptr;
    child->parent = parent;
    if (prev) {
        prev->nextSibling = child;
    } else {
        parent->firstChild = child;
    }
    parent->lastChild = child;
    return true;
}

void ClearSubtreeNodeIds(GuiNode* node) {
    if (!node) return;
    node->nodeId = -1;
    for (GuiNode* child = node->firstChild; child;) {
        GuiNode* const next = child->nextSibling;
        ClearSubtreeNodeIds(child);
        child = next;
    }
}

bool BuildSource(CreatedGuide& created) {
    created.sourceByteCount = 0u;
    if (!lr_message_window::Available()) return false;

    const wchar_t* const text =
        LookupByNativeLanguageId(kLocalizedTexts, lr_message_window::Language());
    if (!text) return false;

    const int textBytes = lr_message_window::WideToGameText(nullptr, text);
    if (textBytes <= 0 ||
        static_cast<size_t>(textBytes) + 3u > sizeof(created.source)) {
        return false;
    }

    created.source[0] = static_cast<BYTE>(kButtonYCode >> 8u);
    created.source[1] = static_cast<BYTE>(kButtonYCode & 0xFFu);
    if (lr_message_window::WideToGameText(
            reinterpret_cast<char*>(created.source + 2u), text) != textBytes) {
        memset(created.source, 0, sizeof(created.source));
        return false;
    }

    created.sourceByteCount = static_cast<uint16_t>(textBytes + 3u);
    return true;
}

} // namespace

float AlignLeftOrigin(void* containerPtr, float baseX, void* referenceLabelPtr,
                      void* standaloneLabelPtr) {
    if (!containerPtr || !referenceLabelPtr || !standaloneLabelPtr) {
        return 0.0f;
    }

    auto* const container = static_cast<GuiNode*>(containerPtr);
    const auto* const refLabel =
        static_cast<const GuiLabelNode*>(referenceLabelPtr);
    const auto* const standaloneLabel =
        static_cast<const GuiLabelNode*>(standaloneLabelPtr);

    const float adjustment = refLabel->innerPosX - standaloneLabel->innerPosX;
    if (adjustment < -512.0f || adjustment > 512.0f) return 0.0f;

    container->posX = baseX + adjustment;
    container->dirtyFlags |= 4u;
    return adjustment;
}

bool Create(void* cameraPtr, const NativeApi& api, CreatedGuide& created) {
    created = {};
    if (!cameraPtr || !api.layoutNodeFind || !api.layoutCreate ||
        !api.textLabelRebuild) {
        return false;
    }

    auto* const camera = static_cast<SnsCameraLayout*>(cameraPtr);
    if (!camera->hudPrefab || !camera->layoutFactory) return false;

    auto* const layoutNode = static_cast<GuiNode*>(
        api.layoutNodeFind(camera->hudPrefab, kLightningGuideNodeId));
    void* const nodePayload = CallVirtualNoArg(layoutNode, 16u);
    auto* const originalLabel =
        static_cast<GuiLabelNode*>(CallVirtualNoArg(nodePayload, 72u));
    auto* const lightningRow = static_cast<GuiNode*>(
        api.layoutNodeFind(camera->hudPrefab, kLightningRowNodeId));
    if (!layoutNode || !originalLabel || !lightningRow ||
        !lightningRow->parent) {
        return false;
    }

    if (!BuildSource(created)) return false;

    // Clone the authored row (3044) so the extra guide keeps the native
    // slanted black backing plate.
    auto* const tempRoot = static_cast<GuiNode*>(
        api.layoutCreate(camera->layoutFactory, kCameraLayoutPrefabId));
    if (!tempRoot) return false;

    auto* const clonedRow = static_cast<GuiNode*>(
        api.layoutNodeFind(tempRoot, kLightningRowNodeId));
    auto* const clonedLabelNode = clonedRow
        ? static_cast<GuiNode*>(
              api.layoutNodeFind(clonedRow, kLightningGuideNodeId))
        : nullptr;
    void* const clonedPayload = CallVirtualNoArg(clonedLabelNode, 16u);
    auto* const clonedLabel =
        static_cast<GuiLabelNode*>(CallVirtualNoArg(clonedPayload, 72u));

    if (!clonedRow || !clonedRow->parent || !clonedLabelNode ||
        !clonedLabel || !clonedLabel->node.vtable) {
        DestroyUnattachedNode(tempRoot);
        return false;
    }

    DetachOwnedChild(clonedRow->parent, clonedRow);
    DestroyUnattachedNode(tempRoot);
    ClearSubtreeNodeIds(clonedRow);

    memcpy(&clonedRow->posX, &lightningRow->posX, 0x40u);

    float stepX = 16.0f;
    float stepY = 24.0f;
    if (const auto* const takeRow = static_cast<const GuiNode*>(
            api.layoutNodeFind(camera->hudPrefab, kTakeRowNodeId))) {
        const float dx = lightningRow->posX - takeRow->posX;
        const float dy = takeRow->posY - lightningRow->posY;
        if (dx >= -64.0f && dx <= 64.0f) stepX = dx;
        if (dy >= 8.0f && dy <= 96.0f) stepY = dy;
    }
    clonedRow->posX = lightningRow->posX + stepX;
    clonedRow->posY = lightningRow->posY - stepY;
    clonedRow->dirtyFlags |= 4u;

    api.textLabelRebuild(clonedLabel, created.source, 0);
    const float labelBaseX = clonedLabelNode->posX;
    (void)AlignLeftOrigin(
        clonedLabelNode, labelBaseX, originalLabel, clonedLabel);
    clonedLabel->node.dirtyFlags |= 4u;

    if (!AttachOwnedChild(lightningRow->parent, clonedRow)) {
        DestroyUnattachedNode(clonedRow);
        return false;
    }

    created.label = clonedLabel;
    created.vtable = clonedLabel->node.vtable;
    created.alignmentContainer = clonedLabelNode;
    created.alignmentReferenceLabel = originalLabel;
    created.alignmentBaseX = labelBaseX;
    return true;
}

} // namespace novafix::game::lr_prompt_guides::snapshot_hud_guide
