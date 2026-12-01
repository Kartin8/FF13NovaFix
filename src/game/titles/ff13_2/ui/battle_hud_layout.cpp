#include "game/titles/ff13_2/ui/battle_hud_layout.h"

#include "diagnostics/log.h"
#include "display/aspect_ratio.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/titles/ff13_2/ui/gui_types.h"
#include "game/titles/ff13_2/ui/menu_chrome.h"
#include "patch/detour32.h"

#include <math.h>
#include <string.h>

namespace novafix::game::xiii2_battle_hud_layout {

using namespace xiii2_ui;

static constexpr uint32_t kProductUpdateRva    = RVA(0x892770);
static constexpr uint32_t kNodeTransformRva    = RVA(0x777AD0);
static constexpr uint32_t kCursorTargetRva     = RVA(0x7DD9D0);
static constexpr uint32_t kGuiManagerPtrRva    = RVA(0x514DE0C);
static constexpr float    kAuthoredHalfHeight  = 360.0f;

static const BYTE kSig_ProductUpdate[] = {
    0x56, 0x8B, 0xF1, 0x83, 0x7E, 0x34, 0x00, 0x0F, 0x84, 0x81, 0x00, 0x00, 0x00
};
static const BYTE kSig_NodeTransform[] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x81, 0xEC, 0x24, 0x04, 0x00, 0x00, 0x53
};
static const BYTE kSig_CursorTarget[] = {
    0xF3, 0x0F, 0x10, 0x4C, 0x24, 0x10, 0x0F, 0x57, 0xC0, 0x0F, 0x2E, 0xC8, 0x9F
};

using ProductUpdateFn = void (__thiscall*)(GuiProduct*, float);
using NodeTransformFn = void (__thiscall*)(GuiNode*, float);
using CursorTargetFn  = char (__thiscall*)(void*, float, float, float, float);

static patch::Detour32 g_productDetour;
static patch::Detour32 g_nodeDetour;
static patch::Detour32 g_cursorDetour;
static ProductUpdateFn oProductUpdate = nullptr;
static NodeTransformFn oNodeTransform = nullptr;
static CursorTargetFn  oCursorTarget  = nullptr;
static uintptr_t       g_base         = 0;
static GuiManager**    g_guiManager   = nullptr;

struct UpdateContext {
    GuiNode* root;
    float    offset;
    xiii2_menu_chrome::VerticalAnchors menu;
    float    menuGutter;
};
static thread_local UpdateContext g_ctx{};

static bool IsLowerListProduct(uintptr_t vtableRva) {
    // 7 battle command/list variants share 0x7BDC30 (returns local Y, not world Y).
    switch (vtableRva) {
    case RVA(0xDE1FA0):
    case RVA(0xDE3F68):
    case RVA(0xDE4B78):
    case RVA(0xDE4E20):
    case RVA(0xDE6DD0):
    case RVA(0xDE7208):
    case RVA(0xDE7640):
        return true;
    default:
        return false;
    }
}

static bool IsLowerHudProduct(uintptr_t vtableRva) {
    if (IsLowerListProduct(vtableRva)) return true;
    switch (vtableRva) {
    case RVA(0xDE42B0): // Party status and HP
    case RVA(0xDE32B0): // Command wheel and ATB graphics
    case RVA(0xDE3548): // Command selection overlay
    case RVA(0xDE5AD8): // Paradigm Shift banner
    case RVA(0xDE39C8): // Right-hand battle banner
    case RVA(0xDE3C98): // Status icons / Feral Link
        return true;
    default:
        return false;
    }
}

static bool IsBattleActive() {
    GuiManager* mgr = g_guiManager ? *g_guiManager : nullptr;
    if (!mgr) return false;

    bool hasWheel = false;
    bool hasParty = false;
    GuiProduct* prod = mgr->products;
    for (int i = 0; i < 128 && prod; ++i, prod = prod->next) {
        const uintptr_t vt = VtableRva(prod, g_base);
        hasWheel |= (vt == RVA(0xDE32B0));
        hasParty |= (vt == RVA(0xDE42B0));
        if (hasWheel && hasParty) return true;
    }
    return false;
}

static float ComputeVerticalGutter() {
    const auto aspect = display::CurrentAspectRatio();
    if (!aspect.valid || !isfinite(aspect.safeScaleY) ||
        aspect.safeScaleY <= 0.0f || aspect.safeScaleY >= 1.0f) {
        return 0.0f;
    }
    const float gutter = kAuthoredHalfHeight * (1.0f / aspect.safeScaleY - 1.0f);
    return isfinite(gutter) ? gutter : 0.0f;
}

static void __fastcall ProductUpdateHook(GuiProduct* product, void*, float delta) {
    const float gutter = ComputeVerticalGutter();
    if (gutter == 0.0f) {
        oProductUpdate(product, delta);
        return;
    }

    const UpdateContext prev = g_ctx;
    g_ctx = {};
    g_ctx.menu = xiii2_menu_chrome::CaptureVerticalAnchors(product, g_base);
    g_ctx.menuGutter = gutter;

    if (product) {
        const uintptr_t vt = VtableRva(product, g_base);
        const bool isLower = IsLowerHudProduct(vt);
        const bool isHelp  = (vt == RVA(0xDEBE70));
        if ((isLower || isHelp) && IsBattleActive() && product->root) {
            g_ctx.root = product->root;
            g_ctx.offset = isHelp ? -gutter : gutter;
            product->root->flags |= kNodeFlagDirty;
        }
    }

    oProductUpdate(product, delta);
    g_ctx = prev;
}

static void __fastcall NodeTransformHook(GuiNode* node, void*, float delta) {
    const auto& menu = g_ctx.menu;
    const bool isMenuHeader = xiii2_menu_chrome::IsHeader(node, menu, g_base);
    const bool isMenuNode   = node && (isMenuHeader || node == menu.footers[0] || node == menu.footers[1]);

    float offset = 0.0f;
    if (g_ctx.root && node == g_ctx.root)
        offset = g_ctx.offset;
    else if (isMenuNode)
        offset = isMenuHeader ? -g_ctx.menuGutter : g_ctx.menuGutter;

    const bool translate = node && offset != 0.0f && (node->flags & kNodeFlagSkip) == 0;
    if (translate)
        node->flags |= kNodeFlagDirty;

    oNodeTransform(node, delta);

    if (translate) {
        node->worldY += offset;
        node->flags |= kNodeFlagPropagate;
        if (isMenuNode)
            node->flags |= kNodeFlagDirty;
    }
}

static char __fastcall CursorTargetHook(void* cursor, void*, float x, float y, float z, float weight) {
    const float gutter = ComputeVerticalGutter();
    if (gutter != 0.0f && cursor && weight != 0.0f && VtableRva(cursor, g_base) == RVA(0xDEB628)) {
        GuiManager* mgr = g_guiManager ? *g_guiManager : nullptr;
        GuiProduct* focused = mgr ? mgr->focusedProduct : nullptr;
        if (focused && IsLowerListProduct(VtableRva(focused, g_base)) && IsBattleActive()) {
            // Selected-row getter reports local Y; shift target once instead of moving cursor root.
            y += gutter;
        }
    }
    return oCursorTarget(cursor, x, y, z, weight);
}

template <size_t N>
static bool SigMatches(const ImageView& image, uint32_t rva, const BYTE (&sig)[N]) {
    const auto bytes = image.At(rva, N);
    return bytes && memcmp(bytes->data(), sig, N) == 0;
}

static BOOL CALLBACK InitializeOnce(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::ArbitraryAspectRatio)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image ||
        !SigMatches(*image, kProductUpdateRva, kSig_ProductUpdate) ||
        !SigMatches(*image, kNodeTransformRva, kSig_NodeTransform) ||
        !SigMatches(*image, kCursorTargetRva,  kSig_CursorTarget)) {
        LogWarning("XIII-2 battle HUD layout disabled: executable contract mismatch");
        return TRUE;
    }

    g_base = reinterpret_cast<uintptr_t>(image->Bytes().data());
    g_guiManager = reinterpret_cast<GuiManager**>(g_base + kGuiManagerPtrRva);

    bool ok = g_productDetour.Install(
        "ff13-2-battle-hud-product", reinterpret_cast<void*>(g_base + kProductUpdateRva),
        reinterpret_cast<void*>(&ProductUpdateHook), ByteSpan(kSig_ProductUpdate),
        reinterpret_cast<void**>(&oProductUpdate));

    ok = ok && g_nodeDetour.Install(
        "ff13-2-battle-hud-node", reinterpret_cast<void*>(g_base + kNodeTransformRva),
        reinterpret_cast<void*>(&NodeTransformHook), ByteSpan(kSig_NodeTransform),
        reinterpret_cast<void**>(&oNodeTransform));

    ok = ok && g_cursorDetour.Install(
        "ff13-2-battle-cursor-target", reinterpret_cast<void*>(g_base + kCursorTargetRva),
        reinterpret_cast<void*>(&CursorTargetHook), ByteSpan(kSig_CursorTarget),
        reinterpret_cast<void**>(&oCursorTarget));

    if (!ok) {
        g_cursorDetour.RevertAndClear(oCursorTarget);
        g_nodeDetour.RevertAndClear(oNodeTransform);
        g_productDetour.RevertAndClear(oProductUpdate);
        LogWarning("XIII-2 battle HUD layout disabled: detour installation failed");
    }
    return TRUE;
}

static INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &InitializeOnce, nullptr, nullptr);
    return g_cursorDetour.IsInstalled();
}

} // namespace novafix::game::xiii2_battle_hud_layout
