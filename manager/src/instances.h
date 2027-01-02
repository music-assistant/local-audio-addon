#pragma once
#include "audio_api.h"
#include "config_paths.h"
#include <set>

namespace YAML { class Node; }

namespace manager {
using Formats = std::vector<std::string>;
Formats format_catalog(Capabilities caps, bool remap);
std::string pulse_format(std::string formats, const Formats* available = nullptr);

struct Instance {
    std::string id, name, identity_guid, device, format;
    std::string effective_format;
    uint16_t port{}, pairing_port{};
    bool source{}, legacy{}, enabled = true, auto_resume{}, paired{};
    bool waiting{}, resume_pending{};
    std::optional<uint32_t> source_index;
    std::optional<std::chrono::steady_clock::time_point> ready_at;
    std::string hook_start, hook_stop;
    std::optional<std::string> server;
    std::optional<int> buffer_ms;
    std::optional<std::string> channel_map;
    std::optional<double> signal_threshold;
};
using Instances = std::map<std::string, Instance>;

struct InstanceStore {
    explicit InstanceStore(ConfigPaths config) : paths(std::move(config)) {}
    ConfigPaths paths;
    uint16_t base_player_port = 8928, base_source_port = 8950;
    bool reset_sinks = true;
    std::optional<int> buffer_ms;
    std::optional<int> effective_buffer(const Instance&) const;
    Instances load();
    void save(const Instances& items, bool source) const;
    void promote();
    void reset(bool archive);
    void allocate(Instances& items) const;
    std::filesystem::path state(const Instance& item) const;
    std::filesystem::path socket(const Instance& item) const;
    std::filesystem::path conf(const Instance& item) const;
    void prepare(const Instance& item) const;
    ManagedProcessSpec render(const Instance& item, const std::string& sink) const;
private:
    void read_settings(const YAML::Node&);
    void read_basic();
    Instance basic_player() const;
    Properties basic_;
    std::optional<int> basic_buffer_ms_;
    std::string pairing_address_;
    uint16_t pairing_port_{};
};
std::string new_guid();
bool valid_id(std::string_view id);
}
