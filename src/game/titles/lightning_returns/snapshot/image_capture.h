#pragma once

#include <d3d9.h>

#include <stddef.h>

namespace novafix::game::lr_snapshot::capture {

struct CapturedImage {
    UINT width;
    UINT height;
    BYTE* pixels;
    size_t sizeBytes;
};

void FreeImage(CapturedImage& image);
bool CaptureBackBufferPixels(IDirect3DDevice9* device, CapturedImage& out);
void SaveAsync(CapturedImage& image);

} // namespace novafix::game::lr_snapshot::capture
