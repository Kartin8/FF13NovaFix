#include "launcher/command_line.h"

#include "diagnostics/log.h"
#include "display/monitor_layout.h"
#include "game/core/game_profile.h"
#include "patch/iat_hook.h"
#include "settings/game_settings.h"
#include "settings/graphics_settings.h"

#include <windows.h>

#include <array>
#include <cwctype>
#include <string>
#include <string_view>

namespace novafix::launcher {
namespace {

using GetCommandLineAFn = LPSTR (WINAPI*)();
using GetCommandLineWFn = LPWSTR (WINAPI*)();

GetCommandLineAFn g_getCommandLineA = nullptr;
GetCommandLineWFn g_getCommandLineW = nullptr;
INIT_ONCE g_ansiOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_wideOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_installOnce = INIT_ONCE_STATIC_INIT;
std::string g_ansiCommandLine;
std::wstring g_wideCommandLine;

bool IsSpace(wchar_t value) {
    return std::iswspace(value) != 0;
}

bool EqualInsensitive(std::wstring_view left, std::wstring_view right) {
    return left.size() == right.size() &&
           CompareStringOrdinal(
               left.data(), static_cast<int>(left.size()),
               right.data(), static_cast<int>(right.size()),
               TRUE) == CSTR_EQUAL;
}

void ReplaceOrAppend(std::wstring& commandLine,
                     std::wstring_view prefix,
                     std::wstring_view value) {
    for (std::size_t pos = 0; pos + prefix.size() <= commandLine.size(); ++pos) {
        if (pos != 0 && !IsSpace(commandLine[pos - 1])) continue;
        if (!EqualInsensitive(std::wstring_view(commandLine).substr(pos, prefix.size()),
                              prefix)) {
            continue;
        }
        std::size_t end = pos + prefix.size();
        while (end < commandLine.size() && !IsSpace(commandLine[end])) ++end;
        std::wstring replacement(prefix);
        replacement.append(value);
        commandLine.replace(pos, end - pos, replacement);
        return;
    }

    if (!commandLine.empty() && !IsSpace(commandLine.back())) {
        commandLine.push_back(L' ');
    }
    commandLine.append(prefix);
    commandLine.append(value);
}

bool HasToken(std::wstring_view commandLine, std::wstring_view token) {
    for (std::size_t pos = 0; pos + token.size() <= commandLine.size(); ++pos) {
        if (pos != 0 && !IsSpace(commandLine[pos - 1])) continue;
        const std::size_t end = pos + token.size();
        if (end != commandLine.size() && !IsSpace(commandLine[end])) continue;
        if (EqualInsensitive(commandLine.substr(pos, token.size()), token)) {
            return true;
        }
    }
    return false;
}

void RemoveToken(std::wstring& commandLine, std::wstring_view token) {
    std::size_t pos = 0;
    while (pos + token.size() <= commandLine.size()) {
        if (pos != 0 && !IsSpace(commandLine[pos - 1])) {
            ++pos;
            continue;
        }
        const std::size_t end = pos + token.size();
        if ((end != commandLine.size() && !IsSpace(commandLine[end])) ||
            !EqualInsensitive(std::wstring_view(commandLine).substr(pos, token.size()),
                              token)) {
            ++pos;
            continue;
        }
        std::size_t eraseBegin = pos;
        std::size_t eraseEnd = end;
        if (eraseBegin != 0 && IsSpace(commandLine[eraseBegin - 1])) {
            --eraseBegin;
        } else {
            while (eraseEnd < commandLine.size() && IsSpace(commandLine[eraseEnd])) {
                ++eraseEnd;
            }
        }
        commandLine.erase(eraseBegin, eraseEnd - eraseBegin);
        pos = eraseBegin;
    }
}

void EnsureToken(std::wstring& commandLine, std::wstring_view token) {
    if (HasToken(commandLine, token)) return;
    if (!commandLine.empty() && !IsSpace(commandLine.back())) {
        commandLine.push_back(L' ');
    }
    commandLine.append(token);
}

std::wstring RewriteWide(std::wstring_view original,
                         const settings::GraphicsSettings& graphics,
                         const settings::GameSettings& gameSettings,
                         unsigned fullscreenWidth,
                         unsigned fullscreenHeight,
                         bool rewriteGraphics,
                         bool rewriteLanguages) {
    std::wstring rewritten(original);
    if (rewriteGraphics) {
        const bool borderless =
            graphics.displayMode == settings::DisplayMode::BorderlessFullscreen;
        const unsigned width = borderless && fullscreenWidth
            ? fullscreenWidth : graphics.width;
        const unsigned height = borderless && fullscreenHeight
            ? fullscreenHeight : graphics.height;
        ReplaceOrAppend(rewritten, L"-FullScreenMode=", L"Disable");
        ReplaceOrAppend(rewritten, L"-Width=", std::to_wstring(width));
        ReplaceOrAppend(rewritten, L"-Height=", std::to_wstring(height));
        ReplaceOrAppend(rewritten, L"-Shadow=",
                        std::to_wstring(graphics.shadowResolution));
        ReplaceOrAppend(rewritten, L"-MSAA=",
                        std::to_wstring(graphics.msaaSamples));
    }
    if (rewriteLanguages) {
        constexpr std::array<std::wstring_view, 8> kLanguageCodes{
            L"US", L"JP", L"GR", L"FR", L"IT", L"SP", L"KR", L"CH",
        };
        const unsigned language =
            static_cast<unsigned>(gameSettings.interfaceLanguage);
        if (language < kLanguageCodes.size()) {
            ReplaceOrAppend(rewritten, L"-Language=", kLanguageCodes[language]);
        }
        if (gameSettings.voiceLanguage == settings::VoiceLanguage::English) {
            RemoveToken(rewritten, L"-VoiceJPMode");
            ReplaceOrAppend(rewritten, L"-Area=", L"US");
        } else {
            EnsureToken(rewritten, L"-VoiceJPMode");
            ReplaceOrAppend(rewritten, L"-Area=", L"CH");
        }
    }
    return rewritten;
}

std::wstring WideFromAnsi(const char* text) {
    if (!text || !*text) return {};
    const int required = MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
    if (required <= 1) return {};
    std::wstring result(static_cast<std::size_t>(required - 1), L'\0');
    if (MultiByteToWideChar(CP_ACP, 0, text, -1, result.data(), required) != required) {
        return {};
    }
    return result;
}

std::string AnsiFromWide(std::wstring_view text) {
    if (text.empty()) return {};
    const int required = WideCharToMultiByte(
        CP_ACP, 0, text.data(), static_cast<int>(text.size()),
        nullptr, 0, nullptr, nullptr);
    if (required <= 0) return {};
    std::string result(static_cast<std::size_t>(required), '\0');
    if (WideCharToMultiByte(
            CP_ACP, 0, text.data(), static_cast<int>(text.size()),
            result.data(), required, nullptr, nullptr) != required) {
        return {};
    }
    return result;
}

std::wstring BuildRewrittenWide(std::wstring_view original, const char* typeName) {
    const game::Title title = game::CurrentProfile().title;
    const bool rewriteGraphics =
        game::Supports(game::Capability::LauncherGraphics) &&
        settings::OverridesLauncherGraphics();
    const bool rewriteLanguages =
        (title == game::Title::FinalFantasyXIII ||
         title == game::Title::FinalFantasyXIII2) &&
        settings::OverridesGameLanguage();
    if (!rewriteGraphics && !rewriteLanguages) {
        return std::wstring(original);
    }

    const settings::GraphicsSettings graphics = settings::Active();
    const settings::GameSettings gameSettings = settings::ActiveGame();
    const SIZE monitor = rewriteGraphics
        ? display::ConfiguredMonitorSize(graphics.monitorIndex) : SIZE{};
    std::wstring output = RewriteWide(
        original, graphics, gameSettings,
        static_cast<unsigned>(monitor.cx),
        static_cast<unsigned>(monitor.cy),
        rewriteGraphics, rewriteLanguages);
    const bool desktopSized =
        graphics.displayMode == settings::DisplayMode::BorderlessFullscreen;
    Log("Launch arguments applied: type=%s graphics=%u mode=%u render=%ux%u interface-language=%u voice-language=%u",
        typeName,
        rewriteGraphics ? 1u : 0u,
        static_cast<unsigned>(graphics.displayMode),
        desktopSized && monitor.cx > 0
            ? static_cast<unsigned>(monitor.cx) : graphics.width,
        desktopSized && monitor.cy > 0
            ? static_cast<unsigned>(monitor.cy) : graphics.height,
        static_cast<unsigned>(gameSettings.interfaceLanguage),
        static_cast<unsigned>(gameSettings.voiceLanguage));
    return output;
}

BOOL CALLBACK BuildWideCommandLine(PINIT_ONCE, PVOID, PVOID*) {
    const wchar_t* original = g_getCommandLineW ? g_getCommandLineW() : nullptr;
    if (!original) return FALSE;
    g_wideCommandLine = BuildRewrittenWide(original, "wide");
    return TRUE;
}

BOOL CALLBACK BuildAnsiCommandLine(PINIT_ONCE, PVOID, PVOID*) {
    const char* original = g_getCommandLineA ? g_getCommandLineA() : nullptr;
    if (!original) return FALSE;
    const std::wstring wide = WideFromAnsi(original);
    if (wide.empty()) {
        g_ansiCommandLine = original;
        return TRUE;
    }
    g_ansiCommandLine = AnsiFromWide(BuildRewrittenWide(wide, "ANSI"));
    return TRUE;
}

LPSTR WINAPI GetCommandLineAHook() {
    InitOnceExecuteOnce(&g_ansiOnce, &BuildAnsiCommandLine, nullptr, nullptr);
    return g_ansiCommandLine.empty() && g_getCommandLineA
        ? g_getCommandLineA() : g_ansiCommandLine.data();
}

LPWSTR WINAPI GetCommandLineWHook() {
    InitOnceExecuteOnce(&g_wideOnce, &BuildWideCommandLine, nullptr, nullptr);
    return g_wideCommandLine.empty() && g_getCommandLineW
        ? g_getCommandLineW() : g_wideCommandLine.data();
}

template <typename Function>
bool PatchFromKnownKernelImports(const char* functionName, void* hook, Function* original) {
    constexpr const char* modules[]{
        "KERNEL32.dll",
        "api-ms-win-core-processenvironment-l1-1-0.dll",
        "api-ms-win-core-processenvironment-l1-2-0.dll",
    };
    for (const char* module : modules) {
        if (PatchExecutableImport(module, functionName, hook, reinterpret_cast<void**>(original))) return true;
    }
    return false;
}

BOOL CALLBACK Install(PINIT_ONCE, PVOID, PVOID*) {
    (void)PatchFromKnownKernelImports(
        "GetCommandLineA", reinterpret_cast<void*>(&GetCommandLineAHook),
        &g_getCommandLineA);
    (void)PatchFromKnownKernelImports(
        "GetCommandLineW", reinterpret_cast<void*>(&GetCommandLineWHook),
        &g_getCommandLineW);
    return TRUE;
}

} // namespace

void InstallCommandLineHooks() {
    InitOnceExecuteOnce(&g_installOnce, &Install, nullptr, nullptr);
}

} // namespace novafix::launcher
