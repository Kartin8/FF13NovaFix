#include "game/titles/ff13_2/ui/menu_chrome.h"

#include "display/aspect_ratio.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/titles/ff13_2/ui/gui_types.h"
#include "patch/detour32.h"

#include <math.h>
#include <string.h>

namespace novafix::game::xiii2_menu_chrome {

using namespace xiii2_ui;

static constexpr uint32_t kDetailUpdateRva       = 0x0049C5C0u;
static constexpr uint32_t kGuideUpdateRva        = 0x003F0A20u;
static constexpr uint32_t kScrollWindowDrawRva   = RVA(0x89B070);

static constexpr uint32_t kDetailVtableRva       = 0x00A41F00u;
static constexpr uint32_t kHistoriaVtableRva     = 0x009EC900u;
static constexpr uint32_t kGuideTextVtableRva    = 0x00A48D58u;
static constexpr uint32_t kHelpVtableRva         = RVA(0xDEBE70);
static constexpr uint32_t kSecondaryGuideVtable  = RVA(0xDEDA40);
static constexpr uint32_t kSaveLoadVtableRva     = RVA(0xE41258);
static constexpr uint32_t kGroupVtableRva        = RVA(0xE48828);
static constexpr uint32_t kPersistentTextVtable  = RVA(0xDE8F58);
static constexpr uint32_t kScrollWindowVtableRva = RVA(0xE41818);

static const BYTE kSig_ScrollWindowDraw[] = {
    0x83, 0xEC, 0x1C, 0x56, 0x8B, 0xF1, 0xF6, 0x86, 0xCC, 0x00, 0x00, 0x00, 0x02
};
static const BYTE kSig_GuideUpdate[] = {
    0x81, 0xEC, 0xD8, 0x04, 0x00, 0x00, 0xA1
};
static const BYTE kSig_DetailUpdate[] = {
    0x56, 0x8B, 0xF1, 0x8B, 0x86, 0x94, 0x00, 0x00, 0x00, 0x57, 0x85, 0xC0, 0x74, 0x19
};

static constexpr uint32_t kIdHeader           = 927u;
static constexpr uint32_t kIdDetail           = 1264u;
static constexpr uint32_t kIdDetailBacking    = 1265u;
static constexpr uint32_t kIdHeaderRow        = 1270u;
static constexpr uint32_t kIdHeaderRowFill    = 1280u;
static constexpr uint32_t kIdHeaderRowBacking = 1471u;
static constexpr uint32_t kIdBottom           = 1291u;
static constexpr uint32_t kIdBottomBacking    = 1483u;

static constexpr float kCenterX          = 640.0f;
static constexpr float kMinSafeScaleX    = 0.25f;
static constexpr float kEpsilon          = 0.0001f;

struct HistoriaProduct {
    GuiProduct base;
    BYTE       pad_38[0x114];
    GuiNode*   location; // +0x14C
    BYTE       pad_150[0x14];
    GuiNode*   list;     // +0x164
    GuiNode*   buttons;  // +0x168
};
static_assert(offsetof(HistoriaProduct, location) == 0x14C);
static_assert(offsetof(HistoriaProduct, list)     == 0x164);
static_assert(offsetof(HistoriaProduct, buttons)  == 0x168);

struct SaveLoadProduct {
    GuiProduct base;
    BYTE       pad_38[0x38];
    GuiNode*   content;  // +0x70
    BYTE       pad_74[0x4A8];
    GuiNode*   label;    // +0x51C
    BYTE       pad_520[0x14];
    GuiNode*   buttons;  // +0x534
};
static_assert(offsetof(SaveLoadProduct, content) == 0x70);
static_assert(offsetof(SaveLoadProduct, label)   == 0x51C);
static_assert(offsetof(SaveLoadProduct, buttons) == 0x534);

using DetailUpdateFn     = char (__thiscall*)(GuiProduct*, float);
using GuideUpdateFn      = void (__thiscall*)(GuiProduct*, float);
using ScrollWindowDrawFn = void (__thiscall*)(GuiNode*, int);

struct NodeBaseline {
    GuiNode* node;
    float    scaleX;
    float    posX;
};

struct BackingBaseline {
    GuiProduct*  product;
    GuiNode*     root;
    NodeBaseline header;
    GuiNode*     detail;
    NodeBaseline detailBacking;
    NodeBaseline headerRowFill;
    NodeBaseline headerRowBacking;
    NodeBaseline bottomBacking;
};

static INIT_ONCE          g_once = INIT_ONCE_STATIC_INIT;
static patch::Detour32    g_updateDetour;
static patch::Detour32    g_guideDetour;
static patch::Detour32    g_scrollDrawDetour;
static DetailUpdateFn     oDetailUpdate     = nullptr;
static GuideUpdateFn      oGuideUpdate      = nullptr;
static ScrollWindowDrawFn oScrollWindowDraw = nullptr;
static uintptr_t          g_base            = 0;

static GuiNode*            g_historiaList     = nullptr;
static DWORD               g_historiaTick     = 0u;
static thread_local GuiNode* g_historiaListDraw = nullptr;
static BackingBaseline     g_baseline{};

static bool CaptureBacking(GuiProduct* product, BackingBaseline& out) {
    GuiNode* root = product->root;
    if (!root) return false;

    GuiNode* header = root->firstChild;
    if (!header || header->parent != root || header->nodeId != kIdHeader) return false;

    GuiNode* detail = header->nextSibling;
    if (!detail || detail->parent != root || detail->nodeId != kIdDetail) return false;

    GuiNode* detailBacking = detail->firstChild;
    if (!detailBacking || detailBacking->nodeId != kIdDetailBacking) return false;

    GuiNode* headerRow = detailBacking->nextSibling;
    if (!headerRow || headerRow->nodeId != kIdHeaderRow) return false;

    GuiNode* headerRowFill = headerRow->firstChild;
    if (!headerRowFill || headerRowFill->nodeId != kIdHeaderRowFill) return false;

    GuiNode* headerRowBacking = headerRowFill->nextSibling;
    if (!headerRowBacking || headerRowBacking->nodeId != kIdHeaderRowBacking) return false;

    GuiNode* label  = headerRow->nextSibling;
    GuiNode* bottom = label ? label->nextSibling : nullptr;
    if (!bottom || bottom->nodeId != kIdBottom) return false;

    GuiNode* bottomBacking = bottom->firstChild;
    if (!bottomBacking || bottomBacking->nodeId != kIdBottomBacking) return false;

    if (!isfinite(header->scaleX) || !isfinite(header->posX) ||
        !isfinite(detailBacking->scaleX) || !isfinite(detailBacking->posX) ||
        !isfinite(headerRowFill->scaleX) || !isfinite(headerRowFill->posX) || headerRowFill->posX <= 0.0f ||
        !isfinite(headerRowBacking->scaleX) || !isfinite(headerRowBacking->posX) ||
        !isfinite(bottomBacking->scaleX) || !isfinite(bottomBacking->posX)) {
        return false;
    }

    out.product          = product;
    out.root             = root;
    out.detail           = detail;
    out.header           = { header,           header->scaleX,           header->posX };
    out.detailBacking    = { detailBacking,    detailBacking->scaleX,    detailBacking->posX };
    out.headerRowFill    = { headerRowFill,    headerRowFill->scaleX,    headerRowFill->posX };
    out.headerRowBacking = { headerRowBacking, headerRowBacking->scaleX, headerRowBacking->posX };
    out.bottomBacking    = { bottomBacking,    bottomBacking->scaleX,    bottomBacking->posX };
    return true;
}

static bool BaselineMatchesLive(const BackingBaseline& cached,
                                const BackingBaseline& live) {
    return cached.product == live.product &&
           cached.root == live.root &&
           cached.detail == live.detail &&
           cached.header.node == live.header.node &&
           cached.detailBacking.node == live.detailBacking.node &&
           cached.headerRowFill.node == live.headerRowFill.node &&
           cached.headerRowBacking.node == live.headerRowBacking.node &&
           cached.bottomBacking.node == live.bottomBacking.node;
}

static void ApplyNode(GuiNode* node, float scaleX, float posX) {
    if (fabsf(node->scaleX - scaleX) <= kEpsilon && fabsf(node->posX - posX) <= kEpsilon)
        return;
    node->scaleX = scaleX;
    node->posX   = posX;
    node->flags |= kNodeFlagDirty;
}

static void ApplyBacking(GuiProduct* product) {
    if (!product || !g_base || VtableRva(product, g_base) != kDetailVtableRva)
        return;

    BackingBaseline live{};
    if (!CaptureBacking(product, live)) return;
    if (!BaselineMatchesLive(g_baseline, live)) {
        g_baseline = live;
    }

    const auto aspect = display::CurrentAspectRatio();
    const float safeScaleX = (aspect.valid && aspect.safeScaleX >= kMinSafeScaleX && aspect.safeScaleX < 1.0f)
        ? aspect.safeScaleX : 1.0f;
    const float overscan = kCenterX * ((1.0f / safeScaleX) - 1.0f);

    ApplyNode(g_baseline.header.node,
              g_baseline.header.scaleX / safeScaleX,
              g_baseline.header.posX - overscan);
    ApplyNode(g_baseline.detailBacking.node,
              g_baseline.detailBacking.scaleX / safeScaleX,
              g_baseline.detailBacking.posX - overscan);
    ApplyNode(g_baseline.headerRowFill.node,
              g_baseline.headerRowFill.scaleX + overscan,
              g_baseline.headerRowFill.posX);
    ApplyNode(g_baseline.headerRowBacking.node,
              g_baseline.headerRowBacking.scaleX * (1.0f + overscan / g_baseline.headerRowFill.posX),
              g_baseline.headerRowBacking.posX - overscan);
    ApplyNode(g_baseline.bottomBacking.node,
              g_baseline.bottomBacking.scaleX / safeScaleX,
              g_baseline.bottomBacking.posX - overscan);
}

static char __fastcall DetailUpdateHook(GuiProduct* product, void*, float delta) {
    ApplyBacking(product);
    return oDetailUpdate ? oDetailUpdate(product, delta) : 0;
}

static void __fastcall GuideUpdateHook(GuiProduct* product, void*, float delta) {
    if (oGuideUpdate) oGuideUpdate(product, delta);

    const auto anchors = CaptureVerticalAnchors(product, g_base);
    if (anchors.historiaRoot) {
        g_historiaList = static_cast<GuiNode*>(anchors.header);
        g_historiaTick = GetTickCount();
    } else if (g_historiaList) {
        g_historiaList = nullptr;
        g_historiaTick = 0u;
    }

    const auto aspect = display::CurrentAspectRatio();
    if (!aspect.valid || aspect.safeScaleX >= 1.0f ||
        aspect.safeScaleX < kMinSafeScaleX || !product ||
        VtableRva(product, g_base) != kHistoriaVtableRva) {
        return;
    }

    GuiNode* const root = product->root;
    if (!root) return;

    GuiNode* guideText = nullptr;
    GuiNode* child = root->firstChild;
    for (int i = 0; child && i < 32; ++i, child = child->nextSibling) {
        if (child->parent == root &&
            VtableRva(child, g_base) == kGuideTextVtableRva &&
            fabsf(child->posY - 642.0f) < kEpsilon) {
            guideText = child;
        }
    }
    if (!guideText) return;

    const float targetX = 544.0f + kCenterX * ((1.0f / aspect.safeScaleX) - 1.0f);
    ApplyNode(guideText, guideText->scaleX, targetX);
}

static void __fastcall ScrollWindowDrawHook(GuiNode* window, void*, int layer) {
    GuiNode* const prev = g_historiaListDraw;
    g_historiaListDraw = nullptr;

    // Derive root directly from the live window being drawn; never dereference a stale global root.
    GuiNode* const root = window ? window->parent : nullptr;
    if (window && window == g_historiaList && root &&
        g_historiaTick != 0u && GetTickCount() - g_historiaTick <= 250u &&
        VtableRva(window, g_base) == kScrollWindowVtableRva &&
        VtableRva(root, g_base) == kGroupVtableRva) {
        GuiNode* footer  = root->firstChild;
        GuiNode* title   = footer ? footer->nextSibling : nullptr;
        GuiNode* counter = title ? title->nextSibling : nullptr;
        const uint32_t counterId = counter ? counter->nodeId : 0u;

        if (title && title->nodeId == 740u && title->parent == root &&
            (counterId == 1583u || counterId == 1442u) &&
            counter->parent == root) {
            g_historiaListDraw = window;
        }
    }

    if (oScrollWindowDraw) oScrollWindowDraw(window, layer);
    g_historiaListDraw = prev;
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
    if (!image || !SigMatches(*image, kDetailUpdateRva, kSig_DetailUpdate))
        return TRUE;

    g_base = reinterpret_cast<uintptr_t>(image->Bytes().data());

    g_updateDetour.Install(
        "ff13-2-menu-detail-backing", reinterpret_cast<void*>(g_base + kDetailUpdateRva),
        reinterpret_cast<void*>(&DetailUpdateHook), ByteSpan(kSig_DetailUpdate),
        reinterpret_cast<void**>(&oDetailUpdate));

    if (SigMatches(*image, kGuideUpdateRva, kSig_GuideUpdate)) {
        g_guideDetour.Install(
            "ff13-2-shared-menu-footer-guide", reinterpret_cast<void*>(g_base + kGuideUpdateRva),
            reinterpret_cast<void*>(&GuideUpdateHook), ByteSpan(kSig_GuideUpdate),
            reinterpret_cast<void**>(&oGuideUpdate));
    }

    if (oGuideUpdate && SigMatches(*image, kScrollWindowDrawRva, kSig_ScrollWindowDraw)) {
        g_scrollDrawDetour.Install(
            "ff13-2-historia-list-clip", reinterpret_cast<void*>(g_base + kScrollWindowDrawRva),
            reinterpret_cast<void*>(&ScrollWindowDrawHook), ByteSpan(kSig_ScrollWindowDraw),
            reinterpret_cast<void**>(&oScrollWindowDraw));
    }
    return TRUE;
}

VerticalAnchors CaptureVerticalAnchors(void* rawProduct, std::uintptr_t imageBase) {
    VerticalAnchors anchors{};
    if (!rawProduct || !imageBase) return anchors;

    auto* product = static_cast<GuiProduct*>(rawProduct);
    const uintptr_t vt = VtableRva(product, imageBase);
    const bool isHelp     = (vt == kHelpVtableRva);
    const bool isGuide    = (vt == kSecondaryGuideVtable);
    const bool isHistoria = (vt == kHistoriaVtableRva);
    const bool isSaveLoad = (vt == kSaveLoadVtableRva);
    if (!isHelp && !isGuide && !isSaveLoad && !isHistoria) return anchors;

    GuiNode* root = product->root;
    if (!root || VtableRva(root, imageBase) != kGroupVtableRva || root->parent)
        return anchors;

    if (isHelp) {
        anchors.header = root;
    } else if (isGuide) {
        anchors.footers[0] = root;
    } else if (isHistoria) {
        auto* h = reinterpret_cast<HistoriaProduct*>(product);
        anchors.historiaRoot = root;

        GuiNode* panel  = h->location ? h->location->parent : nullptr;
        GuiNode* footer = panel ? panel->parent : nullptr;
        if (panel && footer &&
            VtableRva(panel, imageBase) == kGroupVtableRva && panel->nodeId == 717u &&
            VtableRva(footer, imageBase) == kGroupVtableRva && footer->parent == root) {
            anchors.footers[0] = footer;
        }
        if (h->buttons && VtableRva(h->buttons, imageBase) == kGuideTextVtableRva && h->buttons->parent == root) {
            anchors.footers[1] = h->buttons;
        }
        if (oScrollWindowDraw && h->list &&
            VtableRva(h->list, imageBase) == kScrollWindowVtableRva && h->list->parent == root) {
            anchors.header = h->list;
        }
    } else {
        auto* sl = reinterpret_cast<SaveLoadProduct*>(product);
        GuiNode* header = sl->label ? sl->label->parent : nullptr;
        if (header && VtableRva(header, imageBase) == kGroupVtableRva &&
            header->parent == root && header->nodeId == 740u) {
            anchors.header = header;
        }
        GuiNode* bottom = sl->content ? sl->content->nextSibling : nullptr;
        if (bottom && VtableRva(bottom, imageBase) == kGroupVtableRva &&
            bottom->parent == root && bottom->nodeId == 60u) {
            anchors.footers[0] = bottom;
        }
        if (sl->buttons && VtableRva(sl->buttons, imageBase) == kPersistentTextVtable && sl->buttons->parent == root) {
            anchors.footers[1] = sl->buttons;
        }
    }
    return anchors;
}

bool IsHeader(void* rawNode, const VerticalAnchors& anchors, std::uintptr_t imageBase) {
    auto* node = static_cast<GuiNode*>(rawNode);
    if (!node) return false;
    if (node == anchors.header) return true;
    if (!anchors.historiaRoot || node->parent != anchors.historiaRoot ||
        VtableRva(node, imageBase) != kGroupVtableRva) {
        return false;
    }

    switch (node->nodeId) {
    case 740u: case 1583u: case 1442u: // Title and total fragments
    case 755u: case 1687u: case 1574u: case 1711u: // Gate Matrix panels
        return true;
    default:
        return false;
    }
}

display::ScissorRect CorrectScissor(
    display::ScissorRect source, display::ScissorRect corrected,
    const display::AspectRatio& aspect) {
    if (!g_historiaListDraw || !aspect.valid || !aspect.correctionRequired ||
        aspect.safeScaleY <= 0.0f || aspect.safeScaleY >= 1.0f) {
        return corrected;
    }

    GuiNode* const list = g_historiaListDraw;
    const double x = list->posX - 4.0;
    const double y = list->posY;
    const double w = list->clipWidth;
    const double h = list->clipHeight;

    const auto matches = [&](double sx, double sy) {
        const double actualW = static_cast<double>(source.right) - source.left;
        return fabs(source.left   - x * sx) <= 1.5 &&
               fabs(source.top    - y * sy) <= 1.5 &&
               fabs(source.bottom - (y + h) * sy) <= 2.0 &&
               actualW >= (w + 8.0) * sx - 1.5 &&
               actualW <= (w + 16.0) * sx + 1.5;
    };

    if (!matches(1.0, 1.0) && !matches(aspect.width / 1280.0, aspect.height / 720.0))
        return corrected;

    const double gutter = (aspect.height - aspect.width * (9.0 / 16.0)) * 0.5;
    corrected.top    = static_cast<int32_t>(floor(corrected.top - gutter));
    corrected.bottom = static_cast<int32_t>(ceil(corrected.bottom - gutter));
    return corrected;
}

bool Initialize() {
    InitOnceExecuteOnce(&g_once, &InitializeOnce, nullptr, nullptr);
    return g_updateDetour.IsInstalled();
}

} // namespace novafix::game::xiii2_menu_chrome
