#include "game/shared/timing/map_navigation_timing.h"

#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "settings/performance_settings.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::map_navigation_timing {
namespace {

// GuiMainWholeMap pan (15.0 / zoom) and zoom (+-0.025) are hardcoded per-frame
// across all three games, tuned for console 30 fps
constexpr float kRefFrameMs = 1000.0f / 30.0f;
constexpr float kZoomStep = 0.025f;
constexpr float kMinScale = 0.005f;

using UpdateFn = int(__thiscall*)(void* self, float dtMs);
using PanFn = int(__thiscall*)(void* self, float stickX, float stickY,
                               uint32_t z, uint32_t w);
using ZoomFn = int(__thiscall*)(void* self);

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
std::atomic_bool g_available{false};
std::atomic_bool g_enabled{false};

patch::Detour32 g_updateDetour;
patch::Detour32 g_update2Detour;
patch::Detour32 g_panDetour;
patch::Detour32 g_zoomInDetour;
patch::Detour32 g_zoomOutDetour;
patch::Detour32 g_zoomStickDetour;

UpdateFn g_origUpdate = nullptr;
UpdateFn g_origUpdate2 = nullptr;
PanFn g_origPan = nullptr;
ZoomFn g_origZoomIn = nullptr;
ZoomFn g_origZoomOut = nullptr;
PanFn g_origZoomStick = nullptr;

size_t g_zoomOffset = 0;
const float* g_zoomDeadzone = nullptr;

// only scale stick calls that come from the per-frame map update so d-pad nudges stay untouched
thread_local float g_activeDtMs = 0.0f;

float ActiveScale() {
    if (!g_enabled.load(std::memory_order_relaxed)) return 1.0f;
    const float dt = g_activeDtMs;
    if (!std::isfinite(dt) || dt <= 0.0f || dt >= kRefFrameMs) return 1.0f;
    const float scale = dt / kRefFrameMs;
    return scale < kMinScale ? kMinScale : scale;
}

int __fastcall UpdateHook(void* self, void*, float dtMs) {
    if (!g_origUpdate) return 0;
    const float prev = g_activeDtMs;
    g_activeDtMs = dtMs;
    const int ret = g_origUpdate(self, dtMs);
    g_activeDtMs = prev;
    return ret;
}

int __fastcall Update2Hook(void* self, void*, float dtMs) {
    if (!g_origUpdate2) return 0;
    const float prev = g_activeDtMs;
    g_activeDtMs = dtMs;
    const int ret = g_origUpdate2(self, dtMs);
    g_activeDtMs = prev;
    return ret;
}

int __fastcall PanHook(void* self, void*, float stickX, float stickY,
                       uint32_t z, uint32_t w) {
    if (!g_origPan) return 0;
    const float scale = ActiveScale();
    if (scale < 1.0f) {
        stickX *= scale;
        stickY *= scale;
    }
    return g_origPan(self, stickX, stickY, z, w);
}

// pre-offset zoom before calling original so the native clamp and layout refresh still run as-is
int __fastcall ZoomInHook(void* self, void*) {
    if (!g_origZoomIn) return 0;
    const float scale = ActiveScale();
    if (self && scale < 1.0f) {
        auto* zoom = reinterpret_cast<float*>(
            static_cast<BYTE*>(self) + g_zoomOffset);
        *zoom -= kZoomStep * (1.0f - scale);
    }
    return g_origZoomIn(self);
}

int __fastcall ZoomOutHook(void* self, void*) {
    if (!g_origZoomOut) return 0;
    const float scale = ActiveScale();
    if (self && scale < 1.0f) {
        auto* zoom = reinterpret_cast<float*>(
            static_cast<BYTE*>(self) + g_zoomOffset);
        *zoom += kZoomStep * (1.0f - scale);
    }
    return g_origZoomOut(self);
}

int __fastcall ZoomStickHook(void* self, void*, float stickX, float stickY,
                             uint32_t z, uint32_t w) {
    if (!g_origZoomStick) return 0;
    const float scale = ActiveScale();
    if (self && scale < 1.0f && std::fabs(stickY) > std::fabs(stickX)) {
        const float deadzone = g_zoomDeadzone ? *g_zoomDeadzone : 0.2f;
        auto* zoom = reinterpret_cast<float*>(
            static_cast<BYTE*>(self) + g_zoomOffset);
        if (stickY > deadzone) {
            *zoom -= kZoomStep * (1.0f - scale);
        } else if (stickY < -deadzone) {
            *zoom += kZoomStep * (1.0f - scale);
        }
    }
    return g_origZoomStick(self, stickX, stickY, z, w);
}

template <size_t N>
bool InstallFixed(patch::Detour32& detour, const char* name,
                  const ImageView& image, uint32_t rva,
                  const BYTE (&prefix)[N], void* hook, void** orig) {
    const auto range = image.At(rva, N);
    if (!range) return false;
    return detour.Install(
        name, const_cast<std::byte*>(range->data()), hook,
        std::as_bytes(std::span<const BYTE, N>{prefix}), orig);
}

bool InstallXiii(const ImageView& image) {
    static constexpr BYTE kUpdatePrefix[12] = {
        0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0,
        0x81, 0xEC, 0x20, 0x01, 0x00, 0x00,
    };
    static constexpr BYTE kPanPrefix[9] = {
        0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x28, 0x89, 0x4D, 0xD8,
    };
    static constexpr BYTE kZoomPrefix[7] = {
        0x55, 0x8B, 0xEC, 0x51, 0x89, 0x4D, 0xFC,
    };

    g_zoomOffset = 0xB0u;
    if (!InstallFixed(g_updateDetour, "map-nav-xiii-update", image, 0x5F2D70u,
                      kUpdatePrefix, reinterpret_cast<void*>(&UpdateHook),
                      reinterpret_cast<void**>(&g_origUpdate))) {
        return false;
    }
    if (!InstallFixed(g_panDetour, "map-nav-xiii-pan", image, 0x5EEF10u,
                      kPanPrefix, reinterpret_cast<void*>(&PanHook),
                      reinterpret_cast<void**>(&g_origPan))) {
        g_updateDetour.RevertAndClear(g_origUpdate);
        return false;
    }
    InstallFixed(g_zoomInDetour, "map-nav-xiii-zoom-in", image, 0x5EF0E0u,
                 kZoomPrefix, reinterpret_cast<void*>(&ZoomInHook),
                 reinterpret_cast<void**>(&g_origZoomIn));
    InstallFixed(g_zoomOutDetour, "map-nav-xiii-zoom-out", image, 0x5EF140u,
                 kZoomPrefix, reinterpret_cast<void*>(&ZoomOutHook),
                 reinterpret_cast<void**>(&g_origZoomOut));
    return true;
}

bool InstallXiii2(const ImageView& image) {
    static constexpr BYTE kUpdatePrefix[9] = {
        0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC, 0x34,
    };
    static constexpr BYTE kZoomStickPrefix[6] = {
        0xF3, 0x0F, 0x10, 0x4C, 0x24, 0x08,
    };
    static constexpr BYTE kPanOp[4] = {0xF3, 0x0F, 0x10, 0x05};
    static constexpr BYTE kPanNextOp[4] = {0xF3, 0x0F, 0x10, 0x15};
    static constexpr BYTE kPanTail[3] = {0x56, 0x8B, 0xF1};

    // 0x480590 starts with movss xmm0, [abs32] so validate the relocated target before copying live bytes
    const auto panRange = image.At(0x480590u, 19u);
    const auto expectedOne = image.Address32(0x1EDD0C4u, sizeof(float));
    if (!panRange || !expectedOne) return false;

    const BYTE* panBytes = reinterpret_cast<const BYTE*>(panRange->data());
    uint32_t liveAddr = 0;
    std::memcpy(&liveAddr, panBytes + 4u, sizeof(liveAddr));
    if (std::memcmp(panBytes, kPanOp, sizeof(kPanOp)) != 0 ||
        liveAddr != *expectedOne ||
        std::memcmp(panBytes + 8u, kPanNextOp, sizeof(kPanNextOp)) != 0 ||
        std::memcmp(panBytes + 16u, kPanTail, sizeof(kPanTail)) != 0) {
        return false;
    }

    g_zoomOffset = 0xB0u;
    if (const auto deadzoneRange = image.At(0x1F50D78u, sizeof(float))) {
        g_zoomDeadzone = reinterpret_cast<const float*>(deadzoneRange->data());
    }

    if (!InstallFixed(g_updateDetour, "map-nav-xiii2-update", image, 0x482CE0u,
                      kUpdatePrefix, reinterpret_cast<void*>(&UpdateHook),
                      reinterpret_cast<void**>(&g_origUpdate))) {
        return false;
    }
    if (!g_panDetour.Install("map-nav-xiii2-pan",
                             const_cast<std::byte*>(panRange->data()),
                             reinterpret_cast<void*>(&PanHook),
                             panRange->subspan(0u, 8u),
                             reinterpret_cast<void**>(&g_origPan))) {
        g_updateDetour.RevertAndClear(g_origUpdate);
        return false;
    }
    InstallFixed(g_zoomStickDetour, "map-nav-xiii2-zoom", image, 0x480ED0u,
                 kZoomStickPrefix, reinterpret_cast<void*>(&ZoomStickHook),
                 reinterpret_cast<void**>(&g_origZoomStick));
    return true;
}

bool InstallLr(const ImageView& image) {
    static constexpr BYTE kUpdatePrefix[9] = {
        0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08, 0x83, 0xE4, 0xF0,
    };
    static constexpr BYTE kPanPrefix[9] = {
        0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x56, 0x8B, 0xF1,
    };
    static constexpr BYTE kZoomPrefix[8] = {
        0xF3, 0x0F, 0x10, 0x81, 0xC0, 0x00, 0x00, 0x00,
    };

    g_zoomOffset = 0xC0u;
    if (!InstallFixed(g_updateDetour, "map-nav-lr-update", image, 0x43D1B0u,
                      kUpdatePrefix, reinterpret_cast<void*>(&UpdateHook),
                      reinterpret_cast<void**>(&g_origUpdate))) {
        return false;
    }
    if (!InstallFixed(g_panDetour, "map-nav-lr-pan", image, 0x436D50u,
                      kPanPrefix, reinterpret_cast<void*>(&PanHook),
                      reinterpret_cast<void**>(&g_origPan))) {
        g_updateDetour.RevertAndClear(g_origUpdate);
        return false;
    }
    // marker placement mode has its own update loop calling the same pan/zoom methods
    InstallFixed(g_update2Detour, "map-nav-lr-marker-update", image, 0x43C6F0u,
                 kUpdatePrefix, reinterpret_cast<void*>(&Update2Hook),
                 reinterpret_cast<void**>(&g_origUpdate2));
    InstallFixed(g_zoomInDetour, "map-nav-lr-zoom-in", image, 0x436E10u,
                 kZoomPrefix, reinterpret_cast<void*>(&ZoomInHook),
                 reinterpret_cast<void**>(&g_origZoomIn));
    InstallFixed(g_zoomOutDetour, "map-nav-lr-zoom-out", image, 0x436E50u,
                 kZoomPrefix, reinterpret_cast<void*>(&ZoomOutHook),
                 reinterpret_cast<void**>(&g_origZoomOut));
    return true;
}

BOOL CALLBACK InitializeOnce(PINIT_ONCE, PVOID, PVOID*) {
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    bool ok = false;
    switch (CurrentProfile().title) {
    case Title::FinalFantasyXIII:
        ok = InstallXiii(*image);
        break;
    case Title::FinalFantasyXIII2:
        ok = InstallXiii2(*image);
        break;
    case Title::LightningReturns:
        ok = InstallLr(*image);
        break;
    case Title::Unknown:
        return TRUE;
    }

    if (!ok) {
        return TRUE;
    }

    g_enabled.store(settings::ActivePerformance().highFpsCorrectness,
                    std::memory_order_release);
    g_available.store(true, std::memory_order_release);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &InitializeOnce, nullptr, nullptr);
    return g_available.load(std::memory_order_acquire);
}

void Pump() {
    if (!g_available.load(std::memory_order_acquire)) return;
    const bool enabled = settings::ActivePerformance().highFpsCorrectness;
    if (g_enabled.load(std::memory_order_relaxed) != enabled) {
        g_enabled.store(enabled, std::memory_order_release);
    }
}

} // namespace novafix::game::map_navigation_timing
