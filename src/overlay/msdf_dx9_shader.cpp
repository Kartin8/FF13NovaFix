#include "overlay/msdf_dx9_shader.h"

namespace novafix::overlay::msdf_dx9 {
namespace {

alignas(DWORD) constexpr BYTE kVsBytecode[] = {
      0,   3, 254, 255, 254, 255,  31,   0,  67,  84,  65,  66,
     28,   0,   0,   0,  79,   0,   0,   0,   0,   3, 254, 255,
      1,   0,   0,   0,  28,   0,   0,   0,   0,   1,   0,   0,
     72,   0,   0,   0,  48,   0,   0,   0,   2,   0,   0,   0,
      4,   0,   2,   0,  56,   0,   0,   0,   0,   0,   0,   0,
     99,  95, 112, 114, 111, 106,   0, 171,   3,   0,   3,   0,
      4,   0,   4,   0,   1,   0,   0,   0,   0,   0,   0,   0,
    118, 115,  95,  51,  95,  48,   0,  77, 105,  99, 114, 111,
    115, 111, 102, 116,  32,  40,  82,  41,  32,  72,  76,  83,
     76,  32,  83, 104,  97, 100, 101, 114,  32,  67, 111, 109,
    112, 105, 108, 101, 114,  32,  49,  48,  46,  49,   0, 171,
     81,   0,   0,   5,   4,   0,  15, 160,   0,   0, 128,  63,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
     31,   0,   0,   2,   0,   0,   0, 128,   0,   0,  15, 144,
     31,   0,   0,   2,  10,   0,   0, 128,   1,   0,  15, 144,
     31,   0,   0,   2,   5,   0,   0, 128,   2,   0,  15, 144,
     31,   0,   0,   2,   0,   0,   0, 128,   0,   0,  15, 224,
     31,   0,   0,   2,  10,   0,   0, 128,   1,   0,  15, 224,
     31,   0,   0,   2,   5,   0,   0, 128,   2,   0,   3, 224,
      4,   0,   0,   4,   0,   0,   7, 128,   0,   0, 196, 144,
      4,   0, 208, 160,   4,   0, 197, 160,   8,   0,   0,   3,
      0,   0,   1, 224,   0,   0, 228, 128,   0,   0, 244, 160,
      8,   0,   0,   3,   0,   0,   2, 224,   0,   0, 228, 128,
      1,   0, 244, 160,   8,   0,   0,   3,   0,   0,   4, 224,
      0,   0, 228, 128,   2,   0, 244, 160,   8,   0,   0,   3,
      0,   0,   8, 224,   0,   0, 228, 128,   3,   0, 244, 160,
      1,   0,   0,   2,   1,   0,  15, 224,   1,   0, 228, 144,
      1,   0,   0,   2,   2,   0,   3, 224,   2,   0, 228, 144,
    255, 255,   0,   0,
};

alignas(DWORD) constexpr BYTE kPsBytecode[] = {
      0,   3, 255, 255, 254, 255,  44,   0,  67,  84,  65,  66,
     28,   0,   0,   0, 131,   0,   0,   0,   0,   3, 255, 255,
      2,   0,   0,   0,  28,   0,   0,   0,   0,   1,   0,   0,
    124,   0,   0,   0,  68,   0,   0,   0,   2,   0,   0,   0,
      1,   0,   2,   0,  84,   0,   0,   0,   0,   0,   0,   0,
    100,   0,   0,   0,   3,   0,   0,   0,   1,   0,   2,   0,
    108,   0,   0,   0,   0,   0,   0,   0,  99,  95, 109, 115,
    100, 102,  80,  97, 114,  97, 109, 115,   0, 171, 171, 171,
      1,   0,   3,   0,   1,   0,   4,   0,   1,   0,   0,   0,
      0,   0,   0,   0, 115,  95,  97, 116, 108,  97, 115,   0,
      4,   0,  12,   0,   1,   0,   1,   0,   1,   0,   0,   0,
      0,   0,   0,   0, 112, 115,  95,  51,  95,  48,   0,  77,
    105,  99, 114, 111, 115, 111, 102, 116,  32,  40,  82,  41,
     32,  72,  76,  83,  76,  32,  83, 104,  97, 100, 101, 114,
     32,  67, 111, 109, 112, 105, 108, 101, 114,  32,  49,  48,
     46,  49,   0, 171,  81,   0,   0,   5,   1,   0,  15, 160,
    189,  55, 134,  53,   0,   0,   0,   0,   0,   0,   0,  63,
      0,   0, 128,  63,  31,   0,   0,   2,  10,   0,   0, 128,
      0,   0,  15, 144,  31,   0,   0,   2,   5,   0,   0, 128,
      1,   0,   3, 144,  31,   0,   0,   2,   0,   0,   0, 144,
      0,   8,  15, 160,  91,   0,   0,   2,   0,   0,   3, 128,
      1,   0, 228, 144,  92,   0,   0,   2,   0,   0,  12, 128,
      1,   0,  68, 144,   2,   0,   0,   3,   0,   0,   3, 128,
      0,   0, 238, 139,   0,   0, 228, 139,  11,   0,   0,   3,
      1,   0,   3, 128,   0,   0, 228, 128,   1,   0,   0, 160,
      6,   0,   0,   2,   0,   0,   1, 128,   1,   0,   0, 128,
      6,   0,   0,   2,   0,   0,   2, 128,   1,   0,  85, 128,
      1,   0,   0,   2,   1,   0,   2, 128,   1,   0,  85, 160,
     90,   0,   0,   4,   0,   0,   1, 128,   0,   0, 228, 160,
      0,   0, 228, 128,   1,   0,  85, 128,   5,   0,   0,   3,
      0,   0,   1, 128,   0,   0,   0, 128,   1,   0, 170, 160,
     11,   0,   0,   3,   1,   0,   1, 128,   0,   0,   0, 128,
      1,   0, 255, 160,  66,   0,   0,   3,   0,   0,  15, 128,
      1,   0, 228, 144,   0,   8, 228, 160,   2,   0,   0,   3,
      1,   0,   2, 128,   0,   0,  85, 129,   0,   0,   0, 128,
     88,   0,   0,   4,   0,   0,   3, 128,   1,   0,  85, 128,
      0,   0, 225, 128,   0,   0, 228, 128,  10,   0,   0,   3,
      1,   0,   2, 128,   0,   0, 170, 128,   0,   0,  85, 128,
     11,   0,   0,   3,   2,   0,   1, 128,   0,   0,   0, 128,
      1,   0,  85, 128,   2,   0,   0,   3,   0,   0,   1, 128,
      2,   0,   0, 128,   0,   0, 170, 161,   4,   0,   0,   4,
      0,   0,  17, 128,   0,   0,   0, 128,   1,   0,   0, 128,
      1,   0, 170, 160,   5,   0,   0,   3,   0,   0,   1, 128,
      0,   0,   0, 128,   0,   0, 255, 144,   5,   0,   0,   3,
      0,   8,   8, 128,   0,   0, 255, 128,   0,   0,   0, 128,
      1,   0,   0,   2,   0,   8,   7, 128,   0,   0, 228, 144,
    255, 255,   0,   0,
};

struct State {
    IDirect3DDevice9* device = nullptr;
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    IDirect3DVertexDeclaration9* vdecl = nullptr;
};

State g_state;

bool EnsureCreated(IDirect3DDevice9* device) {
    if (!device) return false;
    if (g_state.device == device && g_state.vs && g_state.ps && g_state.vdecl) {
        return true;
    }
    Invalidate();

    static constexpr D3DVERTEXELEMENT9 kElements[] = {
        {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
        {0, 12, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
        {0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
        D3DDECL_END(),
    };

    if (FAILED(device->CreateVertexDeclaration(kElements, &g_state.vdecl)) ||
        FAILED(device->CreateVertexShader(
            reinterpret_cast<const DWORD*>(kVsBytecode), &g_state.vs)) ||
        FAILED(device->CreatePixelShader(
            reinterpret_cast<const DWORD*>(kPsBytecode), &g_state.ps))) {
        Invalidate();
        return false;
    }

    g_state.device = device;
    return true;
}

} // namespace

bool Bind(IDirect3DDevice9* device, const D3DMATRIX& projection,
          float pxRange, float atlasWidth, float atlasHeight) {
    if (!EnsureCreated(device) || atlasWidth <= 0.0f || atlasHeight <= 0.0f) {
        return false;
    }

    const float projT[16] = {
        projection._11, projection._21, projection._31, projection._41,
        projection._12, projection._22, projection._32, projection._42,
        projection._13, projection._23, projection._33, projection._43,
        projection._14, projection._24, projection._34, projection._44,
    };
    const float msdfParams[4] = {
        pxRange / atlasWidth,
        pxRange / atlasHeight,
        0.465f,
        0.0f,
    };

    device->SetVertexDeclaration(g_state.vdecl);
    device->SetVertexShader(g_state.vs);
    device->SetVertexShaderConstantF(0, projT, 4);
    device->SetPixelShader(g_state.ps);
    device->SetPixelShaderConstantF(0, msdfParams, 1);
    return true;
}

void Invalidate() {
    if (g_state.vdecl) {
        g_state.vdecl->Release();
        g_state.vdecl = nullptr;
    }
    if (g_state.vs) {
        g_state.vs->Release();
        g_state.vs = nullptr;
    }
    if (g_state.ps) {
        g_state.ps->Release();
        g_state.ps = nullptr;
    }
    g_state.device = nullptr;
}

} // namespace novafix::overlay::msdf_dx9
