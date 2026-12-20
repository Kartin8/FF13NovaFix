#include "game/core/features.h"

#include "diagnostics/log.h"
#include "diagnostics/hook_profiler.h"
#include "compat/compatibility.h"
#include "game/core/catalog.h"
#include "game/core/game_profile.h"
#include "patch/detour32.h"

#include <windows.h>

#include <atomic>
#include <string>
#include <vector>

namespace novafix::game::features {
namespace {

INIT_ONCE g_registryOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_activationOnce = INIT_ONCE_STATIC_INIT;
struct RegisteredInitializer {
    const char* name{};
    bool (*function)(){};
    bool (*ready)(){};
};
std::vector<RegisteredInitializer> g_initializers;
struct RegisteredUpdate {
    void (*function)(){};
    hook_profiler::DynamicPoint timing;
};
std::vector<RegisteredUpdate> g_updates;
std::vector<void (*)()> g_topologyNotifications;
std::atomic_bool g_activated{false};

BOOL CALLBACK InitializeRegistry(PINIT_ONCE, PVOID, PVOID*) {
    const auto featureSet = adapters::FeaturesFor(CurrentProfile().title);
    g_initializers.reserve(featureSet.size());
    g_updates.reserve(featureSet.size());
    g_topologyNotifications.reserve(featureSet.size());
    const bool compatibilityAllowsChanges = compat::compatibility::AllowsNovaFixChanges();
    if (compatibilityAllowsChanges) {
        for (const adapters::FeatureDescriptor& feature : featureSet) {
            if (!Supports(feature.capability)) continue;
            if (feature.initialize) {
                g_initializers.push_back({
                    feature.name, feature.initialize, feature.ready});
            }
            if (feature.update) {
                std::string timingName = "feature.update.";
                timingName += feature.name;
                g_updates.push_back({
                    feature.update,
                    hook_profiler::RegisterDynamicPoint(timingName),
                });
            }
            if (feature.notifyDeviceTopologyChanged) {
                g_topologyNotifications.push_back(
                    feature.notifyDeviceTopologyChanged);
            }
        }
    }
    return TRUE;
}

void EnsureRegistry() {
    InitOnceExecuteOnce(
        &g_registryOnce, &InitializeRegistry, nullptr, nullptr);
}

BOOL CALLBACK ActivateRegistry(PINIT_ONCE, PVOID, PVOID*) {
    EnsureRegistry();
    struct ActivationRecord {
        const char* name{};
        bool (*ready)(){};
        bool initialized{};
    };
    std::vector<ActivationRecord> records;
    records.reserve(g_initializers.size());

    {
        patch::DetourBatchScope batch;
        for (const RegisteredInitializer& initialize : g_initializers) {
            records.push_back({
                initialize.name,
                initialize.ready,
                initialize.function(),
            });
        }
        batch.Commit();
    }

    std::size_t okCount = 0u;
    std::string failedList;
    for (const ActivationRecord& record : records) {
        const bool succeeded = record.initialized &&
            (!record.ready || record.ready());
        if (succeeded) {
            ++okCount;
        } else {
            if (!failedList.empty()) failedList += ", ";
            failedList += record.name;
        }
        LogDebug("Game hook: %s - %s", record.name,
                 succeeded ? "ok" : "not ok");
    }
    if (failedList.empty()) {
        LogInfo("Game hooks: %zu/%zu ok", okCount, records.size());
    } else {
        LogInfo("Game hooks: %zu/%zu ok (failed: %s)",
                okCount, records.size(), failedList.c_str());
    }
    g_activated.store(true, std::memory_order_release);
    return TRUE;
}

} // namespace

void Activate() {
    if (g_activated.load(std::memory_order_acquire)) return;
    InitOnceExecuteOnce(
        &g_activationOnce, &ActivateRegistry, nullptr, nullptr);
}

void Pump() {
    Activate();
    {
        hook_profiler::Scope profile(
            hook_profiler::Point::FeatureUpdates);
        for (const RegisteredUpdate& update : g_updates) {
            hook_profiler::Scope updateTiming(update.timing);
            update.function();
        }
    }
    hook_profiler::ReportIfDue();
}

void NotifyDeviceTopologyChanged() {
    EnsureRegistry();
    for (const auto notify : g_topologyNotifications) notify();
}

} // namespace novafix::game::features
