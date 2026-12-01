#pragma once

#include <stddef.h>
#include <stdint.h>
#include <windows.h>

#include <span>

namespace novafix::game::xiii2_ui {

constexpr uint32_t RVA(uint32_t va) { return va - 0x400000u; }

constexpr uint32_t kNodeFlagSkip      = 0x01u;
constexpr uint32_t kNodeFlagDirty     = 0x04u;
constexpr uint32_t kNodeFlagPropagate = 0x08u;

struct GuiNode {
    void*    vtable;        // +0x00
    GuiNode* parent;        // +0x04
    GuiNode* firstChild;    // +0x08
    BYTE     pad_0C[0x08];
    GuiNode* nextSibling;   // +0x14
    BYTE     pad_18[0x34];
    float    worldY;        // +0x4C
    BYTE     pad_50[0x18];
    float    scaleX;        // +0x68
    BYTE     pad_6C[0x3C];
    float    posX;          // +0xA8
    float    posY;          // +0xAC
    BYTE     pad_B0[0x10];
    uint32_t nodeId;        // +0xC0
    BYTE     pad_C4[0x08];
    uint32_t flags;         // +0xCC
    BYTE     pad_D0[0x44];
    int32_t  clipWidth;     // +0x114 (ScrollWindow)
    int32_t  clipHeight;    // +0x118 (ScrollWindow)
};
static_assert(offsetof(GuiNode, parent)      == 0x04);
static_assert(offsetof(GuiNode, firstChild)  == 0x08);
static_assert(offsetof(GuiNode, nextSibling) == 0x14);
static_assert(offsetof(GuiNode, worldY)      == 0x4C);
static_assert(offsetof(GuiNode, scaleX)      == 0x68);
static_assert(offsetof(GuiNode, posX)        == 0xA8);
static_assert(offsetof(GuiNode, posY)        == 0xAC);
static_assert(offsetof(GuiNode, nodeId)      == 0xC0);
static_assert(offsetof(GuiNode, flags)       == 0xCC);
static_assert(offsetof(GuiNode, clipWidth)   == 276);
static_assert(offsetof(GuiNode, clipHeight)  == 280);

struct GuiProduct {
    void*       vtable;     // +0x00
    BYTE        pad_04[0x04];
    GuiProduct* next;       // +0x08
    BYTE        pad_0C[0x28];
    GuiNode*    root;       // +0x34
};
static_assert(offsetof(GuiProduct, next) == 0x08);
static_assert(offsetof(GuiProduct, root) == 0x34);

struct GuiManager {
    BYTE        pad_00[996];
    GuiProduct* products;       // +996
    BYTE        pad_3E8[8];
    GuiProduct* focusedProduct; // +1008
};
static_assert(offsetof(GuiManager, products)       == 996);
static_assert(offsetof(GuiManager, focusedProduct) == 1008);

inline uintptr_t VtableRva(const void* obj, uintptr_t imageBase) {
    const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(obj);
    return vt >= imageBase ? vt - imageBase : 0;
}

template <size_t N>
inline std::span<const std::byte> ByteSpan(const BYTE (&arr)[N]) {
    return { reinterpret_cast<const std::byte*>(arr), N };
}

} // namespace novafix::game::xiii2_ui
