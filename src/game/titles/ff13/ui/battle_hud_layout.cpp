#include "game/titles/ff13/ui/battle_hud_layout.h"

#include "display/aspect_ratio.h"
#include "game/core/image_view.h"
#include "game/titles/ff13/ui/ff13_gui.h"
#include "patch/detour32.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace novafix::game::ff13_ui::battle_hud_layout {
namespace {

constexpr std::uint32_t kCursorProductVtableRva      = Rva(0x11499E8u);
constexpr std::uint32_t kLeftHeaderProductVtableRva  = Rva(0x11446D8u);
constexpr std::uint32_t kRightHeaderProductVtableRva = Rva(0x1142628u);
constexpr std::uint32_t kGestaltProductVtableRva     = Rva(0x1142D30u);
constexpr std::uint32_t kCursorTargetRva             = Rva(0x944150u);
constexpr float kLeftEdgeOverlap = 100.0f;
constexpr float kRightEdgeOverlap = 84.0f;
constexpr std::array<std::byte, 9> kCursorTargetPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC},
    std::byte{0x83}, std::byte{0xEC}, std::byte{0x1C},
    std::byte{0x89}, std::byte{0x4D}, std::byte{0xE4}};

using CursorTargetFn = int (__thiscall*)(void*, float, float, float, float);
patch::Detour32 g_cursorTargetDetour;
CursorTargetFn g_cursorTarget{};
GuiManager** g_guiManagerPointer{};
std::uintptr_t g_imageBase{};

struct Context {
    void* root{};
    float offsetX{};
    float offsetY{};
};
thread_local Context g_context{};

bool LowerHudProduct(std::uintptr_t vtableRva) {
    // Product roots, not individual authored strips: status icons and
    // mod-added descendants inherit one translation.
    switch (vtableRva) {
    case Rva(0x1146338u): // BtlTopCmd
    case Rva(0x11416B8u): // BtlAblList
    case Rva(0x1146A58u): // Techniques
    case Rva(0x1143B38u): // BtlItem
    case Rva(0x1145DA0u): // BtlTgtList
    case Rva(0x1142FD8u): // BtlForma (paradigm list)
    case Rva(0x11421E0u): // BtlCmdStk
    case Rva(0x1143400u): // BtlHpAtb
    case Rva(0x1144418u): // BtlOptInfo (portraits/descriptions)
    case Rva(0x11446D8u): // BtlOptName
    case Rva(0x1142628u): // BtlDriveBtn
    case Rva(0x1146CD0u): // BtlTpGauge
        return true;
    default: // Chain/stagger, target frames, world labels and result UI.
        return false;
    }
}

bool UpperHudProduct(std::uintptr_t vtableRva) {
    return vtableRva == Rva(0x1141B98u); // BtlChain/stagger
}

int __fastcall CursorTargetHook(void* cursor, void*, float x, float y,
                                float z, float weight) {
    const float gutter = VerticalGutter(display::CurrentAspectRatio());
    if (gutter == 0.0f) {
        return g_cursorTarget(cursor, x, y, z, weight);
    }
    if (cursor && weight != 0.0f && g_guiManagerPointer &&
        VtableRva(cursor, g_imageBase) == kCursorProductVtableRva) {
        GuiManager* const manager = *g_guiManagerPointer;
        if (manager) {
            GuiProduct* const focused = manager->focusedProduct;
            if (focused && LowerHudProduct(VtableRva(focused, g_imageBase))) {
                // The cursor getter returns authored/local coordinates,
                // while the menu root has already been translated. Battle
                // command products have no resource at +0x4C; use their
                // actual root transform rather than a resource-owner gate.
                GuiNode* const root = focused->root;
                if (root && VtableRva(root, g_imageBase) == kNodeGroupVtableRva) {
                    const float translation = root->WorldY() - root->posY;
                    if (std::isfinite(translation)) y += translation;
                }
            }
        }
    }
    return g_cursorTarget(cursor, x, y, z, weight);
}

} // namespace

ScopedProduct::ScopedProduct(
    void* productPtr, const display::AspectRatio& aspect,
    std::uintptr_t imageBase, void* battleResource)
    : previousRoot_(g_context.root),
      previousOffsetX_(g_context.offsetX),
      previousOffsetY_(g_context.offsetY) {
    g_context = {};
    if (!productPtr || !aspect.valid || imageBase == 0u) return;

    const float gutterX = HorizontalGutter(aspect);
    const float gutterY = VerticalGutter(aspect);
    if (gutterX == 0.0f && gutterY == 0.0f) return;

    const auto* const product = static_cast<const GuiProduct*>(productPtr);
    const std::uintptr_t vtableRva = VtableRva(product, imageBase);
    if (vtableRva == 0u) return;

    GuiNode* const root = product->root;
    if (!root || VtableRva(root, imageBase) != kNodeGroupVtableRva) {
        return;
    }

    // Gestalt gauge (BtlSummon): hug left on ultrawide, bottom on tall displays.
    if (vtableRva == kGestaltProductVtableRva) {
        const float dx = gutterX > 0.0f ? -gutterX : 0.0f;
        const float dy = dx == 0.0f ? gutterY : 0.0f;
        if (dx != 0.0f || dy != 0.0f) {
            g_context = {root, dx, dy};
        }
        return;
    }

    float dx = 0.0f;
    if (gutterX > 0.0f) {
        const int side = vtableRva == kLeftHeaderProductVtableRva ? -1
            : vtableRva == kRightHeaderProductVtableRva ? 1 : 0;
        if (side != 0 && root->resourceId == (side < 0 ? 794 : 1041)) {
            const float overlap = side < 0 ? kLeftEdgeOverlap : kRightEdgeOverlap;
            const float shift = std::max(0.0f, gutterX - overlap);
            dx = side * shift;
        }
    }

    float dy = 0.0f;
    if (gutterY > 0.0f) {
        const bool lower = LowerHudProduct(vtableRva);
        const bool upper = UpperHudProduct(vtableRva);
        if (lower || upper) {
            // The TP product is also instantiated by non-battle menus.
            const bool needsBattleResource =
                vtableRva == Rva(0x1146CD0u) || upper;
            if (!needsBattleResource ||
                (battleResource && product->resource == battleResource)) {
                // Give the paradigm/Gestalt banners extra clearance above the ATB row.
                // Translate the whole root so text, backing and effects stay aligned.
                const bool banner = vtableRva == kLeftHeaderProductVtableRva ||
                                    vtableRva == kRightHeaderProductVtableRva;
                const float bannerLift = banner ? std::min(gutterY, 24.0f) : 0.0f;
                dy = upper ? -gutterY : gutterY - bannerLift;
            }
        }
    }

    if (dx != 0.0f || dy != 0.0f) {
        g_context = {root, dx, dy};
    }
}

ScopedProduct::~ScopedProduct() {
    g_context = {previousRoot_, previousOffsetX_, previousOffsetY_};
}

bool Affects(void* node) {
    return node && node == g_context.root;
}

void Apply(void* nodePtr) {
    auto* const node = static_cast<GuiNode*>(nodePtr);
    node->WorldX() += g_context.offsetX;
    node->WorldY() += g_context.offsetY;
}

void Prepare(const ImageView& image) {
    g_imageBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    g_guiManagerPointer = reinterpret_cast<GuiManager**>(
        Target(image, kGuiManagerPointerRva));
}

bool InstallDetour(const ImageView& image) {
    return g_cursorTargetDetour.Install(
        "ff13-battle-cursor-vertical-anchor",
        Target(image, kCursorTargetRva),
        reinterpret_cast<void*>(&CursorTargetHook), kCursorTargetPrefix,
        reinterpret_cast<void**>(&g_cursorTarget));
}

void Revert() {
    g_cursorTargetDetour.RevertAndClear(g_cursorTarget);
}

} // namespace novafix::game::ff13_ui::battle_hud_layout
