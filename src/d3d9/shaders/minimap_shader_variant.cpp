#include "d3d9/shaders/minimap_shader_variant.h"

#include "d3d9/shaders/bytecode/ff13_2_minimap_clip_coordinates.h"
#include "d3d9/shaders/shader_bytecode_identity.h"
#include "d3d9/shaders/shader_variant_table.h"

#include <cstdint>

namespace novafix::d3d9::minimap_shader_variant {
namespace {

constexpr std::uint64_t kNativeMapVertexHash = 0x3254E4161C0D6A13ull;
constexpr std::size_t kNativeMapVertexBytes = 356u;

ShaderVariantTable<IDirect3DVertexShader9> g_table;

} // namespace

bool MatchesNativeVertexShader(const DWORD* bytecode) {
    const auto identity = InspectVertexShaderBytecode(
        reinterpret_cast<const std::uint32_t*>(bytecode));
    return identity.bytes == kNativeMapVertexBytes &&
           identity.hash == kNativeMapVertexHash;
}

bool Available() {
    return g_table.Count() != 0u;
}

const DWORD* CorrectedBytecode() {
    return reinterpret_cast<const DWORD*>(g_ff13_2_minimap_clip_coordinates);
}

void Record(IDirect3DDevice9* device, IDirect3DVertexShader9* original,
            IDirect3DVertexShader9* corrected) {
    (void)g_table.Record(device, original, corrected,
                         [](const auto&, IDirect3DVertexShader9*,
                            IDirect3DVertexShader9*) {});
}

IDirect3DVertexShader9* Resolve(IDirect3DVertexShader9* original) {
    return g_table.Resolve(original);
}

void ReleaseForDevice(IDirect3DDevice9* device) {
    g_table.ReleaseForDevice(device, [](unsigned, IDirect3DVertexShader9*,
                                        IDirect3DVertexShader9*) {});
}

} // namespace novafix::d3d9::minimap_shader_variant
