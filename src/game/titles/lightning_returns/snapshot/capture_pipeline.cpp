#include "game/titles/lightning_returns/snapshot/capture_pipeline.h"

#include "diagnostics/hook_profiler.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/titles/lightning_returns/snapshot/image_capture.h"
#include "game/titles/lightning_returns/snapshot/outerworld_menu.h"
#include "overlay/overlay.h"
#include "patch/detour32.h"

#include <windows.h>
#include <d3d9.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::lr_snapshot::capture_pipeline {
namespace {

constexpr uint32_t kCameraUpdateRva = 0x00047E30u;
constexpr uint32_t kCameraAcceptRva = 0x00047EC0u;
constexpr uint32_t kCameraHidInputRva = 0x00048030u;
constexpr uint32_t kFilterHidButtonsRva = 0x003A3DD0u;
constexpr uint32_t kGuiManagerSlotRva = 0x04CF19F4u;

constexpr BYTE kCameraUpdatePrefix[16] = {
    0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1, 0x8B, 0x86,
    0x90, 0x00, 0x00, 0x00, 0x83, 0xE8, 0x02, 0x75};
constexpr BYTE kCameraAcceptPrefix[16] = {
    0x56, 0x8B, 0xF1, 0x83, 0xBE, 0x90, 0x00, 0x00,
    0x00, 0x00, 0x75, 0x3F, 0x6A, 0xFF, 0x6A, 0x00};
constexpr BYTE kCameraHidInputPrefix[9] = {
    0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x8B, 0x40, 0x0C};
constexpr BYTE kFilterHidButtonsPrefix[16] = {
    0x55, 0x8B, 0xEC, 0x8B, 0x81, 0x7C, 0x0A, 0x00,
    0x00, 0x23, 0x45, 0x08, 0x5D, 0xC2, 0x04, 0x00};

constexpr uint32_t kGuiHiddenFlag = 0x02u;
constexpr uint32_t kHidButtonY = 0x10u;
constexpr uint32_t kHidButtonA = 0x20u;
constexpr uint32_t kHidButtonB = 0x80u;

struct GuiComponent {
    BYTE pad_00[164];
    uint32_t flags; // +164 (0xA4): bit 0x02 suppresses GuiActionObject::Draw
};
static_assert(offsetof(GuiComponent, flags) == 164u);

struct SnsCameraMode {
    void** vtable;           // +0x00
    BYTE pad_04[140];
    int32_t state;           // +144 (0x90)
    BYTE pad_94[8];
    GuiComponent* hudPrefab; // +156 (0x9C): prefab 3033 child of root (+0x34)
};
static_assert(offsetof(SnsCameraMode, state) == 144u);
static_assert(offsetof(SnsCameraMode, hudPrefab) == 156u);

struct HidInput {
    BYTE pad_00[12];
    uint32_t buttons; // +12 (0x0C)
};
static_assert(offsetof(HidInput, buttons) == 12u);

using CameraUpdateFn = void (__thiscall*)(SnsCameraMode*, float);
using CameraAcceptFn = void (__thiscall*)(SnsCameraMode*);
using CameraHidInputFn =
    int (__thiscall*)(void*, const HidInput*, SnsCameraMode*);
using FilterHidButtonsFn = uint32_t (__thiscall*)(const void*, uint32_t);

enum : LONG {
    kCaptureIdle = 0,
    kCaptureWaitHudFreeFrame = 1,
    kCaptureReadyForPresent = 2,
};

patch::Detour32 g_cameraAcceptDetour;
patch::Detour32 g_cameraUpdateDetour;
patch::Detour32 g_cameraHidInputDetour;
CameraAcceptFn g_originalCameraAccept = nullptr;
CameraUpdateFn g_originalCameraUpdate = nullptr;
CameraHidInputFn g_originalCameraHidInput = nullptr;
FilterHidButtonsFn g_filterHidButtons = nullptr;
const void* const* g_guiManagerSlot = nullptr;

volatile LONG g_captureStage = kCaptureIdle;
volatile LONG g_captureHoldTicks = 0;

template <size_t Size>
bool PrefixMatches(const ImageView& image, uint32_t rva,
                   const BYTE (&expected)[Size]) {
    const auto bytes = image.At(rva, Size);
    return bytes && memcmp(bytes->data(), expected, Size) == 0;
}

int __fastcall CameraHidInputHook(
    void* listener, void*, const HidInput* input, SnsCameraMode* camera) {
    if (camera && camera->state == 0 && camera->hudPrefab && input &&
        g_filterHidButtons && g_guiManagerSlot && *g_guiManagerSlot) {
        const uint32_t pressed =
            g_filterHidButtons(*g_guiManagerSlot, input->buttons);
        if ((pressed & kHidButtonY) != 0u &&
            (pressed & (kHidButtonA | kHidButtonB)) == 0u) {
            camera->hudPrefab->flags ^= kGuiHiddenFlag;
        }
    }
    return g_originalCameraHidInput
        ? g_originalCameraHidInput(listener, input, camera) : 0;
}

void __fastcall CameraAcceptHook(SnsCameraMode* camera, void*) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-camera-accept-total");
    const CameraAcceptFn original = g_originalCameraAccept;
    if (!original) return;

    const bool willCapture =
        camera && camera->state == 0 &&
        outerworld_menu::HasOfflineSnapshotMenu();
    bool alreadyHidden = false;
    if (willCapture && camera->hudPrefab) {
        alreadyHidden = (camera->hudPrefab->flags & kGuiHiddenFlag) != 0u;
        camera->hudPrefab->flags |= kGuiHiddenFlag;
        MemoryBarrier();
    }

    original(camera);

    if (willCapture) {
        InterlockedExchange(&g_captureHoldTicks, 6);
        InterlockedExchange(
            &g_captureStage,
            alreadyHidden ? kCaptureReadyForPresent
                          : kCaptureWaitHudFreeFrame);
    }
}

void __fastcall CameraUpdateHook(
    SnsCameraMode* camera, void*, float deltaSeconds) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.lr.snapshot-camera-update-total");
    const CameraUpdateFn original = g_originalCameraUpdate;
    if (!original) return;

    if (camera && camera->state == 2) {
        // Reaching state == 2 in Update proves SnsCameraMode::Draw(0) already
        // built a frame with root hidden and retired the prior render frame.
        InterlockedCompareExchange(
            &g_captureStage,
            kCaptureReadyForPresent,
            kCaptureWaitHudFreeFrame);
        if (InterlockedCompareExchange(&g_captureStage, 0, 0) !=
            kCaptureIdle) {
            if (InterlockedDecrement(&g_captureHoldTicks) >= 0) {
                return;
            }
            InterlockedExchange(&g_captureStage, kCaptureIdle);
        }
    }

    original(camera, deltaSeconds);
}

} // namespace

bool HasExpectedContract(const ImageView& image) {
    return PrefixMatches(image, kCameraAcceptRva, kCameraAcceptPrefix) &&
        PrefixMatches(image, kCameraUpdateRva, kCameraUpdatePrefix) &&
        PrefixMatches(image, kCameraHidInputRva, kCameraHidInputPrefix) &&
        PrefixMatches(image, kFilterHidButtonsRva, kFilterHidButtonsPrefix) &&
        image.At(kGuiManagerSlotRva, sizeof(void*)).has_value();
}

bool InstallHooks(const ImageView& image) {
    const auto cameraAccept =
        image.At(kCameraAcceptRva, sizeof(kCameraAcceptPrefix));
    const auto cameraUpdate =
        image.At(kCameraUpdateRva, sizeof(kCameraUpdatePrefix));
    const auto cameraHidInput =
        image.At(kCameraHidInputRva, sizeof(kCameraHidInputPrefix));
    const auto filterHidButtons =
        image.At(kFilterHidButtonsRva, sizeof(kFilterHidButtonsPrefix));
    const auto guiManagerSlot =
        image.At(kGuiManagerSlotRva, sizeof(void*));
    if (!cameraAccept || !cameraUpdate || !cameraHidInput ||
        !filterHidButtons || !guiManagerSlot) {
        return false;
    }

    g_filterHidButtons = reinterpret_cast<FilterHidButtonsFn>(
        const_cast<std::byte*>(filterHidButtons->data()));
    g_guiManagerSlot = reinterpret_cast<const void* const*>(
        guiManagerSlot->data());

    if (!g_cameraAcceptDetour.Install(
            "lr-offline-snapshot-camera-accept",
            const_cast<std::byte*>(cameraAccept->data()),
            reinterpret_cast<void*>(&CameraAcceptHook),
            {reinterpret_cast<const std::byte*>(kCameraAcceptPrefix),
             sizeof(kCameraAcceptPrefix)},
            reinterpret_cast<void**>(&g_originalCameraAccept))) {
        return false;
    }
    if (!g_cameraUpdateDetour.Install(
            "lr-offline-snapshot-camera-complete",
            const_cast<std::byte*>(cameraUpdate->data()),
            reinterpret_cast<void*>(&CameraUpdateHook),
            {reinterpret_cast<const std::byte*>(kCameraUpdatePrefix),
             sizeof(kCameraUpdatePrefix)},
            reinterpret_cast<void**>(&g_originalCameraUpdate))) {
        return false;
    }
    if (!g_cameraHidInputDetour.Install(
            "lr-offline-snapshot-camera-hid-input",
            const_cast<std::byte*>(cameraHidInput->data()),
            reinterpret_cast<void*>(&CameraHidInputHook),
            {reinterpret_cast<const std::byte*>(kCameraHidInputPrefix),
             sizeof(kCameraHidInputPrefix)},
            reinterpret_cast<void**>(&g_originalCameraHidInput))) {
        return false;
    }
    return true;
}

bool RevertHooks() {
    InterlockedExchange(&g_captureStage, kCaptureIdle);
    InterlockedExchange(&g_captureHoldTicks, 0);
    bool clean = true;
    clean = g_cameraHidInputDetour.RevertAndClear(
                g_originalCameraHidInput) && clean;
    clean = g_cameraUpdateDetour.RevertAndClear(
                g_originalCameraUpdate) && clean;
    clean = g_cameraAcceptDetour.RevertAndClear(
                g_originalCameraAccept) && clean;
    g_filterHidButtons = nullptr;
    g_guiManagerSlot = nullptr;
    return clean;
}

void OnPresent(IDirect3DDevice9* device) {
    if (CurrentProfile().title != Title::LightningReturns) return;
    if (InterlockedCompareExchange(
            &g_captureStage, kCaptureIdle, kCaptureReadyForPresent) !=
        kCaptureReadyForPresent) {
        return;
    }
    InterlockedExchange(&g_captureHoldTicks, 0);

    capture::CapturedImage image = {};
    if (!capture::CaptureBackBufferPixels(device, image)) {
        overlay::ShowNotification(
            "Snapshot could not be saved\nSee NovaFix.log for details.");
        return;
    }
    capture::SaveAsync(image);
}

} // namespace novafix::game::lr_snapshot::capture_pipeline
