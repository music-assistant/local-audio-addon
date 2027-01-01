#include "embedded_assets.h"

namespace manager {
#include "assets.inc"

const Asset& asset_for(std::string_view path) {
    const Asset* index = nullptr;
    for (const auto& asset : assets) {
        if (asset.path == path) return asset;
        if (asset.path == "/index.html") index = &asset;
    }
    return *index;
}
}
