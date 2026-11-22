#include "d3d9/device/device_registry.h"

#include "d3d9/device/device_shader_hooks.h"
#include "d3d9/device/device_state_hooks.h"
#include "d3d9/shaders/alpha_shadow_variants.h"
#include "d3d9/shaders/minimap_shader_variant.h"
#include "d3d9/shaders/shader_corrections.h"
#include "display/aspect_ratio.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <vector>

namespace novafix::d3d9::device_registry {
namespace {

std::vector<DeviceRecord> g_devices;
std::deque<DeviceVtableRecord> g_deviceVtables;
SRWLOCK g_lock = SRWLOCK_INIT;
std::atomic<LONG> g_deviceGeneration{1};
std::atomic<void**> g_fastVtable0{nullptr};
std::atomic<const DeviceVtableRecord*> g_fastVtableRecord0{nullptr};
std::atomic<void**> g_fastVtable1{nullptr};
std::atomic<const DeviceVtableRecord*> g_fastVtableRecord1{nullptr};

void ResolveDeviceExtent(
    IDirect3DDevice9* device,
    const D3DPRESENT_PARAMETERS* parameters,
    UINT& width, UINT& height) {
    width = parameters ? parameters->BackBufferWidth : 0u;
    height = parameters ? parameters->BackBufferHeight : 0u;
    IDirect3DSurface9* backBuffer = nullptr;
    if (device && SUCCEEDED(device->GetBackBuffer(
            0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) &&
        backBuffer) {
        D3DSURFACE_DESC description{};
        if (SUCCEEDED(backBuffer->GetDesc(&description))) {
            width = description.Width;
            height = description.Height;
        }
        backBuffer->Release();
    }
}

DeviceVtableRecord* RecordDevice(
    IDirect3DDevice9* device, void** table, HWND window, bool forcedProfile,
    UINT backBufferWidth, UINT backBufferHeight, bool extended) {
    bool deviceRecorded = false;
    for (auto& record : g_devices) {
        if (!record.device || record.device == device) {
            record.device = device;
            record.vtable = table;
            record.window = window;
            record.forcedProfile = forcedProfile;
            record.extended = extended;
            record.backBufferWidth = backBufferWidth;
            record.backBufferHeight = backBufferHeight;
            deviceRecorded = true;
            break;
        }
    }
    if (!deviceRecorded) {
        g_devices.push_back({
            device, table, window, forcedProfile, extended,
            backBufferWidth, backBufferHeight,
        });
    }

    DeviceVtableRecord* vtableRecord = nullptr;
    for (auto& record : g_deviceVtables) {
        if (record.vtable == table) {
            vtableRecord = &record;
            break;
        }
    }
    if (!vtableRecord) {
        g_deviceVtables.emplace_back();
        vtableRecord = &g_deviceVtables.back();
    }
    return vtableRecord;
}

} // namespace

DeviceRecord FindDevice(IDirect3DDevice9* device) {
    thread_local IDirect3DDevice9* cachedDevice = nullptr;
    thread_local LONG cachedGeneration = 0;
    thread_local DeviceRecord cachedRecord{};
    const LONG generation = g_deviceGeneration.load(std::memory_order_acquire);
    if (device == cachedDevice && cachedGeneration == generation) {
        return cachedRecord;
    }

    DeviceRecord result{};
    AcquireSRWLockShared(&g_lock);
    for (const auto& record : g_devices) {
        if (record.device == device) {
            result = record;
            break;
        }
    }
    ReleaseSRWLockShared(&g_lock);
    cachedDevice = device;
    cachedGeneration = generation;
    cachedRecord = result;
    return result;
}

__declspec(noinline) const DeviceVtableRecord& FindDeviceVtableSlow(
    void** table) {
    static const DeviceVtableRecord empty{};
    const DeviceVtableRecord* result = nullptr;
    AcquireSRWLockShared(&g_lock);
    for (const auto& record : g_deviceVtables) {
        if (record.vtable == table) {
            result = &record;
            break;
        }
    }
    ReleaseSRWLockShared(&g_lock);
    return result ? *result : empty;
}

const DeviceVtableRecord& FindDeviceVtable(IDirect3DDevice9* device) {
    static const DeviceVtableRecord empty{};
    if (!device) return empty;
    void** const table = *reinterpret_cast<void***>(device);
    if (!table) return empty;
    if (table == g_fastVtable0.load(std::memory_order_acquire)) {
        return *g_fastVtableRecord0.load(std::memory_order_relaxed);
    }
    if (table == g_fastVtable1.load(std::memory_order_acquire)) {
        return *g_fastVtableRecord1.load(std::memory_order_relaxed);
    }
    return FindDeviceVtableSlow(table);
}

void DeactivateDevice(IDirect3DDevice9* device) {
    void** table = nullptr;
    std::array<patch::registry::ClaimId, kDeviceClaimCount> dormantClaims{};
    bool tableDormant = false;

    AcquireSRWLockExclusive(&g_lock);
    for (auto& record : g_devices) {
        if (record.device != device) continue;
        table = record.vtable;
        record = {};
        break;
    }
    if (table) {
        const bool stillActive = std::any_of(
            g_devices.begin(), g_devices.end(),
            [table](const DeviceRecord& record) {
                return record.device && record.vtable == table;
            });
        if (!stillActive) {
            for (const auto& record : g_deviceVtables) {
                if (record.vtable != table) continue;
                dormantClaims = record.claims;
                tableDormant = true;
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_deviceGeneration.fetch_add(2, std::memory_order_acq_rel);

    // Release shader variants owned by this specific device immediately so a
    // second device cannot keep dead shaders alive past device teardown.
    alpha_shadow_variants::ReleaseForDevice(device);
    shader_corrections::ReleaseOpaqueShadowVariantsForDevice(device);
    minimap_shader_variant::ReleaseForDevice(device);

    if (tableDormant) {
        for (const patch::registry::ClaimId claim : dormantClaims) {
            patch::registry::MarkDormant(claim);
        }
        device_shader_hooks::MarkDormant(table);
        device_state_hooks::MarkDormant(table);
    }
}

void UpdateDevicePresentation(IDirect3DDevice9* device,
                              const D3DPRESENT_PARAMETERS* parameters) {
    if (!device || !parameters) return;
    UINT width = 0u;
    UINT height = 0u;
    ResolveDeviceExtent(device, parameters, width, height);
    display::PublishBackBufferExtent(width, height);
    AcquireSRWLockExclusive(&g_lock);
    for (auto& record : g_devices) {
        if (record.device == device) {
            record.window = parameters->hDeviceWindow ? parameters->hDeviceWindow : record.window;
            record.backBufferWidth = width;
            record.backBufferHeight = height;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_deviceGeneration.fetch_add(2, std::memory_order_acq_rel);
}

void RegisterDevice(
    IDirect3DDevice9* device, void** table, HWND window, bool forcedProfile,
    const D3DPRESENT_PARAMETERS* parameters, bool extended,
    const DeviceHookPolicy& hookPolicy, InstallHooksFn installHooks) {
    UINT width = 0u;
    UINT height = 0u;
    ResolveDeviceExtent(device, parameters, width, height);

    AcquireSRWLockExclusive(&g_lock);
    DeviceVtableRecord* record = RecordDevice(
        device, table, window, forcedProfile, width, height, extended);
    installHooks(device, table, record, hookPolicy, extended);
    if (table) {
        void** const fast0 = g_fastVtable0.load(std::memory_order_relaxed);
        if (!fast0) {
            g_fastVtableRecord0.store(record, std::memory_order_relaxed);
            g_fastVtable0.store(table, std::memory_order_release);
        } else if (fast0 != table &&
                   !g_fastVtable1.load(std::memory_order_relaxed)) {
            g_fastVtableRecord1.store(record, std::memory_order_relaxed);
            g_fastVtable1.store(table, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_deviceGeneration.fetch_add(2, std::memory_order_acq_rel);
    display::PublishBackBufferExtent(width, height);
}

} // namespace novafix::d3d9::device_registry
