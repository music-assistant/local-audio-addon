#include "custom_sinks.h"
#include "atomic_yaml.h"
#include "log_store.h"
#include <algorithm>
#include <pulse/channelmap.h>

namespace manager {
namespace {
constexpr std::string_view allowed = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-";

void check_name(const std::string& value) {
    if (value.empty() || value.size() > 100 || value.find_first_not_of(allowed) != value.npos)
        throw std::invalid_argument("Invalid sink name");
}

std::string join(const Names& names) {
    std::string result;
    for (const auto& name : names) {
        if (!result.empty()) result += ',';
        result += name;
    }
    return result;
}

bool supports(const Names& channels, const Names& required) {
    return std::ranges::all_of(required, [&](const auto& c) {
        return std::ranges::find(channels, c) != channels.end();
    });
}
}

Names CustomSink::channels() const {
    if (remap() && master_channels.size() == 1) return {"mono"};
    return {"front-left", "front-right"};
}

Names CustomSink::dependencies() const {
    return remap() ? Names{master} : slaves;
}

void CustomSink::validate() {
    check_name(name);
    if (description.empty()) description = name;
    if (description.size() > 200 || volume < 0 || volume > 100)
        throw std::invalid_argument("Invalid sink settings");
    for (char& c : description)
        if (static_cast<unsigned char>(c) < 32 || c == 127 || c == '\'' || c == '"' || c == '\\') c = ' ';
    for (const auto& dep : dependencies()) check_name(dep);
    if (remap()) {
        if (!slaves.empty() || master_channels.empty() || master_channels.size() > 2 ||
            (master_channels.size() == 2 && master_channels[0] == master_channels[1]))
            throw std::invalid_argument("Invalid channel mapping");
        for (const auto& channel : master_channels) {
            check_name(channel);
            if (pa_channel_position_from_string(channel.c_str()) == PA_CHANNEL_POSITION_INVALID)
                throw std::invalid_argument("Invalid channel");
        }
    } else if (!master_channels.empty() || slaves.size() < 2 ||
               std::set(slaves.begin(), slaves.end()).size() != slaves.size())
        throw std::invalid_argument("Invalid slaves");
}

std::string CustomSink::arguments() const {
    auto args = "sink_name=" + name + " sink_properties=\"device.description='" + description + "'\""
        + " channels=" + std::to_string(channels().size()) + " channel_map=" + join(channels());
    if (!remap()) return args + " slaves=" + join(slaves);
    return args + " master=" + master + " master_channel_map=" + join(master_channels)
        + " remix=" + (remix_explicit && remix ? "yes" : "no");
}

bool CustomSink::owns(const Sink& sink, const AudioSnapshot& audio) const {
    if (sink.name != name || sink.owner_module == UINT32_MAX) return false;
    if (sink.driver == module() + ".c") return true;
    if (sink.driver != "PipeWire" || sink.card != UINT32_MAX) return false;
    auto owner = audio.modules.find(sink.owner_module);
    return owner != audio.modules.end() && owner->second == module();
}

const Sink* live_sink(const AudioSnapshot& audio, const std::string& name) {
    auto it = std::ranges::find(audio.sinks, name, &Sink::name);
    return it == audio.sinks.end() ? nullptr : &*it;
}

const std::map<std::string, Names>& stereo_pairs() {
    static const std::map<std::string, Names> pairs{
        {"fl_fr", {"front-left", "front-right"}}, {"rl_rr", {"rear-left", "rear-right"}},
        {"sl_sr", {"side-left", "side-right"}}, {"fc_lfe", {"front-center", "lfe"}}};
    return pairs;
}

Names available_pairs(const Sink& sink, const Definitions& defs) {
    Names result;
    if (sink.card == UINT32_MAX || sink.channels.size() <= 2 || defs.contains(sink.name)) return result;
    for (const auto& [key, channels] : stereo_pairs()) {
        if (!supports(sink.channels, channels)) continue;
        if (std::ranges::none_of(defs, [&](const auto& item) {
            return item.second.master == sink.name && item.second.master_channels == channels;
        })) result.push_back(key);
    }
    return result;
}

std::string remap_name(const CustomSink& sink, const Definitions& defs, const AudioSnapshot& audio) {
    std::string suffix;
    for (const auto& channel : sink.master_channels) {
        suffix += '_';
        if (channel.find('-') == channel.npos) suffix += channel;
        else {
            suffix += channel.front();
            for (size_t i = 1; i < channel.size(); ++i)
                if (channel[i - 1] == '-') suffix += channel[i];
        }
    }
    for (unsigned i = 1;; ++i) {
        auto tail = suffix + (i == 1 ? "" : "_" + std::to_string(i));
        auto name = sink.master.substr(0, 100 - tail.size()) + tail;
        if (!defs.contains(name) && !live_sink(audio, name)) return name;
    }
}

Names load_order(const Definitions& defs) {
    Names result;
    std::set<std::string> visiting, done;
    auto visit = [&](auto& self, const std::string& name) -> void {
        if (!defs.contains(name) || done.contains(name)) return;
        if (!visiting.insert(name).second) throw std::invalid_argument("Sink cycle");
        for (const auto& dep : defs.at(name).dependencies()) self(self, dep);
        visiting.erase(name);
        done.insert(name);
        result.push_back(name);
    };
    for (const auto& [name, sink] : defs) visit(visit, name);
    return result;
}

Capabilities capabilities(const Sink& sink, const AudioSnapshot& audio, const Definitions& defs, bool mock) {
    const auto* current = &sink;
    std::set<std::string> visited;
    Capabilities fallback{{48000}, {16}, sink.channels.size(), true};
    while (defs.contains(current->name)) {
        auto& def = defs.at(current->name);
        if (!def.remap() || !visited.insert(current->name).second) return fallback;
        current = live_sink(audio, def.master);
        if (!current) return fallback;
    }
    if (current->driver == "module-combine-sink.c" || current->driver == "module-remap-sink.c"
        || (mock && current->card == UINT32_MAX && current != &sink))
        return fallback;
    auto caps = mock ? Capabilities{{44100, 48000, 88200, 96000, 176400, 192000},
                                     {16, 24, 32}, current->channels.size(), false} : probe(*current);
    if (current != &sink && caps.inferred) return fallback;
    caps.channels = sink.channels.size();
    return caps;
}

namespace {
void resolve(const AudioSnapshot& audio, std::string& name, Properties& identifiers) {
    if (identifiers.empty()) {
        if (auto sink = live_sink(audio, name)) identifiers = sink_id(audio, *sink).identifiers;
        return;
    }
    const Sink* match = nullptr;
    auto key = identify(identifiers, "").key;
    for (const auto& sink : audio.sinks) {
        auto id = sink_id(audio, sink);
        if (id.identifiers != identifiers &&
            (key == "sink_" || (id.key != key && id.base_key != key))) continue;
        if (sink.name == name) return;
        if (match) return; // Never guess between outputs of the same card.
        match = &sink;
    }
    if (match) name = match->name;
}

void resolve(const AudioSnapshot& audio, CustomSink& def) {
    if (def.remap()) resolve(audio, def.master, def.master_sink_identifiers);
    else {
        def.duplicate_slave.clear();
        def.slave_identifiers.resize(def.slaves.size());
        for (size_t i = 0; i < def.slaves.size(); ++i) {
            auto candidate = def.slaves[i];
            resolve(audio, candidate, def.slave_identifiers[i]);
            if (candidate != def.slaves[i] && std::ranges::find(def.slaves, candidate) != def.slaves.end())
                def.duplicate_slave = candidate;
            else def.slaves[i] = candidate;
        }
    }
    def.validate();
}

void save(const std::filesystem::path& path, const Definitions& defs) {
    YAML::Node root(YAML::NodeType::Map);
    for (const auto& [name, def] : defs) {
        auto node = root[name];
        node["description"] = def.description;
        node["volume"] = def.volume;
        if (def.remap()) {
            node["master_sink"] = def.master;
            node["master_sink_identifiers"] = def.master_sink_identifiers;
            node["master_channel_map"] = def.master_channels;
            node["remix_explicit"] = def.remix_explicit;
            node["remix"] = def.remix;
        } else {
            node["slaves"] = def.slaves;
            node["slave_identifiers"] = def.slave_identifiers;
        }
    }
    AtomicYaml::write(path, root);
}

std::string restore_problem(const CustomSink& def, const AudioSnapshot& audio) {
    if (!def.duplicate_slave.empty()) return "duplicate slave " + def.duplicate_slave;
    for (const auto& name : def.dependencies()) {
        auto sink = live_sink(audio, name);
        if (!sink) return (def.remap() ? "missing master " : "missing slave ") + name;
        if (!supports(sink->channels, def.master_channels)) return "missing channels on " + name;
    }
    return {};
}
}

Definitions CustomSinks::read(const AudioSnapshot& audio) const {
    Definitions defs;
    if (!std::filesystem::exists(path_)) return defs;
    auto root = YAML::LoadFile(path_.string());
    if (!root.IsMap()) throw std::runtime_error("Invalid custom sinks");
    for (const auto& item : root) {
        const auto node = item.second;
        CustomSink def;
        def.name = item.first.as<std::string>();
        def.description = node["description"].as<std::string>("");
        def.volume = node["volume"].as<int>(100);
        if (node["master_sink"]) {
            def.master = node["master_sink"].as<std::string>();
            def.master_channels = node["master_channel_map"].as<Names>();
            if (node["master_sink_identifiers"])
                def.master_sink_identifiers = node["master_sink_identifiers"].as<Properties>();
            def.remix_explicit = node["remix_explicit"].as<bool>(false);
            def.remix = node["remix"].as<bool>(false);
        } else {
            def.slaves = node["slaves"].as<Names>();
            if (node["slave_identifiers"])
                def.slave_identifiers = node["slave_identifiers"].as<std::vector<Properties>>();
        }
        resolve(audio, def);
        defs.emplace(def.name, def);
    }
    return defs;
}

bool CustomSinks::load(CustomSink& def) {
    auto index = backend_.load_module(def.module(), def.arguments());
    if (!index) return false;
    auto audio = backend_.snapshot();
    auto sink = live_sink(audio, def.name);
    if (sink && sink->owner_module == *index) {
        try {
            auto limit = DeviceStore(path_.parent_path()).device(sink_id(audio, *sink)).max_volume;
            def.volume = std::min(def.volume, limit);
            if (backend_.set_sink_volume(def.name, def.volume)) return true;
        } catch (...) {
            backend_.unload_module(*index);
            throw;
        }
    }
    backend_.unload_module(*index);
    return false;
}

void CustomSinks::restore(AudioSnapshot& audio, LogStore& logs) {
    auto defs = read(audio);
    for (const auto& name : load_order(defs)) {
        auto& def = defs.at(name);
        auto problem = restore_problem(def, audio);
        if (auto sink = live_sink(audio, name)) {
            if (!def.owns(*sink, audio)) problem = "name already in use";
        } else if (problem.empty()) {
            if (load(def)) audio = backend_.snapshot();
            else problem = "failed to load or configure " + def.module();
        }
        if (!problem.empty())
            logs.append({{}, "warn", "audio", "manager", "Cannot restore " + name + ": " + problem});
    }
}

bool CustomSinks::volume(const AudioSnapshot& audio, Definitions& defs, const std::string& name, int value) {
    auto sink = live_sink(audio, name);
    if (!sink || !defs.at(name).owns(*sink, audio)) return false;
    auto limit = DeviceStore(path_.parent_path()).device(sink_id(audio, *sink)).max_volume;
    value = std::min(value, limit);
    if (!backend_.set_sink_volume(name, value)) return false;
    defs.at(name).volume = value;
    try {
        save(path_, defs);
    } catch (...) {
        backend_.set_sink_volume(name, std::min(sink->volume, unsigned(limit)));
        throw;
    }
    return true;
}

unsigned CustomSinks::apply(const AudioSnapshot& audio, const Definitions& before, Definitions after,
                            std::set<std::string> changed) {
    for (auto& [name, def] : after) resolve(audio, def);
    auto order = load_order(after);
    auto previous = load_order(before);
    // Reload downstream modules too: Pulse may remove them when their master disappears.
    for (const auto& name : order) {
        auto& def = after.at(name);
        for (const auto& dep : def.dependencies())
            if (changed.contains(dep)) changed.insert(name);
        if (!changed.contains(name)) continue;
        if (!def.duplicate_slave.empty()) return 409;
        for (const auto& dep : def.dependencies()) {
            if (after.contains(dep)) {
                if (!supports(after.at(dep).channels(), def.master_channels)) return 400;
                if (!changed.contains(dep) && !live_sink(audio, dep)) return 503;
            } else {
                if (before.contains(dep)) return 409;
                auto master = live_sink(audio, dep);
                if (!master || !supports(master->channels, def.master_channels)) return 400;
            }
        }
    }
    for (const auto& name : changed) {
        auto sink = live_sink(audio, name);
        if (sink && (!before.contains(name) || !before.at(name).owns(*sink, audio))) return 409;
    }
    Names removed, added;
    auto rollback = [&] {
        for (auto it = added.rbegin(); it != added.rend(); ++it) {
            auto current = backend_.snapshot();
            if (auto sink = live_sink(current, *it); sink && after.at(*it).owns(*sink, current))
                backend_.unload_module(sink->owner_module);
        }
        for (auto it = removed.rbegin(); it != removed.rend(); ++it) {
            auto old = before.at(*it);
            load(old);
        }
        return 503u;
    };
    for (auto it = previous.rbegin(); it != previous.rend(); ++it) {
        auto sink = live_sink(audio, *it);
        if (!changed.contains(*it) || !sink) continue;
        if (!backend_.unload_module(sink->owner_module)) return rollback();
        removed.push_back(*it);
    }
    try {
        for (const auto& name : order) {
            if (!changed.contains(name)) continue;
            if (!load(after.at(name))) return rollback();
            added.push_back(name);
        }
        save(path_, after);
    } catch (...) {
        rollback();
        throw;
    }
    return 200;
}
}
