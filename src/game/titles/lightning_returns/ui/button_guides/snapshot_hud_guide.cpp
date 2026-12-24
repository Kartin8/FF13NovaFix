#include "game/titles/lightning_returns/ui/button_guides/snapshot_hud_guide.h"

#include "game/shared/crystal_language.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace novafix::game::lr_prompt_guides::snapshot_hud_guide {
namespace {

constexpr std::size_t kGuiProductParentOffset = 0x04u;
constexpr std::size_t kGuiProductFirstChildOffset = 0x08u;
constexpr std::size_t kGuiProductLastChildOffset = 0x0Cu;
constexpr std::size_t kGuiProductPreviousSiblingOffset = 0x10u;
constexpr std::size_t kGuiProductNextSiblingOffset = 0x14u;
constexpr std::size_t kGuiProductTransformOffset = 0x58u;
constexpr std::size_t kGuiProductTransformBytes = 0x40u;
constexpr std::size_t kGuiProductPositionXOffset = 0x58u;
constexpr std::size_t kGuiProductPositionYOffset = 0x5Cu;
constexpr std::size_t kGuiProductDirtyFlagsOffset = 0xA4u;
constexpr std::size_t kGuiProductNodeIdOffset = 0x9Cu;
constexpr std::size_t kCameraLayoutFactoryOffset = 0x58u;
constexpr int kCameraLayoutPrefabId = 3033;
constexpr int kLightningRowNodeId = 3044;
constexpr int kTakeRowNodeId = 3091;
constexpr std::size_t kTextLabelInnerPositionXOffset = 0x11Cu;
constexpr std::size_t kTextLabelMeasuredWidthOffset = 0x1E0u;
constexpr std::size_t kTextLabelFontConfigOffset = 0x1FCu;
constexpr std::size_t kFontPixelSizeOffset = 0x08u;
constexpr std::size_t kTextLabelInitWidthOffset = 0x200u;
constexpr std::size_t kTextLabelInitHeightOffset = 0x202u;
constexpr std::size_t kTextLabelFlagsOffset = 0x210u;
constexpr std::size_t kTextLabelPrimaryColorOffset = 0x358u;
constexpr std::size_t kTextLabelSecondaryColorOffset = 0x35Cu;
constexpr std::size_t kTextLabelTertiaryColorOffset = 0x360u;
constexpr std::size_t kTextLabelAlignmentWidthOffset = 0x36Cu;
constexpr std::size_t kTextLabelAlignmentHeightOffset = 0x36Eu;
constexpr std::size_t kTextLabelTailOffset = 0x370u;
constexpr std::size_t kTextLabelObjectBytes = 0x37Cu;
constexpr std::size_t kGuiComponentObjectBytes = 0xC4u;
constexpr unsigned int kButtonCode = 0xF143u;
constexpr int kLightningGuideNodeId = 3046;
constexpr int kTakeGuideNodeId = 3094;
constexpr std::size_t kCameraLayoutRootOffset = 0x9Cu;
constexpr int kRightTextAlignment = 4;
constexpr float kAuthoredOffsetX = 15.0f;
constexpr short kMissingGameGlyph = 0x25A1;

// Ordered by settings::InterfaceLanguage (English at index 0).
constexpr std::array<const wchar_t*, 8> kLocalizedTexts{{
    L" Show/hide HUD",                          // English
    L" HUD\x306E\x8868\x793A/\x975E\x8868\x793A", // Japanese
    L" HUD ein-/ausblenden",                    // German
    L" Afficher/masquer l'ATH",                 // French
    L" Mostra/nascondi HUD",                    // Italian
    L" Mostrar/ocultar HUD",                    // Spanish
    L" HUD \xD45C\xC2DC/\xC228\xAE30\xAE30",    // Korean
    L" \x986F\x793A/\x96B1\x85CF HUD",          // Traditional Chinese
}};

using VirtualNoArgumentFn = void* (__thiscall*)(void*);
using VirtualDestructorFn = int (__thiscall*)(void*, int);

template <typename T>
bool ReadObjectField(void* object, std::size_t offset, T& value) {
    if (!object) return false;
    std::memcpy(&value, static_cast<std::byte*>(object) + offset,
                sizeof(value));
    return true;
}

void DestroyUnattachedGuiProduct(void* product) {
    if (!product) return;

    void* vtable{};
    std::memcpy(&vtable, product, sizeof(vtable));
    if (!vtable) return;

    VirtualDestructorFn destructor{};
    std::memcpy(&destructor, vtable, sizeof(destructor));
    if (destructor) destructor(product, 1);
}

bool DetachOwnedChild(void* parent, void* child) {
    if (!parent || !child) return false;

    void* prev{};
    void* next{};
    ReadObjectField(child, kGuiProductPreviousSiblingOffset, prev);
    ReadObjectField(child, kGuiProductNextSiblingOffset, next);

    if (prev) {
        std::memcpy(static_cast<std::byte*>(prev) + kGuiProductNextSiblingOffset,
                    &next, sizeof(next));
    } else {
        std::memcpy(static_cast<std::byte*>(parent) + kGuiProductFirstChildOffset,
                    &next, sizeof(next));
    }
    if (next) {
        std::memcpy(static_cast<std::byte*>(next) + kGuiProductPreviousSiblingOffset,
                    &prev, sizeof(prev));
    } else {
        std::memcpy(static_cast<std::byte*>(parent) + kGuiProductLastChildOffset,
                    &prev, sizeof(prev));
    }

    void* nullPtr = nullptr;
    auto* const childBytes = static_cast<std::byte*>(child);
    std::memcpy(childBytes + kGuiProductParentOffset, &nullPtr, sizeof(nullPtr));
    std::memcpy(childBytes + kGuiProductPreviousSiblingOffset, &nullPtr, sizeof(nullPtr));
    std::memcpy(childBytes + kGuiProductNextSiblingOffset, &nullPtr, sizeof(nullPtr));
    return true;
}

void ClearSubtreeNodeIds(void* node) {
    if (!node) return;
    const std::int32_t clearedId = -1;
    std::memcpy(static_cast<std::byte*>(node) + kGuiProductNodeIdOffset,
                &clearedId, sizeof(clearedId));
    void* child{};
    ReadObjectField(node, kGuiProductFirstChildOffset, child);
    while (child) {
        void* next{};
        ReadObjectField(child, kGuiProductNextSiblingOffset, next);
        ClearSubtreeNodeIds(child);
        child = next;
    }
}

bool AttachOwnedChild(void* parent, void* child) {
    if (!parent || !child) return false;

    void* previousSibling{};
    std::memcpy(&previousSibling,
                static_cast<std::byte*>(parent) +
                    kGuiProductLastChildOffset,
                sizeof(previousSibling));

    auto* const childBytes = static_cast<std::byte*>(child);
    std::memcpy(childBytes + kGuiProductPreviousSiblingOffset,
                &previousSibling, sizeof(previousSibling));
    std::memcpy(childBytes + kGuiProductParentOffset, &parent, sizeof(parent));
    if (previousSibling) {
        std::memcpy(static_cast<std::byte*>(previousSibling) +
                        kGuiProductNextSiblingOffset,
                    &child, sizeof(child));
    } else {
        std::memcpy(static_cast<std::byte*>(parent) +
                        kGuiProductFirstChildOffset,
                    &child, sizeof(child));
    }
    std::memcpy(static_cast<std::byte*>(parent) +
                    kGuiProductLastChildOffset,
                &child, sizeof(child));
    return true;
}

void* CallVirtualNoArgument(void* object, std::size_t methodOffset) {
    if (!object) return nullptr;

    void* vtable{};
    std::memcpy(&vtable, object, sizeof(vtable));
    if (!vtable) return nullptr;

    VirtualNoArgumentFn method{};
    std::memcpy(&method, static_cast<std::byte*>(vtable) + methodOffset,
                sizeof(method));
    return method ? method(object) : nullptr;
}

float NativeGuideRowAdvance(void* lightningNode, void* takeNode,
                            void* originalLabel) {
    if (lightningNode && takeNode) {
        float lightningY{};
        float takeY{};
        if (ReadObjectField(lightningNode, kGuiProductPositionYOffset,
                            lightningY) &&
            ReadObjectField(takeNode, kGuiProductPositionYOffset, takeY)) {
            const float authoredAdvance = takeY - lightningY;
            if (authoredAdvance >= 8.0f && authoredAdvance <= 96.0f) {
                return authoredAdvance;
            }
        }
    }

    void* fontConfig{};
    std::int32_t fontSize{};
    if (ReadObjectField(originalLabel, kTextLabelFontConfigOffset,
                        fontConfig) &&
        fontConfig &&
        ReadObjectField(fontConfig, kFontPixelSizeOffset, fontSize) &&
        fontSize > 0 && fontSize <= 128) {
        return static_cast<float>(fontSize + 4);
    }

    short initialHeight{};
    if (ReadObjectField(originalLabel, kTextLabelInitHeightOffset,
                        initialHeight) &&
        initialHeight > 0 && initialHeight <= 128) {
        return static_cast<float>(initialHeight + 4);
    }
    return 32.0f;
}

float NativeGuideRowStepX(void* lightningLabel, void* takeLabel) {
    float lightningInnerX{};
    float takeInnerX{};
    if (!ReadObjectField(lightningLabel, kTextLabelInnerPositionXOffset,
                         lightningInnerX) ||
        !ReadObjectField(takeLabel, kTextLabelInnerPositionXOffset,
                         takeInnerX)) {
        return 0.0f;
    }

    const float step = lightningInnerX - takeInnerX;
    return step >= -96.0f && step <= 96.0f ? step : 0.0f;
}

const wchar_t* CurrentGuideText(const NativeApi& api) {
    const int language = api.gameLanguage ? api.gameLanguage() : 1;
    return LookupByNativeLanguageId(kLocalizedTexts, language);
}

bool BuildSource(const NativeApi& api, CreatedGuide& created) {
    const wchar_t* const localizedText = CurrentGuideText(api);
    created.source = {};
    created.sourceByteCount = 0u;
    if (!api.wideToText || !localizedText) return false;

    const int textBytes =
        api.wideToText(nullptr, localizedText, kMissingGameGlyph);
    if (textBytes <= 0 ||
        static_cast<std::size_t>(textBytes) + 3u > created.source.size()) {
        return false;
    }

    created.source[0] = std::byte{static_cast<unsigned char>(
        kButtonCode >> 8u)};
    created.source[1] = std::byte{static_cast<unsigned char>(
        kButtonCode & 0xFFu)};
    const int converted = api.wideToText(
        reinterpret_cast<char*>(created.source.data() + 2u),
        localizedText, kMissingGameGlyph);
    if (converted != textBytes) {
        created.source = {};
        return false;
    }

    created.sourceByteCount = static_cast<std::uint16_t>(textBytes + 3u);
    return true;
}

} // namespace

float AlignLeftOrigin(void* container, float baseX, void* referenceLabel,
                      void* standaloneLabel, float authoredRowStepX) {
    float referenceInnerX{};
    float standaloneInnerX{};
    if (!ReadObjectField(referenceLabel, kTextLabelInnerPositionXOffset,
                         referenceInnerX) ||
        !ReadObjectField(standaloneLabel, kTextLabelInnerPositionXOffset,
                         standaloneInnerX)) {
        return 0.0f;
    }

    const float adjustment =
        referenceInnerX - standaloneInnerX + authoredRowStepX;
    if (adjustment < -512.0f || adjustment > 512.0f) return 0.0f;

    const float alignedX = baseX + adjustment;
    std::memcpy(static_cast<std::byte*>(container) +
                    kGuiProductPositionXOffset,
                &alignedX, sizeof(alignedX));
    auto* const dirtyFlags = reinterpret_cast<std::uint32_t*>(
        static_cast<std::byte*>(container) + kGuiProductDirtyFlagsOffset);
    *dirtyFlags |= 4u;
    return adjustment;
}

bool Create(void* camera, const NativeApi& api, CreatedGuide& created) {
    created = {};
    if (!camera || !api.layoutNodeFind || !api.textLabelRebuild ||
        !api.guiTextLabelVtable || !api.gameLanguage || !api.wideToText) {
        return false;
    }

    void* layoutRoot{};
    std::memcpy(&layoutRoot,
                static_cast<std::byte*>(camera) + kCameraLayoutRootOffset,
                sizeof(layoutRoot));
    void* const layoutNode =
        api.layoutNodeFind(layoutRoot, kLightningGuideNodeId);
    void* const takeLayoutNode =
        api.layoutNodeFind(layoutRoot, kTakeGuideNodeId);
    void* layoutParent{};
    ReadObjectField(layoutNode, kGuiProductParentOffset, layoutParent);
    void* const nodePayload = CallVirtualNoArgument(layoutNode, 16u);
    void* const originalLabel = CallVirtualNoArgument(nodePayload, 72u);
    void* const takeNodePayload =
        CallVirtualNoArgument(takeLayoutNode, 16u);
    void* const takeLabel = CallVirtualNoArgument(takeNodePayload, 72u);
    if (!layoutNode || !layoutParent || !originalLabel) {
        return false;
    }

    if (!BuildSource(api, created)) {
        return false;
    }

    // clone the whole authored row (3044) so our extra HUD guide gets the same
    // slanted black backing plate as the 5 native rows
    void* layoutFactory{};
    if (api.layoutCreate &&
        ReadObjectField(camera, kCameraLayoutFactoryOffset, layoutFactory) &&
        layoutFactory) {
        void* const lightningRow =
            api.layoutNodeFind(layoutRoot, kLightningRowNodeId);
        void* rowParent{};
        ReadObjectField(lightningRow, kGuiProductParentOffset, rowParent);
        if (lightningRow && rowParent) {
            void* const takeRow =
                api.layoutNodeFind(layoutRoot, kTakeRowNodeId);
            void* const tempRoot =
                api.layoutCreate(layoutFactory, kCameraLayoutPrefabId);
            void* const clonedRow = tempRoot
                ? api.layoutNodeFind(tempRoot, kLightningRowNodeId)
                : nullptr;
            void* clonedRowParent{};
            ReadObjectField(clonedRow, kGuiProductParentOffset, clonedRowParent);
            void* const clonedLabelNode = clonedRow
                ? api.layoutNodeFind(clonedRow, kLightningGuideNodeId)
                : nullptr;
            void* const clonedPayload =
                CallVirtualNoArgument(clonedLabelNode, 16u);
            void* const clonedLabel = CallVirtualNoArgument(clonedPayload, 72u);

            void* clonedVtable{};
            if (clonedRow && clonedRowParent && clonedLabelNode &&
                clonedLabel &&
                ReadObjectField(clonedLabel, 0u, clonedVtable) &&
                clonedVtable) {
                DetachOwnedChild(clonedRowParent, clonedRow);
                DestroyUnattachedGuiProduct(tempRoot);
                ClearSubtreeNodeIds(clonedRow);

                auto* const clonedRowBytes = static_cast<std::byte*>(clonedRow);
                std::memcpy(clonedRowBytes + kGuiProductTransformOffset,
                            static_cast<std::byte*>(lightningRow) +
                                kGuiProductTransformOffset,
                            kGuiProductTransformBytes);

                float rowX{};
                float rowY{};
                ReadObjectField(lightningRow, kGuiProductPositionXOffset, rowX);
                ReadObjectField(lightningRow, kGuiProductPositionYOffset, rowY);
                float stepX = 16.0f;
                float stepY = 24.0f;
                if (takeRow) {
                    float takeX{};
                    float takeY{};
                    if (ReadObjectField(takeRow, kGuiProductPositionXOffset, takeX) &&
                        ReadObjectField(takeRow, kGuiProductPositionYOffset, takeY)) {
                        const float dx = rowX - takeX;
                        const float dy = takeY - rowY;
                        if (dx >= -64.0f && dx <= 64.0f) stepX = dx;
                        if (dy >= 8.0f && dy <= 96.0f) stepY = dy;
                    }
                }
                rowX += stepX;
                rowY -= stepY;
                std::memcpy(clonedRowBytes + kGuiProductPositionXOffset, &rowX, sizeof(rowX));
                std::memcpy(clonedRowBytes + kGuiProductPositionYOffset, &rowY, sizeof(rowY));
                *reinterpret_cast<std::uint32_t*>(
                    clonedRowBytes + kGuiProductDirtyFlagsOffset) |= 4u;

                api.textLabelRebuild(clonedLabel, created.source.data(), 0);
                float labelBaseX{};
                ReadObjectField(clonedLabelNode, kGuiProductPositionXOffset, labelBaseX);
                (void)AlignLeftOrigin(
                    clonedLabelNode, labelBaseX, originalLabel, clonedLabel, 0.0f);
                *reinterpret_cast<std::uint32_t*>(
                    static_cast<std::byte*>(clonedLabel) + kGuiProductDirtyFlagsOffset) |= 4u;

                if (AttachOwnedChild(rowParent, clonedRow)) {
                    created.label = clonedLabel;
                    created.vtable = clonedVtable;
                    created.alignmentContainer = clonedLabelNode;
                    created.alignmentReferenceLabel = originalLabel;
                    created.alignmentBaseX = labelBaseX;
                    created.alignmentRowStepX = 0.0f;
                    return true;
                }
                DestroyUnattachedGuiProduct(clonedRow);
            } else if (tempRoot) {
                DestroyUnattachedGuiProduct(tempRoot);
            }
        }
    }

    if (!api.allocate || !api.guiComponentConstructor ||
        !api.textLabelBaseConstructor || !api.textLabelTailConstructor ||
        !api.textLabelInitialize || !api.textLabelGeometry) {
        return false;
    }

    void* originalVtable{};
    void* fontConfig{};
    short initialWidth{};
    short initialHeight{};
    short textFlags{};
    short alignmentWidth{};
    short alignmentHeight{};
    std::uint32_t primaryColor{};
    std::uint32_t secondaryColor{};
    std::uint32_t tertiaryColor{};
    if (!ReadObjectField(originalLabel, 0u, originalVtable) ||
        !originalVtable ||
        !ReadObjectField(originalLabel, kTextLabelFontConfigOffset,
                         fontConfig) ||
        !ReadObjectField(originalLabel, kTextLabelInitWidthOffset,
                         initialWidth) ||
        !ReadObjectField(originalLabel, kTextLabelInitHeightOffset,
                         initialHeight) ||
        !ReadObjectField(originalLabel, kTextLabelFlagsOffset, textFlags) ||
        !ReadObjectField(originalLabel, kTextLabelAlignmentWidthOffset,
                         alignmentWidth) ||
        !ReadObjectField(originalLabel, kTextLabelAlignmentHeightOffset,
                         alignmentHeight) ||
        !ReadObjectField(originalLabel, kTextLabelPrimaryColorOffset,
                         primaryColor) ||
        !ReadObjectField(originalLabel, kTextLabelSecondaryColorOffset,
                         secondaryColor) ||
        !ReadObjectField(originalLabel, kTextLabelTertiaryColorOffset,
                         tertiaryColor) ||
        !fontConfig) {
        return false;
    }
    if (!api.guiTextLabelVtable) {
        return false;
    }

    void* const container = api.allocate(kGuiComponentObjectBytes);
    if (!container) return false;
    api.guiComponentConstructor(container);
    auto* const containerBytes = static_cast<std::byte*>(container);
    std::memcpy(containerBytes + kGuiProductTransformOffset,
                static_cast<std::byte*>(layoutNode) +
                    kGuiProductTransformOffset,
                kGuiProductTransformBytes);
    float containerY{};
    if (!ReadObjectField(container, kGuiProductPositionYOffset, containerY)) {
        DestroyUnattachedGuiProduct(container);
        return false;
    }
    const float rowAdvance =
        NativeGuideRowAdvance(layoutNode, takeLayoutNode, originalLabel);
    const float rowStepX = NativeGuideRowStepX(originalLabel, takeLabel);
    containerY -= rowAdvance;
    std::memcpy(containerBytes + kGuiProductPositionYOffset, &containerY,
                sizeof(containerY));
    auto* const containerDirtyFlags = reinterpret_cast<std::uint32_t*>(
        containerBytes + kGuiProductDirtyFlagsOffset);
    *containerDirtyFlags |= 4u;

    void* const newLabel = api.allocate(kTextLabelObjectBytes);
    if (!newLabel) {
        DestroyUnattachedGuiProduct(container);
        return false;
    }
    api.textLabelBaseConstructor(newLabel);
    std::memcpy(newLabel, &api.guiTextLabelVtable,
                sizeof(api.guiTextLabelVtable));
    api.textLabelTailConstructor(
        static_cast<std::byte*>(newLabel) + kTextLabelTailOffset);
    api.textLabelInitialize(
        newLabel, fontConfig, initialWidth, initialHeight, 12, 1,
        static_cast<std::byte*>(newLabel) + kTextLabelTailOffset);

    auto* const originalBytes = static_cast<std::byte*>(originalLabel);
    auto* const newBytes = static_cast<std::byte*>(newLabel);
    std::memcpy(newBytes + kGuiProductTransformOffset,
                originalBytes + kGuiProductTransformOffset,
                kGuiProductTransformBytes);
    std::memcpy(newBytes + kTextLabelFlagsOffset, &textFlags,
                sizeof(textFlags));
    std::memcpy(newBytes + kTextLabelPrimaryColorOffset, &primaryColor,
                sizeof(primaryColor));
    std::memcpy(newBytes + kTextLabelSecondaryColorOffset, &secondaryColor,
                sizeof(secondaryColor));
    std::memcpy(newBytes + kTextLabelTertiaryColorOffset, &tertiaryColor,
                sizeof(tertiaryColor));

    api.textLabelRebuild(newLabel, created.source.data(), 0);
    int nativeWidth = alignmentWidth;
    if (nativeWidth <= 0) {
        float innerPositionX{};
        float measuredWidth{};
        float horizontalScale{};
        if (ReadObjectField(originalLabel, kTextLabelInnerPositionXOffset,
                            innerPositionX) &&
            ReadObjectField(originalLabel, kTextLabelMeasuredWidthOffset,
                            measuredWidth) &&
            ReadObjectField(originalLabel, 0x78u, horizontalScale) &&
            horizontalScale > 0.0f) {
            nativeWidth = static_cast<int>(
                innerPositionX + measuredWidth * horizontalScale + 0.5f);
        }
    }
    if (nativeWidth <= 0) nativeWidth = 384;
    int nativeHeight = alignmentHeight;
    if (nativeHeight <= 0) {
        nativeHeight = static_cast<int>(rowAdvance - 4.0f);
    }
    api.textLabelGeometry(
        newLabel, kRightTextAlignment, nativeWidth, nativeHeight);

    float containerX{};
    ReadObjectField(container, kGuiProductPositionXOffset, containerX);
    const float fallbackRowStepX = rowStepX + kAuthoredOffsetX;
    (void)AlignLeftOrigin(
        container, containerX, originalLabel, newLabel, fallbackRowStepX);
    auto* const dirtyFlags = reinterpret_cast<std::uint32_t*>(
        newBytes + kGuiProductDirtyFlagsOffset);
    *dirtyFlags |= 4u;

    if (!AttachOwnedChild(container, newLabel)) {
        DestroyUnattachedGuiProduct(newLabel);
        DestroyUnattachedGuiProduct(container);
        return false;
    }
    if (!AttachOwnedChild(layoutParent, container)) {
        DestroyUnattachedGuiProduct(container);
        return false;
    }

    created.label = newLabel;
    created.vtable = api.guiTextLabelVtable;
    created.alignmentContainer = container;
    created.alignmentReferenceLabel = originalLabel;
    created.alignmentBaseX = containerX;
    created.alignmentRowStepX = fallbackRowStepX;
    return true;
}

} // namespace novafix::game::lr_prompt_guides::snapshot_hud_guide
