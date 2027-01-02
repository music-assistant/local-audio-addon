#include "alsa_capabilities.h"
#include "advanced.h"
#include "atomic_yaml.h"
#include "audio_api.h"
#include "device_store.h"
#include "log_store.h"
#include "instances.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <unistd.h>

using namespace manager;
namespace fs = std::filesystem;

TEST_CASE("Format preferences preserve hardware channels and clamp remaps") {
    for (unsigned channels : {6, 8}) {
        Capabilities caps{{44100,48000}, {16,24,32}, channels, false};
        auto native = format_catalog(caps, false);
        auto suffix = std::to_string(channels);
        REQUIRE(std::ranges::find(native, "flac:48000:24:" + suffix) != native.end());
        REQUIRE(std::ranges::find(native, "pcm:44100:32:" + suffix) != native.end());
        for (auto& format : native) {
            REQUIRE_FALSE(format.starts_with("opus"));
            REQUIRE_FALSE(format.starts_with("flac:48000:32"));
        }
        auto stereo = format_catalog(caps, true);
        REQUIRE(stereo.back() == "opus:48000:16:2");
        for (auto& format : stereo) REQUIRE(format.ends_with(":2"));
        caps.channels = 1;
        REQUIRE(format_catalog(caps, true).back() == "opus:48000:16:1");
        caps.inferred = true;
        REQUIRE(format_catalog(caps, true) == Formats{"pcm:48000:16:1"});
    }
    REQUIRE(pulse_format("flac:48000:24:8,opus:48000:16:6,pcm:44100:16:6,opus:48000:16:1") ==
            "flac:48000:24:8,opus:48000:16:2,pcm:44100:16:6,opus:48000:16:1");
}

namespace {
struct Directory {
    char path[32] = "/tmp/manager-audio-XXXXXX";
    fs::path dir = mkdtemp(path);
    ~Directory() { fs::remove_all(dir); }
};

struct AudioManager : Directory {
    boost::asio::io_context io;
    boost::asio::thread_pool worker{1};
    std::shared_ptr<LogStore> logs = std::make_shared<LogStore>();
    ProcessSupervisor supervisor{io, logs, [](int) {}};
    ConfigPaths paths{.data = dir, .run = dir / "run", .ingress_only = true, .mock_hardware = true};
    std::optional<AudioApi> audio;
    std::optional<Advanced> manager;
    InstanceStore store;

    AudioManager() : store(paths) {
        paths.basic.executable = dir / "fake-player";
        AtomicYaml::write_text(paths.basic.executable,
            "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$2.args\"\nexec sleep 60\n", 0700);
        AtomicYaml::write(paths.config(), YAML::Load("advanced_mode: true\nreset_sinks: false"));
        store.save({}, false);
        audio.emplace(paths.config(), std::make_unique<MockAudioBackend>(), true, [] {}, logs);
        manager.emplace(io, paths, supervisor, worker, audio, logs);
    }
    void start() {
        manager->start([] {});
        io.run_for(std::chrono::milliseconds(150));
        REQUIRE(manager->startup().back() == "mqtt");
    }
    AudioResponse request(std::string method, std::string path, nlohmann::json body) {
        using namespace std::chrono_literals;
        auto result = boost::asio::co_spawn(io, manager->request(method, path, "", body.dump()),
                                            boost::asio::use_future);
        auto deadline = std::chrono::steady_clock::now() + 2s;
        while (result.wait_for(0ms) != std::future_status::ready)
            REQUIRE(io.run_one_until(deadline) == 1);
        return result.get();
    }
};
}

TEST_CASE("HID routes a promoted player only to the current Pulse default output") {
    auto audio = MockAudioBackend().snapshot();
    const auto& dac = audio.sinks.front();
    auto key = sink_id(audio, dac).key;
    REQUIRE(hid_matches_output(audio, key, ""));
    audio.default_sink = audio.sinks.back().name;
    REQUIRE_FALSE(hid_matches_output(audio, key, ""));
    REQUIRE(hid_matches_output(audio, sink_id(audio, audio.sinks.back()).key, ""));
    REQUIRE(hid_matches_output(audio, key, dac.name));
    REQUIRE(hid_matches_output(audio, key, key));
    audio.default_sink.clear();
    REQUIRE_FALSE(hid_matches_output(audio, key, ""));
}

TEST_CASE_METHOD(AudioManager, "MQTT commands wait for startup, run in order and continue after failure") {
    using namespace std::chrono_literals;
    Instance player;
    player.id = player.name = player.identity_guid = "desk";
    player.enabled = false;
    store.save({{player.id, player}}, false);
    AtomicYaml::write(paths.config().parent_path() / "triggers.yaml",
        YAML::Load("enabled: true\nboards: [{id: 'VIRTUAL:12345678', type: virtual, channel_count: 1}]"));
    std::vector<bool> changes;
    manager->start([&] {
        const auto& boards = manager->trigger_state().at("boards");
        if (boards.empty()) return;
        bool on = boards.front().at("channels").front().at("override");
        if (changes.empty() || changes.back() != on) changes.push_back(on);
    });
    auto path = "/api/triggers/boards/VIRTUAL:12345678/1/override";
    manager->enqueue_mqtt({"POST", "/api/players/desk/restart", nlohmann::json::object()});
    manager->enqueue_mqtt({"PUT", path, {{"enabled", true}}});
    manager->enqueue_mqtt({"POST", "/api/players/missing/restart", nlohmann::json::object()});
    manager->enqueue_mqtt({"PUT", path, {{"enabled", false}}});
    auto deadline = std::chrono::steady_clock::now() + 2s;
    while (changes.size() < 3) REQUIRE(io.run_one_until(deadline) == 1);
    REQUIRE(changes == std::vector<bool>{false, true, false});
    REQUIRE(supervisor.managed("desk"));
    auto failures = logs->recent({"error", "mqtt", ""});
    REQUIRE(failures.size() == 1);
    REQUIRE(failures.front().message.find("/api/players/missing/restart failed (status 404)") != std::string::npos);
}

TEST_CASE_METHOD(AudioManager, "Launch checks saved formats against the current card profile") {
    auto snapshot = audio->snapshot();
    Instance p;
    p.id = p.name = p.identity_guid = "desk";
    p.device = sink_id(snapshot, snapshot.sinks.front()).key;
    p.format = "pcm:48000:24:8,flac:48000:16:6";
    std::string expected;
    SECTION("all saved formats are stale") {}
    SECTION("supported preferences keep their order") {
        expected = "flac:48000:24:2,pcm:44100:16:2";
        p.format += ",pcm:12345:16:2," + expected;
    }
    store.save({{p.id, p}}, false);
    start();
    REQUIRE(store.load().at(p.id).format == p.format);
    REQUIRE(manager->players().front().at("effective_format") == expected);
    REQUIRE_FALSE(logs->recent({"warn", "advanced", "unsupported saved audio formats"}).empty());
    std::ifstream args(store.conf(p).string() + ".args");
    REQUIRE(args.good());
    std::string text{std::istreambuf_iterator<char>(args), {}};
    if (expected.empty()) REQUIRE(text.find("--audio-format") == text.npos);
    else REQUIRE(text.find("--audio-format\n" + expected + "\n") != text.npos);
}

TEST_CASE_METHOD(AudioManager, "The instance API validates, persists and clears audio options") {
    start();
    const std::string map = "fl,fr,rl,rr,fc,lfe";
    auto player = request("POST", "/api/players", {{"id","desk"}, {"name","Desk"}, {"channel_map",map}});
    REQUIRE(player.status == 201);
    REQUIRE(player.body.at("channel_map") == map);
    auto source = request("POST", "/api/line-ins", {{"id","usb"}, {"name","USB"},
                          {"source","alsa_input.usb-LineIn"}, {"signal_threshold",-56.5}});
    REQUIRE(source.status == 201);
    REQUIRE(source.body.at("signal_threshold") == -56.5);
    for (auto bad : nlohmann::json::array({"fl,fr,fl", 123})) {
        auto result = request("PUT", "/api/players/desk", {{"channel_map", bad}});
        REQUIRE(result.status == 400);
        REQUIRE(result.body.at("error").get<std::string>().find("fl,fr,fc,lfe,rl,rr") != std::string::npos);
    }
    for (auto bad : nlohmann::json::array({-101, 0.1, "0", false})) {
        auto result = request("PUT", "/api/line-ins/usb", {{"signal_threshold", bad}});
        REQUIRE(result.status == 400);
        REQUIRE(result.body.at("error").get<std::string>().find("-100 to 0 dBFS") != std::string::npos);
    }
    REQUIRE(request("PUT", "/api/players/desk", {{"signal_threshold", 0}}).status == 400);
    REQUIRE(request("PUT", "/api/line-ins/usb", {{"channel_map", map}}).status == 400);
    REQUIRE(store.load().at("desk").channel_map == map);
    REQUIRE(store.load().at("usb").signal_threshold == -56.5);
    REQUIRE(request("PUT", "/api/players/desk", {{"channel_map", map + ",sl,sr"}}).status == 200);
    REQUIRE(request("PUT", "/api/line-ins/usb", {{"signal_threshold", 0}}).status == 200);
    REQUIRE(store.load().at("desk").channel_map == map + ",sl,sr");
    REQUIRE(store.load().at("usb").signal_threshold == 0);
    REQUIRE(request("PUT", "/api/players/desk", {{"channel_map", nullptr}}).status == 200);
    REQUIRE(request("PUT", "/api/line-ins/usb", {{"signal_threshold", nullptr}}).status == 200);
    REQUIRE_FALSE(store.load().at("desk").channel_map);
    REQUIRE_FALSE(store.load().at("usb").signal_threshold);
}

TEST_CASE_METHOD(Directory, "Player maps and line-in thresholds round-trip into CLI arguments") {
    ConfigPaths paths;
    paths.data = paths.run = dir;
    InstanceStore store(paths);
    store.promote();
    auto items = store.load();
    auto& player = items.at("basic");
    auto& source = items["usb"];
    source.id = source.name = source.identity_guid = "usb";
    source.source = true;
    source.device = "input";
    auto argument = [&](const Instance& p, std::string flag) {
        auto args = store.render(p, "hardware").args;
        auto it = std::ranges::find(args, flag);
        return it == args.end() ? std::string{} : args.at(it - args.begin() + 1);
    };
    REQUIRE(argument(player, "--channel-map").empty());
    REQUIRE(argument(source, "--signal-threshold").empty());
    for (auto map : {"fl,fr,rl,rr,fc,lfe", "fl,fr,rl,rr,fc,lfe,sl,sr"}) {
        player.channel_map = map;
        player.format = std::string(map).ends_with("sr") ? "pcm:48000:24:8" : "flac:48000:16:6";
        store.save(items, false);
        auto loaded = store.load().at("basic");
        REQUIRE(argument(loaded, "--channel-map") == map);
        REQUIRE(argument(loaded, "--audio-format") == player.format);
    }
    for (double threshold : {-100., -45.25, 0.}) {
        source.signal_threshold = threshold;
        store.save(items, true);
        auto loaded = store.load().at("usb");
        REQUIRE(std::stod(argument(loaded, "--signal-threshold")) == threshold);
    }
    for (auto map : {"", "fl,fr", "fl,fr,rl,rr,fc,fl", "fl,fr,rl,rr,fc,bad", "fl,fr,rl,rr,fc,lfe,"}) {
        player.channel_map = map;
        REQUIRE_THROWS_AS(store.render(player, "hardware"), std::invalid_argument);
    }
    for (double value : {-100.1, 0.1, std::numeric_limits<double>::infinity(),
                         std::numeric_limits<double>::quiet_NaN()}) {
        source.signal_threshold = value;
        REQUIRE_THROWS_AS(store.save(items, true), std::invalid_argument);
    }
    std::ofstream(paths.config().parent_path() / "line-ins.yaml")
        << "- id: usb\n  name: USB\n  identity_guid: usb\n  signal_threshold: .nan\n";
    REQUIRE_THROWS_AS(store.load(), std::invalid_argument);
}

TEST_CASE_METHOD(Directory, "Audio requests distinguish unreachable servers from empty inventories") {
    struct Backend : MockAudioBackend {
        AudioSnapshot result;
        AudioSnapshot snapshot() override { return result; }
    };
    auto backend = std::make_unique<Backend>();
    auto& inventory = backend->result;
    AudioApi api(dir / "config.yaml", std::move(backend), true, [] {}, std::make_shared<LogStore>());
    REQUIRE(api.request("GET", "/api/cards", "").status == 503);
    REQUIRE(api.request("GET", "/api/devices", "").status == 503);
    REQUIRE(api.request("PUT", "/api/devices/missing", "{}").status == 503);
    inventory.available = true;
    auto response = api.request("GET", "/api/devices", "");
    REQUIRE(response.status == 200);
    REQUIRE(response.body == nlohmann::json::array());
    REQUIRE(api.request("PUT", "/api/devices/missing", "{}").status == 404);
}

TEST_CASE_METHOD(Directory, "Explicit Basic Mode ignores the old file marker and refuses live changes") {
    auto config = dir / "config.yaml";
    std::ofstream(config) << "advanced_mode: false\n";
    auto backend = std::make_unique<MockAudioBackend>();
    auto& mock = *backend;
    AudioApi api(config, std::move(backend), true, [] {}, std::make_shared<LogStore>());
    auto key = api.request("GET", "/api/cards", "").body.front()["key"].get<std::string>();
    auto path = "/api/cards/" + key;
    REQUIRE(api.request("PUT", path + "/profile", R"({"profile_name":"off"})").status == 409);
    REQUIRE(api.request("PUT", path + "/mute", R"({"muted":true})").status == 409);
    REQUIRE(api.request("PUT", path + "/max-volume", R"({"max_volume":10})").status == 200);
    api.apply_saved_settings();
    auto audio = mock.snapshot();
    REQUIRE(audio.sinks.size() == 2);
    REQUIRE_FALSE(audio.sinks.front().muted);
    REQUIRE(audio.sinks.front().volume == 75);
}

TEST_CASE_METHOD(Directory, "Only overlapping tones are conflicts; backend failures log and return 503") {
    struct Backend : MockAudioBackend {
        ToneResult result = ToneResult::Busy;
        ToneResult play_test_tone(const Sink&, const Tone&) override { return result; }
    };
    auto backend = std::make_unique<Backend>();
    auto& result = backend->result;
    auto logs = std::make_shared<LogStore>();
    AudioApi api(dir / "config.yaml", std::move(backend), true, [] {}, logs);
    auto devices = api.request("GET", "/api/devices", "").body;
    auto path = "/api/devices/" + devices.front()["key"].get<std::string>() + "/test-tone";
    REQUIRE(api.request("POST", path, "").status == 409);
    REQUIRE(logs->recent({}).empty());
    result = ToneResult::Unavailable;
    REQUIRE(api.request("POST", path, "").status == 503);
    REQUIRE(logs->recent({"error", "audio", "test tone"}).size() == 1);
}

TEST_CASE_METHOD(Directory, "Corrupt device YAML logs the error without exposing it in the response") {
    auto logs = std::make_shared<LogStore>();
    AudioApi api(dir / "config.yaml", std::make_unique<MockAudioBackend>(), true, [] {}, logs);
    std::ofstream(dir / "devices.yaml") << "invalid: [";
    auto result = api.request("GET", "/api/devices", "");
    REQUIRE(result.status == 500);
    REQUIRE(result.body.empty());
    auto errors = logs->recent({"error", "audio", ""});
    REQUIRE(errors.size() == 1);
    REQUIRE(errors.front().source == "manager");
    REQUIRE_FALSE(errors.front().message.empty());
}

struct MultiOutputBackend : MockAudioBackend {
    AudioSnapshot snapshot() override {
        auto audio = MockAudioBackend::snapshot();
        auto extra = audio.sinks.front();
        extra.name += ".extra";
        extra.volume = 20;
        audio.sinks.push_back(extra);
        return audio;
    }
};

TEST_CASE_METHOD(Directory, "Multi-output profiles inherit settings until an output overrides them") {
    auto backend = std::make_unique<MultiOutputBackend>();
    auto sink = backend->snapshot().sinks.front();
    DeviceStore(dir).save_device(identify(sink.properties, sink.name), {"Desk", sink.name, true, 35});
    AudioApi api(dir / "config.yaml", std::move(backend), true, [] {}, std::make_shared<LogStore>());
    auto devices = [&] { return api.request("GET", "/api/devices", "").body; };
    auto extra = devices().back();
    REQUIRE(extra["alias"] == "Desk");
    REQUIRE(extra["hidden"] == true);
    REQUIRE(extra["max_volume"] == 35);
    auto path = "/api/devices/" + extra["key"].get<std::string>();
    REQUIRE(api.request("PUT", path, R"({"alias":"Second"})").status == 200);
    REQUIRE(devices().front()["alias"] == "Desk");
    REQUIRE(devices().back()["alias"] == "Second");
}

TEST_CASE_METHOD(Directory, "Raising a card limit preserves and enforces the separate output limit") {
    std::unique_ptr<MockAudioBackend> backend;
    SECTION("same hardware key") { backend = std::make_unique<MockAudioBackend>(); }
    SECTION("multi-output suffix") { backend = std::make_unique<MultiOutputBackend>(); }
    auto& hardware = *backend;
    auto sink = hardware.snapshot().sinks.front();
    auto id = identify(sink.properties, sink.name);
    std::ofstream(dir / "config.yaml") << "{}";
    AudioApi api(dir / "config.yaml", std::move(backend), true, [] {}, std::make_shared<LogStore>());
    auto card = "/api/cards/" + id.key + "/max-volume";
    REQUIRE(api.request("PUT", card, R"({"max_volume":50})").status == 200);
    auto devices = [&] { return api.request("GET", "/api/devices", "").body; };
    auto output = "/api/devices/" + devices().front()["key"].get<std::string>();
    REQUIRE(api.request("PUT", output, R"({"max_volume":30})").status == 200);
    REQUIRE(hardware.set_sink_volume(sink.name, 90));
    REQUIRE(api.request("PUT", card, R"({"max_volume":80})").status == 200);
    REQUIRE(DeviceStore(dir).card(id).max_volume == 80);
    REQUIRE(devices().front()["max_volume"] == 30);
    REQUIRE(hardware.snapshot().sinks.front().volume == 30);
}

TEST_CASE_METHOD(Directory, "Saved caps handle initial connection and external changes only in Advanced Mode") {
    struct Backend : MockAudioBackend {
        unsigned writes{};
        bool set_sink_volume(const std::string& name, unsigned value) override {
            ++writes;
            return MockAudioBackend::set_sink_volume(name, value);
        }
    };
    auto backend = std::make_unique<Backend>();
    auto& hardware = *backend;
    auto sink = hardware.snapshot().sinks.front();
    auto id = identify(sink.properties, sink.name);
    auto config = dir / "config.yaml";
    AudioApi api(config, std::move(backend), true, [] {}, std::make_shared<LogStore>());
    REQUIRE(api.request("PUT", "/api/cards/" + id.key + "/max-volume", R"({"max_volume":50})").status == 200);
    REQUIRE(api.request("PUT", "/api/devices/" + id.key, R"({"max_volume":30})").status == 200);
    REQUIRE(hardware.writes == 0);
    SECTION("Basic leaves shared outputs unchanged") {
        api.apply_saved_settings();
        REQUIRE(hardware.MockAudioBackend::set_sink_volume(sink.name, 90));
        api.apply_saved_settings();
        REQUIRE(hardware.snapshot().sinks.front().volume == 90);
        REQUIRE(hardware.writes == 0);
    }
    SECTION("Advanced lowers spikes without a feedback loop or raising quieter outputs") {
        std::ofstream(config) << "{}";
        api.apply_saved_settings();
        REQUIRE(hardware.snapshot().sinks.front().volume == 30);
        REQUIRE(hardware.MockAudioBackend::set_sink_volume(sink.name, 90));
        api.apply_saved_settings();
        REQUIRE(hardware.snapshot().sinks.front().volume == 30);
        api.apply_saved_settings();
        REQUIRE(hardware.MockAudioBackend::set_sink_volume(sink.name, 15));
        api.apply_saved_settings();
        REQUIRE(hardware.writes == 2);
        REQUIRE(hardware.snapshot().sinks.front().volume == 15);
    }
}

TEST_CASE_METHOD(Directory, "Startup mute runs once in Advanced Mode and never in Basic Mode") {
    auto config = dir / "config.yaml";
    auto backend = std::make_unique<MockAudioBackend>();
    auto& hardware = *backend;
    auto audio = hardware.snapshot();
    auto& first = audio.cards.front();
    auto& last = audio.cards.back();
    DeviceStore store(dir);
    store.save_card(identify(first.properties, first.name), {first.name, first.active_profile, "muted"});
    store.save_card(identify(last.properties, last.name), {last.name, last.active_profile, "unmuted"});
    REQUIRE(hardware.set_sink_mute(audio.sinks.back().name, true));
    AudioApi api(config, std::move(backend), true, [] {}, std::make_shared<LogStore>());
    SECTION("Basic ignores saved settings even if the mode changes later") {
        api.apply_saved_settings();
        std::ofstream(config) << "{}";
        api.apply_saved_settings();
        REQUIRE_FALSE(hardware.snapshot().sinks.front().muted);
        REQUIRE(hardware.snapshot().sinks.back().muted);
    }
    SECTION("Advanced applies both preferences but leaves later manual changes alone") {
        std::ofstream(config) << "{}";
        api.apply_saved_settings();
        REQUIRE(hardware.snapshot().sinks.front().muted);
        REQUIRE_FALSE(hardware.snapshot().sinks.back().muted);
        REQUIRE(hardware.set_sink_mute(audio.sinks.front().name, false));
        api.apply_saved_settings();
        REQUIRE_FALSE(hardware.snapshot().sinks.front().muted);
    }
}

TEST_CASE_METHOD(Directory, "Stable hardware priority and legacy migration on write") {
    Properties props;
    auto id = [&] { return identify(props, "default"); };
    REQUIRE(id().key == "sink_default");
    props = {{"device.vendor.id","1234"}, {"device.product.id","abcd"},
             {"alsa.long_card_name","USB DAC"}};
    REQUIRE(id().key == "vidpid_1234:abcd_USB_DAC");
    props["device.serial"] = "unique";
    REQUIRE(id().key == "serial_unique");
    DeviceStore store(dir);
    store.save_device(id(), {"Desk", "old", true, 42});
    store.save_card(id(), {"card", "off", "muted"});
    props["device.bus_path"] = "usb-2";
    REQUIRE(id().key == "path_usb-2");
    REQUIRE(store.device(id()).hidden);
    store.save_device(id(), store.device(id()));
    store.save_card(id(), store.card(id()));
    DeviceStore reopened(dir);
    REQUIRE(reopened.device(id()).alias == "Desk");
    REQUIRE(reopened.device(id()).max_volume == 42);
    REQUIRE(reopened.card(id()).boot_muted == "muted");
    props.erase("device.bus_path");
    REQUIRE(reopened.device(id()).alias.empty());
    REQUIRE(reopened.card(id()).profile_name.empty());
}

TEST_CASE("Duplicate labels, Bluetooth metadata and mock hardware controls") {
    MockAudioBackend backend;
    auto audio = backend.snapshot();
    auto& card = audio.cards.at(1);
    REQUIRE(card_labels(audio.cards).at(1) == "Creative X-Fi 7.1");
    card.properties["device.description"] = "Topping E30 II";
    REQUIRE(card_labels(audio.cards).at(0) == "Topping E30 II (card 0)");
    auto bt = identify({{"api.bluez5.codec","aac"}}, "bluez_output.AA_BB_CC_DD_EE_FF.1");
    REQUIRE(bt.bus_type == "bluetooth");
    REQUIRE(bt.identifiers.at("mac") == "AA:BB:CC:DD:EE:FF");
    REQUIRE(bt.identifiers.at("codec") == "aac");
    REQUIRE_FALSE(audio.sources.at(0).monitor);
    REQUIRE_FALSE(backend.set_card_profile(card.name, "no"));
    REQUIRE(backend.set_card_profile(card.name, "off"));
    REQUIRE(backend.snapshot().sinks.size() == 1);
    REQUIRE(backend.set_card_profile(card.name, "output:analog-surround-51"));
    auto sink = backend.snapshot().sinks.back();
    REQUIRE(sink.channels.size() == 6);
    REQUIRE(backend.set_sink_volume(sink.name, 31));
    REQUIRE(backend.set_sink_mute(sink.name, true));
    REQUIRE(backend.snapshot().sinks.back().volume == 31);
    REQUIRE(backend.snapshot().sinks.back().muted);
    REQUIRE(backend.play_test_tone(sink, {"rear-right"}) == ToneResult::Ok);
    REQUIRE(backend.play_test_tone(sink, {"side-right"}) == ToneResult::Unavailable);
}

TEST_CASE_METHOD(Directory, "DAC probing prefers host USB playback, then local HDA and negotiated spec") {
    auto sink = MockAudioBackend().snapshot().sinks.back();
    auto read = [&] { return probe(sink, dir / "host", dir); };
    REQUIRE(read().inferred);
    REQUIRE(read().channels == 8);
    REQUIRE(read().rates == std::set<unsigned>{48000});
    REQUIRE(read().bit_depths == std::set<unsigned>{32});
    fs::create_directory(dir / "card1");
    std::ofstream(dir / "card1/codec#2")
        << "Default PCM:\n rates [0xff]: 96000\n bits [0xf]: 32\n"
           "Node 0x02 [Audio Output] wcaps 0x41d:\n"
           " rates [0x6]: 44100 48000\n bits [0x2]: 16 24\n"
           "Node 0x08 [Audio Input] wcaps 0x10051b:\n"
           " rates [0xff]: 8000 192000\n bits [0xf]: 8 32\n";
    REQUIRE_FALSE(read().inferred);
    REQUIRE(read().rates == std::set<unsigned>{44100,48000});
    REQUIRE(read().bit_depths == std::set<unsigned>{16,24});
    REQUIRE(read().channels == 8);
    fs::create_directories(dir / "host/card1");
    std::ofstream(dir / "host/card1/stream0") << "Playback:\n Format: S16_LE\n Format: S24_3LE\n"
        " Format: FLOAT_LE\n Rates: 44100, 192000\nCapture:\n Rates: 8000\n";
    sink.channels.resize(6);
    REQUIRE(read().channels == 6);
    REQUIRE(read().rates == std::set<unsigned>{44100,192000});
    REQUIRE(read().bit_depths == std::set<unsigned>{16,24,32});
}

TEST_CASE_METHOD(Directory, "USB probing selects the matching PCM stream or infers ambiguous formats") {
    auto sink = MockAudioBackend().snapshot().sinks.front();
    auto read = [&] { return probe(sink, dir / "host", dir); };
    fs::create_directory(dir / "card0");
    std::ofstream(dir / "card0/stream2") << "Playback:\n Format: S24_3LE\n Rates: 96000\n";
    REQUIRE(read().rates == std::set<unsigned>{96000});
    std::ofstream(dir / "card0/stream0") << "Playback:\n Format: S16_LE\n Rates: 44100\n";
    REQUIRE(read().inferred);
    REQUIRE(read().rates == std::set<unsigned>{sink.rate});
    REQUIRE(read().bit_depths == std::set<unsigned>{32});
    sink.properties["alsa.device"] = "2";
    REQUIRE_FALSE(read().inferred);
    REQUIRE(read().rates == std::set<unsigned>{96000});
    REQUIRE(read().bit_depths == std::set<unsigned>{24});
    sink.properties["alsa.device"] = "1";
    REQUIRE(read().inferred);
    REQUIRE(read().rates == std::set<unsigned>{sink.rate});
}

TEST_CASE_METHOD(Directory, "HDA requires a unique playback PCM match on multi-codec cards") {
    auto sink = MockAudioBackend().snapshot().sinks.back();
    auto read = [&] { return probe(sink, dir / "host", dir); };
    fs::create_directory(dir / "card1");
    std::ofstream(dir / "card1/codec#0")
        << "Node 0x02 [Audio Output]\n Device: name=\"Analog\", type=\"Audio\", device=0\n"
           " rates [0x1]: 44100\n bits [0x1]: 16\n"
           "Node 0x08 [Audio Input]\n Device: name=\"Mic\", type=\"Audio\", device=3\n"
           " rates [0x1]: 8000\n bits [0x1]: 8\n";
    std::ofstream(dir / "card1/codec#3")
        << "Node 0x02 [Audio Output]\n rates [0x1]: 192000\n bits [0x1]: 24\n"
           "Node 0x05 [Pin Complex]\n Control: name=\"HDMI/DP,pcm=3 Jack\", index=0, device=0\n";
    REQUIRE(read().inferred);
    REQUIRE(read().rates == std::set<unsigned>{48000});
    REQUIRE(read().bit_depths == std::set<unsigned>{32});
    sink.properties["alsa.device"] = "3";
    REQUIRE_FALSE(read().inferred);
    REQUIRE(read().rates == std::set<unsigned>{192000});
    REQUIRE(read().bit_depths == std::set<unsigned>{24});
    sink.properties["alsa.device"] = "0";
    REQUIRE_FALSE(read().inferred);
    REQUIRE(read().rates == std::set<unsigned>{44100});
    sink.properties["alsa.device"] = "1";
    REQUIRE(read().inferred);
    std::ofstream(dir / "card1/codec#1")
        << "Node 0x02 [Audio Output]\n Device: name=\"Other\", type=\"Audio\", device=3\n"
           " rates [0x1]: 96000\n bits [0x1]: 16\n";
    sink.properties["alsa.device"] = "3";
    REQUIRE(read().inferred);
    REQUIRE(read().rates == std::set<unsigned>{48000});
}

TEST_CASE("Tone samples have silent endpoints and bounded duration and gain") {
    auto pcm = tone_pcm({});
    REQUIRE(pcm.size() == 66150);
    REQUIRE(pcm.front() == 0);
    REQUIRE(pcm.back() == 0);
    REQUIRE(std::abs(pcm[11]) < 400);
    REQUIRE(std::abs(pcm[452]) > 12000);
    REQUIRE(std::abs(pcm[pcm.size()-12]) < 400);
    REQUIRE_THROWS_AS(tone_pcm({"front-left", 0}), std::invalid_argument);
    REQUIRE_THROWS_AS(tone_pcm({"front-left", 1000, -1}), std::invalid_argument);
    REQUIRE_THROWS_AS(tone_pcm({"front-left", 1000, 100, 1.1}), std::invalid_argument);
}

TEST_CASE("Reset skips suspended, virtual and PipeWire sinks and retries resume") {
    struct Backend : MockAudioBackend {
        std::vector<bool> calls;
        AudioSnapshot snapshot() override {
            auto audio = MockAudioBackend::snapshot();
            audio.sinks[1].state = "SUSPENDED";
            for (auto driver : {"PipeWire", "module-null-sink.c"}) {
                Sink sink;
                sink.driver = driver;
                audio.sinks.push_back(sink);
            }
            return audio;
        }
        bool suspend_sink(const std::string& name, bool suspend) override {
            calls.push_back(suspend);
            return calls.size() != 2 && MockAudioBackend::suspend_sink(name, suspend);
        }
    } backend;
    REQUIRE(apply_sink_reset(backend));
    REQUIRE(backend.calls == std::vector<bool>{true, false, false});
    REQUIRE(backend.snapshot().sinks.front().state == "IDLE");
}
