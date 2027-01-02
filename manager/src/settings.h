#pragma once
#include "audio_api.h"
#include <boost/asio/awaitable.hpp>

namespace manager {
boost::asio::awaitable<AudioResponse> settings_request(std::filesystem::path config,
    std::string path, std::optional<nlohmann::json> update = {});
}
