#include "game/titles/lightning_returns/ui/native_menu_bridge.h"

#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "overlay/overlay.h"
#include "overlay/panels/settings_widgets.h"
#include "overlay/ui_state.h"

#include "imgui.h"

#include <windows.h>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace novafix::game::lr_native_menu_bridge {
namespace {

constexpr uint32_t kMenuManagerGlobalRva = 0x04D15554u;
constexpr uint32_t kMenuManagerRootMenuOffset = 0x08u;
constexpr UINT kAddonParentCommand = 0xDFFEu;
constexpr ULONGLONG kSnapshotRefreshMs = 150u;

enum class NativeGroup : uint8_t {
    Unknown = 0,
    Graphics,
    Control,
    DisplayMode,
    Resolution,
    Scaling,
    ColorCorrection,
    Glare,
    DepthOfField,
    Shadowing,
    Lighting,
    TextureFiltering,
    FrameRate,
    ConfirmButton,
};

struct NativeCallbackInfo {
    uint32_t rva;
    NativeGroup group;
    const char* englishLabel;
};

constexpr NativeCallbackInfo kNativeCallbacks[] = {
    {0x006CA830u, NativeGroup::DisplayMode,      "Fullscreen"},
    {0x006CA870u, NativeGroup::DisplayMode,      "Windowed"},
    {0x006CA8B0u, NativeGroup::Resolution,       "3840x2160"},
    {0x006CA8F0u, NativeGroup::Resolution,       "3200x1800"},
    {0x006CA930u, NativeGroup::Resolution,       "2880x1620"},
    {0x006CA970u, NativeGroup::Resolution,       "2560x1440"},
    {0x006CA9B0u, NativeGroup::Resolution,       "2400x1350"},
    {0x006CA9F0u, NativeGroup::Resolution,       "2160x1215"},
    {0x006CAA30u, NativeGroup::Resolution,       "1920x1080"},
    {0x006CAA70u, NativeGroup::Resolution,       "1600x900"},
    {0x006CAAB0u, NativeGroup::Resolution,       "1440x810"},
    {0x006CAAF0u, NativeGroup::Resolution,       "1366x768"},
    {0x006CAB30u, NativeGroup::Resolution,       "1280x720"},
    {0x006CAEA0u, NativeGroup::Scaling,          "Advanced"},
    {0x006CAEE0u, NativeGroup::Scaling,          "Standard"},
    {0x006CAF20u, NativeGroup::Scaling,          "No Scaling"},
    {0x006CAB70u, NativeGroup::ColorCorrection,  "Advanced"},
    {0x006CABA0u, NativeGroup::ColorCorrection,  "Standard"},
    {0x006CABD0u, NativeGroup::Glare,            "Advanced"},
    {0x006CAC00u, NativeGroup::Glare,            "Standard"},
    {0x006CAC30u, NativeGroup::DepthOfField,     "Advanced"},
    {0x006CAC60u, NativeGroup::DepthOfField,     "Standard"},
    {0x006CAC90u, NativeGroup::Shadowing,        "Advanced"},
    {0x006CACC0u, NativeGroup::Shadowing,        "Standard"},
    {0x006CACF0u, NativeGroup::Lighting,         "Advanced"},
    {0x006CAD20u, NativeGroup::Lighting,         "Standard"},
    {0x006CAD50u, NativeGroup::TextureFiltering, "Advanced"},
    {0x006CAD80u, NativeGroup::TextureFiltering, "Standard"},
    {0x006CADB0u, NativeGroup::FrameRate,        "Variable"},
    {0x006CADE0u, NativeGroup::FrameRate,        "Fixed (30 FPS)"},
    {0x006CAE10u, NativeGroup::ConfirmButton,    "A: Confirm / B: Cancel"},
    {0x006CAE40u, NativeGroup::ConfirmButton,    "B: Confirm / A: Cancel"},
};

const char* GroupEnglishLabel(NativeGroup group) {
    switch (group) {
    case NativeGroup::DisplayMode:      return "Display mode";
    case NativeGroup::Resolution:       return "Resolution";
    case NativeGroup::Scaling:          return "Display scaling";
    case NativeGroup::ColorCorrection:  return "Color correction";
    case NativeGroup::Glare:            return "Glare";
    case NativeGroup::DepthOfField:     return "Depth of field";
    case NativeGroup::Shadowing:        return "Shadow processing";
    case NativeGroup::Lighting:         return "Lighting";
    case NativeGroup::TextureFiltering: return "Texture filtering";
    case NativeGroup::FrameRate:        return "Frame rate";
    case NativeGroup::ConfirmButton:    return "Confirm button";
    default:                            return nullptr;
    }
}

bool IsDisplayGroup(NativeGroup group) {
    return group == NativeGroup::DisplayMode ||
           group == NativeGroup::Resolution ||
           group == NativeGroup::Scaling;
}

bool IsGraphicsChildGroup(NativeGroup group) {
    return IsDisplayGroup(group) ||
           group == NativeGroup::ColorCorrection ||
           group == NativeGroup::Glare ||
           group == NativeGroup::DepthOfField ||
           group == NativeGroup::Shadowing ||
           group == NativeGroup::Lighting ||
           group == NativeGroup::TextureFiltering ||
           group == NativeGroup::FrameRate;
}

struct MenuNode {
    std::string label;
    UINT commandId = 0u;
    bool isSubmenu = false;
    bool isSeparator = false;
    bool checked = false;
    bool disabled = false;
    NativeGroup group = NativeGroup::Unknown;
    std::vector<MenuNode> children;
};

struct Snapshot {
    std::vector<MenuNode> roots;
    ULONGLONG capturedAtMs = 0u;
    bool valid = false;
    bool dirty = true;
};

struct ExeImageRange {
    uintptr_t base = 0u;
    std::size_t size = 0u;
    bool hasMenuManagerSlot = false;
};

Snapshot g_snapshot;
INIT_ONCE g_exeRangeOnce = INIT_ONCE_STATIC_INIT;
ExeImageRange g_exeRange{};

BOOL CALLBACK InitExeRange(PINIT_ONCE, PVOID, PVOID*) {
    if (const auto image = ImageView::FromModule(GetModuleHandleW(nullptr))) {
        g_exeRange.base = reinterpret_cast<uintptr_t>(image->Bytes().data());
        g_exeRange.size = image->Bytes().size();
        g_exeRange.hasMenuManagerSlot =
            image->At(kMenuManagerGlobalRva, sizeof(void*)).has_value();
    }
    return TRUE;
}

const ExeImageRange& GetExeRange() {
    InitOnceExecuteOnce(&g_exeRangeOnce, &InitExeRange, nullptr, nullptr);
    return g_exeRange;
}

std::string WideToUtf8Clean(std::wstring_view text) {
    std::wstring stripped;
    stripped.reserve(text.size());
    for (std::size_t i = 0u; i < text.size(); ++i) {
        if (text[i] == L'&') {
            if (i + 1u < text.size() && text[i + 1u] == L'&') {
                stripped.push_back(L'&');
                ++i;
            }
            continue;
        }
        if (text[i] == L'\t') break;
        stripped.push_back(text[i]);
    }
    if (stripped.empty()) return {};

    const int required = WideCharToMultiByte(
        CP_UTF8, 0, stripped.data(), static_cast<int>(stripped.size()),
        nullptr, 0, nullptr, nullptr);
    if (required <= 0) return {};
    std::string out(static_cast<std::size_t>(required), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, stripped.data(), static_cast<int>(stripped.size()),
        out.data(), required, nullptr, nullptr);
    return out;
}

bool ContainsCaseInsensitive(std::string_view haystack,
                             std::string_view needle) {
    if (needle.empty() || haystack.size() < needle.size()) return false;
    for (std::size_t i = 0u; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0u; j < needle.size(); ++j) {
            const unsigned char a = static_cast<unsigned char>(haystack[i + j]);
            const unsigned char b = static_cast<unsigned char>(needle[j]);
            if (std::tolower(a) != std::tolower(b)) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

bool LooksLikeFrameRateLabel(std::string_view label) {
    return ContainsCaseInsensitive(label, "frame rate") ||
           ContainsCaseInsensitive(label, "framerate") ||
           ContainsCaseInsensitive(label, "bildrate") ||
           ContainsCaseInsensitive(label, "fotogram") ||
           label.find("Fr\xC3\xA9quence") != std::string_view::npos ||
           label.find("\xE3\x83\x95\xE3\x83\xAC\xE3\x83\xBC\xE3\x83\xA0") != std::string_view::npos ||
           label.find("\xED\x94\x84\xEB\xA0\x88\xEC\x9E\x84") != std::string_view::npos ||
           label.find("\xE5\xB9\x80") != std::string_view::npos;
}

bool LooksLikeResetAction(std::string_view label) {
    return ContainsCaseInsensitive(label, "reset") ||
           ContainsCaseInsensitive(label, "restore") ||
           ContainsCaseInsensitive(label, "reimposta") ||
           ContainsCaseInsensitive(label, "restablecer") ||
           ContainsCaseInsensitive(label, "zur\xC3\xBC""cksetzen") ||
           label.find("R\xC3\xA9initialiser") != std::string_view::npos ||
           label.find("\xE3\x83\xAA\xE3\x82\xBB\xE3\x83\x83\xE3\x83\x88") != std::string_view::npos ||
           label.find("\xE5\x88\x9D\xE6\x9C\x9F\xE5\x8C\x96") != std::string_view::npos;
}

std::string NormalizeLocalizedLabel(std::string_view label) {
    struct ExactMapping {
        const char* source;
        const char* english;
    };
    static constexpr ExactMapping kExact[] = {
        // Common values (JP / KR / ZH)
        {"\xE3\x82\xAA\xE3\x83\x95", "Off"},                       // オフ
        {"\xE3\x82\xAA\xE3\x83\xB3", "On"},                        // オン
        {"\xE3\x83\x87\xE3\x83\x95\xE3\x82\xA9\xE3\x83\xAB\xE3\x83\x88", "Default"}, // デフォルト
        {"\xE6\xA8\x99\xE6\xBA\x96", "Standard"},                  // 標準
        {"\xE9\xAB\x98\xE5\xBA\xA6", "Advanced"},                  // 高度
        {"\xE6\x8B\xA1\xE5\xBC\xB5", "Advanced"},                  // 拡張
        {"\xE3\x81\xAA\xE3\x81\x97", "Off"},                       // なし
        {"\xE7\x84\xA1\xE5\x8A\xB9", "Off"},                       // 無効
        {"\xE6\x9C\x89\xE5\x8A\xB9", "On"},                        // 有効
        {"\xE4\xBD\x8E", "Low"},                                   // 低
        {"\xE4\xB8\xAD", "Medium"},                                // 中
        {"\xE9\xAB\x98", "High"},                                  // 高
        {"\xE6\x9C\x80\xE9\xAB\x98", "Very High"},                 // 最高
        {"\xE8\xB6\x85\xE9\xAB\x98", "Very High"},                 // 超高
        {"\xE7\x84\xA1\xE5\x88\xB6\xE9\x99\x90", "Unlimited"},     // 無制限
        {"\xE3\x82\xBD\xE3\x83\x95\xE3\x83\x88", "Soft"},          // ソフト
        {"\xE3\x82\xB7\xE3\x83\xA3\xE3\x83\xBC\xE3\x83\x97", "Sharp"}, // シャープ
        {"\xE8\xBF\x91\xE3\x81\x84", "Near"},                      // 近い
        {"\xE9\x81\xA0\xE3\x81\x84", "Far"},                       // 遠い
        {"\xE9\x95\xB7\xE3\x81\x84", "Far"},                       // 長い
        {"\xE7\x9F\xAD\xE3\x81\x84", "Near"},                      // 短い
        {"\xE5\x9E\x82\xE7\x9B\xB4\xE5\x90\x8C\xE6\x9C\x9F", "VSync"}, // 垂直同期
        // Common values (KR / ZH)
        {"\xEB\x81\x84\xEA\xB8\xB0", "Off"},                       // 끄기
        {"\xEC\xBC\x9C\xEA\xB8\xB0", "On"},                        // 켜기
        {"\xEA\xB8\xB0\xEB\xB3\xB8\xEA\xB0\x92", "Default"},       // 기본값
        {"\xED\x91\x9C\xEC\xA4\x80", "Standard"},                  // 표준
        {"\xEA\xB0\x95\xED\x95\x98\xEA\xB2\x8C", "Advanced"},      // 강하게
        {"\xE9\x97\x9C\xE9\x96\x89", "Off"},                       // 關閉
        {"\xE9\x96\x8B\xE5\x95\x9F", "On"},                        // 開啟
        {"\xE9\xA0\x90\xE8\xA8\xAD", "Default"},                   // 預設
        {"\xE9\xAB\x98\xE7\xB4\x9A", "Advanced"},                  // 高級
    };
    for (const auto& m : kExact) {
        if (label == m.source) return m.english;
    }

    // Prefix match for values like "高度 (2048)" / "標準 (1024)".
    static constexpr ExactMapping kPrefixes[] = {
        {"\xE9\xAB\x98\xE5\xBA\xA6 ", "Advanced "},
        {"\xE6\x8B\xA1\xE5\xBC\xB5 ", "Advanced "},
        {"\xE6\xA8\x99\xE6\xBA\x96 ", "Standard "},
        {"\xE4\xBD\x8E ", "Low "},
        {"\xE4\xB8\xAD ", "Medium "},
        {"\xE9\xAB\x98 ", "High "},
        {"\xE6\x9C\x80\xE9\xAB\x98 ", "Very High "},
        {"\xED\x91\x9C\xEC\xA4\x80 ", "Standard "},
        {"\xEA\xB0\x95\xED\x95\x98\xEA\xB2\x8C ", "Advanced "},
        {"\xE9\xAB\x98\xE7\xB4\x9A ", "Advanced "},
    };
    for (const auto& p : kPrefixes) {
        const std::string_view prefix(p.source);
        if (label.size() > prefix.size() &&
            label.substr(0, prefix.size()) == prefix) {
            return std::string(p.english) +
                   std::string(label.substr(prefix.size()));
        }
    }
    return std::string(label);
}

HMENU ResolveRootMenu() {
    if (CurrentProfile().title != Title::LightningReturns) return nullptr;

    const auto& profile = CurrentProfile();
    if (profile.support == BuildSupport::ExactBuild ||
        profile.support == BuildSupport::CompatibleLayout) {
        const ExeImageRange& exe = GetExeRange();
        if (exe.base && exe.hasMenuManagerSlot) {
            const BYTE* const mgr = *reinterpret_cast<const BYTE* const*>(
                exe.base + kMenuManagerGlobalRva);
            if (mgr) {
                const HMENU root = *reinterpret_cast<const HMENU*>(
                    mgr + kMenuManagerRootMenuOffset);
                if (root && IsMenu(root)) return root;
            }
        }
    }

    const HWND hwnd = overlay::PresentationWindow();
    if (hwnd && IsWindow(hwnd)) {
        const HMENU root = GetMenu(hwnd);
        if (root && IsMenu(root)) return root;
    }
    return nullptr;
}

const NativeCallbackInfo* FindNativeCallback(ULONG_PTR itemData,
                                             uintptr_t exeBase,
                                             std::size_t exeSize) {
    if (!itemData || !exeBase) return nullptr;
    const uintptr_t addr = static_cast<uintptr_t>(itemData);
    if (addr < exeBase || addr >= exeBase + exeSize) return nullptr;
    const uint32_t rva = static_cast<uint32_t>(addr - exeBase);
    for (const auto& entry : kNativeCallbacks) {
        if (entry.rva == rva) return &entry;
    }
    return nullptr;
}

void ReadMenuLevel(HMENU menu, uintptr_t exeBase, std::size_t exeSize,
                   int depth, std::vector<MenuNode>& out) {
    if (!menu || !IsMenu(menu) || depth > 5) return;
    const int count = GetMenuItemCount(menu);
    if (count <= 0) return;

    out.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        MENUITEMINFOW mii{};
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_STATE | MIIM_ID | MIIM_FTYPE | MIIM_SUBMENU |
                    MIIM_DATA | MIIM_STRING;
        if (!GetMenuItemInfoW(menu, static_cast<UINT>(i), TRUE, &mii)) continue;

        MenuNode node{};
        if ((mii.fType & MFT_SEPARATOR) != 0u) {
            node.isSeparator = true;
            out.push_back(std::move(node));
            continue;
        }

        if (mii.cch > 0u) {
            std::wstring buf(static_cast<std::size_t>(mii.cch) + 1u, L'\0');
            mii.dwTypeData = buf.data();
            mii.cch = static_cast<UINT>(buf.size());
            if (GetMenuItemInfoW(menu, static_cast<UINT>(i), TRUE, &mii)) {
                buf.resize(static_cast<std::size_t>(mii.cch));
                node.label = WideToUtf8Clean(buf);
            }
        }

        node.commandId = mii.wID;
        node.isSubmenu = (mii.hSubMenu != nullptr);
        node.checked = (mii.fState & MFS_CHECKED) != 0u;
        node.disabled = (mii.fState & (MFS_DISABLED | MFS_GRAYED)) != 0u;

        if (node.isSubmenu) {
            if (node.commandId == kAddonParentCommand) {
                continue;
            }
            ReadMenuLevel(mii.hSubMenu, exeBase, exeSize,
                          depth + 1, node.children);
            for (const MenuNode& child : node.children) {
                if (child.group == NativeGroup::Unknown) continue;
                if (depth == 0) {
                    if (IsGraphicsChildGroup(child.group)) {
                        node.group = NativeGroup::Graphics;
                        break;
                    }
                    if (child.group == NativeGroup::ConfirmButton) {
                        node.group = NativeGroup::Control;
                        break;
                    }
                } else {
                    node.group = child.group;
                    break;
                }
            }
            if (const char* english = GroupEnglishLabel(node.group)) {
                node.label = english;
            } else {
                node.label = NormalizeLocalizedLabel(node.label);
            }
        } else {
            if (const NativeCallbackInfo* cb =
                    FindNativeCallback(mii.dwItemData, exeBase, exeSize)) {
                node.group = cb->group;
                if (cb->englishLabel) {
                    node.label = cb->englishLabel;
                }
            } else {
                node.label = NormalizeLocalizedLabel(node.label);
            }
        }

        out.push_back(std::move(node));
    }
}

void RefreshSnapshot(bool force = false) {
    const ULONGLONG now = GetTickCount64();
    if (!force && !g_snapshot.dirty &&
        now - g_snapshot.capturedAtMs < kSnapshotRefreshMs) {
        return;
    }

    g_snapshot.roots.clear();
    g_snapshot.capturedAtMs = now;
    g_snapshot.valid = false;
    g_snapshot.dirty = false;

    const HMENU root = ResolveRootMenu();
    if (!root) return;

    const ExeImageRange& exe = GetExeRange();
    ReadMenuLevel(root, exe.base, exe.size, 0, g_snapshot.roots);
    g_snapshot.valid = !g_snapshot.roots.empty();
}

void TriggerCommand(UINT commandId) {
    if (commandId == 0u) return;
    const HWND hwnd = overlay::PresentationWindow();
    if (!hwnd || !IsWindow(hwnd)) return;
    PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(commandId, 0u), 0);
    g_snapshot.dirty = true;
}

const MenuNode* FindTopLevel(NativeGroup group) {
    for (const MenuNode& root : g_snapshot.roots) {
        if (root.isSubmenu && root.group == group) return &root;
    }
    return nullptr;
}

bool HasChildSubmenu(const MenuNode& node) {
    for (const MenuNode& child : node.children) {
        if (child.isSubmenu) return true;
    }
    return false;
}

bool IsFrameRateSubmenu(const MenuNode& node) {
    if (!node.isSubmenu) return false;
    return node.group == NativeGroup::FrameRate ||
           LooksLikeFrameRateLabel(node.label);
}

bool IsVSyncItem(const MenuNode& node) {
    return ContainsCaseInsensitive(node.label, "vsync") ||
           ContainsCaseInsensitive(node.label, "v-sync") ||
           ContainsCaseInsensitive(node.label, "vertical sync") ||
           ContainsCaseInsensitive(node.label, "vertikale sync") ||
           ContainsCaseInsensitive(node.label, "synchronisation verticale") ||
           ContainsCaseInsensitive(node.label, "sincronizzazione verticale") ||
           ContainsCaseInsensitive(node.label, "sincronizaci\xC3\xB3n vertical") ||
           node.label.find("\xE5\x9E\x82\xE7\x9B\xB4\xE5\x90\x8C\xE6\x9C\x9F") != std::string::npos ||
           node.label.find("\xE5\x9E\x82\xE7\x9B\xB4\xE5\x90\x8C\xE6\xAD\xA5") != std::string::npos ||
           node.label.find("\xEC\x88\x98\xEC\xA7\x81") != std::string::npos;
}

void DrawFlatSubmenuRow(const MenuNode& node,
                        const char* labelOverride = nullptr) {
    if (node.children.empty()) return;

    const char* preview = nullptr;
    for (const MenuNode& child : node.children) {
        if (child.isSeparator) continue;
        if (child.checked) {
            preview = child.label.c_str();
            break;
        }
    }
    if (!preview) {
        for (const MenuNode& child : node.children) {
            if (!child.isSeparator && !child.label.empty()) {
                preview = child.label.c_str();
                break;
            }
        }
    }
    if (!preview) preview = "";

    const char* const rowLabel =
        (labelOverride && *labelOverride) ? labelOverride : node.label.c_str();
    ui::widgets::SettingRow(rowLabel);
    ImGui::BeginDisabled(node.disabled);
    if (ImGui::BeginCombo("##LrMenuCombo", preview)) {
        for (std::size_t i = 0u; i < node.children.size(); ++i) {
            const MenuNode& child = node.children[i];
            if (child.isSeparator) {
                ImGui::Separator();
                continue;
            }
            ImGui::PushID(static_cast<int>(i));
            ImGui::BeginDisabled(child.disabled);
            if (ImGui::Selectable(child.label.c_str(), child.checked)) {
                TriggerCommand(child.commandId);
            }
            if (child.checked) ImGui::SetItemDefaultFocus();
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
}

void DrawLeafRow(const MenuNode& node, const char* labelOverride = nullptr) {
    const char* const rowLabel =
        (labelOverride && *labelOverride) ? labelOverride : node.label.c_str();
    if (node.isSeparator || !*rowLabel) return;
    ui::widgets::SettingRow(rowLabel);
    ImGui::BeginDisabled(node.disabled);
    if (!node.checked && LooksLikeResetAction(node.label)) {
        if (ImGui::Button("Reset", ImVec2(-1.0f, 0.0f))) {
            TriggerCommand(node.commandId);
        }
    } else {
        bool checked = node.checked;
        if (ImGui::Checkbox("##LrMenuToggle", &checked)) {
            TriggerCommand(node.commandId);
        }
    }
    ImGui::EndDisabled();
}

void DrawNestedNodeTableRows(const MenuNode& node,
                             const std::string& prefix = {}) {
    for (std::size_t i = 0u; i < node.children.size(); ++i) {
        const MenuNode& child = node.children[i];
        if (child.isSeparator) continue;
        ImGui::PushID(static_cast<int>(i));
        if (child.isSubmenu && HasChildSubmenu(child)) {
            const std::string nextPrefix = prefix.empty()
                ? child.label
                : (prefix + " / " + child.label);
            DrawNestedNodeTableRows(child, nextPrefix);
        } else {
            const std::string fullLabel = prefix.empty()
                ? std::string{}
                : (prefix + " - " + child.label);
            const char* const labelOverride =
                fullLabel.empty() ? nullptr : fullLabel.c_str();
            if (child.isSubmenu) {
                DrawFlatSubmenuRow(child, labelOverride);
            } else {
                DrawLeafRow(child, labelOverride);
            }
        }
        ImGui::PopID();
    }
}

void DrawNestedSection(const MenuNode& node, int idSeed) {
    if (node.children.empty() || node.label.empty()) return;
    ImGui::Spacing();
    ImGui::PushID(idSeed);
    if (ImGui::CollapsingHeader(node.label.c_str())) {
        if (ui::widgets::BeginSettingsTable("##LrNestedMenuTable")) {
            DrawNestedNodeTableRows(node);
            ui::widgets::EndSettingsTable();
        }
    }
    ImGui::PopID();
}

} // namespace

bool Available() {
    if (CurrentProfile().title != Title::LightningReturns) return false;
    RefreshSnapshot();
    return g_snapshot.valid;
}

void DrawGraphicsSettings() {
    RefreshSnapshot();
    const MenuNode* graphics = FindTopLevel(NativeGroup::Graphics);
    if (!graphics) {
        ImGui::TextDisabled("Game graphics menu is not available yet.");
        return;
    }

    std::vector<const MenuNode*> displayNodes;
    std::vector<const MenuNode*> renderingFlatNodes;
    std::vector<const MenuNode*> nestedSections;

    for (const MenuNode& child : graphics->children) {
        if (child.isSeparator) continue;
        if (IsFrameRateSubmenu(child) || IsVSyncItem(child)) continue;
        if (IsDisplayGroup(child.group)) {
            displayNodes.push_back(&child);
        } else if (child.isSubmenu && HasChildSubmenu(child)) {
            nestedSections.push_back(&child);
        } else {
            renderingFlatNodes.push_back(&child);
        }
    }

    if (!displayNodes.empty() &&
        ui::state::CollapsingHeader("Display", L"LrGraphicsDisplay",
                                    ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ui::widgets::BeginSettingsTable("##LrDisplaySettings")) {
            for (std::size_t i = 0u; i < displayNodes.size(); ++i) {
                const MenuNode& node = *displayNodes[i];
                ImGui::PushID(100 + static_cast<int>(i));
                if (node.isSubmenu) {
                    DrawFlatSubmenuRow(node);
                } else {
                    DrawLeafRow(node);
                }
                ImGui::PopID();
            }
            ui::widgets::EndSettingsTable();
        }
    }

    if (!renderingFlatNodes.empty()) {
        ImGui::Spacing();
        if (ui::state::CollapsingHeader("Rendering", L"LrGraphicsRendering",
                                        ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ui::widgets::BeginSettingsTable("##LrRenderingSettings")) {
                for (std::size_t i = 0u; i < renderingFlatNodes.size(); ++i) {
                    const MenuNode& node = *renderingFlatNodes[i];
                    ImGui::PushID(200 + static_cast<int>(i));
                    if (node.isSubmenu) {
                        DrawFlatSubmenuRow(node);
                    } else {
                        DrawLeafRow(node);
                    }
                    ImGui::PopID();
                }
                ui::widgets::EndSettingsTable();
            }
        }
    }

    for (std::size_t i = 0u; i < nestedSections.size(); ++i) {
        DrawNestedSection(*nestedSections[i], 300 + static_cast<int>(i));
    }
}

void DrawInputSettings() {
    RefreshSnapshot();
    const MenuNode* control = FindTopLevel(NativeGroup::Control);
    if (!control) return;

    for (std::size_t i = 0u; i < control->children.size(); ++i) {
        const MenuNode& child = control->children[i];
        if (child.isSeparator) continue;
        ImGui::PushID(600 + static_cast<int>(i));
        if (child.isSubmenu) {
            if (HasChildSubmenu(child)) {
                DrawNestedNodeTableRows(child, child.label);
            } else {
                DrawFlatSubmenuRow(child);
            }
        } else {
            DrawLeafRow(child);
        }
        ImGui::PopID();
    }
}

bool EnsureExternalFrameRateUnlimited() {
    if (CurrentProfile().title != Title::LightningReturns) return false;
    RefreshSnapshot(true);
    const MenuNode* graphics = FindTopLevel(NativeGroup::Graphics);
    if (!graphics) return false;

    for (const MenuNode& child : graphics->children) {
        if (!IsFrameRateSubmenu(child)) continue;

        // Only touch a third-party replaced Frame rate submenu (not vanilla
        // Variable / Fixed 30 FPS callbacks).
        const MenuNode* explicitUnlimited = nullptr;
        const MenuNode* fallbackUnlimited = nullptr;
        int realItems = 0;
        for (const MenuNode& item : child.children) {
            if (item.isSeparator || item.isSubmenu || item.commandId == 0u) {
                continue;
            }
            if (item.group == NativeGroup::FrameRate) return true;
            ++realItems;
            if (ContainsCaseInsensitive(item.label, "unlimited") ||
                ContainsCaseInsensitive(item.label, "uncapped") ||
                ContainsCaseInsensitive(item.label, "unlock") ||
                ContainsCaseInsensitive(item.label, "variable")) {
                explicitUnlimited = &item;
            } else if (!ContainsCaseInsensitive(item.label, "30") &&
                       !ContainsCaseInsensitive(item.label, "60")) {
                fallbackUnlimited = &item;
            }
        }
        const MenuNode* const unlimitedItem =
            explicitUnlimited ? explicitUnlimited : fallbackUnlimited;
        if (realItems < 3 || !unlimitedItem) return true;
        if (!unlimitedItem->checked && !unlimitedItem->disabled) {
            TriggerCommand(unlimitedItem->commandId);
            return false;
        }
        return true;
    }
    return false;
}

} // namespace novafix::game::lr_native_menu_bridge
