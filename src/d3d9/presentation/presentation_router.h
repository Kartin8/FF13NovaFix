#pragma once

#include "d3d9/device/mip_lod_bias_controller.h"
#include "diagnostics/hook_profiler.h"
#include "game/shared/timing/cutscene_terminal_frame.h"

#include <windows.h>

struct IDirect3DDevice9;

namespace novafix::d3d9::presentation {

enum class Path { Device, SwapChain };

bool Begin(IDirect3DDevice9* device, HWND window, Path path);
void End(HRESULT result);
void ResetPath();

template <typename OriginalFn>
HRESULT RunPresent(IDirect3DDevice9* device, HWND window, Path path,
                   hook_profiler::DynamicPoint totalPoint,
                   hook_profiler::DynamicPoint originalPoint,
                   OriginalFn&& callOriginal) {
    hook_profiler::Scope totalTiming(totalPoint);
    const bool owner = Begin(device, window, path);
    if (owner) mip_lod_bias::ApplyPendingState(device);
    const bool held = owner &&
        game::cutscene_terminal_frame::ShouldSuppressPresent();
    HRESULT result = S_OK;
    if (!held) {
        hook_profiler::Scope originalTiming(originalPoint);
        result = callOriginal();
    }
    if (owner) End(result);
    return result;
}

} // namespace novafix::d3d9::presentation
