#pragma once

namespace novafix::game::xiii2_loader_opt {

// Eliminates 33-ms/100-ms loader polling sleeps and bypasses D3DX validation
// overhead when IDirect3DDevice9 texture creation succeeds directly.
bool Initialize();

} // namespace novafix::game::xiii2_loader_opt
