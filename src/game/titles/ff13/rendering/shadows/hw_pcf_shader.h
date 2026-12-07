#pragma once

#include <windows.h>

namespace novafix::game::ff13_hw_shadow_pcf {

struct ShaderPatchStats {
    bool sawCtab{};
    bool sawShadowCtab{};
    bool expanded16Tap{};
};

UINT PatchShadowReceiverBytecode(const DWORD* src, UINT shadowWidth,
                                 UINT maxPs30Slots, DWORD* outBuf, UINT outCap,
                                 ShaderPatchStats& stats) noexcept;

} // namespace novafix::game::ff13_hw_shadow_pcf
