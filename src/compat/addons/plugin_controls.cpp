#include "compat/addons/plugin_controls.h"
#include "compat/addons/plugin_descriptor.h"
#include "compat/addons/native_notifications.h"

#include "common/guarded_call.h"
#include "diagnostics/log.h"
#include "novafix/plugin.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

// Plugin C/C++ ABI contract assertions (32-bit x86 host).
static_assert(sizeof(void*) == 4u);
static_assert(offsetof(NovaFixPluginNativeMenuItem, userData) == 28u);
static_assert(sizeof(NovaFixPluginNativeMenuItem) == 32u);
static_assert(offsetof(NovaFixPluginNativeMenu, items) == 20u);
static_assert(sizeof(NovaFixPluginNativeMenu) == 24u);
static_assert(offsetof(NovaFixPluginControl, extensions) == 56u);
static_assert(offsetof(NovaFixPluginDescriptor, author) == 40u);
static_assert(offsetof(NovaFixPluginHost, hostContext) == 28u);
static_assert(sizeof(NovaFixPluginControl) == 60u);
static_assert(sizeof(NovaFixPluginDescriptor) == 76u);
static_assert(sizeof(NovaFixPluginHost) == 36u);
static_assert(sizeof(NovaFixPluginExtension) == 16u);
static_assert(sizeof(NovaFixPluginControlStateExtension) == 24u);
static_assert(sizeof(NovaFixPluginStatusTextExtension) == 28u);
static_assert(sizeof(NovaFixPluginColorExtension) == 32u);
static_assert(sizeof(NovaFixPluginPresentationExtension) == 20u);
static_assert(sizeof(NovaFixPluginValueDisplayExtension) == 28u);
static_assert(sizeof(NovaFixPluginServiceHeader) == 8u);
static_assert(sizeof(NovaFixPluginLogService) == 16u);
static_assert(offsetof(NovaFixPluginNativeNotificationOptions, position) == 20u);
static_assert(sizeof(NovaFixPluginNativeNotificationOptions) == 24u);
static_assert(sizeof(NovaFixPluginNativeNotificationService) == 20u);
static_assert(std::is_trivially_copyable_v<NovaFixPluginControl>);
static_assert(std::is_trivially_copyable_v<NovaFixPluginDescriptor>);
static_assert(std::is_trivially_copyable_v<NovaFixPluginHost>);
static_assert(std::is_trivially_copyable_v<NovaFixPluginNativeNotificationOptions>);
static_assert(std::is_nothrow_constructible_v<
              novafix::Plugin, const char*, const char*,
              const NovaFixPluginControl(&)[1], novafix::PluginMetadata>);
static_assert(std::is_nothrow_constructible_v<
              novafix::Plugin, const char*, const char*,
              const novafix::Control(&)[1], novafix::PluginMetadata>);

namespace novafix::compat::plugin_controls {
namespace {

template <std::size_t Capacity>
bool CopyPluginLogText(const char* source, std::array<char, Capacity>* output,
                       bool allowTruncation) {
    if (!source || !output) return false;
    DWORD exceptionCode{};
    return guarded_call::ResultOr<bool>([&] {
        for (std::size_t index = 0u; index < Capacity; ++index) {
            const char value = source[index];
            (*output)[index] = value == '\r' || value == '\n' ? ' ' : value;
            if (value == '\0') return true;
        }
        (*output)[Capacity - 1u] = '\0';
        return allowTruncation;
    }, false, &exceptionCode);
}

LogLevel CoreLogLevel(std::uint32_t level) {
    switch (level) {
    case NOVAFIX_PLUGIN_LOG_DEBUG: return LogLevel::Debug;
    case NOVAFIX_PLUGIN_LOG_INFO: return LogLevel::Info;
    case NOVAFIX_PLUGIN_LOG_WARNING: return LogLevel::Warning;
    case NOVAFIX_PLUGIN_LOG_ERROR: return LogLevel::Error;
    default: return LogLevel::Off;
    }
}

std::uint32_t NOVAFIX_PLUGIN_CALL WritePluginLog(
    void*, std::uint32_t level, const char* pluginId,
    const char* utf8Message) {
    const LogLevel coreLevel = CoreLogLevel(level);
    if (coreLevel == LogLevel::Off || !pluginId || !utf8Message) {
        return NOVAFIX_PLUGIN_RESULT_INVALID_ARGUMENT;
    }

    std::array<char, NOVAFIX_PLUGIN_MAX_ID_BYTES + 1u> id{};
    std::array<char, NOVAFIX_PLUGIN_MAX_LOG_MESSAGE_BYTES + 1u> message{};
    if (!CopyPluginLogText(pluginId, &id, false) ||
        !CopyPluginLogText(utf8Message, &message, true) ||
        id[0] == '\0' || message[0] == '\0') {
        return NOVAFIX_PLUGIN_RESULT_INVALID_ARGUMENT;
    }

    LogMessage(coreLevel, "[Add-on:%s] %s", id.data(), message.data());
    return NOVAFIX_PLUGIN_RESULT_ACCEPTED;
}

const NovaFixPluginLogService kLogService{
    {sizeof(NovaFixPluginLogService), NOVAFIX_PLUGIN_LOG_SERVICE_VERSION},
    nullptr, &WritePluginLog};

bool ServiceIdEquals(const char* candidate, std::string_view expected) {
    if (!candidate) return false;
    DWORD exceptionCode{};
    return guarded_call::ResultOr<bool>([&] {
        for (std::size_t index = 0u; index <= expected.size(); ++index) {
            if (candidate[index] !=
                (index == expected.size() ? '\0' : expected[index])) {
                return false;
            }
        }
        return true;
    }, false, &exceptionCode);
}

const void* NOVAFIX_PLUGIN_CALL GetPluginService(
    void*, const char* serviceId, std::uint32_t minimumVersion) {
    if (minimumVersion <= kLogService.header.version &&
        ServiceIdEquals(serviceId, NOVAFIX_PLUGIN_SERVICE_LOG)) {
        return &kLogService;
    }
    const NovaFixPluginNativeNotificationService* const notifications =
        native_notifications::Service();
    if (notifications &&
        minimumVersion <= notifications->header.version &&
        ServiceIdEquals(
            serviceId, NOVAFIX_PLUGIN_SERVICE_NATIVE_NOTIFICATIONS)) {
        return notifications;
    }
    return nullptr;
}

std::vector<Plugin> g_plugins;
bool g_hasNativeMenus{};
std::string g_hostGameName{"Unknown application"};
std::string g_hostVersion{"unknown"};
NovaFixPluginHost g_host{
    sizeof(NovaFixPluginHost), NOVAFIX_PLUGIN_API_VERSION,
    NOVAFIX_PLUGIN_GAME_UNKNOWN, g_hostGameName.c_str(),
    g_hostVersion.c_str(), nullptr, nullptr, nullptr,
    &GetPluginService};

FARPROC NamedExport(HMODULE module, const char* name,
                    const char* decoratedName) {
    if (!module) return nullptr;
    FARPROC query = GetProcAddress(module, name);
    // Accept the leading underscore used by some x86 toolchains.
    if (!query) query = GetProcAddress(module, decoratedName);
    return query;
}

using plugin_descriptor::IsNormalizedColor;

void MarkControlCallbackFailed(const Plugin& plugin, const Control& control,
                               bool& failed, const char* operation,
                               DWORD exceptionCode) {
    if (failed) return;
    failed = true;
    if (exceptionCode) {
        LogWarning("Add-on UI callback disabled: addon=%s control=%s operation=%s exception=0x%08lX",
                   plugin.id.c_str(), control.id.c_str(), operation,
                   exceptionCode);
    } else {
        LogWarning("Add-on UI callback disabled: addon=%s control=%s operation=%s reason=invalid value",
                   plugin.id.c_str(), control.id.c_str(), operation);
    }
}

void MarkMenuCallbackFailed(const Plugin& plugin, const NativeMenuItem& item,
                            const char* operation, DWORD exceptionCode) {
    if (item.callbackFailed) return;
    item.callbackFailed = true;
    LogWarning("Add-on native menu callback disabled: addon=%s item=%s operation=%s "
        "exception=0x%08lX", plugin.id.c_str(),
        item.id.c_str(), operation, exceptionCode);
}

} // namespace

void ConfigureHost(NovaFixPluginGame game, const char* gameName,
                   const char* novaFixVersion,
                   NovaFixPluginShowNativeMessageFn showNativeMessage,
                   NovaFixPluginShowNativeMessageExFn showNativeMessageEx) {
    // Query may retain these pointers.
    g_hostGameName = gameName && *gameName ? gameName : "Unknown application";
    g_hostVersion = novaFixVersion && *novaFixVersion ? novaFixVersion : "unknown";
    g_host.structSize = sizeof(g_host);
    g_host.apiVersion = NOVAFIX_PLUGIN_API_VERSION;
    g_host.game = game;
    g_host.gameName = g_hostGameName.c_str();
    g_host.novaFixVersion = g_hostVersion.c_str();
    g_host.showNativeMessage = showNativeMessage;
    g_host.showNativeMessageEx = showNativeMessageEx;
    g_host.hostContext = nullptr;
    g_host.getService = &GetPluginService;
}

bool Discover(HMODULE module, std::wstring_view source) {
    if (std::any_of(g_plugins.begin(), g_plugins.end(),
                    [module](const Plugin& item) {
                        return item.module == module;
                    })) {
        return false;
    }
    const NovaFixPluginDescriptor* descriptorAddress = nullptr;
    DWORD exceptionCode = 0;
    const FARPROC queryAddress = NamedExport(
        module, NOVAFIX_PLUGIN_QUERY_EXPORT, "_NovaFixPlugin_Query");
    if (!queryAddress) return false;
    const auto queryFn = reinterpret_cast<NovaFixPluginQueryFn>(queryAddress);
    if (!guarded_call::Run([&] { descriptorAddress = queryFn(&g_host); },
                           &exceptionCode)) {
        const std::wstring sourceText(source);
        LogWarning("Add-on UI query failed: source=%ls exception=0x%08lX",
            sourceText.c_str(), exceptionCode);
        return false;
    }
    if (!descriptorAddress) return false;

    NovaFixPluginDescriptor descriptor{};
    if (!plugin_descriptor::CopyDescriptor(
            descriptorAddress, &descriptor, &exceptionCode) ||
        descriptor.apiVersion != NOVAFIX_PLUGIN_API_VERSION) {
        const std::wstring sourceText(source);
        LogWarning("Add-on API descriptor rejected: source=%ls",
            sourceText.c_str());
        return false;
    }

    Plugin plugin{};
    plugin.module = module;
    plugin.source = source;
    plugin_descriptor::ReadIdentity(
        descriptor, source, g_plugins.size(), plugin);

    if (std::any_of(g_plugins.begin(), g_plugins.end(), [&](const Plugin& item) {
            return item.module == module ||
                plugin_descriptor::SameId(item.id, plugin.id);
        })) {
        return false;
    }

    plugin_descriptor::ReadControls(descriptor, plugin);
    plugin_descriptor::ReadNativeMenus(descriptor, plugin);
    Log("Add-on API registered: source=%ls id=%s controls=%zu nativeMenus=%zu game=%u",
        plugin.source.c_str(), plugin.id.c_str(), plugin.controls.size(),
        plugin.nativeMenus.size(), g_host.game);
    g_hasNativeMenus = g_hasNativeMenus || !plugin.nativeMenus.empty();
    g_plugins.push_back(std::move(plugin));
    return true;
}

bool HasNativeMenus() {
    return g_hasNativeMenus;
}

const std::vector<Plugin>& CurrentPlugins() {
    return g_plugins;
}

bool ReadValue(const Plugin& plugin, const Control& control, float* value) {
    if (!value || !control.available || control.callbackFailed ||
        !control.readValue) {
        return false;
    }
    DWORD exceptionCode = 0;
    float result = 0.0f;
    if (!guarded_call::Run([&] { result = control.readValue(control.userData); },
                           &exceptionCode) ||
        !std::isfinite(result)) {
        MarkControlCallbackFailed(
            plugin, control, control.callbackFailed, "read", exceptionCode);
        return false;
    }
    *value = result;
    return true;
}

bool WriteValue(const Plugin& plugin, const Control& control, float value) {
    if (!std::isfinite(value) || !control.available || control.callbackFailed ||
        !control.writeValue) {
        return false;
    }
    DWORD exceptionCode = 0;
    if (!guarded_call::Run([&] { control.writeValue(control.userData, value); },
                           &exceptionCode)) {
        MarkControlCallbackFailed(
            plugin, control, control.callbackFailed, "write", exceptionCode);
        return false;
    }
    return true;
}

bool ActivateControl(const Plugin& plugin, const Control& control) {
    if (!control.available || control.callbackFailed || !control.activate) {
        return false;
    }
    DWORD exceptionCode = 0;
    if (!guarded_call::Run([&] { control.activate(control.userData); },
                           &exceptionCode)) {
        MarkControlCallbackFailed(
            plugin, control, control.callbackFailed, "activate", exceptionCode);
        return false;
    }
    return true;
}

uint32_t ReadControlState(const Plugin& plugin, const Control& control) {
    constexpr std::uint32_t kDefault =
        NOVAFIX_PLUGIN_CONTROL_STATE_VISIBLE |
        NOVAFIX_PLUGIN_CONTROL_STATE_ENABLED;
    if (!control.available) return NOVAFIX_PLUGIN_CONTROL_STATE_VISIBLE;
    if (!control.readState) return kDefault;
    if (control.stateCallbackFailed) {
        return NOVAFIX_PLUGIN_CONTROL_STATE_VISIBLE;
    }

    DWORD exceptionCode{};
    std::uint32_t state{};
    if (!guarded_call::Run(
            [&] { state = control.readState(control.stateUserData); },
            &exceptionCode)) {
        MarkControlCallbackFailed(
            plugin, control, control.stateCallbackFailed,
            "read-state", exceptionCode);
        return NOVAFIX_PLUGIN_CONTROL_STATE_VISIBLE;
    }
    return state & (NOVAFIX_PLUGIN_CONTROL_STATE_VISIBLE |
                    NOVAFIX_PLUGIN_CONTROL_STATE_ENABLED |
                    NOVAFIX_PLUGIN_CONTROL_STATE_READ_ONLY |
                    NOVAFIX_PLUGIN_CONTROL_STATE_BUSY);
}

bool ReadText(const Plugin& plugin, const Control& control,
              const char** value) {
    if (!value || !control.available || !control.readText ||
        control.textCallbackFailed) {
        return false;
    }

    const auto now = std::chrono::steady_clock::now();
    if (control.textCacheValid && now < control.nextTextRefresh) {
        *value = control.cachedText.c_str();
        return true;
    }

    constexpr std::uint32_t kCapacity =
        NOVAFIX_PLUGIN_MAX_STATUS_TEXT_BYTES + 1u;
    std::array<char, kCapacity> buffer{};
    std::uint32_t length{};
    DWORD exceptionCode{};
    if (!guarded_call::Run([&] {
            length = control.readText(
                control.textUserData, buffer.data(), kCapacity);
        }, &exceptionCode)) {
        MarkControlCallbackFailed(
            plugin, control, control.textCallbackFailed,
            "read-text", exceptionCode);
        return false;
    }
    length = std::min(length, kCapacity - 1u);
    const auto terminator = std::find(
        buffer.begin(), buffer.begin() + length, '\0');
    length = static_cast<std::uint32_t>(
        std::distance(buffer.begin(), terminator));
    buffer[length] = '\0';
    control.cachedText.assign(buffer.data(), length);
    control.textCacheValid = true;
    control.nextTextRefresh = now +
        std::chrono::milliseconds(control.refreshIntervalMs);
    *value = control.cachedText.c_str();
    return true;
}

bool ReadColor(const Plugin& plugin, const Control& control,
               NovaFixPluginColor* value) {
    if (!value || !control.available || !control.readColor ||
        control.colorCallbackFailed) {
        return false;
    }
    DWORD exceptionCode{};
    NovaFixPluginColor result{};
    if (!guarded_call::Run(
            [&] { control.readColor(control.colorUserData, &result); },
            &exceptionCode) ||
        !IsNormalizedColor(result)) {
        MarkControlCallbackFailed(
            plugin, control, control.colorCallbackFailed,
            "read-color", exceptionCode);
        return false;
    }
    *value = result;
    return true;
}

bool WriteColor(const Plugin& plugin, const Control& control,
                const NovaFixPluginColor& value) {
    if (!control.available || !control.writeColor ||
        control.colorCallbackFailed || !IsNormalizedColor(value)) {
        return false;
    }
    DWORD exceptionCode{};
    if (!guarded_call::Run(
            [&] { control.writeColor(control.colorUserData, &value); },
            &exceptionCode)) {
        MarkControlCallbackFailed(
            plugin, control, control.colorCallbackFailed,
            "write-color", exceptionCode);
        return false;
    }
    return true;
}

bool ReadMenuState(const Plugin& plugin, const NativeMenuItem& item,
                   uint32_t* state) {
    if (!state || !item.available || item.callbackFailed) return false;
    if (!item.readState) {
        *state = NOVAFIX_PLUGIN_NATIVE_MENU_ENABLED;
        return true;
    }
    DWORD exceptionCode = 0;
    uint32_t result = 0;
    if (!guarded_call::Run([&] { result = item.readState(item.userData); },
                           &exceptionCode)) {
        MarkMenuCallbackFailed(plugin, item, "read", exceptionCode);
        return false;
    }
    *state = result;
    return true;
}

bool ActivateMenuItem(const Plugin& plugin, const NativeMenuItem& item) {
    if (!item.available || item.callbackFailed || !item.activate) return false;
    DWORD exceptionCode = 0;
    if (!guarded_call::Run([&] { item.activate(item.userData); },
                           &exceptionCode)) {
        MarkMenuCallbackFailed(plugin, item, "activate", exceptionCode);
        return false;
    }
    return true;
}

} // namespace novafix::compat::plugin_controls
