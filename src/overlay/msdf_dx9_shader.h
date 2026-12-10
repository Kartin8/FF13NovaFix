#pragma once

#include <windows.h>
#include <d3d9.h>

namespace novafix::overlay::msdf_dx9 {

bool Bind(IDirect3DDevice9* device, const D3DMATRIX& projection,
          float pxRange, float atlasWidth, float atlasHeight);
void Invalidate();

} // namespace novafix::overlay::msdf_dx9
