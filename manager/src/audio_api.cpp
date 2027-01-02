#include "audio_api.h"
#include "alsa_capabilities.h"
#include "atomic_yaml.h"
#include "default_pa_parser.h"
#include "log_store.h"
#include <algorithm>
#include <system_error>

namespace manager {
using nlohmann::json;

AudioApi::AudioApi(std::filesystem::path config, std::unique_ptr<IAudioBackend> backend,
                   bool mock, std::function<void()> changed, std::shared_ptr<LogStore> logs,
                   std::filesystem::path default_pa)
    : config_(std::move(config)), default_pa_(std::move(default_pa)), store_(config_.parent_path()),
      logs_(std::move(logs)), backend_(std::move(backend)),
      changed_(std::move(changed)), mock_(mock) {}

AudioResponse AudioApi::list(bool cards) {
    auto audio = backend_->snapshot();
    if (!audio.available) return {503};
    auto result = json::array();
    if (cards) {
        auto labels = card_labels(audio.cards);
        for (const auto& card : audio.cards) {
            auto id = identify(card.properties, card.name);
            auto settings = store_.card(id);
            auto profiles = json::array();
            for (const auto& p : card.profiles)
                profiles.push_back({{"name", p.name}, {"description", p.description},
                                    {"available", p.available}});
            bool muted = false;
            for (const auto& sink : audio.sinks)
                if (sink.card == card.index && sink.muted) muted = true;
            result.push_back({{"key", id.key}, {"card_name", card.name}, {"index", card.index},
                {"display_name", labels.at(card.index)}, {"bus_type", id.bus_type},
                {"identifiers", id.identifiers}, {"profiles", profiles}, {"ports", card.ports},
                {"active_profile", card.active_profile}, {"off", card.active_profile == "off"},
                {"boot_muted", settings.boot_muted}, {"muted", muted},
                {"max_volume", settings.max_volume}});
        }
        return {200, result};
    }
    auto defs = CustomSinks(config_.parent_path(), *backend_).read(audio);
    for (const auto& sink : audio.sinks) {
        auto id = sink_id(audio, sink);
        auto settings = store_.device(id);
        auto caps = capabilities(sink, audio, defs, mock_);
        result.push_back({{"key", id.key}, {"alias", settings.alias}, {"hidden", settings.hidden},
            {"max_volume", settings.max_volume}, {"bus_type", id.bus_type},
            {"identifiers", id.identifiers}, {"description", sink.description},
            {"capabilities", {{"rates", caps.rates}, {"bit_depths", caps.bit_depths},
                              {"channels", caps.channels}, {"inferred", caps.inferred}}},
            {"sink", {{"name", sink.name}, {"state", sink.state}, {"muted", sink.muted},
                      {"volume", sink.volume}, {"channel_map", sink.channels}, {"rate", sink.rate},
                      {"format", sink.format}, {"active_port", sink.active_port}}}});
    }
    return {200, result};
}

static int integer(const json& value, int low, int high) {
    if (!value.is_number_integer() || value.get<double>() < low || value.get<double>() > high)
        throw std::invalid_argument("Out of range");
    return value.get<int>();
}

static bool fields(const json& body, std::initializer_list<std::string_view> allowed) {
    for (auto it = body.begin(); it != body.end(); ++it)
        if (std::ranges::find(allowed, it.key()) == allowed.end()) return false;
    return true;
}

static bool apply_limit(IAudioBackend& backend, const Sink& sink, int card_limit, int output_limit) {
    unsigned limit = std::min(card_limit, output_limit);
    return sink.volume <= limit || backend.limit_sink_volume(sink.name, limit);
}

static CardSettings card_settings(const DeviceStore& store, const AudioSnapshot& audio, const Sink& sink) {
    auto card = std::ranges::find(audio.cards, sink.card, &Card::index);
    if (card == audio.cards.end()) return {};
    return store.card(identify(card->properties, card->name));
}

Inventory AudioApi::inventory() {
    Inventory result;
    result.audio = backend_->snapshot();
    if (!result.audio.available) return result;
    auto defs = CustomSinks(config_.parent_path(), *backend_).read(result.audio);
    for (auto& sink : result.audio.sinks) {
        result.formats.emplace(sink.name, capabilities(sink, result.audio, defs, mock_));
        auto id = sink_id(result.audio, sink);
        if (id.bus_type == "usb" && store_.device(id).hid_buttons.enabled)
            result.hid.emplace(id.key, id);
    }
    return result;
}

void AudioApi::hid_connection(const Identity& id, const std::string& path, int error) {
    if (path.empty()) {
        if (!hid_inputs_.erase(id.key)) return;
    } else {
        auto settings = store_.device(id);
        if (!settings.hid_buttons.enabled) return;
        std::string message;
        if (error) {
            message = "Cannot open HID input " + path + ": " + std::generic_category().message(error) +
                      " (errno " + std::to_string(error) + ")";
            logs_->append({{}, "error", "audio", "manager", message});
        } else if (settings.hid_buttons.last_input_path != path) {
            settings.hid_buttons.last_input_path = path;
            store_.save_device(id, settings);
        }
        hid_inputs_[id.key] = {id.identifiers, message};
    }
    changed_();
}

void AudioApi::apply_saved_settings(Phase phase, bool reset) try {
    if (!AtomicYaml::advanced(config_)) {
        boot_mute_pending_ = false;
        return;
    }
    if (phase) {
        boot_mute_pending_ = true;
        phase("profiles");
    }
    auto audio = backend_->snapshot();
    if (!audio.available) return;
    const bool startup = boot_mute_pending_;
    boot_mute_pending_ = false;
    if (startup) {
        for (auto& card : audio.cards) {
            auto profile = store_.card(identify(card.properties, card.name)).profile_name;
            if (!profile.empty() && profile != card.active_profile &&
                !backend_->set_card_profile(card.name, profile))
                logs_->append({{}, "warn", "audio", "manager", "Could not restore profile"});
        }
        audio = backend_->snapshot();
    }
    if (phase) phase("sinks");
    try {
        CustomSinks(config_.parent_path(), *backend_).restore(audio, *logs_);
    } catch (const std::exception& error) {
        logs_->append({{}, "error", "audio", "manager", error.what()});
    }
    if (phase) phase("sinkreset");
    if (reset && !apply_sink_reset(*backend_))
        logs_->append({{}, "warn", "audio", "manager", "Sink reset incomplete"});
    if (phase) phase("devices");
    for (const auto& sink : audio.sinks) {
        auto card = card_settings(store_, audio, sink);
        auto output = store_.device(sink_id(audio, sink));
        if (!apply_limit(*backend_, sink, card.max_volume, output.max_volume))
            logs_->append({{}, "warn", "audio", "manager", "Could not apply volume limit"});
        if (!startup || (card.boot_muted != "muted" && card.boot_muted != "unmuted")) continue;
        bool muted = card.boot_muted == "muted";
        if (sink.muted != muted && !backend_->set_sink_mute(sink.name, muted))
            logs_->append({{}, "warn", "audio", "manager", "Could not apply startup mute"});
    }
} catch (const std::exception& error) {
    logs_->append({{}, "error", "audio", "manager", error.what()});
}

bool AudioApi::apply_card_limit(const AudioSnapshot& audio, uint32_t card, int limit) {
    bool ok = true;
    for (const auto& sink : audio.sinks) {
        if (sink.card != card) continue;
        auto output = store_.device(sink_id(audio, sink));
        if (!apply_limit(*backend_, sink, limit, output.max_volume)) ok = false;
    }
    return ok;
}

AudioResponse AudioApi::play(const Sink& sink, const json& body) {
    if (!fields(body, {"channel", "frequency_hz", "duration_ms", "amplitude"})) return {400};
    Tone tone;
    tone.channel = body.value("channel", tone.channel);
    if (body.contains("frequency_hz")) tone.frequency_hz = integer(body.at("frequency_hz"), 20, 20000);
    if (body.contains("duration_ms")) tone.duration_ms = integer(body.at("duration_ms"), 20, 5000);
    if (body.contains("amplitude") && !body.at("amplitude").is_number()) return {400};
    tone.amplitude = body.value("amplitude", tone.amplitude);
    if (tone.amplitude < 0 || tone.amplitude > 1 ||
        std::ranges::find(sink.channels, tone.channel) == sink.channels.end()) return {400};
    auto result = backend_->play_test_tone(sink, tone);
    if (result == ToneResult::Busy) return {409};
    if (result == ToneResult::Unavailable) {
        logs_->append({{}, "error", "audio", "manager", "Failed to start PulseAudio test tone"});
        return {503};
    }
    return {200};
}

AudioResponse AudioApi::update(bool cards, std::string_view key, std::string_view action,
                               const json& body) {
    auto audio = backend_->snapshot();
    if (!audio.available) {
        if (action == "test-tone")
            logs_->append({{}, "error", "audio", "manager", "Test tone unavailable: no audio snapshot"});
        return {503};
    }
    const bool saving_limit = body.contains("max_volume");
    const bool enforce = (saving_limit || action == "profile") && AtomicYaml::advanced(config_);
    if (!cards) {
        auto sink = std::ranges::find_if(audio.sinks, [&](const Sink& s) {
            return sink_id(audio, s).key == key;
        });
        if (sink == audio.sinks.end()) return {404};
        if (action == "test-tone") return play(*sink, body);
        auto id = sink_id(audio, *sink);
        auto settings = store_.device(id);
        if (action == "hid-status" || action == "hid-buttons") {
            if (id.bus_type != "usb") return {400};
            auto& hid = settings.hid_buttons;
            if (action == "hid-buttons") {
                if (body.size() != 1 || !body.at("enabled").is_boolean()) return {400};
                hid.enabled = body.at("enabled");
                settings.last_known_sink = sink->name;
                store_.save_device(id, settings);
                changed_();
            }
            auto input = hid_inputs_.find(id.key);
            bool current = hid.enabled && input != hid_inputs_.end() &&
                           input->second.identifiers == id.identifiers;
            auto error = current ? input->second.error : "";
            return {200, {{"enabled", hid.enabled}, {"connected", current && error.empty()}, {"error", error},
                          {"last_input_path", hid.last_input_path}}};
        }
        if (body.empty() || !fields(body, {"alias", "hidden", "max_volume"})) return {400};
        settings.alias = body.value("alias", settings.alias);
        if (settings.alias.size() > 128 || settings.alias.find('\0') != std::string::npos) return {400};
        settings.hidden = body.value("hidden", settings.hidden);
        if (saving_limit) {
            settings.max_volume = integer(body.at("max_volume"), 0, 100);
            if (enforce &&
                !apply_limit(*backend_, *sink, card_settings(store_, audio, *sink).max_volume,
                             settings.max_volume)) return {503};
        }
        settings.last_known_sink = sink->name;
        store_.save_device(id, settings);
    } else {
        auto card = std::ranges::find_if(audio.cards, [&](const Card& c) {
            return identify(c.properties, c.name).key == key;
        });
        if (card == audio.cards.end()) return {404};
        if (body.size() != 1) return {400};
        auto id = identify(card->properties, card->name);
        if (action == "mute") {
            bool muted = body.at("muted").get<bool>();
            for (const auto& sink : audio.sinks)
                if (sink.card == card->index && !backend_->set_sink_mute(sink.name, muted)) return {503};
        } else {
            auto settings = store_.card(id);
            settings.card_name = card->name;
            if (action == "profile") {
                auto profile = body.at("profile_name").get<std::string>();
                auto p = std::ranges::find(card->profiles, profile, &Profile::name);
                if (p == card->profiles.end() || !p->available) return {400};
                if (!backend_->set_card_profile(card->name, profile)) return {503};
                auto updated = backend_->snapshot();
                if (!updated.available) return {503};
                if (enforce && !apply_card_limit(updated, card->index, settings.max_volume)) return {503};
                settings.profile_name = profile;
            } else if (action == "max-volume") {
                settings.max_volume = integer(body.at("max_volume"), 0, 100);
                if (enforce && !apply_card_limit(audio, card->index, settings.max_volume)) return {503};
            } else {
                auto boot = body.at("boot_muted").get<std::string>();
                if (boot != "unset" && boot != "muted" && boot != "unmuted") return {400};
                settings.boot_muted = boot;
                if (settings.profile_name.empty()) settings.profile_name = card->active_profile;
            }
            store_.save_card(id, settings);
        }
    }
    changed_();
    if (saving_limit) return {200, {{"enforced", enforce}}};
    return {200};
}

static json describe(const CustomSink& def) {
    json result{{"name", def.name}, {"description", def.description}, {"volume", def.volume},
                {"type", def.remap() ? "remap" : "combine"}, {"channel_map", def.channels()}};
    if (def.remap()) {
        result["master_sink"] = def.master;
        result["master_channel_map"] = def.master_channels;
        result["remix"] = def.remix_explicit && def.remix;
    } else result["slaves"] = def.slaves;
    return result;
}

AudioResponse AudioApi::sinks(std::string_view method, std::string_view path, const json& body) {
    CustomSinks store(config_.parent_path(), *backend_);
    std::optional<DefaultPa> legacy;
    if ((method == "GET" && path == "/import/scan") || (method == "POST" && path == "/import")) {
        if (method == "POST" && !AtomicYaml::advanced(config_)) return {409};
        try {
            legacy.emplace(default_pa_);
        } catch (const DefaultPaReadError& error) {
            if (error.code() == std::errc::no_such_file_or_directory)
                return {404, {{"error", "default.pa not found; check the configured path or mount"}}};
            return {503, {{"error", "Cannot read default.pa: " + error.code().message()}}};
        }
    }
    auto audio = backend_->snapshot();
    if (!audio.available) return {503};
    auto before = store.read(audio);
    if (method == "GET") {
        auto items = json::array();
        if (path == "/import/scan") {
            for (const auto& [name, def] : legacy->sinks) {
                auto item = describe(def);
                item["already_present"] = before.contains(name);
                item["importable"] = !legacy->unsupported.contains(name);
                if (legacy->unsupported.contains(name)) item["unsupported_option"] = legacy->unsupported.at(name);
                items.push_back(item);
            }
            return {200, {{"sinks", items}}};
        }
        if (!path.empty()) return {405};
        for (const auto& [name, def] : before) {
            auto item = describe(def);
            auto sink = live_sink(audio, name);
            bool loaded = sink && def.owns(*sink, audio) && def.duplicate_slave.empty();
            item["loaded"] = loaded;
            item["module_index"] = loaded ? json(sink->owner_module) : json(nullptr);
            item["live_volume"] = loaded ? json(sink->volume) : json(nullptr);
            items.push_back(item);
        }
        auto pairs = json::object();
        for (const auto& sink : audio.sinks)
            if (sink.card != UINT32_MAX && sink.channels.size() > 2)
                pairs[sink.name] = available_pairs(sink, before);
        return {200, {{"sinks", items}, {"available_pairs", pairs}}};
    }
    if (path.empty() || path == "/import/scan") return {405};
    if (!AtomicYaml::advanced(config_)) return {409};
    auto after = before;
    std::set<std::string> changed;
    if (method == "POST" && (path == "/remap" || path == "/combine")) {
        CustomSink def;
        if (path == "/remap") {
            if (!fields(body, {"name", "description", "volume", "master_sink", "master_channel_map"}))
                return {400};
            def.master = body.at("master_sink").get<std::string>();
            def.master_channels = body.at("master_channel_map").get<Names>();
            if (def.master.empty() || def.master_channels.size() > 2) return {400};
            def.name = body.contains("name") ? body.at("name").get<std::string>()
                                             : remap_name(def, before, audio);
        } else {
            if (!fields(body, {"name", "description", "volume", "slaves"})) return {400};
            def.name = body.at("name").get<std::string>();
            def.slaves = body.at("slaves").get<Names>();
        }
        if (before.contains(def.name)) {
            const auto& old = before.at(def.name);
            if (old.remap() != def.remap()) return {409};
            def.volume = old.volume;
            def.description = old.description;
            def.remix_explicit = old.remix_explicit;
            def.remix = old.remix;
        }
        def.description = body.value("description", def.description);
        if (body.contains("volume")) def.volume = integer(body.at("volume"), 0, 100);
        def.validate();
        changed.insert(def.name);
        after[def.name] = def;
    } else if (method == "POST" && path == "/remap-batch") {
        if (!fields(body, {"master_sink", "pairs"})) return {400};
        auto master = live_sink(audio, body.at("master_sink").get<std::string>());
        auto pairs = body.at("pairs").get<Names>();
        if (!master || master->card == UINT32_MAX || master->channels.size() <= 2 || pairs.empty()) return {400};
        for (const auto& key : pairs) {
            if (!stereo_pairs().contains(key)) return {400};
            CustomSink def;
            def.master = master->name;
            def.master_channels = stereo_pairs().at(key);
            auto available = available_pairs(*master, after);
            if (std::ranges::find(available, key) == available.end()) {
                for (const auto& channel : def.master_channels)
                    if (std::ranges::find(master->channels, channel) == master->channels.end()) return {400};
                continue;
            }
            def.name = remap_name(def, after, audio);
            changed.insert(def.name);
            after[def.name] = def;
        }
    } else if (method == "POST" && path == "/import") {
        if (!fields(body, {"names"})) return {400};
        auto names = body.at("names").get<Names>();
        if (names.empty()) return {400};
        for (const auto& name : names) {
            if (!legacy->sinks.contains(name)) return {400};
            if (legacy->unsupported.contains(name))
                return {400, {{"error", name + " has unsupported option " + legacy->unsupported.at(name)}}};
            if (after.contains(name)) continue;
            auto def = legacy->sinks.at(name);
            if (auto sink = live_sink(audio, name); sink && def.owns(*sink, audio)) {
                def.volume = std::min(100u, sink->volume);
                before[name] = def;
            }
            after[name] = def;
            changed.insert(name);
        }
        if (auto conflict = legacy->import_conflict(changed); !conflict.empty())
            return {400, {{"error", conflict}}};
    } else {
        path.remove_prefix(1);
        auto split = path.find('/');
        auto name = std::string(path.substr(0, split));
        auto action = split == path.npos ? "" : path.substr(split);
        if (!after.contains(name)) return {404};
        auto& def = after.at(name);
        if (method == "POST" && action == "/test-tone") {
            if (!def.remap()) return {400};
            auto tone = body;
            auto channel = body.value("channel", def.channels().front());
            const auto* current = &def;
            std::set<std::string> visited;
            while (visited.insert(current->name).second) {
                auto channels = current->channels();
                auto it = std::ranges::find(channels, channel);
                if (it == channels.end()) return {400};
                channel = current->master_channels[it - channels.begin()];
                auto master = live_sink(audio, current->master);
                if (!master) return {503};
                auto next = after.find(master->name);
                if (next == after.end() || !next->second.remap()) {
                    tone["channel"] = channel;
                    return play(*master, tone);
                }
                current = &next->second;
            }
            return {409};
        }
        if (method == "PUT" && action == "/volume") {
            if (body.size() != 1) return {400};
            auto value = integer(body.at("volume"), 0, 100);
            if (!store.volume(audio, after, name, value)) return {503};
            changed_();
            return {200, {{"volume", def.volume}}};
        }
        if (method == "DELETE" && action.empty()) after.erase(name);
        else if (method != "POST" || action != "/reload") return {405};
        if (!body.empty()) return {400};
        changed.insert(name);
    }
    if (!changed.empty()) {
        auto status = store.apply(audio, before, std::move(after), changed);
        if (status != 200) return {status};
        changed_();
    }
    json result{{"names", changed}};
    if (legacy) result["file_updated"] = legacy->comment(changed);
    return {200, result};
}

AudioResponse AudioApi::request(std::string_view method, std::string_view path,
                                std::string_view body) try {
    constexpr std::string_view sink_path = "/api/sinks";
    if (path == sink_path || path.starts_with("/api/sinks/")) {
        auto data = body.empty() ? json::object() : json::parse(body);
        if (!data.is_object()) return {400};
        return sinks(method, path.substr(sink_path.size()), data);
    }
    constexpr std::string_view card_path = "/api/cards", device_path = "/api/devices";
    bool cards = path.starts_with(card_path);
    if (!cards && !path.starts_with(device_path)) return {404};
    path.remove_prefix(cards ? card_path.size() : device_path.size());
    if (path.empty()) return method == "GET" ? list(cards) : AudioResponse{405};
    if (!path.starts_with('/')) return {404};
    path.remove_prefix(1);
    auto split = path.find('/');
    auto action = split == path.npos ? std::string_view{} : path.substr(split + 1);
    bool tone = !cards && action == "test-tone";
    if (cards && action != "profile" && action != "mute" && action != "boot-mute" &&
        action != "max-volume") return {404};
    if (!cards && action == "hid-status") {
        if (method != "GET") return {405};
        return update(false, path.substr(0, split), action, json::object());
    }
    if (!cards && split != path.npos && !tone && action != "hid-buttons") return {404};
    if (method != (tone ? "POST" : "PUT")) return {405};
    if (cards && (action == "profile" || action == "mute") && !AtomicYaml::advanced(config_))
        return {409};
    auto data = tone && body.empty() ? json::object() : json::parse(body);
    if (!data.is_object()) return {400};
    return update(cards, path.substr(0, split), action, data);
} catch (const json::exception&) {
    return {400};
} catch (const std::invalid_argument&) {
    return {400};
} catch (const std::exception& error) {
    logs_->append({{}, "error", "audio", "manager", error.what()});
    return {500};
}
}
