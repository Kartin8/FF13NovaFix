#pragma once

namespace novafix::game::shutdown {

enum class RequestResult {
    Requested,
    Unsupported,
    NotReady,
    ContractMismatch,
};

bool Initialize();
RequestResult RequestApplicationShutdown();

} // namespace novafix::game::shutdown
