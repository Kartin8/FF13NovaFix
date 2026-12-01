#include "game/titles/ff13/ui/menu/menu_chrome.h"

#include "display/aspect_ratio.h"
#include "game/core/image_view.h"
#include "game/titles/ff13/ui/ff13_gui.h"
#include "patch/detour32.h"

#include <windows.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace novafix::game::ff13_ui::menu_chrome {
namespace {

constexpr std::uint32_t kMainMenuUpdateRva = Rva(0x9B5720u);
constexpr std::array<std::byte, 6> kMainMenuUpdatePrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xEC}, std::byte{0x7C}};

struct MainMenuChromeProduct {
    BYTE pad_00[0x88];
    int mode;              // +0x88
    BYTE pad_8C[0x04];
    GuiNode* gil;          // +0x90
    BYTE pad_94[0x04];
    GuiNode* time;         // +0x98
    GuiNode* backdrop;     // +0x9C
    GuiNode* container;    // +0xA0
    BYTE pad_A4[0x0C];
    GuiNode* guide;        // +0xB0
};
static_assert(offsetof(MainMenuChromeProduct, mode)      == 0x88u);
static_assert(offsetof(MainMenuChromeProduct, gil)       == 0x90u);
static_assert(offsetof(MainMenuChromeProduct, time)      == 0x98u);
static_assert(offsetof(MainMenuChromeProduct, backdrop)  == 0x9Cu);
static_assert(offsetof(MainMenuChromeProduct, container) == 0xA0u);
static_assert(offsetof(MainMenuChromeProduct, guide)     == 0xB0u);

using MainMenuUpdateFn = int (__thiscall*)(void*, float);

patch::Detour32 g_mainMenuUpdateDetour;
MainMenuUpdateFn g_mainMenuUpdate{};
void* g_backdropVtable{};
std::uintptr_t g_imageBase{};
thread_local Context g_chromeUpdate{};

class ScopedChromeUpdate {
public:
    explicit ScopedChromeUpdate(void* menuPtr) : previous_(g_chromeUpdate) {
        g_chromeUpdate = {};
        const auto aspect = display::CurrentAspectRatio();
        if (!menuPtr || !aspect.valid || !aspect.correctionRequired) return;

        const auto* const menu =
            static_cast<const MainMenuChromeProduct*>(menuPtr);
        if (menu->mode == 3 || menu->mode == 4) return;

        GuiNode* const container = menu->container;
        if (!container) return;
        GuiNode* const header = container->firstChild;
        if (!header) return;
        GuiNode* const footer = header->nextSibling;
        if (!footer ||
            header->parent != container || footer->parent != container ||
            footer->nextSibling != nullptr) {
            return;
        }

        const float offset = 360.0f * (1.0f / aspect.safeScaleY - 1.0f);
        if (!std::isfinite(offset)) return;

        g_chromeUpdate = {header, footer, offset};
        if (menu->backdrop && menu->backdrop->vtable == g_backdropVtable) {
            g_chromeUpdate.backdrop = menu->backdrop;
        }
        g_chromeUpdate.widthScale = 1.0f / aspect.safeScaleX;
        g_chromeUpdate.heightScale = 1.0f / aspect.safeScaleY;

        if (aspect.safeScaleX < 1.0f) {
            const auto isFooterValue = [footer](GuiNode* node) {
                return node && node->parent == footer &&
                    VtableRva(node, g_imageBase) == kPartyStatusValueVtableRva;
            };
            if (isFooterValue(menu->gil) && isFooterValue(menu->time)) {
                g_chromeUpdate.footerGil = menu->gil;
                g_chromeUpdate.footerTime = menu->time;
                g_chromeUpdate.footerValueOffset = HorizontalColumnOffset(
                    aspect, ColumnSide::Left);
            }
            if (isFooterValue(menu->guide)) {
                g_chromeUpdate.footerGuide = menu->guide;
                g_chromeUpdate.footerGuideOffset = HorizontalColumnOffset(
                    aspect, ColumnSide::Right);
            }
            const auto backingChild = [](GuiNode* root) -> GuiNode* {
                GuiNode* child = root->firstChild;
                return child && child->parent == root &&
                        child->firstChild == nullptr
                    ? child : nullptr;
            };
            g_chromeUpdate.headerBacking = backingChild(header);
            g_chromeUpdate.footerBacking = backingChild(footer);
        }
    }

    ~ScopedChromeUpdate() { g_chromeUpdate = previous_; }

    ScopedChromeUpdate(const ScopedChromeUpdate&) = delete;
    ScopedChromeUpdate& operator=(const ScopedChromeUpdate&) = delete;

private:
    Context previous_{};
};

int __fastcall MainMenuUpdateHook(void* menu, void*, float delta) {
    const ScopedChromeUpdate context(menu);
    return g_mainMenuUpdate(menu, delta);
}

} // namespace

const Context& Current() {
    return g_chromeUpdate;
}

void Prepare(const ImageView& image) {
    g_imageBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    g_backdropVtable = Target(image, kBackdropVtableRva);
}

bool InstallDetour(const ImageView& image) {
    return g_mainMenuUpdateDetour.Install(
        "ff13-main-menu-chrome-anchor", Target(image, kMainMenuUpdateRva),
        reinterpret_cast<void*>(&MainMenuUpdateHook), kMainMenuUpdatePrefix,
        reinterpret_cast<void**>(&g_mainMenuUpdate));
}

void Revert() {
    g_mainMenuUpdateDetour.RevertAndClear(g_mainMenuUpdate);
}

} // namespace novafix::game::ff13_ui::menu_chrome
