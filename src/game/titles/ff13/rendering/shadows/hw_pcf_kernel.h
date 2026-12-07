#pragma once

#include <windows.h>

namespace novafix::game::ff13_hw_shadow_pcf {

struct Float2 {
    float x;
    float y;
};

inline constexpr Float2 kUnitD0 = { +0.2617063f, +0.2008143f };
inline constexpr Float2 kUnitD1 = { -0.2008143f, +0.2617063f };

float KernelRadiusTexels(UINT width) noexcept;
void InstallApplyParamHookOnce() noexcept;

} // namespace novafix::game::ff13_hw_shadow_pcf
