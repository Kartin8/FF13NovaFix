#include "game/titles/lightning_returns/camera/fov.h"

#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/shared/camera/fov_adjust.h"
#include "patch/detour32.h"

#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace novafix::game::lr_camera_fov {
namespace {

constexpr std::uint32_t kSceneCameraPerspectiveRva = 0x0030A070u;
constexpr std::uint32_t kSceneCameraSetFovRva = 0x00309EF0u;

constexpr std::array<std::uint32_t, 2> kFieldPerspectiveReturnRvas{
    0x00210D34u,
    0x0020CD22u,
};
constexpr std::array<std::uint32_t, 4> kBattleSetFovReturnRvas{
    0x0016B31Bu,
    0x00178C86u,
    0x00178DD5u,
    0x00178EB0u,
};

constexpr std::array<std::byte, 10> kSceneCameraPerspectivePrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xEC}, std::byte{0x0C}, std::byte{0x56}, std::byte{0x57},
    std::byte{0x8B}, std::byte{0xF1},
};
constexpr std::array<std::byte, 9> kSceneCameraSetFovPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xEC}, std::byte{0x0C}, std::byte{0x56}, std::byte{0x8B},
    std::byte{0xF1},
};

using SceneCameraPerspectiveFn = int (__thiscall*)(
    void* sceneCamera, float fov, float nearPlane, float farPlane,
    float aspect, int tracked);
using SceneCameraSetFovFn = int (__thiscall*)(
    void* sceneCamera, float fov, std::uint8_t index, int tracked);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
std::uintptr_t g_moduleBase{};
patch::Detour32 g_perspectiveDetour;
patch::Detour32 g_setFovDetour;
SceneCameraPerspectiveFn g_origPerspective{};
SceneCameraSetFovFn g_origSetFov{};

int __fastcall SceneCameraPerspectiveHook(
    void* sceneCamera, void*, float fov, float nearPlane, float farPlane,
    float aspect, int tracked) {
    if (camera_fov::MatchesReturnRva(
            NOVAFIX_RETURN_ADDRESS(), g_moduleBase,
            kFieldPerspectiveReturnRvas)) {
        fov = camera_fov::ApplyHalfFovRadians(fov);
    }
    return g_origPerspective(
        sceneCamera, fov, nearPlane, farPlane, aspect, tracked);
}

int __fastcall SceneCameraSetFovHook(
    void* sceneCamera, void*, float fov, std::uint8_t index, int tracked) {
    if (index == 0u &&
        camera_fov::MatchesReturnRva(
            NOVAFIX_RETURN_ADDRESS(), g_moduleBase, kBattleSetFovReturnRvas)) {
        fov = camera_fov::ApplyHalfFovRadians(fov);
    }
    return g_origSetFov(sceneCamera, fov, index, tracked);
}

BOOL CALLBACK InitializeOnce(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::FieldOfView)) {
        return TRUE;
    }
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;
    g_moduleBase = reinterpret_cast<std::uintptr_t>(image->Bytes().data());

    const auto perspective = image->At(
        kSceneCameraPerspectiveRva, kSceneCameraPerspectivePrefix.size());
    const auto setFov = image->At(
        kSceneCameraSetFovRva, kSceneCameraSetFovPrefix.size());
    if (!perspective || !setFov) return TRUE;

    if (!g_perspectiveDetour.Install(
            "lr-scene-camera-perspective-fov",
            const_cast<std::byte*>(perspective->data()),
            reinterpret_cast<void*>(&SceneCameraPerspectiveHook),
            kSceneCameraPerspectivePrefix,
            reinterpret_cast<void**>(&g_origPerspective)) ||
        !g_setFovDetour.Install(
            "lr-scene-camera-fov",
            const_cast<std::byte*>(setFov->data()),
            reinterpret_cast<void*>(&SceneCameraSetFovHook),
            kSceneCameraSetFovPrefix,
            reinterpret_cast<void**>(&g_origSetFov))) {
        g_setFovDetour.RevertAndClear(g_origSetFov);
        g_perspectiveDetour.RevertAndClear(g_origPerspective);
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &InitializeOnce, nullptr, nullptr);
    return g_perspectiveDetour.IsInstalled() && g_setFovDetour.IsInstalled();
}

} // namespace novafix::game::lr_camera_fov
