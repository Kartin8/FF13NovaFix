#include "game/titles/ff13/title_adapter.h"
#include "game/titles/ff13/camera/aspect_ratio.h"

#include "game/core/image_view.h"
#include "game/shared/audio/auto_se_debug_bypass.h"
#include "game/shared/controllers/controller_hotplug.h"
#include "game/shared/controllers/controller_vibration.h"
#include "game/shared/timing/facial_animation_timing.h"
#include "game/shared/timing/map_navigation_timing.h"
#include "game/titles/ff13/ui/scissor_fix.h"
#include "game/titles/ff13/animation/motion_blend_correction.h"
#include "game/titles/ff13/audio/filter_hang_fix.h"
#include "game/titles/ff13/timing/cutscene_terminal_frame.h"
#include "game/titles/ff13/timing/frame_pacing_runtime.h"
#include "game/titles/ff13/timing/step_counter_correction.h"
#include "game/titles/ff13/titan_route_correction.h"
#include "game/titles/ff13/ui/prompts/prompt_mode_manager.h"
#include "patch/detour32.h"

#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace novafix::game::adapters::ff13 {
namespace {

struct TaskDebugRing {
    void* heap;
    void* buffer;
    std::uint32_t capacity;
    std::uint32_t count;
};
static_assert(offsetof(TaskDebugRing, buffer) == 0x04u);
static_assert(offsetof(TaskDebugRing, capacity) == 0x08u);
static_assert(offsetof(TaskDebugRing, count) == 0x0Cu);

using TaskDebugResetFn = void(__thiscall*)(TaskDebugRing*);
constexpr std::uint32_t kTaskDebugResetRva = 0x00C00EC0u;
constexpr std::array<std::uint8_t, 12> kTaskDebugResetPrefix{
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x24, 0x89, 0x4D, 0xDC, 0x8B, 0x45, 0xDC,
};
patch::Detour32 g_taskDebugResetDetour;
TaskDebugResetFn g_origTaskDebugReset = nullptr;

void __fastcall TaskDebugResetHook(TaskDebugRing* self, void* /*edx*/) {
    if (self && self->buffer && self->capacity != 0u &&
        self->count == self->capacity) {
        self->count = 0u;
    }
    if (g_origTaskDebugReset) {
        g_origTaskDebugReset(self);
    }
}

bool InitializeTaskDebugGuard() {
    if (g_taskDebugResetDetour.IsInstalled()) return true;
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return false;
    const auto target = image->At(kTaskDebugResetRva, kTaskDebugResetPrefix.size());
    if (!target) return false;
    return g_taskDebugResetDetour.Install(
        "ff13-task-debug-guard",
        const_cast<std::byte*>(target->data()),
        reinterpret_cast<void*>(&TaskDebugResetHook),
        std::as_bytes(std::span{kTaskDebugResetPrefix}),
        reinterpret_cast<void**>(&g_origTaskDebugReset));
}

constexpr BYTE kAutoSeDebugPrefix[18] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C, 0x89, 0x4D, 0xF4,
    0x6A, 0xFF, 0x8B, 0x45, 0xF4, 0x8B, 0x48, 0x04, 0x51,
};
constexpr auto_se_debug::Contract kAutoSeDebugContract{
    "ff13-autosedebug-write4",
    "ff13-autosedebug-write6",
    0x0038F3D0u,
    0x0086B9A0u,
    kAutoSeDebugPrefix,
    kAutoSeDebugPrefix,
};
auto_se_debug::InstalledHooks g_autoSeDebugHooks;

bool InitializeAutoSeDebugBypass() {
    if (g_autoSeDebugHooks.write4.IsInstalled() ||
        g_autoSeDebugHooks.write6.IsInstalled()) {
        return true;
    }
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return false;
    return auto_se_debug::Install(
        *image, kAutoSeDebugContract, g_autoSeDebugHooks) > 0u;
}

constexpr CapabilityMask kCapabilities =
    CapabilityBit(Capability::LauncherGraphics) |
    CapabilityBit(Capability::FramePacing) |
    CapabilityBit(Capability::HighFpsFacialTiming) |
    CapabilityBit(Capability::DynamicPrompts) |
    CapabilityBit(Capability::ControllerHotplug) |
    CapabilityBit(Capability::ControllerVibration) |
    CapabilityBit(Capability::HighResolutionScissor) |
    CapabilityBit(Capability::PresentationOverride) |
    CapabilityBit(Capability::GracefulShutdown) |
    CapabilityBit(Capability::UiVertexBufferOptimization) |
    CapabilityBit(Capability::ScreenSpaceAlignment) |
    CapabilityBit(Capability::TextureFiltering) |
    CapabilityBit(Capability::MotionBlendCorrection) |
    CapabilityBit(Capability::TitanRouteCorrection) |
    CapabilityBit(Capability::ArbitraryAspectRatio) |
    CapabilityBit(Capability::AudioFilterHangCorrection) |
    CapabilityBit(Capability::PerformanceOptimization) |
    CapabilityBit(Capability::NativeNotifications) |
    CapabilityBit(Capability::FieldOfView);

constexpr std::array<BuildDescriptor, 2> kBuilds{{
    {
        {IMAGE_FILE_MACHINE_I386, IMAGE_NT_OPTIONAL_HDR32_MAGIC,
         0x545C8A57u, 38313984u, 13185024u, 0x650CAF9A22A812E3ull},
        ReleaseChannel::Steam,
        "Steam 2014 (Nova/community replacement executable)",
        "Steam 2014 Nova/community layout (modified executable)",
        kCapabilities,
    },
    {
        {IMAGE_FILE_MACHINE_I386, IMAGE_NT_OPTIONAL_HDR32_MAGIC,
         0x545C8A57u, 38899712u, 13181582u, 0xD12001E1F49CAE5Aull},
        ReleaseChannel::Steam,
        "Steam 2014 (original CEG executable)",
        "Steam 2014 original CEG/LAA layout (modified executable)",
        kCapabilities,
    },
}};

constexpr std::array<FeatureDescriptor, 15> kFeatures{{
    {"arbitrary-aspect-ratio", Capability::ArbitraryAspectRatio,
     &ff13_aspect_ratio::Initialize, nullptr, nullptr,
     &ff13_aspect_ratio::IsActive},
    {"frame-pacing", Capability::FramePacing,
     &ff13_frame_pacing_runtime::Initialize,
     &ff13_frame_pacing_runtime::Pump, nullptr},
    {"high-fps-facial-timing", Capability::HighFpsFacialTiming,
     &facial_animation_timing::Initialize, &facial_animation_timing::Pump,
     nullptr},
    {"map-navigation-timing", Capability::FramePacing,
     &map_navigation_timing::Initialize, &map_navigation_timing::Pump,
     nullptr},
    {"dynamic-prompts", Capability::DynamicPrompts,
     &ff13_prompt_mode::Initialize, nullptr, nullptr},
    {"controller-hotplug", Capability::ControllerHotplug,
     &controller_hotplug::Initialize,
     &controller_hotplug::Pump,
     &controller_hotplug::NotifyDeviceTopologyChanged,
     &controller_hotplug::Available},
    {"controller-vibration", Capability::ControllerVibration,
     &controller_vibration::Initialize,
     &controller_vibration::Pump,
     &controller_vibration::NotifyDeviceTopologyChanged},
    {"high-resolution-scissor", Capability::HighResolutionScissor,
     &scissor_fix::Initialize, &scissor_fix::Pump, nullptr},
    {"ff13-motion-blend", Capability::MotionBlendCorrection,
     &ff13_motion_blend_correction::Initialize, nullptr, nullptr},
    {"ff13-titan-route", Capability::TitanRouteCorrection,
     &ff13_titan_route_correction::Initialize, nullptr, nullptr},
    {"cutscene-terminal-frame-fix", Capability::FramePacing,
     &ff13_cutscene_terminal_frame::Initialize, nullptr, nullptr},
    {"ff13-step-counter-fix", Capability::FramePacing,
     &ff13_step_counter_correction::Initialize,
     &ff13_step_counter_correction::Pump, nullptr,
     &ff13_step_counter_correction::IsActive},
    {"ff13-audio-filter-hang-fix", Capability::AudioFilterHangCorrection,
     &ff13_audio_filter_hang_fix::Initialize, nullptr, nullptr,
     &ff13_audio_filter_hang_fix::IsActive},
    {"ff13-task-debug-guard", Capability::FramePacing,
     &InitializeTaskDebugGuard, nullptr, nullptr},
    {"ff13-autosedebug-bypass", Capability::PerformanceOptimization,
     &InitializeAutoSeDebugBypass, nullptr, nullptr},
}};

} // namespace

std::span<const BuildDescriptor> Builds() {
    return kBuilds;
}

std::span<const FeatureDescriptor> Features() {
    return kFeatures;
}

} // namespace novafix::game::adapters::ff13
