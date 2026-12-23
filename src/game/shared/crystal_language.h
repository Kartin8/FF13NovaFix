#pragma once

#include "settings/game_settings.h"

#include <array>
#include <cstddef>
#include <optional>

namespace novafix::game {

struct CrystalLanguageInfo {
    settings::InterfaceLanguage language;
    int nativeId;
    unsigned codePage;
};

// Canonical Crystal Tools language mapping shared by FF13, FF13-2, and LR.
// Order matches settings::InterfaceLanguage (English at index 0).
inline constexpr std::array<CrystalLanguageInfo, 8> kCrystalLanguages{{
    {settings::InterfaceLanguage::English,            1,  1252u},
    {settings::InterfaceLanguage::Japanese,           0,  932u},
    {settings::InterfaceLanguage::German,             4,  1252u},
    {settings::InterfaceLanguage::French,             5,  1252u},
    {settings::InterfaceLanguage::Italian,            3,  1252u},
    {settings::InterfaceLanguage::Spanish,            6,  1252u},
    {settings::InterfaceLanguage::Korean,             8,  949u},
    {settings::InterfaceLanguage::TraditionalChinese, 10, 950u},
}};

inline constexpr std::optional<int> ToNativeLanguageId(
    settings::InterfaceLanguage language) {
    const auto index = static_cast<std::size_t>(language);
    if (index >= kCrystalLanguages.size()) return std::nullopt;
    return kCrystalLanguages[index].nativeId;
}

inline constexpr std::optional<settings::InterfaceLanguage> FromNativeLanguageId(
    int nativeId) {
    for (const auto& entry : kCrystalLanguages) {
        if (entry.nativeId == nativeId) return entry.language;
    }
    return std::nullopt;
}

inline constexpr unsigned CodePageForLanguage(
    settings::InterfaceLanguage language) {
    const auto index = static_cast<std::size_t>(language);
    return index < kCrystalLanguages.size()
        ? kCrystalLanguages[index].codePage : 1252u;
}

// Look up an entry in an 8-element table ordered by settings::InterfaceLanguage
// (English at index 0) using a Crystal Tools native language ID.
template <typename T>
inline constexpr const T& LookupByNativeLanguageId(
    const std::array<T, 8>& table, int nativeId) {
    const auto language = FromNativeLanguageId(nativeId)
        .value_or(settings::InterfaceLanguage::English);
    return table[static_cast<std::size_t>(language)];
}

template <typename T>
inline constexpr const T& LookupByNativeLanguageId(
    const T (&table)[8], int nativeId) {
    const auto language = FromNativeLanguageId(nativeId)
        .value_or(settings::InterfaceLanguage::English);
    return table[static_cast<std::size_t>(language)];
}

} // namespace novafix::game
