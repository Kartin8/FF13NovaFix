#pragma once

#include <d3d9.h>

namespace novafix::game::ff13_gpu_sync_opt {

bool Initialize();
void BeforeDeviceReset(IDirect3DDevice9* device);

} // namespace novafix::game::ff13_gpu_sync_opt
