#pragma once
#include "audio_backend.h"
#include <filesystem>

namespace manager {
std::string property(const Properties&, const std::string& name);
struct Identity {
    std::string key, base_key, legacy, bus_type;
    Properties identifiers;
};
Identity identify(const Properties&, const std::string& fallback);
Identity sink_id(const AudioSnapshot&, const Sink&);
std::map<uint32_t, std::string> card_labels(const std::vector<Card>& cards);

struct DeviceSettings {
    std::string alias, last_known_sink;
    bool hidden{};
    int max_volume = 100;
    struct {
        bool enabled{};
        std::string last_input_path;
    } hid_buttons{};
};
struct CardSettings {
    std::string card_name, profile_name, boot_muted = "unset";
    int max_volume = 100;
};
class DeviceStore {
    std::filesystem::path devices_, profiles_;
public:
    explicit DeviceStore(const std::filesystem::path& dir)
        : devices_(dir / "devices.yaml"), profiles_(dir / "card-profiles.yaml") {}
    DeviceSettings device(const Identity& id) const;
    CardSettings card(const Identity& id) const;
    void save_device(const Identity& id, const DeviceSettings& settings);
    void save_card(const Identity& id, const CardSettings& settings);
};
}
