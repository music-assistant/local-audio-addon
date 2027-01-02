#pragma once
#include "device_store.h"
#include "alsa_capabilities.h"
#include <nlohmann/json.hpp>

namespace manager {
struct AudioResponse {
    unsigned status;
    nlohmann::json body = nlohmann::json::object();
    bool no_store{};
};
struct Inventory {
    AudioSnapshot audio;
    std::map<std::string, Capabilities> formats;
    std::map<std::string, Identity> hid;
};
class AudioApi {
    std::filesystem::path config_, default_pa_;
    DeviceStore store_;
    std::shared_ptr<LogStore> logs_;
    std::unique_ptr<IAudioBackend> backend_;
    std::function<void()> changed_;
    struct HidState {
        Properties identifiers;
        std::string error;
    };
    std::map<std::string, HidState> hid_inputs_;
    bool mock_;
    bool boot_mute_pending_ = true;
    bool apply_card_limit(const AudioSnapshot& audio, uint32_t card, int limit);
    AudioResponse list(bool cards);
    AudioResponse sinks(std::string_view method, std::string_view path, const nlohmann::json& body);
    AudioResponse play(const Sink&, const nlohmann::json&);
    AudioResponse update(bool cards, std::string_view key, std::string_view action,
                         const nlohmann::json& body);
public:
    AudioApi(std::filesystem::path config, std::unique_ptr<IAudioBackend> backend,
             bool mock, std::function<void()> changed, std::shared_ptr<LogStore> logs,
             std::filesystem::path default_pa = "/etc/pulse/default.pa");
    using Phase = std::function<void(std::string)>;
    void apply_saved_settings(Phase phase = {}, bool reset = false);
    Inventory inventory();
    void hid_connection(const Identity&, const std::string& path, int error = 0);
    AudioSnapshot snapshot() { return backend_->snapshot(); }
    AudioResponse request(std::string_view method, std::string_view path, std::string_view body);
};
}
