#include "game/titles/lightning_returns/timing/fast_mutex.h"

#include "game/core/game_profile.h"
#include "game/shared/timing/fair_mutex.h"

#include <windows.h>

namespace novafix::game::lr_fast_mutex {
namespace {

constexpr BYTE kCreatePrefix11[11] = {
    0x56, 0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00, 0x8B, 0xF1, 0xFF, 0x15,
};
constexpr BYTE kMethodPrefix15[15] = {
    0x83, 0x39, 0x00, 0x75, 0x0A, 0xC7, 0x05, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
constexpr BYTE kBarrierSleepCall[5] = {0xE8, 0x65, 0xDD, 0x35, 0x00};

constexpr fair_mutex::TitleContract kContract{
    "LR",
    "lr-fast-mutex:create",
    "lr-fast-mutex:destroy",
    "lr-fast-mutex:lock-ret1",
    "lr-fast-mutex:lock",
    "lr-fast-mutex:unlock",
    0x00326850u,
    0x00326870u,
    0x00326890u,
    0x003268B0u,
    0x003268D0u,
    0x009E90A0u,
    kCreatePrefix11,
    kMethodPrefix15,
    "lr-worker-barrier:spin-yield",
    0x00601B76u,
    kBarrierSleepCall,
};

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
fair_mutex::InstalledHooks g_hooks;

bool g_installed{};

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title == Title::LightningReturns) {
        g_installed = fair_mutex::InstallForTitle(kContract, g_hooks);
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &Initialize, nullptr, nullptr);
    return g_installed;
}

} // namespace novafix::game::lr_fast_mutex
