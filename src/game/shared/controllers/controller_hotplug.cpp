#include "game/shared/controllers/controller_hotplug.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/shared/controllers/controller_hotplug_backend.h"
#include "settings/performance_settings.h"

#include <windows.h>

#include <atomic>

namespace novafix::game::controller_hotplug {
namespace {

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
std::atomic_bool g_available{false};
bool g_previousSmartHotplugEnabled{};

void MaintainSettingState() {
    const bool enabled = settings::ActivePerformance().smartControllerHotplug;
    if (enabled && !g_previousSmartHotplugEnabled) {
        backend::NotifyTopologyChanged();
    }
    g_previousSmartHotplugEnabled = enabled;
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (!Supports(Capability::ControllerHotplug) || !backend::Initialize()) {
        LogWarning("Smart controller hotplug disabled: unsupported native backend");
        return TRUE;
    }

    g_previousSmartHotplugEnabled =
        settings::ActivePerformance().smartControllerHotplug;
    g_available.store(true, std::memory_order_release);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &Initialize, nullptr, nullptr);
    return g_available.load(std::memory_order_acquire);
}

bool Available() {
    return g_available.load(std::memory_order_acquire);
}

void Pump() {
    if (!g_available.load(std::memory_order_acquire)) return;
    MaintainSettingState();
    backend::Pump();
}

void NotifyDeviceTopologyChanged() {
    if (!g_available.load(std::memory_order_acquire) ||
        !settings::ActivePerformance().smartControllerHotplug) {
        return;
    }
    backend::NotifyTopologyChanged();
}

} // namespace novafix::game::controller_hotplug
