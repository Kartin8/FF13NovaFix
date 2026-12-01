#include "game/titles/lightning_returns/ui/window_menu_win32.h"

#include "diagnostics/log.h"
#include "compat/addons/plugin_controls.h"
#include "game/core/game_profile.h"
#include "overlay/overlay.h"

#include <windows.h>
#include <commctrl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace novafix::game::lr_native_menu {
namespace {

constexpr UINT kFirstAddonCommand = 0xD000u;
constexpr UINT kLastAddonCommand = 0xDFFDu;
constexpr UINT kAddonParentCommand = 0xDFFEu;
constexpr UINT_PTR kAddonSubclassId = 0x4E464D31u; // 'NFM1'

SRWLOCK g_menuLock = SRWLOCK_INIT;
HMENU g_rootMenu{};
HMENU g_addonMenu{};
HWND g_hookedWindow{};
HWND g_lastHookFailureWindow{};
std::atomic_bool g_hasAddonMenu{false};
std::atomic_bool g_patchPending{false};
std::atomic<HWND> g_pendingWindow{};

struct AddonCommand {
    UINT id{};
    HMENU ownerMenu{};
    size_t pluginIndex{};
    size_t menuIndex{};
    size_t itemIndex{};
};

std::vector<AddonCommand> g_addonCommands;

struct ConfirmLayoutLabels {
    std::wstring_view parent;
    std::wstring_view opposite;
    std::wstring_view normal;
    std::wstring_view oppositeReplacement;
    std::wstring_view normalReplacement;
};

constexpr std::array<ConfirmLayoutLabels, 7> kConfirmLayoutLabels{{
    {L"Confirm Button Assignment", L"Type 1", L"Type 2",
     L"A: Confirm / B: Cancel",
     L"B: Confirm / A: Cancel"},
    {L"Tastenbelegung bestätigen", L"Layout 1", L"Layout 2",
     L"A: Bestätigen / B: Abbrechen",
     L"B: Bestätigen / A: Abbrechen"},
    {L"Confirmer l'attribution des touches", L"Type 1", L"Type 2",
     L"A : Confirmer / B : Annuler",
     L"B : Confirmer / A : Annuler"},
    {L"Conferma la configurazione dei tasti", L"Tipo 1", L"Tipo 2",
     L"A: Conferma / B: Annulla",
     L"B: Conferma / A: Annulla"},
    {L"결정 버튼 배치", L"TYPE 1", L"TYPE 2", L"A: 결정 / B: 취소",
     L"B: 결정 / A: 취소"},
    {L"確定按鈕配置", L"第1型", L"第2型", L"A：確定 / B：取消",
     L"B：確定 / A：取消"},
    {L"決定ボタンの配置", L"タイプ１", L"タイプ２",
     L"A：決定 / B：キャンセル",
     L"B：決定 / A：キャンセル"},
}};

struct TopLevelMenuLabel {
    std::wstring_view original;
    std::wstring_view replacement;
};

constexpr std::array<TopLevelMenuLabel, 7> kGameMenuLabels{{
    {L"File", L"Game"},
    {L"Datei", L"Spiel"},
    {L"Fichier", L"Jeu"},
    {L"Cartella", L"Gioco"},
    {L"Archivo", L"Juego"},
    {L"파일", L"게임"},
    {L"檔案", L"遊戲"},
}};

bool HasNativeAddonMenus() {
    return compat::plugin_controls::HasNativeMenus();
}

std::wstring Wide(std::string_view value) {
    if (value.empty()) return {};
    const int required = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0);
    if (required <= 0) return std::wstring(value.begin(), value.end());
    std::wstring result(static_cast<size_t>(required), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                        static_cast<int>(value.size()), result.data(), required);
    return result;
}

HMENU FindSubmenuByCommand(HMENU menu, UINT command) {
    if (!menu) return nullptr;
    const int count = GetMenuItemCount(menu);
    for (int position = 0; position < count; ++position) {
        MENUITEMINFOW item{};
        item.cbSize = sizeof(item);
        item.fMask = MIIM_ID | MIIM_SUBMENU;
        if (GetMenuItemInfoW(menu, static_cast<UINT>(position), TRUE, &item) &&
            item.wID == command) {
            return item.hSubMenu;
        }
    }
    return nullptr;
}

std::wstring MenuItemText(HMENU menu, UINT position) {
    const int length = GetMenuStringW(menu, position, nullptr, 0, MF_BYPOSITION);
    if (length <= 0) return {};
    std::wstring text(static_cast<size_t>(length) + 1u, L'\0');
    const int written = GetMenuStringW(
        menu, position, text.data(), static_cast<int>(text.size()),
        MF_BYPOSITION);
    text.resize(written > 0 ? static_cast<size_t>(written) : 0u);
    return text;
}

bool ReplaceConfirmLayoutLabels(HMENU menu, std::wstring_view parentLabel = {}) {
    if (!menu) return false;
    const int count = GetMenuItemCount(menu);
    if (count == 2) {
        const std::wstring first = MenuItemText(menu, 0);
        const std::wstring second = MenuItemText(menu, 1);
        for (const auto& labels : kConfirmLayoutLabels) {
            if (parentLabel != labels.parent || first != labels.opposite ||
                second != labels.normal) {
                continue;
            }
            MENUITEMINFOW item{};
            item.cbSize = sizeof(item);
            item.fMask = MIIM_STRING;
            item.dwTypeData = const_cast<wchar_t*>(
                labels.oppositeReplacement.data());
            const bool firstChanged =
                SetMenuItemInfoW(menu, 0, TRUE, &item) != FALSE;
            item.dwTypeData = const_cast<wchar_t*>(
                labels.normalReplacement.data());
            const bool secondChanged =
                SetMenuItemInfoW(menu, 1, TRUE, &item) != FALSE;
            if (firstChanged && secondChanged) {
                return true;
            }
            return false;
        }
    }
    for (int position = 0; position < count; ++position) {
        const HMENU child = GetSubMenu(menu, position);
        if (child && ReplaceConfirmLayoutLabels(
                         child, MenuItemText(menu, position))) {
            return true;
        }
    }
    return false;
}

bool ReplaceGameMenuLabel(HMENU root) {
    if (!root || GetMenuItemCount(root) <= 0) return false;
    const std::wstring current = MenuItemText(root, 0);
    std::wstring_view replacement;
    if (current == L"ファイル") {
        replacement = L"ゲーム";
    } else {
        const auto found = std::find_if(
            kGameMenuLabels.begin(), kGameMenuLabels.end(),
            [&current](const TopLevelMenuLabel& label) {
                return current == label.original;
            });
        if (found == kGameMenuLabels.end()) return false;
        replacement = found->replacement;
    }

    MENUITEMINFOW item{};
    item.cbSize = sizeof(item);
    item.fMask = MIIM_STRING;
    item.dwTypeData = const_cast<wchar_t*>(replacement.data());
    if (!SetMenuItemInfoW(root, 0, TRUE, &item)) return false;
    return true;
}

bool InitialAddonState(const compat::plugin_controls::Plugin& plugin,
                       const compat::plugin_controls::NativeMenuItem& source,
                       UINT* state) {
    if (!state) return false;
    uint32_t value = 0;
    const bool readable =
        compat::plugin_controls::ReadMenuState(plugin, source, &value);
    *state = readable && (value & NOVAFIX_PLUGIN_NATIVE_MENU_ENABLED)
                 ? MFS_ENABLED
                 : MFS_DISABLED | MFS_GRAYED;
    if (readable && (value & NOVAFIX_PLUGIN_NATIVE_MENU_CHECKED)) {
        *state |= MFS_CHECKED;
    }
    return readable;
}

bool InsertAddonItem(HMENU owner, UINT position, const std::wstring& label,
                     UINT state, UINT type, UINT command, HMENU submenu) {
    MENUITEMINFOW item{};
    item.cbSize = sizeof(item);
    item.fMask = MIIM_FTYPE | MIIM_STATE;
    item.fType = type;
    item.fState = state;
    if (type != MFT_SEPARATOR) {
        item.fMask |= MIIM_STRING;
        item.dwTypeData = const_cast<wchar_t*>(label.c_str());
    }
    if (submenu) {
        item.fMask |= MIIM_SUBMENU;
        item.hSubMenu = submenu;
    } else if (type != MFT_SEPARATOR) {
        item.fMask |= MIIM_ID;
        item.wID = command;
    }
    return InsertMenuItemW(owner, position, TRUE, &item) != FALSE;
}

void AddAddonMenuItems(
    HMENU pluginMenu, const compat::plugin_controls::Plugin& plugin,
    size_t pluginIndex, const compat::plugin_controls::NativeMenu& menu,
    size_t menuIndex, UINT& nextCommand,
    std::vector<AddonCommand>& outCommands) {
    std::vector<HMENU> submenuByItem(menu.items.size(), nullptr);
    for (size_t itemIndex = 0; itemIndex < menu.items.size(); ++itemIndex) {
        const auto& source = menu.items[itemIndex];
        HMENU owner = pluginMenu;
        if (source.parentIndex >= 0) {
            owner = submenuByItem[static_cast<size_t>(source.parentIndex)];
        }
        if (!owner) owner = pluginMenu;

        const UINT position = static_cast<UINT>(GetMenuItemCount(owner));
        UINT state = MFS_DISABLED | MFS_GRAYED;
        InitialAddonState(plugin, source, &state);
        const std::wstring label = Wide(source.label);

        if (source.type == NOVAFIX_PLUGIN_NATIVE_MENU_SEPARATOR) {
            InsertAddonItem(owner, position, {}, MFS_ENABLED,
                            MFT_SEPARATOR, 0u, nullptr);
            continue;
        }
        if (source.type == NOVAFIX_PLUGIN_NATIVE_MENU_SUBMENU) {
            HMENU child = CreatePopupMenu();
            if (!child || !InsertAddonItem(owner, position, label, state,
                                           MFT_STRING, 0u, child)) {
                if (child) DestroyMenu(child);
                continue;
            }
            submenuByItem[itemIndex] = child;
            continue;
        }
        if (nextCommand > kLastAddonCommand) {
            InsertAddonItem(owner, position, label,
                            MFS_DISABLED | MFS_GRAYED, MFT_STRING,
                            0u, nullptr);
            continue;
        }

        const UINT type =
            source.type == NOVAFIX_PLUGIN_NATIVE_MENU_RADIO
                ? MFT_STRING | MFT_RADIOCHECK
                : MFT_STRING;
        if (InsertAddonItem(owner, position, label, state, type,
                            nextCommand, nullptr)) {
            outCommands.push_back({nextCommand, owner, pluginIndex,
                                   menuIndex, itemIndex});
            ++nextCommand;
        }
    }
}

bool BuildAddonMenus(HMENU root, HMENU& outAddonMenu,
                     std::vector<AddonCommand>& outCommands) {
    outAddonMenu = nullptr;
    outCommands.clear();
    if (!root || !HasNativeAddonMenus()) return true;
    HMENU master = CreatePopupMenu();
    if (!master) return false;

    UINT nextCommand = kFirstAddonCommand;
    const auto& plugins = compat::plugin_controls::CurrentPlugins();
    for (size_t pluginIndex = 0; pluginIndex < plugins.size(); ++pluginIndex) {
        const auto& plugin = plugins[pluginIndex];
        for (size_t menuIndex = 0; menuIndex < plugin.nativeMenus.size();
             ++menuIndex) {
            const auto& menu = plugin.nativeMenus[menuIndex];
            HMENU pluginMenu = CreatePopupMenu();
            if (!pluginMenu) continue;
            AddAddonMenuItems(pluginMenu, plugin, pluginIndex, menu,
                              menuIndex, nextCommand, outCommands);

            MENUITEMINFOW parent{};
            parent.cbSize = sizeof(parent);
            parent.fMask = MIIM_STRING | MIIM_SUBMENU;
            parent.hSubMenu = pluginMenu;
            std::wstring label = Wide(menu.label);
            parent.dwTypeData = label.data();
            const UINT position = static_cast<UINT>(
                GetMenuItemCount(master));
            if (!InsertMenuItemW(master, position, TRUE, &parent)) {
                DestroyMenu(pluginMenu);
            }
        }
    }

    MENUITEMINFOW parent{};
    parent.cbSize = sizeof(parent);
    parent.fMask = MIIM_ID | MIIM_STRING | MIIM_SUBMENU;
    parent.wID = kAddonParentCommand;
    parent.hSubMenu = master;
    parent.dwTypeData = const_cast<wchar_t*>(L"Add-ons");
    const UINT position = static_cast<UINT>(GetMenuItemCount(root));
    if (!InsertMenuItemW(root, position, TRUE, &parent)) {
        DestroyMenu(master);
        outCommands.clear();
        return false;
    }
    outAddonMenu = master;
    return true;
}

void RefreshAddonChecks() {
    std::vector<AddonCommand> commands;
    AcquireSRWLockShared(&g_menuLock);
    commands = g_addonCommands;
    ReleaseSRWLockShared(&g_menuLock);

    const auto& plugins = compat::plugin_controls::CurrentPlugins();
    for (const AddonCommand& command : commands) {
        if (command.pluginIndex >= plugins.size()) continue;
        const auto& plugin = plugins[command.pluginIndex];
        if (command.menuIndex >= plugin.nativeMenus.size()) continue;
        const auto& menu = plugin.nativeMenus[command.menuIndex];
        if (command.itemIndex >= menu.items.size()) continue;
        const auto& item = menu.items[command.itemIndex];
        UINT state = MFS_DISABLED | MFS_GRAYED;
        InitialAddonState(plugin, item, &state);
        EnableMenuItem(command.ownerMenu, command.id, MF_BYCOMMAND |
            ((state & (MFS_DISABLED | MFS_GRAYED)) ? MF_GRAYED : MF_ENABLED));
        CheckMenuItem(command.ownerMenu, command.id, MF_BYCOMMAND |
            ((state & MFS_CHECKED) ? MF_CHECKED : MF_UNCHECKED));
    }
}

bool ActivateAddonCommand(UINT id) {
    AddonCommand matched{};
    bool found = false;
    AcquireSRWLockShared(&g_menuLock);
    for (const AddonCommand& item : g_addonCommands) {
        if (item.id == id) {
            matched = item;
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_menuLock);
    if (!found) return false;

    const auto& plugins = compat::plugin_controls::CurrentPlugins();
    if (matched.pluginIndex >= plugins.size()) return true;
    const auto& plugin = plugins[matched.pluginIndex];
    if (matched.menuIndex >= plugin.nativeMenus.size()) return true;
    const auto& menu = plugin.nativeMenus[matched.menuIndex];
    if (matched.itemIndex >= menu.items.size()) return true;
    const auto& item = menu.items[matched.itemIndex];
    uint32_t state = 0;
    if (compat::plugin_controls::ReadMenuState(plugin, item, &state) &&
        (state & NOVAFIX_PLUGIN_NATIVE_MENU_ENABLED)) {
        compat::plugin_controls::ActivateMenuItem(plugin, item);
    }
    RefreshAddonChecks();
    return true;
}

LRESULT CALLBACK AddonSubclassProc(
    HWND window, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR) {
    if (message == WM_COMMAND && HIWORD(wParam) == 0) {
        const UINT id = LOWORD(wParam);
        if (id >= kFirstAddonCommand && id <= kLastAddonCommand &&
            ActivateAddonCommand(id)) {
            return 0;
        }
    } else if (message == WM_INITMENUPOPUP) {
        if (g_hasAddonMenu.load(std::memory_order_acquire)) {
            RefreshAddonChecks();
        }
    } else if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, &AddonSubclassProc, subclassId);
        AcquireSRWLockExclusive(&g_menuLock);
        if (window == g_hookedWindow) {
            g_hookedWindow = nullptr;
            g_rootMenu = nullptr;
            g_addonMenu = nullptr;
            g_addonCommands.clear();
            g_hasAddonMenu.store(false, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&g_menuLock);
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

bool InstallWindowBridgeOnWindowThread(HWND window) {
    AcquireSRWLockExclusive(&g_menuLock);
    if (window == g_hookedWindow) {
        ReleaseSRWLockExclusive(&g_menuLock);
        return true;
    }
    if (g_hookedWindow) {
        if (IsWindow(g_hookedWindow)) {
            ReleaseSRWLockExclusive(&g_menuLock);
            return false;
        }
        g_hookedWindow = nullptr;
        g_rootMenu = nullptr;
        g_addonMenu = nullptr;
        g_addonCommands.clear();
        g_hasAddonMenu.store(false, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_menuLock);

    if (!SetWindowSubclass(window, &AddonSubclassProc, kAddonSubclassId, 0u)) {
        AcquireSRWLockExclusive(&g_menuLock);
        if (g_lastHookFailureWindow != window) {
            LogWarning("Add-on menu disabled: SetWindowSubclass failed; repeats suppressed until window changes");
            g_lastHookFailureWindow = window;
        }
        ReleaseSRWLockExclusive(&g_menuLock);
        return false;
    }

    AcquireSRWLockExclusive(&g_menuLock);
    g_lastHookFailureWindow = nullptr;
    g_hookedWindow = window;
    ReleaseSRWLockExclusive(&g_menuLock);
    return true;
}

bool PatchMenusOnWindowThread(HWND window) {
    if (!window || !IsWindow(window)) return false;
    if (GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) {
        return false;
    }

    const HMENU root = GetMenu(window);
    if (!root) return false;
    if (!InstallWindowBridgeOnWindowThread(window)) return false;
    ReplaceGameMenuLabel(root);
    ReplaceConfirmLayoutLabels(root);

    HMENU cachedRoot{};
    HMENU cachedAddon{};
    AcquireSRWLockShared(&g_menuLock);
    cachedRoot = g_rootMenu;
    cachedAddon = g_addonMenu;
    ReleaseSRWLockShared(&g_menuLock);

    const HMENU existingAddon = FindSubmenuByCommand(root, kAddonParentCommand);
    const bool rebuildAddons =
        root != cachedRoot ||
        (HasNativeAddonMenus() && (!existingAddon || existingAddon != cachedAddon));

    // Build HMENU and query plugin callbacks completely outside g_menuLock.
    HMENU builtAddon = cachedAddon;
    std::vector<AddonCommand> builtCommands;
    if (rebuildAddons) {
        if (!BuildAddonMenus(root, builtAddon, builtCommands)) {
            AcquireSRWLockExclusive(&g_menuLock);
            g_addonMenu = nullptr;
            g_addonCommands.clear();
            g_hasAddonMenu.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_menuLock);
            return false;
        }
    }

    AcquireSRWLockExclusive(&g_menuLock);
    g_rootMenu = root;
    if (rebuildAddons) {
        g_addonMenu = builtAddon;
        g_addonCommands = std::move(builtCommands);
        g_hasAddonMenu.store(g_addonMenu != nullptr, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_menuLock);

    RefreshAddonChecks();
    DrawMenuBar(window);
    return true;
}

HWND FindOwnGameWindow() {
    if (const HWND presentation = overlay::PresentationWindow();
        presentation && IsWindow(presentation)) {
        return presentation;
    }
    struct SearchState {
        DWORD processId;
        HWND found;
    } state{GetCurrentProcessId(), nullptr};
    EnumWindows(
        [](HWND hwnd, LPARAM lParam) -> BOOL {
            auto* s = reinterpret_cast<SearchState*>(lParam);
            DWORD pid = 0u;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != s->processId || !GetMenu(hwnd)) return TRUE;
            wchar_t title[128]{};
            if (GetWindowTextW(hwnd, title, static_cast<int>(std::size(title))) > 0 &&
                std::wstring_view(title) == L"LIGHTNING RETURNS: FINAL FANTASY XIII") {
                s->found = hwnd;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&state));
    return state.found;
}

} // namespace

void PumpOnWindowThread() {
    if (!g_patchPending.load(std::memory_order_acquire)) return;
    const HWND window = g_pendingWindow.load(std::memory_order_acquire);
    if (!window || !IsWindow(window)) {
        g_patchPending.store(false, std::memory_order_release);
        return;
    }
    if (GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) {
        return;
    }
    if (!g_patchPending.exchange(false, std::memory_order_acq_rel)) return;
    PatchMenusOnWindowThread(window);
}

void Pump() {
    static const bool supported =
        CurrentProfile().title == Title::LightningReturns &&
        Supports(Capability::NativeMenuExtensions);
    if (!supported) return;

    static ULONGLONG nextProbe{};
    const ULONGLONG now = GetTickCount64();
    if (now < nextProbe) return;
    nextProbe = now + 250u;

    HWND hooked{};
    HMENU cachedRoot{};
    HMENU cachedAddon{};
    AcquireSRWLockShared(&g_menuLock);
    hooked = g_hookedWindow;
    cachedRoot = g_rootMenu;
    cachedAddon = g_addonMenu;
    ReleaseSRWLockShared(&g_menuLock);

    const HWND window = hooked && IsWindow(hooked) ? hooked : FindOwnGameWindow();
    if (!window) return;
    const HMENU root = GetMenu(window);
    const HMENU existingAddon = FindSubmenuByCommand(root, kAddonParentCommand);
    const bool needsPatch =
        root != cachedRoot ||
        (HasNativeAddonMenus() && (!existingAddon || existingAddon != cachedAddon)) ||
        hooked != window;
    if (!needsPatch) return;

    if (GetWindowThreadProcessId(window, nullptr) == GetCurrentThreadId()) {
        PatchMenusOnWindowThread(window);
    } else {
        g_pendingWindow.store(window, std::memory_order_release);
        g_patchPending.store(true, std::memory_order_release);
        PostMessageW(window, WM_NULL, 0, 0);
    }
}

} // namespace novafix::game::lr_native_menu
