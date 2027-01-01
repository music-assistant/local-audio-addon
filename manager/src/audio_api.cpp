#include "audio_api.h"
#include "alsa_capabilities.h"
#include "atomic_yaml.h"
#include "log_store.h"
#include <algorithm>

namespace manager {
using nlohmann::json;

AudioApi::AudioApi(std::filesystem::path config, std::unique_ptr<IAudioBackend> backend,
                   bool mock, std::function<void()> changed, std::shared_ptr<LogStore> logs)
    : config_(std::move(config)), store_(config_.parent_path()), logs_(std::move(logs)), backend_(std::move(backend)),
      changed_(std::move(changed)), mock_(mock) {}

static Identity sink_id(const AudioSnapshot& audio, const Sink& sink) {
    auto card = std::ranges::find(audio.cards, sink.card, &Card::index);
    auto props = sink.properties;
    if (card != audio.cards.end()) props.insert(card->properties.begin(), card->properties.end());
    auto id = identify(props, sink.name);
    if (card != audio.cards.end() && std::ranges::count(audio.sinks, sink.card, &Sink::card) > 1) {
        id.base_key = id.key;
        id.key += "_" + identify({}, sink.name).key;
    }
    return id;
}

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
    for (const auto& sink : audio.sinks) {
        auto id = sink_id(audio, sink);
        auto settings = store_.device(id);
        auto caps = mock_ ? Capabilities{{44100, 48000, 88200, 96000, 176400, 192000},
                                         {16, 24, 32}, sink.channels.size(), false} : probe(sink);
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
    return sink.volume <= limit || backend.set_sink_volume(sink.name, limit);
}

static CardSettings card_settings(const DeviceStore& store, const AudioSnapshot& audio, const Sink& sink) {
    auto card = std::ranges::find(audio.cards, sink.card, &Card::index);
    if (card == audio.cards.end()) return {};
    return store.card(identify(card->properties, card->name));
}

void AudioApi::apply_saved_settings() try {
    if (!AtomicYaml::advanced(config_)) {
        boot_mute_pending_ = false;
        return;
    }
    auto audio = backend_->snapshot();
    if (!audio.available) return;
    const bool startup = boot_mute_pending_;
    boot_mute_pending_ = false;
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
        if (action == "test-tone") {
            if (!fields(body, {"channel", "frequency_hz", "duration_ms", "amplitude"})) return {400};
            Tone tone;
            tone.channel = body.value("channel", tone.channel);
            if (body.contains("frequency_hz")) tone.frequency_hz = integer(body.at("frequency_hz"), 20, 20000);
            if (body.contains("duration_ms")) tone.duration_ms = integer(body.at("duration_ms"), 20, 5000);
            if (body.contains("amplitude") && !body.at("amplitude").is_number()) return {400};
            tone.amplitude = body.value("amplitude", tone.amplitude);
            if (tone.amplitude < 0 || tone.amplitude > 1 ||
                std::ranges::find(sink->channels, tone.channel) == sink->channels.end()) return {400};
            auto result = backend_->play_test_tone(*sink, tone);
            if (result == ToneResult::Busy) return {409};
            if (result == ToneResult::Unavailable) {
                logs_->append({{}, "error", "audio", "manager", "Failed to start PulseAudio test tone"});
                return {503};
            }
            return {200};
        }
        if (body.empty() || !fields(body, {"alias", "hidden", "max_volume"})) return {400};
        auto id = sink_id(audio, *sink);
        auto settings = store_.device(id);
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

AudioResponse AudioApi::request(std::string_view method, std::string_view path,
                                std::string_view body) try {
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
    if (!cards && split != path.npos && !tone) return {404};
    if (method != (tone ? "POST" : "PUT")) return {405};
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
