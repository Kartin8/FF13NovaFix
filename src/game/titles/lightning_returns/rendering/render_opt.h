#pragma once

namespace novafix::game::lr_render_opt {

// Bypasses the unused AutoSeDebug shared-memory mutex logger and batches
// skinning palette and material shader constant uploads into contiguous runs.
bool Initialize();

} // namespace novafix::game::lr_render_opt
