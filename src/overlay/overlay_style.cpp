#include "overlay/overlay_style.h"
#include "overlay/msdf_font_loader.h"
#include "settings/input_settings.h"

#include "common/module_path.h"
#include "compat/platform.h"
#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/shared/language_override.h"
#include "resource_ids.h"
#include "settings/game_settings.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>

#include "imgui.h"
#include "imgui_internal.h"

namespace novafix::overlay::style {
namespace {

constexpr int kEmbeddedUiFontResource = IDR_NOVAFIX_UI_FONT;
std::atomic_bool g_fontFallbackLogged{};
ImFont* g_pluginTitleFont = nullptr;
float g_currentUiScale = 1.0f;

std::wstring WindowsFontsDirectory() {
    wchar_t windowsDirectory[MAX_PATH]{};
    const UINT length = GetWindowsDirectoryW(windowsDirectory, MAX_PATH);
    if (!length || length >= MAX_PATH) return {};
    return std::wstring(windowsDirectory, length) + L"\\Fonts\\";
}

bool AddFirstAvailableFont(ImGuiIO& io, const std::wstring& fontsDirectory,
                           const wchar_t* const* candidates,
                           std::size_t candidateCount, float pixelSize,
                           bool merge) {
    if (fontsDirectory.empty()) return false;
    ImFontConfig config{};
    config.MergeMode = merge;
    config.OversampleH = 1;
    config.OversampleV = 1;
    for (std::size_t index = 0; index < candidateCount; ++index) {
        const std::wstring path = fontsDirectory + candidates[index];
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        const std::string utf8Path = path::WideToUtf8(path);
        if (!utf8Path.empty() &&
            io.Fonts->AddFontFromFileTTF(utf8Path.c_str(), pixelSize,
                                         &config)) {
            return true;
        }
    }
    return false;
}

bool AddSystemUiFont(ImGuiIO& io, float scale) {
    const std::wstring fontsDirectory = WindowsFontsDirectory();
    constexpr const wchar_t* candidates[]{
        L"segoeui.ttf",
        L"tahoma.ttf",
        L"arial.ttf",
    };
    return AddFirstAvailableFont(
        io, fontsDirectory, candidates, std::size(candidates), 15.0f * scale, false);
}

void AddSystemLanguageFallbacks(ImGuiIO& io, float pixelSize) {
    // only load CJK fallback when needed, TTCs eat ~45 MB of 32-bit VA
    const LANGID userLang = PRIMARYLANGID(GetUserDefaultUILanguage());
    const LANGID systemLang = PRIMARYLANGID(GetSystemDefaultUILanguage());
    const auto activeGameLang =
        game::language_override::CurrentInterfaceLanguage(
            game::CurrentProfile().title);
    const settings::GameSettings storedGame = settings::StoredGame();
    const auto wantsGameLang = [&](settings::InterfaceLanguage lang) {
        return (activeGameLang && *activeGameLang == lang) ||
               (storedGame.overrideLanguageSettings &&
                storedGame.interfaceLanguage == lang);
    };
    const auto wants = [&](LANGID primary, settings::InterfaceLanguage gameLang) {
        return userLang == primary || systemLang == primary ||
               wantsGameLang(gameLang);
    };

    const std::wstring fontsDirectory = WindowsFontsDirectory();
    if (wants(LANG_JAPANESE, settings::InterfaceLanguage::Japanese)) {
        constexpr const wchar_t* japaneseCandidates[]{
            L"YuGothR.ttc",
            L"meiryo.ttc",
            L"msgothic.ttc",
        };
        AddFirstAvailableFont(
            io, fontsDirectory, japaneseCandidates,
            std::size(japaneseCandidates), pixelSize, true);
    }
    if (wants(LANG_KOREAN, settings::InterfaceLanguage::Korean)) {
        constexpr const wchar_t* koreanCandidates[]{
            L"malgun.ttf",
            L"gulim.ttc",
        };
        AddFirstAvailableFont(
            io, fontsDirectory, koreanCandidates,
            std::size(koreanCandidates), pixelSize, true);
    }
    if (wants(LANG_CHINESE, settings::InterfaceLanguage::TraditionalChinese)) {
        constexpr const wchar_t* chineseCandidates[]{
            L"msyh.ttc",
            L"simsun.ttc",
            L"mingliu.ttc",
        };
        AddFirstAvailableFont(
            io, fontsDirectory, chineseCandidates,
            std::size(chineseCandidates), pixelSize, true);
    }
}

ImFont* AddEmbeddedFont(ImGuiIO& io, float pixelSize) {
    const HMODULE module = path::OwnModule();
    if (!module) return nullptr;
    const HRSRC resource = FindResourceW(
        module, MAKEINTRESOURCEW(kEmbeddedUiFontResource), RT_RCDATA);
    if (!resource) return nullptr;
    const HGLOBAL loaded = LoadResource(module, resource);
    const DWORD size = SizeofResource(module, resource);
    void* data = loaded ? LockResource(loaded) : nullptr;
    if (!data || !size) return nullptr;

    ImFontConfig config{};
    // Resource data is owned by the module; ImGui must not free it
    config.FontDataOwnedByAtlas = false;
    config.GlyphExtraAdvanceX = 0.25f;
    return io.Fonts->AddFontFromMemoryTTF(
        data, static_cast<int>(size), pixelSize, &config);
}

ImFont* AddCustomUserFont(ImGuiIO& io, float pixelSize) {
    const HMODULE module = path::OwnModule();
    if (!module) return nullptr;
    wchar_t modPath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(module, modPath, MAX_PATH);
    if (!len || len >= MAX_PATH) return nullptr;
    const std::wstring fullMod(modPath, len);
    const std::size_t slash = fullMod.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return nullptr;
    const std::wstring dir = fullMod.substr(0, slash);
    constexpr const wchar_t* kNames[] = {
        L"\\NovaFixFont.ttf",
        L"\\NovaFixFont.otf",
    };
    for (const wchar_t* name : kNames) {
        const std::wstring full = dir + name;
        if (GetFileAttributesW(full.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        const std::string utf8Path = path::WideToUtf8(full);
        if (utf8Path.empty()) continue;
        ImFontConfig config{};
        return io.Fonts->AddFontFromFileTTF(utf8Path.c_str(), pixelSize, &config);
    }
    return nullptr;
}

} // namespace

float ResolveUiScale(HWND window) {
    using GetDpiForWindowFn = UINT (WINAPI*)(HWND);
    UINT dpi = USER_DEFAULT_SCREEN_DPI;
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    const auto getDpiForWindow = user32
        ? reinterpret_cast<GetDpiForWindowFn>(
              GetProcAddress(user32, "GetDpiForWindow"))
        : nullptr;
    if (getDpiForWindow && window) {
        const UINT reported = getDpiForWindow(window);
        if (reported) dpi = reported;
    } else {
        HDC deviceContext = GetDC(window);
        if (deviceContext) {
            const int reported = GetDeviceCaps(deviceContext, LOGPIXELSX);
            if (reported > 0) dpi = static_cast<UINT>(reported);
            ReleaseDC(window, deviceContext);
        }
    }
    g_currentUiScale = std::clamp(
        static_cast<float>(dpi) / static_cast<float>(USER_DEFAULT_SCREEN_DPI),
        1.0f, 2.5f);
    return g_currentUiScale;
}

float CurrentUiScale() {
    return g_currentUiScale;
}

void ConfigureFonts(ImGuiIO& io, float scale) {
    g_pluginTitleFont = nullptr;
    const bool classic = settings::ActiveInput().classicOverlayStyle;
    if (classic) {
        const bool underWine =
            compat::CurrentEnvironment().host != compat::Host::Windows;
        const bool embeddedFont = underWine &&
            AddEmbeddedFont(io, 15.0f * scale) != nullptr;
        const bool systemFont = !embeddedFont && AddSystemUiFont(io, scale);
        const bool lateEmbeddedFont =
            !embeddedFont && !systemFont &&
            AddEmbeddedFont(io, 15.0f * scale) != nullptr;
        if (!embeddedFont && !systemFont && !lateEmbeddedFont) {
            ImFontConfig fontConfig{};
            fontConfig.SizePixels = 15.0f * scale;
            io.Fonts->AddFontDefault(&fontConfig);
            if (!g_fontFallbackLogged.exchange(
                    true, std::memory_order_acq_rel)) {
                LogWarning("Overlay font fallback: bitmap font");
            }
        }
        AddSystemLanguageFallbacks(io, 15.0f * scale);
        g_pluginTitleFont = AddEmbeddedFont(io, 16.5f * scale);
        return;
    }

    io.Fonts->FontLoader = overlay::msdf::FontLoader();
    const bool customFont = AddCustomUserFont(io, 14.5f * scale) != nullptr;
    const bool embeddedFont =
        !customFont && AddEmbeddedFont(io, 16.0f * scale) != nullptr;
    const bool systemFont =
        !customFont && !embeddedFont && AddSystemUiFont(io, scale);
    if (!customFont && !embeddedFont && !systemFont) {
        ImFontConfig fontConfig{};
        fontConfig.SizePixels = 14.0f * scale;
        io.Fonts->AddFontDefault(&fontConfig);
        if (!g_fontFallbackLogged.exchange(
                true, std::memory_order_acq_rel)) {
            LogWarning("Overlay font fallback: bitmap font");
        }
    }
    AddSystemLanguageFallbacks(io, embeddedFont ? (16.0f * scale) : (14.5f * scale));
    g_pluginTitleFont = AddCustomUserFont(io, 16.0f * scale);
    if (!g_pluginTitleFont) {
        g_pluginTitleFont = AddEmbeddedFont(io, 17.0f * scale);
    }
}

ImFont* PluginTitleFont(const char* utf8Text) {
    if (!g_pluginTitleFont || !utf8Text) return nullptr;

    const char* cursor = utf8Text;
    const char* end = utf8Text + std::strlen(utf8Text);
    while (cursor < end) {
        unsigned int codepoint = 0;
        const int byteCount = ImTextCharFromUtf8(&codepoint, cursor, end);
        if (byteCount <= 0 || codepoint == 0 ||
            codepoint > IM_UNICODE_CODEPOINT_MAX ||
            !g_pluginTitleFont->IsGlyphInFont(
                static_cast<ImWchar>(codepoint))) {
            return nullptr;
        }
        cursor += byteCount;
    }
    return g_pluginTitleFont;
}

void ConfigureStyle(float scale) {
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle{};
    ImGui::StyleColorsDark(&style);
    style.WindowPadding = ImVec2(12.0f, 10.0f);
    style.FramePadding = ImVec2(8.0f, 4.0f);
    style.ItemSpacing = ImVec2(8.0f, 7.0f);
    style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    style.WindowRounding = 5.0f;
    style.ChildRounding = 4.0f;
    style.FrameRounding = 3.0f;
    style.PopupRounding = 4.0f;
    style.ScrollbarRounding = 4.0f;
    style.GrabRounding = 3.0f;
    style.TabRounding = 3.0f;
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 0.0f;
    style.WindowTitleAlign = settings::ActiveInput().classicOverlayStyle
        ? ImVec2(0.0f, 0.5f)
        : ImVec2(0.5f, 0.5f);

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_WindowBg] = ImVec4(0.035f, 0.045f, 0.060f, 0.96f);
    colors[ImGuiCol_ChildBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_FrameBg] = ImVec4(0.085f, 0.145f, 0.235f, 0.90f);
    colors[ImGuiCol_FrameBgHovered] = ImVec4(0.11f, 0.22f, 0.36f, 1.0f);
    colors[ImGuiCol_FrameBgActive] = ImVec4(0.13f, 0.27f, 0.44f, 1.0f);
    colors[ImGuiCol_Button] = ImVec4(0.10f, 0.24f, 0.40f, 1.0f);
    colors[ImGuiCol_ButtonHovered] = ImVec4(0.14f, 0.34f, 0.56f, 1.0f);
    colors[ImGuiCol_ButtonActive] = ImVec4(0.10f, 0.29f, 0.49f, 1.0f);
    colors[ImGuiCol_Header] = ImVec4(0.10f, 0.23f, 0.38f, 0.90f);
    colors[ImGuiCol_HeaderHovered] = ImVec4(0.14f, 0.32f, 0.52f, 1.0f);
    colors[ImGuiCol_HeaderActive] = ImVec4(0.13f, 0.28f, 0.47f, 1.0f);
    colors[ImGuiCol_Tab] = ImVec4(0.07f, 0.13f, 0.21f, 1.0f);
    colors[ImGuiCol_TabHovered] = ImVec4(0.14f, 0.32f, 0.52f, 1.0f);
    colors[ImGuiCol_TabSelected] = ImVec4(0.11f, 0.26f, 0.43f, 1.0f);
    colors[ImGuiCol_CheckMark] = ImVec4(0.35f, 0.68f, 1.0f, 1.0f);
    colors[ImGuiCol_SliderGrab] = ImVec4(0.30f, 0.60f, 0.92f, 1.0f);
    colors[ImGuiCol_NavCursor] = ImVec4(0.42f, 0.78f, 1.0f, 1.0f);
    style.ScaleAllSizes(scale);
}

} // namespace novafix::overlay::style
