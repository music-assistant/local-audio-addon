#pragma once
#include <cstdint>
#include <span>
#include <string_view>

namespace manager {
struct Asset {
    std::string_view path, type, etag;
    std::span<const uint8_t> bytes;
};
const Asset& asset_for(std::string_view path);
}
