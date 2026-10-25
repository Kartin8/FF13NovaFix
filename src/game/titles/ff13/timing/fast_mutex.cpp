#include "game/titles/ff13/timing/fast_mutex.h"

#include "game/core/game_profile.h"
#include "game/shared/timing/fair_mutex.h"

#include <windows.h>

namespace novafix::game::ff13_fast_mutex {
namespace {

constexpr BYTE kCreatePrefix7[7] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x4C, 0xA1,
};
constexpr BYTE kMethodPrefix14[14] = {
    0x55, 0x8B, 0xEC, 0x51, 0x89, 0x4D, 0xFC,
    0x8B, 0x45, 0xFC, 0x83, 0x38, 0x00, 0x75,
};
constexpr BYTE kBarrierSleepCall[5] = {0xE8, 0x4E, 0xF8, 0xFF, 0xFF};

constexpr fair_mutex::TitleContract kContract{
    "XIII",
    "ff13-fast-mutex:create",
    "ff13-fast-mutex:destroy",
    "ff13-fast-mutex:lock-ret1",
    "ff13-fast-mutex:lock",
    "ff13-fast-mutex:unlock",
    0x00409270u,
    0x00409300u,
    0x00409330u,
    0x00409370u,
    0x004093B0u,
    0x022E5A84u,
    kCreatePrefix7,
    kMethodPrefix14,
    "ff13-worker-barrier:spin-yield",
    0x00BFF80Du,
    kBarrierSleepCall,
};

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
fair_mutex::InstalledHooks g_hooks;

bool g_installed{};

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title == Title::FinalFantasyXIII) {
        g_installed = fair_mutex::InstallForTitle(kContract, g_hooks);
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &Initialize, nullptr, nullptr);
    return g_installed;
}

} // namespace novafix::game::ff13_fast_mutex
