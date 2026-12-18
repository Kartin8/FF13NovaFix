#pragma once

namespace novafix::game::lr_loader_opt {

// Replaces 33-ms/100-ms polling sleeps in FileController and BgLoader with
// CV wakeups and 1-ms sleeps.
bool Initialize();

} // namespace novafix::game::lr_loader_opt
