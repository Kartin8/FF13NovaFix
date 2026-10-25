#include "game/titles/ff13_2/timing/fast_mutex.h"

#include "game/core/game_profile.h"
#include "game/shared/timing/fair_mutex.h"

#include <windows.h>

namespace novafix::game::xiii2_fast_mutex {
namespace {

constexpr BYTE kCreatePrefix4[4] = {0x83, 0xEC, 0x44, 0xA1};
constexpr BYTE kMethodPrefix8[8] = {
    0x56, 0x8B, 0xF1, 0x83, 0x3E, 0x00, 0x75, 0x11,
};

constexpr fair_mutex::TitleContract kContract{
    "XIII-2",
    "ff13-2-fast-mutex:create",
    "ff13-2-fast-mutex:destroy",
    "ff13-2-fast-mutex:lock-ret1",
    "ff13-2-fast-mutex:lock",
    "ff13-2-fast-mutex:unlock",
    0x00282DE0u,
    0x00282E70u,
    0x00282EA0u,
    0x00282ED0u,
    0x00282F00u,
    0x01FA90DCu,
    kCreatePrefix4,
    kMethodPrefix8,
};

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
fair_mutex::InstalledHooks g_hooks;

bool g_installed{};

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title == Title::FinalFantasyXIII2) {
        g_installed = fair_mutex::InstallForTitle(kContract, g_hooks);
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &Initialize, nullptr, nullptr);
    return g_installed;
}

} // namespace novafix::game::xiii2_fast_mutex
