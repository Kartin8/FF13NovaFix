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
const char* RequestResultName(RequestResult result);

} // namespace novafix::game::shutdown
