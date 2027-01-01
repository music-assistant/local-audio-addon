#pragma once
#include "device_store.h"
#include <nlohmann/json.hpp>

namespace manager {
struct AudioResponse {
    unsigned status;
    nlohmann::json body = nlohmann::json::object();
};
class AudioApi {
    DeviceStore store_;
    std::shared_ptr<LogStore> logs_;
    std::unique_ptr<IAudioBackend> backend_;
    std::function<void()> changed_;
    bool mock_;
    AudioResponse list(bool cards);
    AudioResponse update(bool cards, std::string_view key, std::string_view action,
                         const nlohmann::json& body);
public:
    AudioApi(std::filesystem::path dir, std::unique_ptr<IAudioBackend> backend,
             bool mock, std::function<void()> changed, std::shared_ptr<LogStore> logs);
    AudioResponse request(std::string_view method, std::string_view path, std::string_view body);
};
}
