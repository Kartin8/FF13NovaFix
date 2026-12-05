#pragma once

#include <d3d9.h>

#include <cstdint>
#include <vector>

namespace novafix::game::lr_snapshot::capture {

struct CapturedImage {
    UINT width{};
    UINT height{};
    std::vector<std::uint8_t> pixels;

    bool Empty() const noexcept {
        return !width || !height || pixels.empty();
    }
};

bool CaptureNativePixels(void* listener, CapturedImage& out);
bool CaptureBackBufferPixels(IDirect3DDevice9* device, CapturedImage& out);
void SaveAsync(CapturedImage image, bool highResolution);

} // namespace novafix::game::lr_snapshot::capture
