#pragma once

#include "display/aspect_ratio.h"
#include "game/core/image_view.h"

#include <windows.h>

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace novafix::game::ff13_ui {

constexpr std::uint32_t Rva(std::uint32_t va) { return va - 0x400000u; }

constexpr std::uint32_t kNodeFlagSkip      = 0x01u;
constexpr std::uint32_t kNodeFlagDirty     = 0x04u;
constexpr std::uint32_t kNodeFlagPropagate = 0x08u;

// Shared FF13 GUI global & vtable RVAs (based on default 0x400000 image base).
constexpr std::uint32_t kGuiManagerPointerRva        = Rva(0x2826A4Cu);
constexpr std::uint32_t kMainMenuProductVtableRva    = Rva(0x11549A8u);
constexpr std::uint32_t kMissionListProductVtableRva = Rva(0x1152578u);
constexpr std::uint32_t kMissionListVtableRva        = Rva(0x1152708u);
constexpr std::uint32_t kSettingsListVtableRva       = Rva(0x114DAF0u);
constexpr std::uint32_t kPartyStatusValueVtableRva   = Rva(0x1148098u);
constexpr std::uint32_t kBackdropVtableRva           = Rva(0x119F880u);
constexpr std::uint32_t kNodeGroupVtableRva          = Rva(0x119C470u);
constexpr std::uint32_t kNodeBackingVtableRva        = Rva(0x119FBB0u);
constexpr std::uint32_t kSharedOverlayVtableRva      = Rva(0x119F010u);

constexpr std::size_t kMissionListOffset      = 0x70u;
constexpr std::size_t kMissionListWidthOffset = 0x1170u;
constexpr int kMissionCollapsedWidth          = 510;
constexpr int kMissionExpandedWidth           = 1280;

struct GuiNode {
    void* vtable;             // +0x00
    GuiNode* parent;          // +0x04
    GuiNode* firstChild;      // +0x08
    BYTE pad_0C[0x08];
    GuiNode* nextSibling;     // +0x14
    float worldMatrix[16];    // +0x18 ([12] = worldX @ +0x48, [13] = worldY @ +0x4C)
    float secondaryMatrix[16];// +0x58
    BYTE pad_98[0x10];
    float posX;               // +0xA8
    float posY;               // +0xAC
    BYTE pad_B0[0x10];
    std::int32_t resourceId;  // +0xC0
    BYTE pad_C4[0x04];
    void* owner;              // +0xC8
    std::uint32_t dirtyFlags; // +0xCC

    float& WorldX() { return worldMatrix[12]; }
    float& WorldY() { return worldMatrix[13]; }
    float WorldX() const { return worldMatrix[12]; }
    float WorldY() const { return worldMatrix[13]; }
};
static_assert(sizeof(GuiNode) == 0xD0u);
static_assert(offsetof(GuiNode, parent)          == 0x04u);
static_assert(offsetof(GuiNode, firstChild)      == 0x08u);
static_assert(offsetof(GuiNode, nextSibling)     == 0x14u);
static_assert(offsetof(GuiNode, worldMatrix)     == 0x18u);
static_assert(offsetof(GuiNode, worldMatrix) + 12u * sizeof(float) == 0x48u);
static_assert(offsetof(GuiNode, worldMatrix) + 13u * sizeof(float) == 0x4Cu);
static_assert(offsetof(GuiNode, secondaryMatrix) == 0x58u);
static_assert(offsetof(GuiNode, posX)            == 0xA8u);
static_assert(offsetof(GuiNode, posY)            == 0xACu);
static_assert(offsetof(GuiNode, resourceId)      == 0xC0u);
static_assert(offsetof(GuiNode, owner)           == 0xC8u);
static_assert(offsetof(GuiNode, dirtyFlags)      == 0xCCu);

struct GuiProduct {
    void** vtable;            // +0x00 (slot 62 / +0xF8 = Update)
    BYTE pad_04[0x04];
    GuiProduct* next;         // +0x08
    BYTE pad_0C[0x28];
    GuiNode* root;            // +0x34
    BYTE pad_38[0x02];
    std::uint8_t state;       // +0x3A
    BYTE pad_3B[0x11];
    void* resource;           // +0x4C
};
static_assert(offsetof(GuiProduct, next)     == 0x08u);
static_assert(offsetof(GuiProduct, root)     == 0x34u);
static_assert(offsetof(GuiProduct, state)    == 0x3Au);
static_assert(offsetof(GuiProduct, resource) == 0x4Cu);

struct GuiManager {
    BYTE pad_00[712];
    GuiProduct* products;            // +712 (0x2C8)
    BYTE pad_2CC[8];
    GuiProduct* focusedProduct;      // +724 (0x2D4)
    BYTE pad_2D8[2252 - 728];
    void* battleResource;            // +2252 (0x8CC)
    BYTE pad_8D0[2288 - 2256];
    void* subLocationResource;       // +2288 (0x8F0)
};
static_assert(offsetof(GuiManager, products)            == 712u);
static_assert(offsetof(GuiManager, focusedProduct)      == 724u);
static_assert(offsetof(GuiManager, battleResource)      == 2252u);
static_assert(offsetof(GuiManager, subLocationResource) == 2288u);

enum class ColumnSide : int { Left = -1, Center = 0, Right = 1 };

template <typename T>
inline T& Field(void* object, std::size_t offset) {
    return *reinterpret_cast<T*>(static_cast<std::byte*>(object) + offset);
}

inline std::uintptr_t VtableRva(const void* obj, std::uintptr_t imageBase) {
    if (!obj || imageBase == 0u) return 0u;
    const auto vt = *reinterpret_cast<const std::uintptr_t*>(obj);
    return vt >= imageBase ? vt - imageBase : 0u;
}

inline void* Target(const ImageView& image, std::uint32_t rva) {
    const auto range = image.At(rva, 1u);
    return range ? const_cast<std::byte*>(range->data()) : nullptr;
}

inline float HorizontalGutter(const display::AspectRatio& aspect) {
    if (!aspect.valid || !std::isfinite(aspect.safeScaleX) ||
        aspect.safeScaleX <= 0.0f || aspect.safeScaleX >= 1.0f) {
        return 0.0f;
    }
    const float gutter = 640.0f * (1.0f / aspect.safeScaleX - 1.0f);
    return std::isfinite(gutter) ? gutter : 0.0f;
}

inline float VerticalGutter(const display::AspectRatio& aspect) {
    if (!aspect.valid || !std::isfinite(aspect.safeScaleY) ||
        aspect.safeScaleY <= 0.0f || aspect.safeScaleY >= 1.0f) {
        return 0.0f;
    }
    const float gutter = 360.0f * (1.0f / aspect.safeScaleY - 1.0f);
    return std::isfinite(gutter) ? gutter : 0.0f;
}

inline float HorizontalColumnOffset(const display::AspectRatio& aspect,
                                    ColumnSide side) {
    if (side == ColumnSide::Center) return 0.0f;
    return HorizontalGutter(aspect) * static_cast<int>(side);
}

inline void ScaleNodeX(GuiNode* node, float scaleX) {
    node->worldMatrix[0] *= scaleX;
    node->worldMatrix[4] *= scaleX;
    node->worldMatrix[8] *= scaleX;
    node->WorldX() = 640.0f + (node->WorldX() - 640.0f) * scaleX;
}

inline void ScaleNodeY(GuiNode* node, float scaleY) {
    node->worldMatrix[1] *= scaleY;
    node->worldMatrix[5] *= scaleY;
    node->worldMatrix[9] *= scaleY;
    node->WorldY() = 360.0f + (node->WorldY() - 360.0f) * scaleY;
}

inline void ScaleNodeXY(GuiNode* node, float scaleX, float scaleY) {
    ScaleNodeX(node, scaleX);
    ScaleNodeY(node, scaleY);
}

} // namespace novafix::game::ff13_ui
