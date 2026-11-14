#include "game/titles/ff13/audio/filter_hang_fix.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::ff13_audio_filter_hang_fix {
namespace {

constexpr uint32_t kWriteFilterRva = 0xCFB350u - 0x400000u;
constexpr uint32_t kReadFilterBlockRva = 0xCFB3CBu - 0x400000u;
constexpr uint32_t kReleaseVoiceRva = 0xCF91A0u - 0x400000u;
constexpr BYTE kWriteFilterPrefix[]{
    0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x1C, 0x04, 0x00, 0x00,
};
constexpr BYTE kReadFilterBlock[]{
    0x8D, 0x55, 0xF4, 0x52, 0x8B, 0x85, 0xE8, 0xFB,
    0xFF, 0xFF, 0x8B, 0x48, 0x0C, 0x8B, 0x95, 0xE8,
    0xFB, 0xFF, 0xFF, 0x8B, 0x42, 0x0C, 0x8B, 0x09,
    0x50, 0x8B, 0x51, 0x24, 0xFF, 0xD2, 0xF3, 0x0F,
    0x10, 0x45, 0xF8, 0x0F, 0x2E, 0x45, 0x08, 0x9F,
    0xF6, 0xC4, 0x44, 0x0F, 0x8B, 0x8F, 0x00, 0x00, 0x00,
};
constexpr BYTE kReleaseVoicePrefix[]{
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10, 0x89, 0x4D, 0xF4, 0x8B,
};

struct FilterParameters {
    uint32_t type;
    float frequency;
    float oneOverQ;
};

struct NativeVoice;
using SetFilterParametersFn = HRESULT (WINAPI*)(
    NativeVoice*, const FilterParameters*, uint32_t);

struct NativeVoiceVtable {
    void* beforeFilter[8];
    SetFilterParametersFn setFilterParameters;
};

struct NativeVoice {
    const NativeVoiceVtable* vtable;
};

struct DriverVoice {
    BYTE beforeVoice[0x0C];
    NativeVoice* voice;
    BYTE beforeState[0x80];
    uint32_t state;
    BYTE tail[0x04];
};

static_assert(sizeof(void*) == 4u);
static_assert(sizeof(FilterParameters) == 0x0Cu);
static_assert(offsetof(FilterParameters, frequency) == 0x04u);
static_assert(offsetof(FilterParameters, oneOverQ) == 0x08u);
static_assert(offsetof(NativeVoiceVtable, setFilterParameters) == 0x20u);
static_assert(offsetof(DriverVoice, voice) == 0x0Cu);
static_assert(offsetof(DriverVoice, state) == 0x90u);
static_assert(sizeof(DriverVoice) == 0x98u);

using ReleaseVoiceFn = DriverVoice* (__thiscall*)(DriverVoice*);

struct LastFilter {
    DriverVoice* owner;
    NativeVoice* voice;
    float frequency;
    uint32_t pending;
    bool applied;
    bool discard;
};

INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_releaseVoiceDetour;
patch::Detour32 g_writeFilterDetour;
ReleaseVoiceFn g_releaseVoice{};
SRWLOCK g_filterLock = SRWLOCK_INIT;
constexpr uint32_t kCacheSize = 256u;
LastFilter g_filters[kCacheSize]{};
LONG g_setFailureLogged{};

LastFilter& FilterFor(const DriverVoice* owner) {
    return g_filters[(reinterpret_cast<uintptr_t>(owner) >> 3u) &
                     (kCacheSize - 1u)];
}

DriverVoice* __fastcall ReleaseVoiceHook(DriverVoice* owner, void*) {
    LastFilter& filter = FilterFor(owner);
    AcquireSRWLockExclusive(&g_filterLock);
    if (filter.owner == owner) {
        filter.applied = false;
        filter.discard = true;
    }
    ReleaseSRWLockExclusive(&g_filterLock);
    return g_releaseVoice(owner);
}

void __fastcall WriteFilterHook(DriverVoice* owner, void*, float frequency) {
    NativeVoice* const voice = owner->voice;
    if (!voice || (owner->state >= 4u && owner->state <= 6u)) return;

    LastFilter& filter = FilterFor(owner);
    AcquireSRWLockExclusive(&g_filterLock);
    if (filter.pending == 0u && filter.applied && filter.owner == owner &&
        filter.voice == voice && filter.frequency == frequency) {
        ReleaseSRWLockExclusive(&g_filterLock);
        return;
    }
    if (filter.pending == 0u) {
        filter.owner = owner;
        filter.voice = voice;
        filter.discard = false;
    } else {
        filter.discard = true;
    }
    ++filter.pending;
    filter.applied = false;
    ReleaseSRWLockExclusive(&g_filterLock);

    // The native getter can spin on a pending filter update. Submit the same
    // low-pass parameters as the game, without reading them back from XAudio2.
    const FilterParameters parameters{0u, frequency, 1.0f};
    const HRESULT result = voice->vtable->setFilterParameters(
        voice, &parameters, 0u);

    AcquireSRWLockExclusive(&g_filterLock);
    if (--filter.pending == 0u && !filter.discard && SUCCEEDED(result)) {
        filter.frequency = frequency;
        filter.applied = true;
    }
    ReleaseSRWLockExclusive(&g_filterLock);
    if (FAILED(result) && InterlockedExchange(&g_setFailureLogged, 1) == 0) {
        LogWarning("XIII audio filter update failed: result=0x%08lX",
                   static_cast<unsigned long>(result));
    }
}

using ImageBytes = decltype(ImageView::FromModule(nullptr)->Bytes());

template <size_t Size>
ImageBytes Bytes(const BYTE (&expected)[Size]) {
    return {reinterpret_cast<const ImageBytes::element_type*>(expected), Size};
}

BOOL CALLBACK InitializeOnce(PINIT_ONCE, PVOID, PVOID*) {
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image || CurrentProfile().title != Title::FinalFantasyXIII ||
        !Supports(Capability::AudioFilterHangCorrection)) return TRUE;

    const auto read = image->At(kReadFilterBlockRva, sizeof(kReadFilterBlock));
    const auto write = image->At(kWriteFilterRva, sizeof(kWriteFilterPrefix));
    const auto release = image->At(kReleaseVoiceRva, sizeof(kReleaseVoicePrefix));
    if (!read || !write || !release ||
        memcmp(read->data(), kReadFilterBlock, sizeof(kReadFilterBlock)) != 0) {
        LogWarning("XIII audio filter hang fix disabled: executable contract mismatch");
        return TRUE;
    }

    using ImageByte = ImageBytes::value_type;
    if (!g_releaseVoiceDetour.Install(
            "ff13-audio-filter-voice-release", const_cast<ImageByte*>(release->data()),
            reinterpret_cast<void*>(&ReleaseVoiceHook), Bytes(kReleaseVoicePrefix),
            reinterpret_cast<void**>(&g_releaseVoice))) {
        LogWarning("XIII audio filter hang fix disabled: voice release hook failed");
        return TRUE;
    }
    if (!g_writeFilterDetour.Install(
            "ff13-audio-filter-write", const_cast<ImageByte*>(write->data()),
            reinterpret_cast<void*>(&WriteFilterHook), Bytes(kWriteFilterPrefix))) {
        g_releaseVoiceDetour.RevertAndClear(g_releaseVoice);
        LogWarning("XIII audio filter hang fix disabled: filter update hook failed");
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_once, &InitializeOnce, nullptr, nullptr);
    return IsActive();
}

bool IsActive() {
    return g_writeFilterDetour.IsInstalled();
}

} // namespace novafix::game::ff13_audio_filter_hang_fix
