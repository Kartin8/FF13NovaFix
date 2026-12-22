#pragma once

#include "settings/graphics_settings.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

#if defined(_MSC_VER)
#include <intrin.h>
#define NOVAFIX_RETURN_ADDRESS() _ReturnAddress()
#else
#define NOVAFIX_RETURN_ADDRESS() __builtin_return_address(0)
#endif

namespace novafix::game::camera_fov {

inline constexpr float kPi = 3.14159265358979323846f;
inline constexpr float kDegToHalfRad = kPi / 360.0f;
inline constexpr float kMinHalfFovRad = 15.0f * kDegToHalfRad;
inline constexpr float kMaxHalfFovRad = 115.0f * kDegToHalfRad;

inline bool MatchesReturnRva(const void* returnAddress,
                             std::uintptr_t moduleBase,
                             std::span<const std::uint32_t> allowedRvas) {
    if (!returnAddress || moduleBase == 0u) return false;
    const auto addr = reinterpret_cast<std::uintptr_t>(returnAddress);
    if (addr < moduleBase) return false;
    const std::uintptr_t rva = addr - moduleBase;
    for (const std::uint32_t expected : allowedRvas) {
        if (rva == expected) return true;
    }
    return false;
}

inline float ApplyHalfFovRadians(float halfFovRad) {
    const float offsetDeg = settings::FieldOfViewOffset();
    if (offsetDeg == 0.0f || !std::isfinite(halfFovRad)) return halfFovRad;
    return std::clamp(
        halfFovRad + offsetDeg * kDegToHalfRad,
        kMinHalfFovRad, kMaxHalfFovRad);
}

} // namespace novafix::game::camera_fov
