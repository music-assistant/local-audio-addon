#pragma once
#include "alsa_capabilities.h"
#include "device_store.h"

namespace manager {
using Names = std::vector<std::string>;
struct CustomSink {
    std::string name, description, master;
    Names master_channels, slaves;
    Properties master_sink_identifiers;
    std::vector<Properties> slave_identifiers;
    std::string duplicate_slave;
    int volume = 100;
    bool remix_explicit = false, remix = false;

    bool remap() const { return !master.empty(); }
    std::string module() const { return remap() ? "module-remap-sink" : "module-combine-sink"; }
    Names channels() const;
    Names dependencies() const;
    void validate();
    std::string arguments() const;
    bool owns(const Sink& sink, const AudioSnapshot& audio) const;
};

using Definitions = std::map<std::string, CustomSink>;
const std::map<std::string, Names>& stereo_pairs();
Names available_pairs(const Sink&, const Definitions&);
std::string remap_name(const CustomSink&, const Definitions&, const AudioSnapshot&);
Names load_order(const Definitions&);
const Sink* live_sink(const AudioSnapshot&, const std::string&);
Capabilities capabilities(const Sink&, const AudioSnapshot&, const Definitions&, bool mock);

class CustomSinks {
    std::filesystem::path path_;
    IAudioBackend& backend_;
    bool load(CustomSink&);
public:
    CustomSinks(const std::filesystem::path& dir, IAudioBackend& backend)
        : path_(dir / "custom-sinks.yaml"), backend_(backend) {}
    Definitions read(const AudioSnapshot&) const;
    void restore(AudioSnapshot&, LogStore&);
    unsigned apply(const AudioSnapshot&, const Definitions& before, Definitions after,
                   std::set<std::string> changed);
    bool volume(const AudioSnapshot&, Definitions&, const std::string&, int);
};
}
