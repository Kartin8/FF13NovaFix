#pragma once

#include <string>
#include <vector>

namespace novafix::compat::compatibility {

enum class ForeignProduct {
    None,
    FF13FixFamily,
};

struct Detection {
    ForeignProduct product{ForeignProduct::None};
    std::wstring path;
};

struct Report {
    std::vector<Detection> blocked;
    std::vector<Detection> active;
};

bool ShouldBlockBackend(const std::wstring& path);
bool ShouldBlockExtraLibrary(const std::wstring& path);
bool AllowsNovaFixChanges();
Report CurrentReport();

} // namespace novafix::compat::compatibility
