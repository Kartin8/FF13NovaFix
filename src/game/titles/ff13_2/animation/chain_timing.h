#pragma once

namespace novafix::game::xiii2_chain_timing {

bool Initialize();

// Steps ChainInstance (hair/cloth/feathers) at native 30 Hz and interpolates
// parent-local bone transforms (SLERP rotation + LERP translation) every frame
// above 30 FPS.
void Pump();

} // namespace novafix::game::xiii2_chain_timing
