#include "game/shared/language_override.h"

#include "diagnostics/log.h"
#include "game/core/image_view.h"
#include "game/shared/crystal_language.h"
#include "patch/iat_hook.h"
#include "settings/game_settings.h"

#include <windows.h>

#if defined(_MSC_VER)
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)
#endif

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>

namespace novafix::game::language_override {
namespace {

struct Contract {
    std::uint32_t checkpointReturnRva{};
    std::uint32_t languageRva{};
    std::uint32_t areaRva{};
    std::uint32_t voiceRva{};
};

constexpr Contract kXiii{
    0x00A921DFu, 0x022A19B8u, 0x022A19BCu, 0x0243E361u};
constexpr Contract kXiii2{
    0x00807D20u, 0x01F46D98u, 0x01F46D9Cu, 0x04D6B365u};

constexpr std::uint32_t kLrLanguageRva = 0x01EB12ECu;
constexpr std::uint32_t kLrVoiceStateSlotRva = 0x01F510C8u;
// Native VoiceLanguage callbacks write the state DWORD: Japanese=0,
// English=1. The following byte belongs to DownloadContent.
constexpr std::uint32_t kLrEnglishVoiceSetterRva = 0x00086810u;
constexpr std::uint32_t kLrJapaneseVoiceSetterRva = 0x000867E0u;
constexpr std::uint32_t kLrEnvironmentWaitSaveRva = 0x00086890u;
constexpr std::uint32_t kLrEnvironmentSaveRva = 0x00086920u;
constexpr std::array<std::byte, 9> kLrVoiceSetterPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC},
    std::byte{0x80}, std::byte{0x7D}, std::byte{0x08},
    std::byte{0x00}, std::byte{0x74}, std::byte{0x0B}};
constexpr std::array<std::byte, 12> kLrEnvironmentWaitSavePrefix{
    std::byte{0x56}, std::byte{0x8B}, std::byte{0xF1},
    std::byte{0x80}, std::byte{0xBE}, std::byte{0x10},
    std::byte{0x08}, std::byte{0x00}, std::byte{0x00},
    std::byte{0x00}, std::byte{0x74}, std::byte{0x19}};
constexpr std::array<std::byte, 4> kLrEnvironmentSavePrefix{
    std::byte{0x56}, std::byte{0x57}, std::byte{0x8B}, std::byte{0xF1}};

using SleepFn = void (WINAPI*)(DWORD);
using TimeGetTimeFn = DWORD (WINAPI*)();

SleepFn g_originalSleep{};
TimeGetTimeFn g_originalTimeGetTime{};
Contract g_contract{};
Title g_title{Title::Unknown};
std::uintptr_t g_imageBase{};
std::atomic_bool g_installed{};
std::atomic_bool g_applied{};
std::atomic_int g_appliedLanguage{-1};
std::atomic_int g_appliedArea{-1};
std::atomic_int g_appliedVoice{-1};

#if defined(_MSC_VER)
#define NOVAFIX_RETURN_ADDRESS() _ReturnAddress()
#else
#define NOVAFIX_RETURN_ADDRESS() __builtin_return_address(0)
#endif

bool ResolveStatePointers(int*& language, int*& area,
                          unsigned char*& voice) {
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return false;
    const auto languageBytes = image->At(g_contract.languageRva, sizeof(int));
    const auto areaBytes = image->At(g_contract.areaRva, sizeof(int));
    const auto voiceBytes = image->At(g_contract.voiceRva, sizeof(char));
    if (!languageBytes || !areaBytes || !voiceBytes) return false;
    language = reinterpret_cast<int*>(const_cast<std::byte*>(
        languageBytes->data()));
    area = reinterpret_cast<int*>(const_cast<std::byte*>(
        areaBytes->data()));
    voice = reinterpret_cast<unsigned char*>(const_cast<std::byte*>(
        voiceBytes->data()));
    return true;
}

void Apply() {
    int* language{};
    int* area{};
    unsigned char* voice{};
    if (!ResolveStatePointers(language, area, voice)) return;
    if (*language < -1 || *language > 10 || *area < -1 || *area > 4 ||
        *voice > 1u) {
        return;
    }

    const settings::GameSettings settings = settings::ActiveGame();
    if (!settings.overrideLanguageSettings) {
        g_appliedLanguage.store(*language, std::memory_order_release);
        g_appliedArea.store(*area, std::memory_order_release);
        g_appliedVoice.store(*voice, std::memory_order_release);
        g_applied.store(true, std::memory_order_release);
        return;
    }
    if (const auto nativeId = ToNativeLanguageId(settings.interfaceLanguage)) {
        *language = *nativeId;
    }
    // Leave *area unset so the game probes available Steam filelists (filelistu/filelistc)
    // instead of attempting to open nonexistent filelisti/filelist binaries.
    *area = -1;
    *voice = settings.voiceLanguage == settings::VoiceLanguage::Japanese
        ? 1u : 0u;

    g_appliedLanguage.store(*language, std::memory_order_release);
    g_appliedArea.store(*area, std::memory_order_release);
    g_appliedVoice.store(*voice, std::memory_order_release);
    g_applied.store(true, std::memory_order_release);
}

bool ApplyLightningReturnsInterface() {
    const settings::GameSettings configured = settings::ActiveGame();
    if (!configured.overrideLanguageSettings) return true;
    const auto nativeId = ToNativeLanguageId(configured.interfaceLanguage);
    if (!nativeId) return false;

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return false;
    const auto bytes = image->At(kLrLanguageRva, sizeof(int));
    if (!bytes) return false;
    auto* language = reinterpret_cast<int*>(
        const_cast<std::byte*>(bytes->data()));
    if (*language < -1 || *language > 10) return false;
    *language = *nativeId;
    g_appliedLanguage.store(*language, std::memory_order_release);
    return true;
}

using LrVoiceSetter = int (__cdecl*)(char);
using LrEnvironmentSave = int (__thiscall*)(void*);

struct LrVoiceBindings {
    unsigned char* const* stateSlot{};
    LrVoiceSetter englishSetter{};
    LrVoiceSetter japaneseSetter{};
    LrEnvironmentSave save{};
    LrEnvironmentSave waitSave{};
};

struct CachedQueryPointers {
    INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    Title title{Title::Unknown};
    const int* interfaceLanguage{};
    const int* area{};
    const unsigned char* voice{};
    LrVoiceBindings lrVoice{};
};

CachedQueryPointers g_queryCache{};

BOOL CALLBACK ResolveQueryPointersOnce(PINIT_ONCE, PVOID parameter, PVOID*) {
    const Title title = *static_cast<const Title*>(parameter);
    g_queryCache.title = title;
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    if (title == Title::FinalFantasyXIII ||
        title == Title::FinalFantasyXIII2) {
        const Contract& contract = title == Title::FinalFantasyXIII
            ? kXiii : kXiii2;
        if (const auto bytes = image->At(contract.languageRva, sizeof(int))) {
            g_queryCache.interfaceLanguage =
                reinterpret_cast<const int*>(bytes->data());
        }
        if (const auto bytes = image->At(contract.areaRva, sizeof(int))) {
            g_queryCache.area = reinterpret_cast<const int*>(bytes->data());
        }
        if (const auto bytes = image->At(contract.voiceRva, sizeof(char))) {
            g_queryCache.voice =
                reinterpret_cast<const unsigned char*>(bytes->data());
        }
        return TRUE;
    }

    if (title != Title::LightningReturns) return TRUE;

    if (const auto bytes = image->At(kLrLanguageRva, sizeof(int))) {
        g_queryCache.interfaceLanguage =
            reinterpret_cast<const int*>(bytes->data());
    }

    const auto slotBytes = image->At(
        kLrVoiceStateSlotRva, sizeof(unsigned char*));
    const auto englishBytes = image->At(
        kLrEnglishVoiceSetterRva, kLrVoiceSetterPrefix.size());
    const auto japaneseBytes = image->At(
        kLrJapaneseVoiceSetterRva, kLrVoiceSetterPrefix.size());
    const auto saveBytes = image->At(
        kLrEnvironmentSaveRva, kLrEnvironmentSavePrefix.size());
    const auto waitSaveBytes = image->At(
        kLrEnvironmentWaitSaveRva, kLrEnvironmentWaitSavePrefix.size());
    if (!slotBytes || !englishBytes || !japaneseBytes || !saveBytes ||
        !waitSaveBytes ||
        std::memcmp(englishBytes->data(), kLrVoiceSetterPrefix.data(),
                    kLrVoiceSetterPrefix.size()) != 0 ||
        std::memcmp(japaneseBytes->data(), kLrVoiceSetterPrefix.data(),
                    kLrVoiceSetterPrefix.size()) != 0 ||
        std::memcmp(saveBytes->data(), kLrEnvironmentSavePrefix.data(),
                    kLrEnvironmentSavePrefix.size()) != 0 ||
        std::memcmp(waitSaveBytes->data(), kLrEnvironmentWaitSavePrefix.data(),
                    kLrEnvironmentWaitSavePrefix.size()) != 0) {
        return TRUE;
    }

    g_queryCache.lrVoice.stateSlot =
        reinterpret_cast<unsigned char* const*>(slotBytes->data());
    g_queryCache.lrVoice.englishSetter = reinterpret_cast<LrVoiceSetter>(
        const_cast<std::byte*>(englishBytes->data()));
    g_queryCache.lrVoice.japaneseSetter = reinterpret_cast<LrVoiceSetter>(
        const_cast<std::byte*>(japaneseBytes->data()));
    g_queryCache.lrVoice.save = reinterpret_cast<LrEnvironmentSave>(
        const_cast<std::byte*>(saveBytes->data()));
    g_queryCache.lrVoice.waitSave = reinterpret_cast<LrEnvironmentSave>(
        const_cast<std::byte*>(waitSaveBytes->data()));
    return TRUE;
}

const CachedQueryPointers& QueryPointers(Title title) {
    InitOnceExecuteOnce(
        &g_queryCache.once, &ResolveQueryPointersOnce, &title, nullptr);
    return g_queryCache;
}

void WINAPI SleepHook(DWORD milliseconds) {
    if (!g_applied.load(std::memory_order_relaxed)) {
        const auto caller =
            reinterpret_cast<std::uintptr_t>(NOVAFIX_RETURN_ADDRESS());
        if (g_imageBase != 0u &&
            caller == g_imageBase + g_contract.checkpointReturnRva) {
            Apply();
            if (g_applied.load(std::memory_order_acquire) && g_originalSleep) {
                RestoreExecutableImport(
                    "KERNEL32.dll", "Sleep",
                    reinterpret_cast<void*>(&SleepHook),
                    reinterpret_cast<void*>(g_originalSleep));
            }
        }
    }
    if (g_originalSleep) g_originalSleep(milliseconds);
}

DWORD WINAPI TimeGetTimeHook() {
    // The second startup timer returns after Environment.ini has been read,
    // but before language-dependent file lists are selected.
    if (!g_applied.load(std::memory_order_relaxed)) {
        constexpr std::uint32_t kLrCheckpointReturnRva = 0x0003249Cu;
        const auto caller =
            reinterpret_cast<std::uintptr_t>(NOVAFIX_RETURN_ADDRESS());
        if (g_imageBase != 0u &&
            caller == g_imageBase + kLrCheckpointReturnRva &&
            ApplyLightningReturnsInterface()) {
            g_applied.store(true, std::memory_order_release);
            if (g_originalTimeGetTime) {
                RestoreExecutableImport(
                    "winmm.dll", "timeGetTime",
                    reinterpret_cast<void*>(&TimeGetTimeHook),
                    reinterpret_cast<void*>(g_originalTimeGetTime));
            }
        }
    }
    return g_originalTimeGetTime ? g_originalTimeGetTime() : 0u;
}

} // namespace

void InstallEarly(Title title) {
    g_title = title;
    if (title == Title::FinalFantasyXIII) {
        g_contract = kXiii;
    } else if (title == Title::FinalFantasyXIII2) {
        g_contract = kXiii2;
    } else if (title == Title::LightningReturns) {
        g_imageBase =
            reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        if (g_imageBase != 0u && PatchExecutableImport(
                "winmm.dll", "timeGetTime",
                reinterpret_cast<void*>(&TimeGetTimeHook),
                reinterpret_cast<void**>(&g_originalTimeGetTime))) {
            g_installed.store(true, std::memory_order_release);
        }
        return;
    } else {
        return;
    }
    g_imageBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    if (g_imageBase != 0u && PatchExecutableImport(
            "KERNEL32.dll", "Sleep", reinterpret_cast<void*>(&SleepHook),
            reinterpret_cast<void**>(&g_originalSleep))) {
        g_installed.store(true, std::memory_order_release);
    }
}

std::optional<settings::InterfaceLanguage> CurrentInterfaceLanguage(
    Title title) {
    const CachedQueryPointers& cache = QueryPointers(title);
    if (cache.title != title || !cache.interfaceLanguage) return std::nullopt;
    return FromNativeLanguageId(*cache.interfaceLanguage);
}

std::optional<settings::VoiceLanguage> CurrentVoiceLanguage(Title title) {
    const CachedQueryPointers& cache = QueryPointers(title);
    if (cache.title != title) return std::nullopt;
    if (title == Title::FinalFantasyXIII ||
        title == Title::FinalFantasyXIII2) {
        if (!cache.voice) return std::nullopt;
        const unsigned char current = *cache.voice;
        if (current > 1u) return std::nullopt;
        const int area = cache.area ? *cache.area : -1;
        const bool japanese = current != 0u || area == 0 || area == 2;
        return japanese ? settings::VoiceLanguage::Japanese
                        : settings::VoiceLanguage::English;
    }
    if (title != Title::LightningReturns || !cache.lrVoice.stateSlot) {
        return std::nullopt;
    }
    unsigned char* const state = *cache.lrVoice.stateSlot;
    if (!state) return std::nullopt;
    const std::uint32_t current =
        *reinterpret_cast<const std::uint32_t*>(state);
    if (current > 1u) return std::nullopt;
    return current == 0u ? settings::VoiceLanguage::Japanese
                         : settings::VoiceLanguage::English;
}

bool ApplyVoiceLanguage(Title title, settings::VoiceLanguage language) {
    if (title != Title::LightningReturns ||
        !settings::OverridesGameLanguage()) {
        return false;
    }
    const CachedQueryPointers& cache = QueryPointers(title);
    if (cache.title != title || !cache.lrVoice.stateSlot) return false;
    unsigned char* const state = *cache.lrVoice.stateSlot;
    if (!state) return false;
    const LrVoiceSetter setter =
        language == settings::VoiceLanguage::Japanese
            ? cache.lrVoice.japaneseSetter
            : cache.lrVoice.englishSetter;
    if (!setter || !cache.lrVoice.save || !cache.lrVoice.waitSave) {
        return false;
    }
    setter(1);
    cache.lrVoice.save(state);
    cache.lrVoice.waitSave(state);
    settings::SaveVoiceLanguage(language);
    return true;
}

void Report() {
    if (!g_installed.load(std::memory_order_acquire)) {
        LogWarning("Game language override unavailable: startup checkpoint hook failed");
        return;
    }
    if (!g_applied.load(std::memory_order_acquire)) {
        if (g_title == Title::LightningReturns) return;
        LogWarning("Game language override unavailable: startup checkpoint was missed");
        return;
    }
    if (g_title == Title::LightningReturns) {
        const int language =
            g_appliedLanguage.load(std::memory_order_acquire);
        LogDebug("Game language startup state: interface=%s voice=Game setting",
                 language >= 0 ? std::to_string(language).c_str() : "Steam");
        return;
    }
    LogDebug("Game language applied: language=%d area=%d voice=%s",
             g_appliedLanguage.load(std::memory_order_acquire),
             g_appliedArea.load(std::memory_order_acquire),
             g_appliedVoice.load(std::memory_order_acquire) != 0
                 ? "Japanese" : "English");
}

} // namespace novafix::game::language_override
