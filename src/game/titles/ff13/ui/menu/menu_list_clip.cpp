#include "game/titles/ff13/ui/menu/menu_list_clip.h"

#include "display/aspect_ratio.h"
#include "display/scissor_transform.h"
#include "game/core/image_view.h"
#include "game/titles/ff13/ui/ff13_gui.h"
#include "game/titles/ff13/ui/scissor_fix.h"
#include "patch/detour32.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace novafix::game::ff13_ui::menu_list_clip {
namespace {

constexpr std::uint32_t kMissionListDrawRva          = Rva(0x9BDA80u);
constexpr std::uint32_t kMissionScissorSubmitCallRva = Rva(0x9BDAE8u);
constexpr std::uint32_t kDatalogListVtableRva        = Rva(0x114C4A8u);
constexpr std::uint32_t kDatalogListDrawRva          = Rva(0x9662F0u);
constexpr std::uint32_t kEnemySubtypeListVtableRva   = Rva(0x114C430u);
constexpr std::uint32_t kEnemySubtypeListDrawRva     = Rva(0x965690u);
constexpr std::uint32_t kSettingsListDrawRva         = Rva(0x972AB0u);
constexpr std::uint32_t kNativeScissorSubmitRva      = Rva(0xEABFE0u);
constexpr std::array<std::uint32_t, 3> kListScissorSubmitCallRvas{{
    Rva(0xA68EBBu),
    Rva(0xA68F11u),
    kMissionScissorSubmitCallRva,
}};
constexpr std::size_t kDatalogListClipXOffset = 0x154u;
constexpr std::size_t kEnemySubtypeListClipXOffset = 0x2E8u;
constexpr std::size_t kSettingsListClipXOffset = 0x1C0u;
constexpr std::array<std::byte, 9> kGuiListDrawPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xEC}, std::byte{0x0C}, std::byte{0x89}, std::byte{0x4D},
    std::byte{0xF4}};
constexpr std::array<std::byte, 9> kMissionListDrawPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xEC}, std::byte{0x28}, std::byte{0x89}, std::byte{0x4D},
    std::byte{0xD8}};

using GuiListDrawFn = void (__thiscall*)(void*, int);
using MissionListDrawFn = void* (__thiscall*)(void*, int);
using NativeScissorSubmitFn = void (__cdecl*)(int, int, int, int);

struct ListScissorState {
    bool pending{};
    bool active{};
    bool missionScope{};
    bool missionNestedPending{};
    int missionNativeLeft{};
    int missionNativeWidth{};
    float missionExpansion{};
    display::ScissorRect rect{};
    display::ScissorRect source{};
};

patch::Detour32 g_datalogListDrawDetour;
patch::Detour32 g_enemySubtypeListDrawDetour;
patch::Detour32 g_settingsListDrawDetour;
patch::Detour32 g_missionListDrawDetour;
GuiListDrawFn g_datalogListDraw{};
GuiListDrawFn g_enemySubtypeListDraw{};
GuiListDrawFn g_settingsListDraw{};
MissionListDrawFn g_missionListDraw{};
NativeScissorSubmitFn g_nativeScissorSubmit{};
thread_local ListScissorState g_scissor{};
std::uintptr_t g_imageBase{};

struct ScopedScissorState {
    ListScissorState previous;
    ScopedScissorState() : previous(g_scissor) {}
    ~ScopedScissorState() { g_scissor = previous; }
};

bool HasListVtable(void* list, std::uint32_t vtableRva) {
    return list && g_imageBase != 0u &&
        VtableRva(list, g_imageBase) == vtableRva;
}

bool ResolveListScissor(void* list, std::size_t clipXOffset,
                        bool extendToViewport,
                        const display::AspectRatio& aspect,
                        display::ScissorRect& output) {
    if (!aspect.valid || !list) return false;
    const int width = Field<int>(list, clipXOffset + sizeof(int));
    const int height = Field<int>(list, clipXOffset + 2u * sizeof(int));
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096)
        return false;

    const auto* matrix = reinterpret_cast<const float*>(
        static_cast<const std::byte*>(list) + 0x18u);
    for (const std::size_t index : {0u, 1u, 4u, 5u, 12u, 13u}) {
        if (!std::isfinite(matrix[index])) return false;
    }
    constexpr float kMatrixTolerance = 0.0001f;
    if (std::abs(matrix[3]) > kMatrixTolerance ||
        std::abs(matrix[7]) > kMatrixTolerance ||
        std::abs(matrix[15] - 1.0f) > kMatrixTolerance) return false;
    const double left = Field<int>(list, clipXOffset);
    const double right = left + width;
    const auto point = [matrix](double x, double y) {
        return std::array<double, 2>{
            matrix[0] * x + matrix[4] * y + matrix[12],
            matrix[1] * x + matrix[5] * y + matrix[13]};
    };
    const std::array corners{
        point(left, 0.0), point(right, 0.0),
        point(left, height), point(right, height)};
    double minX = corners[0][0];
    double maxX = minX;
    double minY = corners[0][1];
    double maxY = minY;
    for (const auto& corner : corners) {
        minX = std::min(minX, corner[0]);
        maxX = std::max(maxX, corner[0]);
        minY = std::min(minY, corner[1]);
        maxY = std::max(maxY, corner[1]);
    }
    constexpr double limit = static_cast<double>(
        std::numeric_limits<std::int32_t>::max() / 2);
    if (!std::isfinite(minX) || !std::isfinite(maxX) ||
        !std::isfinite(minY) || !std::isfinite(maxY) ||
        std::max({std::abs(minX), std::abs(maxX),
                  std::abs(minY), std::abs(maxY)}) > limit) return false;
    display::ScissorRect authored{
        static_cast<std::int32_t>(std::floor(minX)),
        static_cast<std::int32_t>(std::floor(minY)),
        static_cast<std::int32_t>(std::ceil(maxX)),
        static_cast<std::int32_t>(std::ceil(maxY))};
    if (extendToViewport && aspect.safeScaleX < 1.0f) {
        const auto gutter = static_cast<std::int32_t>(std::ceil(
            ff13_ui::HorizontalColumnOffset(
                aspect, ff13_ui::ColumnSide::Right)));
        authored.left -= gutter;
        authored.right += gutter;
    }
    output = display::FitAuthoredScissorRectToViewport(authored, aspect);
    return output.right > output.left && output.bottom > output.top;
}

void DrawClippedList(void* list, int pass, GuiListDrawFn draw,
                     std::uint32_t vtableRva, std::size_t clipXOffset,
                     bool extendToViewport) {
    display::ScissorRect rect{};
    if (!HasListVtable(list, vtableRva) || !ResolveListScissor(
            list, clipXOffset, extendToViewport,
            display::CurrentAspectRatio(), rect)) {
        draw(list, pass);
        return;
    }
    ScopedScissorState restore;
    g_scissor.rect = rect;
    g_scissor.pending = true;
    g_scissor.active = false;
    draw(list, pass);
}

void __fastcall DatalogListDrawHook(void* list, void*, int pass) {
    DrawClippedList(list, pass, g_datalogListDraw,
                    kDatalogListVtableRva, kDatalogListClipXOffset, false);
}

void __fastcall EnemySubtypeListDrawHook(void* list, void*, int pass) {
    DrawClippedList(list, pass, g_enemySubtypeListDraw,
                    kEnemySubtypeListVtableRva,
                    kEnemySubtypeListClipXOffset, false);
}

void __fastcall SettingsListDrawHook(void* list, void*, int pass) {
    DrawClippedList(list, pass, g_settingsListDraw,
                    kSettingsListVtableRva, kSettingsListClipXOffset, true);
}

void* __fastcall MissionListDrawHook(void* product, void*, int pass) {
    const auto aspect = display::CurrentAspectRatio();
    if (!product || !aspect.valid || aspect.safeScaleX >= 1.0f ||
        !scissor_fix::IsActive() || g_imageBase == 0u ||
        reinterpret_cast<std::uintptr_t>(Field<void*>(product, 0u)) !=
            g_imageBase + kMissionListProductVtableRva) {
        return g_missionListDraw(product, pass);
    }
    void* list = Field<void*>(product, kMissionListOffset);
    if (!list ||
        reinterpret_cast<std::uintptr_t>(Field<void*>(list, 0u)) !=
            g_imageBase + kMissionListVtableRva) {
        return g_missionListDraw(product, pass);
    }

    const int width = Field<int>(list, kMissionListWidthOffset);
    if (width < kMissionCollapsedWidth ||
        width > kMissionExpandedWidth) {
        return g_missionListDraw(product, pass);
    }

    const float gutter = ff13_ui::HorizontalColumnOffset(
        aspect, ff13_ui::ColumnSide::Right);
    const float progress =
        static_cast<float>(width - kMissionCollapsedWidth) /
        static_cast<float>(kMissionExpandedWidth - kMissionCollapsedWidth);
    const display::ScissorRect authored{
        static_cast<std::int32_t>(std::floor(-gutter)), 0,
        static_cast<std::int32_t>(std::ceil(
            width + gutter * (2.0f * progress - 1.0f))), 720};
    display::ScissorRect rect =
        display::FitAuthoredScissorRectToViewport(authored, aspect);
    rect.top = 0;
    rect.bottom = static_cast<std::int32_t>(aspect.height);
    if (rect.right <= rect.left) return g_missionListDraw(product, pass);

    ScopedScissorState restore;
    g_scissor.rect = rect;
    g_scissor.pending = true;
    g_scissor.active = false;
    g_scissor.missionScope = true;
    g_scissor.missionNestedPending = true;
    g_scissor.missionNativeLeft = authored.left;
    g_scissor.missionNativeWidth = authored.right - authored.left;
    g_scissor.missionExpansion = progress;
    return g_missionListDraw(product, pass);
}

void __cdecl ListScissorSubmitHook(int left, int top,
                                  int width, int height) {
    if (!g_scissor.pending) {
        if (g_scissor.missionScope && g_scissor.missionNestedPending) {
            g_scissor.missionNestedPending = false;
            const auto aspect = display::CurrentAspectRatio();
            const float gutter = ff13_ui::HorizontalColumnOffset(
                aspect, ff13_ui::ColumnSide::Right);
            left = g_scissor.missionNativeLeft;
            width += static_cast<int>(std::lround(
                2.0f * gutter * g_scissor.missionExpansion));
            const display::ScissorRect authored{
                left, top, left + width, top + height};
            g_scissor.rect =
                display::FitAuthoredScissorRectToViewport(authored, aspect);
            g_scissor.source = {
                std::max(left, 0), std::max(top, 0),
                left + width, top + height};
            g_scissor.active = true;
        }
        g_nativeScissorSubmit(left, top, width, height);
        return;
    }
    g_scissor.pending = false;
    if (g_scissor.missionScope) {
        left = g_scissor.missionNativeLeft;
        width = g_scissor.missionNativeWidth;
    }
    const auto aspect = display::CurrentAspectRatio();
    const auto trailing = [](int origin, int extent, std::uint32_t limit) {
        return static_cast<std::int32_t>(std::min(
            static_cast<std::int64_t>(origin) + extent,
            static_cast<std::int64_t>(limit)));
    };
    g_scissor.source = g_scissor.missionScope
        ? display::ScissorRect{
            std::max(left, 0), std::max(top, 0),
            left + width, top + height}
        : display::ScissorRect{
            std::max(left, 0), std::max(top, 0),
            trailing(left, width, aspect.width),
            trailing(top, height, aspect.height)};
    if (g_scissor.missionScope) g_scissor.active = true;
    g_nativeScissorSubmit(left, top, width, height);
    g_scissor.active = true;
}

} // namespace

bool RegisterCalls(patch::Transaction& calls, const ImageView& image) {
    for (const auto rva : kListScissorSubmitCallRvas) {
        const auto site = reinterpret_cast<std::uintptr_t>(Target(image, rva));
        const auto native = reinterpret_cast<std::uintptr_t>(
            Target(image, kNativeScissorSubmitRva));
        const auto expected = patch::EncodeRelativeCall32(site, native);
        const auto replacement = patch::EncodeRelativeCall32(
            site, reinterpret_cast<std::uintptr_t>(
                &ListScissorSubmitHook));
        if (!expected || !replacement ||
            !calls.Add(rva, *expected, *replacement)) return false;
    }
    return true;
}

void Prepare(const ImageView& image) {
    g_imageBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    g_nativeScissorSubmit = reinterpret_cast<NativeScissorSubmitFn>(
        Target(image, kNativeScissorSubmitRva));
}

bool InstallDetours(const ImageView& image) {
    return g_datalogListDrawDetour.Install(
            "ff13-datalog-list-scissor-scope",
            Target(image, kDatalogListDrawRva),
            reinterpret_cast<void*>(&DatalogListDrawHook),
            kGuiListDrawPrefix,
            reinterpret_cast<void**>(&g_datalogListDraw)) &&
        g_enemySubtypeListDrawDetour.Install(
            "ff13-enemy-subtype-list-scissor-scope",
            Target(image, kEnemySubtypeListDrawRva),
            reinterpret_cast<void*>(&EnemySubtypeListDrawHook),
            kGuiListDrawPrefix,
            reinterpret_cast<void**>(&g_enemySubtypeListDraw)) &&
        g_settingsListDrawDetour.Install(
            "ff13-settings-list-scissor-scope",
            Target(image, kSettingsListDrawRva),
            reinterpret_cast<void*>(&SettingsListDrawHook),
            kGuiListDrawPrefix,
            reinterpret_cast<void**>(&g_settingsListDraw)) &&
        g_missionListDrawDetour.Install(
            "ff13-mission-list-scissor-scope",
            Target(image, kMissionListDrawRva),
            reinterpret_cast<void*>(&MissionListDrawHook),
            kMissionListDrawPrefix,
            reinterpret_cast<void**>(&g_missionListDraw));
}

void Revert() {
    g_missionListDrawDetour.RevertAndClear(g_missionListDraw);
    g_settingsListDrawDetour.RevertAndClear(g_settingsListDraw);
    g_enemySubtypeListDrawDetour.RevertAndClear(g_enemySubtypeListDraw);
    g_datalogListDrawDetour.RevertAndClear(g_datalogListDraw);
}

bool ActiveRect(const display::ScissorRect& source,
                display::ScissorRect& output) {
    if (!g_scissor.active ||
        source.left != g_scissor.source.left ||
        source.top != g_scissor.source.top ||
        source.right != g_scissor.source.right ||
        source.bottom != g_scissor.source.bottom) return false;
    output = g_scissor.rect;
    return true;
}

} // namespace novafix::game::ff13_ui::menu_list_clip
