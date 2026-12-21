#pragma once

namespace novafix::game::ff13_prompt_mode {

bool Initialize();

// saves the controller atlas before D3D9 Reset so we can restore it after
void BeforeDeviceReset();

} // namespace novafix::game::ff13_prompt_mode
