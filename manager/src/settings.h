#pragma once
#include "audio_api.h"
#include <boost/asio/awaitable.hpp>

namespace YAML { class Node; }

namespace manager {
std::optional<int> read_buffer_ms(const YAML::Node& config);
nlohmann::json mqtt_config(const std::filesystem::path& file);
boost::asio::awaitable<AudioResponse> settings_request(LogStore& logs, std::filesystem::path config,
    std::string path, std::optional<nlohmann::json> update = {});
}
