#include "game/titles/lightning_returns/ui/window_menu_win32.h"

#include "compat/addons/plugin_controls.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/shared/crystal_language.h"
#include "game/titles/lightning_returns/ui/message_window.h"
#include "overlay/overlay.h"

#include <windows.h>
#include <commctrl.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

namespace novafix::game::lr_native_menu {
namespace {

constexpr UINT kFirstAddonCommand = 0xD000u;
constexpr UINT kLastAddonCommand = 0xDFFDu;
constexpr UINT kAddonParentCommand = 0xDFFEu;
constexpr UINT_PTR kAddonSubclassId = 0x4E464D31u; // 'NFM1'
constexpr size_t kMaxAddonCommands = 256u;
constexpr size_t kMaxSubmenuItems = 256u;

// SQEX::CDev::Engine::Fw::Framework::Menu::MenuManager (*0x04D15554) stores
// the built HMENU (+0x08), its active language FNV-1 hash (+0x0C), and places
// each item's callback function address directly in MENUITEMINFOW::dwItemData.
constexpr uint32_t kMenuManagerSlotRva = 0x04D15554u;
constexpr uint32_t kFileRebootCallbackRva = 0x006CA7F0u;
constexpr uint32_t kFileQuitCallbackRva = 0x006CA810u;
constexpr uint32_t kConfirmOppositeCallbackRva = 0x006CAE10u;
constexpr uint32_t kConfirmNormalCallbackRva = 0x006CAE40u;

struct NativeMenuManager {
    void* vtable;          // +0x00
    void* stringTable;     // +0x04
    HMENU rootMenu;        // +0x08
    uint32_t languageHash; // +0x0C
};
static_assert(offsetof(NativeMenuManager, rootMenu) == 0x08u);
static_assert(offsetof(NativeMenuManager, languageHash) == 0x0Cu);

constexpr uint32_t Fnv1Hash(const char* text) {
    uint32_t hash = 0x811C9DC5u;
    while (*text) {
        hash = (hash * 16777619u) ^ static_cast<uint8_t>(*text++);
    }
    return hash;
}

struct LocalizedMenuReplacements {
    uint32_t languageHash;
    const wchar_t* game;
    const wchar_t* confirmOpposite;
    const wchar_t* confirmNormal;
};

// Ordered by settings::InterfaceLanguage (matching kCrystalLanguages).
constexpr LocalizedMenuReplacements kMenuReplacements[8] = {
    {Fnv1Hash("English"), L"Game",
     L"A: Confirm / B: Cancel", L"B: Confirm / A: Cancel"},
    {Fnv1Hash("Japanese"), L"\x30B2\x30FC\x30E0",
     L"A\xFF1A\x6C7A\x5B9A / B\xFF1A\x30AD\x30E3\x30F3\x30BB\x30EB",
     L"B\xFF1A\x6C7A\x5B9A / A\xFF1A\x30AD\x30E3\x30F3\x30BB\x30EB"},
    {Fnv1Hash("German"), L"Spiel",
     L"A: Best\x00E4tigen / B: Abbrechen",
     L"B: Best\x00E4tigen / A: Abbrechen"},
    {Fnv1Hash("French"), L"Jeu",
     L"A : Confirmer / B : Annuler", L"B : Confirmer / A : Annuler"},
    {Fnv1Hash("Italian"), L"Gioco",
     L"A: Conferma / B: Annulla", L"B: Conferma / A: Annulla"},
    {Fnv1Hash("Spanish"), L"Juego",
     L"A: Confirmar / B: Cancelar", L"B: Confirmar / A: Cancelar"},
    {Fnv1Hash("Korean"), L"\xAC8C\xC784",
     L"A: \xACB0\xC815 / B: \xCDE8\xC18C",
     L"B: \xACB0\xC815 / A: \xCDE8\xC18C"},
    {Fnv1Hash("TraditionalChinese"), L"\x904A\x6232",
     L"A\xFF1A\x78BA\x5B9A / B\xFF1A\x53D6\x6D88",
     L"B\xFF1A\x78BA\x5B9A / A\xFF1A\x53D6\x6D88"},
};

struct ExeMenuContext {
    uintptr_t base;
    size_t size;
    const NativeMenuManager* const* managerSlot;
};

INIT_ONCE g_exeOnce = INIT_ONCE_STATIC_INIT;
ExeMenuContext g_exe = {};

struct AddonCommand {
    UINT id;
    HMENU ownerMenu;
    size_t pluginIndex;
    size_t menuIndex;
    size_t itemIndex;
};

SRWLOCK g_menuLock = SRWLOCK_INIT;
HMENU g_rootMenu = nullptr;
HMENU g_addonMenu = nullptr;
HWND g_hookedWindow = nullptr;
uint32_t g_patchedLanguageHash = 0u;
volatile LONG g_hasAddonMenu = 0;
volatile LONG g_patchPending = 0;
PVOID volatile g_pendingWindow = nullptr;
AddonCommand g_addonCommands[kMaxAddonCommands] = {};
size_t g_addonCommandCount = 0u;

BOOL CALLBACK InitExeContext(PINIT_ONCE, PVOID, PVOID*) {
    if (const auto image = ImageView::FromModule(GetModuleHandleW(nullptr))) {
        g_exe.base = reinterpret_cast<uintptr_t>(image->Bytes().data());
        g_exe.size = image->Bytes().size();
        if (const auto slot = image->At(kMenuManagerSlotRva, sizeof(void*))) {
            g_exe.managerSlot =
                reinterpret_cast<const NativeMenuManager* const*>(
                    slot->data());
        }
    }
    return TRUE;
}

const ExeMenuContext& ExeContext() {
    InitOnceExecuteOnce(&g_exeOnce, &InitExeContext, nullptr, nullptr);
    return g_exe;
}

uint32_t CurrentMenuLanguageHash() {
    const ExeMenuContext& exe = ExeContext();
    if (exe.managerSlot && *exe.managerSlot) {
        return (*exe.managerSlot)->languageHash;
    }
    return 0u;
}

const LocalizedMenuReplacements& ActiveReplacements(uint32_t languageHash) {
    if (languageHash != 0u) {
        for (const auto& entry : kMenuReplacements) {
            if (entry.languageHash == languageHash) return entry;
        }
    }
    return LookupByNativeLanguageId(
        kMenuReplacements, lr_message_window::Language());
}

bool CallbackRvaForItem(const ExeMenuContext& exe, ULONG_PTR itemData,
                        uint32_t& outRva) {
    if (!itemData || !exe.base) return false;
    const uintptr_t addr = static_cast<uintptr_t>(itemData);
    if (addr < exe.base || addr >= exe.base + exe.size) return false;
    outRva = static_cast<uint32_t>(addr - exe.base);
    return true;
}

bool SetMenuPositionText(HMENU menu, UINT position, const wchar_t* text) {
    MENUITEMINFOW item = {};
    item.cbSize = sizeof(item);
    item.fMask = MIIM_STRING;
    item.dwTypeData = const_cast<wchar_t*>(text);
    return SetMenuItemInfoW(menu, position, TRUE, &item) != FALSE;
}

bool SubmenuHasFileCallbacks(const ExeMenuContext& exe, HMENU submenu) {
    const int count = GetMenuItemCount(submenu);
    for (int i = 0; i < count; ++i) {
        MENUITEMINFOW item = {};
        item.cbSize = sizeof(item);
        item.fMask = MIIM_DATA;
        uint32_t rva = 0u;
        if (GetMenuItemInfoW(submenu, static_cast<UINT>(i), TRUE, &item) &&
            CallbackRvaForItem(exe, item.dwItemData, rva) &&
            (rva == kFileRebootCallbackRva || rva == kFileQuitCallbackRva)) {
            return true;
        }
    }
    return false;
}

void ApplyMenuLabelFixesRecursive(
    const ExeMenuContext& exe, HMENU menu,
    const LocalizedMenuReplacements& labels, int depth) {
    if (!menu || depth > 3) return;
    const int count = GetMenuItemCount(menu);
    for (int pos = 0; pos < count; ++pos) {
        MENUITEMINFOW item = {};
        item.cbSize = sizeof(item);
        item.fMask = MIIM_DATA | MIIM_SUBMENU | MIIM_ID;
        if (!GetMenuItemInfoW(menu, static_cast<UINT>(pos), TRUE, &item)) {
            continue;
        }
        if (item.hSubMenu) {
            if (item.wID == kAddonParentCommand) continue;
            if (depth == 0 && SubmenuHasFileCallbacks(exe, item.hSubMenu)) {
                SetMenuPositionText(menu, static_cast<UINT>(pos), labels.game);
            }
            ApplyMenuLabelFixesRecursive(
                exe, item.hSubMenu, labels, depth + 1);
            continue;
        }

        uint32_t rva = 0u;
        if (!CallbackRvaForItem(exe, item.dwItemData, rva)) continue;
        if (rva == kConfirmOppositeCallbackRva) {
            SetMenuPositionText(
                menu, static_cast<UINT>(pos), labels.confirmOpposite);
        } else if (rva == kConfirmNormalCallbackRva) {
            SetMenuPositionText(
                menu, static_cast<UINT>(pos), labels.confirmNormal);
        }
    }
}

bool HasNativeAddonMenus() {
    return compat::plugin_controls::HasNativeMenus();
}

void Utf8ToWideBuf(const char* src, size_t srcLen,
                   wchar_t* dst, size_t dstCap) {
    if (!dst || dstCap == 0u) return;
    dst[0] = L'\0';
    if (!src || srcLen == 0u) return;

    const int written = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, src, static_cast<int>(srcLen),
        dst, static_cast<int>(dstCap - 1u));
    if (written > 0) {
        dst[written] = L'\0';
        return;
    }

    const size_t copyLen = srcLen < dstCap - 1u ? srcLen : dstCap - 1u;
    for (size_t i = 0u; i < copyLen; ++i) {
        dst[i] = static_cast<unsigned char>(src[i]);
    }
    dst[copyLen] = L'\0';
}

HMENU FindSubmenuByCommand(HMENU menu, UINT command) {
    if (!menu) return nullptr;
    const int count = GetMenuItemCount(menu);
    for (int position = 0; position < count; ++position) {
        MENUITEMINFOW item = {};
        item.cbSize = sizeof(item);
        item.fMask = MIIM_ID | MIIM_SUBMENU;
        if (GetMenuItemInfoW(
                menu, static_cast<UINT>(position), TRUE, &item) &&
            item.wID == command) {
            return item.hSubMenu;
        }
    }
    return nullptr;
}

bool InitialAddonState(const compat::plugin_controls::Plugin& plugin,
                       const compat::plugin_controls::NativeMenuItem& source,
                       UINT* state) {
    if (!state) return false;
    uint32_t value = 0u;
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

bool InsertAddonItem(HMENU owner, UINT position, const wchar_t* label,
                     UINT state, UINT type, UINT command, HMENU submenu) {
    MENUITEMINFOW item = {};
    item.cbSize = sizeof(item);
    item.fMask = MIIM_FTYPE | MIIM_STATE;
    item.fType = type;
    item.fState = state;
    if (type != MFT_SEPARATOR) {
        item.fMask |= MIIM_STRING;
        item.dwTypeData = const_cast<wchar_t*>(label ? label : L"");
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
    AddonCommand (&outCommands)[kMaxAddonCommands], size_t& outCount) {
    HMENU submenuByItem[kMaxSubmenuItems] = {};
    for (size_t itemIndex = 0u; itemIndex < menu.items.size(); ++itemIndex) {
        const auto& source = menu.items[itemIndex];
        HMENU owner = pluginMenu;
        if (source.parentIndex >= 0 &&
            static_cast<size_t>(source.parentIndex) < kMaxSubmenuItems &&
            submenuByItem[static_cast<size_t>(source.parentIndex)]) {
            owner = submenuByItem[static_cast<size_t>(source.parentIndex)];
        }

        const UINT position = static_cast<UINT>(GetMenuItemCount(owner));
        UINT state = MFS_DISABLED | MFS_GRAYED;
        InitialAddonState(plugin, source, &state);
        wchar_t label[256];
        Utf8ToWideBuf(source.label.data(), source.label.size(),
                      label, sizeof(label) / sizeof(label[0]));

        if (source.type == NOVAFIX_PLUGIN_NATIVE_MENU_SEPARATOR) {
            InsertAddonItem(owner, position, nullptr, MFS_ENABLED,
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
            if (itemIndex < kMaxSubmenuItems) {
                submenuByItem[itemIndex] = child;
            }
            continue;
        }
        if (nextCommand > kLastAddonCommand ||
            outCount >= kMaxAddonCommands) {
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
            outCommands[outCount++] = {
                nextCommand, owner, pluginIndex, menuIndex, itemIndex};
            ++nextCommand;
        }
    }
}

bool BuildAddonMenus(
    HMENU root, HMENU& outAddonMenu,
    AddonCommand (&outCommands)[kMaxAddonCommands], size_t& outCount) {
    outAddonMenu = nullptr;
    outCount = 0u;
    if (!root || !HasNativeAddonMenus()) return true;
    HMENU master = CreatePopupMenu();
    if (!master) return false;

    UINT nextCommand = kFirstAddonCommand;
    const auto& plugins = compat::plugin_controls::CurrentPlugins();
    for (size_t pluginIndex = 0u; pluginIndex < plugins.size();
         ++pluginIndex) {
        const auto& plugin = plugins[pluginIndex];
        for (size_t menuIndex = 0u; menuIndex < plugin.nativeMenus.size();
             ++menuIndex) {
            const auto& menu = plugin.nativeMenus[menuIndex];
            HMENU pluginMenu = CreatePopupMenu();
            if (!pluginMenu) continue;
            AddAddonMenuItems(pluginMenu, plugin, pluginIndex, menu,
                              menuIndex, nextCommand, outCommands, outCount);

            wchar_t label[256];
            Utf8ToWideBuf(menu.label.data(), menu.label.size(),
                          label, sizeof(label) / sizeof(label[0]));
            MENUITEMINFOW parent = {};
            parent.cbSize = sizeof(parent);
            parent.fMask = MIIM_STRING | MIIM_SUBMENU;
            parent.hSubMenu = pluginMenu;
            parent.dwTypeData = label;
            const UINT position =
                static_cast<UINT>(GetMenuItemCount(master));
            if (!InsertMenuItemW(master, position, TRUE, &parent)) {
                DestroyMenu(pluginMenu);
            }
        }
    }

    MENUITEMINFOW parent = {};
    parent.cbSize = sizeof(parent);
    parent.fMask = MIIM_ID | MIIM_STRING | MIIM_SUBMENU;
    parent.wID = kAddonParentCommand;
    parent.hSubMenu = master;
    parent.dwTypeData = const_cast<wchar_t*>(L"Add-ons");
    const UINT position = static_cast<UINT>(GetMenuItemCount(root));
    if (!InsertMenuItemW(root, position, TRUE, &parent)) {
        DestroyMenu(master);
        outCount = 0u;
        return false;
    }
    outAddonMenu = master;
    return true;
}

void RefreshAddonChecks() {
    AddonCommand commands[kMaxAddonCommands];
    size_t count = 0u;
    AcquireSRWLockShared(&g_menuLock);
    count = g_addonCommandCount;
    if (count > 0u) {
        memcpy(commands, g_addonCommands, count * sizeof(AddonCommand));
    }
    ReleaseSRWLockShared(&g_menuLock);

    const auto& plugins = compat::plugin_controls::CurrentPlugins();
    for (size_t i = 0u; i < count; ++i) {
        const AddonCommand& command = commands[i];
        if (command.pluginIndex >= plugins.size()) continue;
        const auto& plugin = plugins[command.pluginIndex];
        if (command.menuIndex >= plugin.nativeMenus.size()) continue;
        const auto& menu = plugin.nativeMenus[command.menuIndex];
        if (command.itemIndex >= menu.items.size()) continue;
        const auto& item = menu.items[command.itemIndex];
        UINT state = MFS_DISABLED | MFS_GRAYED;
        InitialAddonState(plugin, item, &state);
        EnableMenuItem(
            command.ownerMenu, command.id,
            MF_BYCOMMAND |
                ((state & (MFS_DISABLED | MFS_GRAYED))
                     ? MF_GRAYED : MF_ENABLED));
        CheckMenuItem(
            command.ownerMenu, command.id,
            MF_BYCOMMAND |
                ((state & MFS_CHECKED) ? MF_CHECKED : MF_UNCHECKED));
    }
}

bool ActivateAddonCommand(UINT id) {
    AddonCommand matched = {};
    bool found = false;
    AcquireSRWLockShared(&g_menuLock);
    for (size_t i = 0u; i < g_addonCommandCount; ++i) {
        if (g_addonCommands[i].id == id) {
            matched = g_addonCommands[i];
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
    uint32_t state = 0u;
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
        if (InterlockedCompareExchange(&g_hasAddonMenu, 0, 0) != 0) {
            RefreshAddonChecks();
        }
    } else if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, &AddonSubclassProc, subclassId);
        AcquireSRWLockExclusive(&g_menuLock);
        if (window == g_hookedWindow) {
            g_hookedWindow = nullptr;
            g_rootMenu = nullptr;
            g_addonMenu = nullptr;
            g_patchedLanguageHash = 0u;
            g_addonCommandCount = 0u;
            InterlockedExchange(&g_hasAddonMenu, 0);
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
        g_patchedLanguageHash = 0u;
        g_addonCommandCount = 0u;
        InterlockedExchange(&g_hasAddonMenu, 0);
    }
    ReleaseSRWLockExclusive(&g_menuLock);

    if (!SetWindowSubclass(
            window, &AddonSubclassProc, kAddonSubclassId, 0u)) {
        return false;
    }

    AcquireSRWLockExclusive(&g_menuLock);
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

    const uint32_t languageHash = CurrentMenuLanguageHash();
    ApplyMenuLabelFixesRecursive(
        ExeContext(), root, ActiveReplacements(languageHash), 0);

    HMENU cachedRoot = nullptr;
    HMENU cachedAddon = nullptr;
    AcquireSRWLockShared(&g_menuLock);
    cachedRoot = g_rootMenu;
    cachedAddon = g_addonMenu;
    ReleaseSRWLockShared(&g_menuLock);

    const HMENU existingAddon =
        FindSubmenuByCommand(root, kAddonParentCommand);
    const bool rebuildAddons =
        root != cachedRoot ||
        (HasNativeAddonMenus() &&
         (!existingAddon || existingAddon != cachedAddon));

    HMENU builtAddon = cachedAddon;
    AddonCommand builtCommands[kMaxAddonCommands];
    size_t builtCount = 0u;
    if (rebuildAddons) {
        if (!BuildAddonMenus(root, builtAddon, builtCommands, builtCount)) {
            AcquireSRWLockExclusive(&g_menuLock);
            g_addonMenu = nullptr;
            g_addonCommandCount = 0u;
            InterlockedExchange(&g_hasAddonMenu, 0);
            ReleaseSRWLockExclusive(&g_menuLock);
            return false;
        }
    }

    AcquireSRWLockExclusive(&g_menuLock);
    g_rootMenu = root;
    g_patchedLanguageHash = languageHash;
    if (rebuildAddons) {
        g_addonMenu = builtAddon;
        g_addonCommandCount = builtCount;
        if (builtCount > 0u) {
            memcpy(g_addonCommands, builtCommands,
                   builtCount * sizeof(AddonCommand));
        }
        InterlockedExchange(&g_hasAddonMenu, g_addonMenu ? 1 : 0);
    }
    ReleaseSRWLockExclusive(&g_menuLock);

    RefreshAddonChecks();
    DrawMenuBar(window);
    return true;
}

struct WindowSearchState {
    DWORD processId;
    HWND found;
};

BOOL CALLBACK EnumOwnGameWindow(HWND hwnd, LPARAM lParam) {
    auto* const s = reinterpret_cast<WindowSearchState*>(lParam);
    DWORD pid = 0u;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != s->processId || !GetMenu(hwnd)) return TRUE;
    wchar_t title[128] = {};
    if (GetWindowTextW(hwnd, title, 128) > 0 &&
        wcscmp(title, L"LIGHTNING RETURNS: FINAL FANTASY XIII") == 0) {
        s->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

HWND FindOwnGameWindow() {
    if (const HWND presentation = overlay::PresentationWindow();
        presentation && IsWindow(presentation)) {
        return presentation;
    }
    WindowSearchState state{GetCurrentProcessId(), nullptr};
    EnumWindows(&EnumOwnGameWindow, reinterpret_cast<LPARAM>(&state));
    return state.found;
}

} // namespace

void PumpOnWindowThread() {
    if (InterlockedCompareExchange(&g_patchPending, 0, 0) == 0) return;
    const auto window = static_cast<HWND>(
        InterlockedCompareExchangePointer(&g_pendingWindow, nullptr, nullptr));
    if (!window || !IsWindow(window)) {
        InterlockedExchange(&g_patchPending, 0);
        return;
    }
    if (GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) {
        return;
    }
    if (InterlockedExchange(&g_patchPending, 0) == 0) return;
    PatchMenusOnWindowThread(window);
}

void Pump() {
    static const bool supported =
        CurrentProfile().title == Title::LightningReturns &&
        Supports(Capability::NativeMenuExtensions);
    if (!supported) return;

    static ULONGLONG nextProbe = 0u;
    const ULONGLONG now = GetTickCount64();
    if (now < nextProbe) return;
    nextProbe = now + 250u;

    HWND hooked = nullptr;
    HMENU cachedRoot = nullptr;
    HMENU cachedAddon = nullptr;
    uint32_t cachedLanguageHash = 0u;
    AcquireSRWLockShared(&g_menuLock);
    hooked = g_hookedWindow;
    cachedRoot = g_rootMenu;
    cachedAddon = g_addonMenu;
    cachedLanguageHash = g_patchedLanguageHash;
    ReleaseSRWLockShared(&g_menuLock);

    const HWND window =
        (hooked && IsWindow(hooked)) ? hooked : FindOwnGameWindow();
    if (!window) return;
    const HMENU root = GetMenu(window);
    const HMENU existingAddon =
        FindSubmenuByCommand(root, kAddonParentCommand);
    const uint32_t currentLanguageHash = CurrentMenuLanguageHash();
    const bool needsPatch =
        root != cachedRoot ||
        currentLanguageHash != cachedLanguageHash ||
        (HasNativeAddonMenus() &&
         (!existingAddon || existingAddon != cachedAddon)) ||
        hooked != window;
    if (!needsPatch) return;

    if (GetWindowThreadProcessId(window, nullptr) == GetCurrentThreadId()) {
        PatchMenusOnWindowThread(window);
    } else {
        InterlockedExchangePointer(&g_pendingWindow, window);
        InterlockedExchange(&g_patchPending, 1);
        PostMessageW(window, WM_NULL, 0, 0);
    }
}

} // namespace novafix::game::lr_native_menu
