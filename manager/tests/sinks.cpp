#include "audio_api.h"
#include "default_pa_parser.h"
#include "log_store.h"
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <unistd.h>

using namespace manager;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {
struct Backend : MockAudioBackend {
    Names args;
    std::string target, channel;
    ToneResult result = ToneResult::Ok;
    size_t fail_at = 0;
    std::vector<unsigned> writes;
    std::function<void(AudioSnapshot&)> adjust;
    AudioSnapshot snapshot() override {
        auto audio = MockAudioBackend::snapshot();
        if (adjust) adjust(audio);
        return audio;
    }
    bool set_sink_volume(const std::string& name, unsigned value) override {
        writes.push_back(value);
        return MockAudioBackend::set_sink_volume(name, value);
    }
    std::optional<uint32_t> load_module(const std::string& module, const std::string& value) override {
        args.push_back(value);
        if (args.size() == fail_at) return {};
        return MockAudioBackend::load_module(module, value);
    }
    ToneResult play_test_tone(const Sink& sink, const Tone& tone) override {
        target = sink.name;
        channel = tone.channel;
        return result;
    }
};

struct Sinks {
    char tmp[32] = "/tmp/manager-sinks-XXXXXX";
    fs::path dir = mkdtemp(tmp), config = dir / "config.yaml", legacy = dir / "default.pa";
    std::unique_ptr<Backend> backend = std::make_unique<Backend>();
    Backend& hardware = *backend;
    std::string master = hardware.snapshot().sinks.back().name, usb = hardware.snapshot().sinks.front().name;
    int changes = 0;
    std::shared_ptr<LogStore> logs = std::make_shared<LogStore>();
    AudioApi api{config, std::move(backend), true, [&] { ++changes; }, logs, legacy};
    Sinks() { std::ofstream(config) << "{}"; }
    ~Sinks() { fs::remove_all(dir); }
    AudioResponse post(std::string path, json body = json::object()) {
        return api.request("POST", "/api/sinks/" + path, body.dump());
    }
    json remap(std::string name, Names channels = {"rear-left"}) {
        return {{"name", name}, {"master_sink", master}, {"master_channel_map", channels}};
    }
    json list() { return api.request("GET", "/api/sinks", "").body; }
};

std::string read_file(const fs::path& path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), {}};
}
}

TEST_CASE_METHOD(Sinks, "Remaps isolate mono, preserve spaces, and never trust module arguments") {
    auto body = remap("desk");
    body["description"] = "My Room'\"\\\n";
    REQUIRE(post("remap", body).status == 200);
    REQUIRE(hardware.args.front().find("sink_properties=\"device.description='My Room    '\"") != std::string::npos);
    REQUIRE(hardware.args.front().ends_with("remix=no"));
    REQUIRE(hardware.snapshot().sinks.back().channels == Names{"mono"});
    REQUIRE(post("remap", remap("bad remix=yes")).status == 400);
    REQUIRE(post("remap", remap("bad", {"aux7"})).status == 400);
    REQUIRE(post("remap", remap("bad", {"rear-left remix=yes"})).status == 400);
    REQUIRE(post("remap", remap(std::string(101, 'x'))).status == 400);
    body["description"] = std::string(201, 'x');
    REQUIRE(post("remap", body).status == 400);
    body["description"] = "Desk";
    body["remix_explicit"] = true;
    body["remix"] = true;
    REQUIRE(post("remap", body).status == 400);
    REQUIRE(changes == 1);
    REQUIRE(post("desk/test-tone").status == 200);
    REQUIRE(hardware.target == master);
    REQUIRE(hardware.channel == "rear-left");
    hardware.result = ToneResult::Busy;
    REQUIRE(post("desk/test-tone").status == 409);
    hardware.result = ToneResult::Unavailable;
    REQUIRE(post("desk/test-tone").status == 503);
}

TEST_CASE_METHOD(Sinks, "PipeWire remap and combine sinks follow their owner modules") {
    hardware.adjust = [](AudioSnapshot& audio) {
        for (auto& sink : audio.sinks) sink.driver = "PipeWire";
    };
    REQUIRE(post("remap", remap("desk", {"rear-left", "rear-right"})).status == 200);
    REQUIRE(post("combine", {{"name", "rooms"}, {"slaves", {"desk", usb}}}).status == 200);
    auto before = hardware.snapshot();
    REQUIRE(hardware.set_sink_volume("desk", 42));
    auto sinks = list()["sinks"];
    REQUIRE(sinks.size() == 2);
    for (auto& item : sinks) {
        auto sink = live_sink(before, item.at("name"));
        REQUIRE(sink);
        REQUIRE(item["loaded"] == true);
        REQUIRE(item["module_index"] == sink->owner_module);
        REQUIRE(item["live_volume"] == (sink->name == "desk" ? 42 : sink->volume));
    }
    REQUIRE(post("desk/reload").status == 200);
    auto after = hardware.snapshot();
    REQUIRE(after.modules.size() == 2);
    for (auto& [index, module] : before.modules) REQUIRE_FALSE(after.modules.contains(index));
    REQUIRE(api.request("DELETE", "/api/sinks/rooms", "").status == 200);
    REQUIRE(api.request("DELETE", "/api/sinks/desk", "").status == 200);
    REQUIRE(hardware.snapshot().modules.empty());
}

TEST_CASE_METHOD(Sinks, "Unrelated PipeWire sinks are not claimed or unloaded") {
    REQUIRE(post("remap", remap("desk")).status == 200);
    auto audio = hardware.snapshot();
    auto& sink = audio.sinks.back();
    sink.driver = "PipeWire";
    SECTION("missing owner") { audio.modules.clear(); }
    SECTION("different module") { audio.modules.at(sink.owner_module) = "module-null-sink"; }
    SECTION("hardware card") { sink.card = 1; }
    hardware.adjust = [&](AudioSnapshot& snapshot) { snapshot = audio; };
    auto item = list()["sinks"].front();
    REQUIRE(item["loaded"] == false);
    REQUIRE(item.at("module_index").is_null());
    REQUIRE(item.at("live_volume").is_null());
    REQUIRE(post("desk/reload").status == 409);
    REQUIRE(api.request("DELETE", "/api/sinks/desk", "").status == 409);
    REQUIRE(hardware.MockAudioBackend::snapshot().modules.contains(sink.owner_module));
}

TEST_CASE_METHOD(Sinks, "Batch detects multichannel pairs, suffixes collisions and skips repeats") {
    auto pairs = list()["available_pairs"][master];
    REQUIRE(pairs.size() == 4);
    REQUIRE(post("remap", remap(master + "_fl_fr")).status == 200);
    json batch{{"master_sink", master}, {"pairs", pairs}};
    SECTION("success") {
        REQUIRE(post("remap-batch", batch).status == 200);
        REQUIRE(live_sink(hardware.snapshot(), master + "_fl_fr_2") != nullptr);
        REQUIRE(list()["available_pairs"][master].empty());
        REQUIRE(post("remap-batch", batch).body["names"].empty());
        REQUIRE(changes == 2);
        REQUIRE(list()["sinks"].size() == 5);
    }
    SECTION("partial failure rolls back") {
        hardware.fail_at = 3;
        REQUIRE(post("remap-batch", batch).status == 503);
        REQUIRE(list()["sinks"].size() == 1);
        REQUIRE(hardware.snapshot().sinks.size() == 3);
    }
}

TEST_CASE_METHOD(Sinks, "Remap and combine dependencies reload in order and reject cycles") {
    REQUIRE(post("remap", remap("z", {"rear-left", "rear-right"})).status == 200);
    auto mono = remap("mono", {"front-right"});
    mono["master_sink"] = "z";
    REQUIRE(post("remap", mono).status == 200);
    REQUIRE(post("mono/test-tone").status == 200);
    REQUIRE(hardware.target == master);
    REQUIRE(hardware.channel == "rear-right");
    REQUIRE(post("combine", {{"name", "b"}, {"slaves", {"z", "z"}}}).status == 400);
    REQUIRE(post("combine", {{"name", "b"}, {"slaves", {"z", "unknown"}}}).status == 400);
    REQUIRE(post("combine", {{"name", "b"}, {"slaves", {"z", usb}}}).status == 200);
    auto top = remap("a", {"front-left"});
    top["master_sink"] = "b";
    REQUIRE(post("remap", top).status == 200);
    top["name"] = "z";
    REQUIRE(post("remap", top).status == 400);
    REQUIRE(api.request("DELETE", "/api/sinks/z", "").status == 409);
    hardware.args.clear();
    REQUIRE(post("z/reload").status == 200);
    REQUIRE(hardware.args.size() == 4);
    REQUIRE(hardware.args[0].starts_with("sink_name=z "));
    REQUIRE(hardware.args[1].starts_with("sink_name=b "));
    REQUIRE(hardware.args[2].starts_with("sink_name=a "));
    auto devices = api.request("GET", "/api/devices", "").body;
    json caps;
    for (auto& device : devices) caps[device["sink"]["name"].get<std::string>()] = device["capabilities"];
    REQUIRE(caps["z"]["channels"] == 2);
    REQUIRE(caps["mono"]["channels"] == 1);
    REQUIRE(caps["mono"]["rates"] == caps[master]["rates"]);
    REQUIRE(caps["mono"]["bit_depths"] == caps[master]["bit_depths"]);
    REQUIRE(caps["b"]["inferred"] == true);
    REQUIRE(caps["a"]["rates"] == json::array({48000}));
}

TEST_CASE_METHOD(Sinks, "Custom volume writes and reloads never exceed the saved device limit") {
    REQUIRE(post("remap", remap("desk")).status == 200);
    auto device = api.request("GET", "/api/devices", "").body.back();
    auto path = "/api/devices/" + device["key"].get<std::string>();
    REQUIRE(api.request("PUT", path, R"({"max_volume":35})").status == 200);
    hardware.writes.clear();
    REQUIRE(post("desk/reload").status == 200);
    REQUIRE(hardware.writes == std::vector<unsigned>{35});
    auto result = api.request("PUT", "/api/sinks/desk/volume", R"({"volume":90})");
    REQUIRE(result.status == 200);
    REQUIRE(result.body["volume"] == 35);
    REQUIRE(hardware.writes == std::vector<unsigned>{35, 35});
    REQUIRE(list()["sinks"].front()["volume"] == 35);
}

TEST_CASE_METHOD(Sinks, "Colliding slave identities leave only the affected combine unavailable") {
    std::ofstream(dir / "custom-sinks.yaml")
        << "all:\n  slaves: [old_output, " << master << "]\n"
        << "  slave_identifiers: [{device.bus_path: 'pci-0000:04:00.0'}, {}]\n";
    REQUIRE(post("remap", remap("desk")).status == 200);
    api.apply_saved_settings();
    auto items = list()["sinks"];
    REQUIRE(items[0]["slaves"] == Names{"old_output", master});
    REQUIRE(items[0]["loaded"] == false);
    REQUIRE(items[1]["loaded"] == true);
    REQUIRE(logs->recent({"warn", "audio", "all: duplicate slave " + master}).size() == 1);
    REQUIRE(api.request("GET", "/api/devices", "").status == 200);
    REQUIRE(api.request("DELETE", "/api/sinks/all", "").status == 200);
    REQUIRE(list()["sinks"].size() == 1);
}

TEST_CASE_METHOD(Sinks, "Restore warnings identify the missing master and failed module") {
    std::ofstream(dir / "custom-sinks.yaml")
        << "desk:\n  master_sink: missing\n  master_channel_map: [front-left]\n"
        << "room:\n  master_sink: " << master << "\n  master_channel_map: [front-left]\n";
    hardware.fail_at = 1;
    api.apply_saved_settings();
    REQUIRE(logs->recent({"warn", "audio", "desk: missing master missing"}).size() == 1);
    REQUIRE(logs->recent({"warn", "audio", "room: failed to load"}).size() == 1);
}

TEST_CASE_METHOD(Sinks, "Audio events restore only missing sinks after restart and late USB arrival") {
    REQUIRE(post("remap", remap("desk")).status == 200);
    REQUIRE(post("combine", {{"name", "all"}, {"slaves", {"desk", usb}}}).status == 200);
    api.apply_saved_settings();
    auto audio = hardware.snapshot();
    REQUIRE(hardware.unload_module(live_sink(audio, "all")->owner_module));
    REQUIRE(hardware.unload_module(live_sink(audio, "desk")->owner_module));
    REQUIRE(hardware.set_card_profile(audio.cards.front().name, "off"));
    hardware.args.clear();
    api.apply_saved_settings();
    REQUIRE(hardware.args.size() == 1);
    REQUIRE(logs->recent({"warn", "audio", "all: missing slave " + usb}).size() == 1);
    REQUIRE(hardware.args.front().starts_with("sink_name=desk "));
    REQUIRE(hardware.set_sink_volume("desk", 23));
    REQUIRE(hardware.set_card_profile(audio.cards.front().name, "output:analog-stereo"));
    api.apply_saved_settings();
    api.apply_saved_settings();
    REQUIRE(hardware.args.size() == 2);
    REQUIRE(hardware.args.back().starts_with("sink_name=all "));
    REQUIRE(live_sink(hardware.snapshot(), "desk")->volume == 23);
}

TEST_CASE_METHOD(Sinks, "Advanced startup resolves stale master and slave names and restores volume") {
    REQUIRE(post("remap", remap("desk")).status == 200);
    REQUIRE(post("combine", {{"name", "all"}, {"slaves", {"desk", usb}}}).status == 200);
    auto path = "/api/sinks/desk/volume";
    REQUIRE(api.request("PUT", path, R"({"volume":101})").status == 400);
    REQUIRE(api.request("PUT", path, R"({"volume":30})").status == 200);
    REQUIRE(api.request("PUT", path, R"({"volume":72})").status == 200);
    auto file = dir / "custom-sinks.yaml";
    auto text = read_file(file);
    text.replace(text.find(master), master.size(), "old_pci");
    text.replace(text.find(usb), usb.size(), "old_usb");
    std::ofstream(file) << text;
    auto fresh = std::make_unique<Backend>();
    auto& restored = *fresh;
    bool advanced = true;
    SECTION("basic") { fs::remove(config); advanced = false; }
    SECTION("advanced") {}
    AudioApi restart(config, std::move(fresh), true, [] {}, std::make_shared<LogStore>());
    restart.apply_saved_settings();
    if (!advanced) {
        REQUIRE(restored.args.empty());
        return;
    }
    REQUIRE(restored.args.size() == 2);
    REQUIRE(restored.args[0].find("master=" + master) != std::string::npos);
    REQUIRE(restored.args[1].ends_with("slaves=desk," + usb));
    REQUIRE(restored.snapshot().sinks[2].volume == 72);
}

TEST_CASE_METHOD(Sinks, "Legacy scan and import distinguish missing, unreadable and empty files") {
    auto scan = [&] { return api.request("GET", "/api/sinks/import/scan", ""); };
    auto import = [&] { return post("import", {{"names", {"desk"}}}); };
    REQUIRE(scan().status == 404);
    REQUIRE(scan().body["error"].get<std::string>().find("not found") != std::string::npos);
    REQUIRE(import().status == 404);
    std::ofstream(legacy) << "";
    REQUIRE(scan().status == 200);
    REQUIRE(scan().body["sinks"].empty());
    fs::permissions(legacy, fs::perms::none);
    REQUIRE(scan().status == 503);
    REQUIRE(import().status == 503);
    REQUIRE(import().body["error"].get<std::string>().starts_with("Cannot read default.pa"));
    REQUIRE_FALSE(fs::exists(dir / "custom-sinks.yaml"));
}

TEST_CASE_METHOD(Sinks, "Editing an imported remap preserves explicit remix") {
    std::ofstream(legacy) << "load-module module-remap-sink sink_name=desk master=" << master
                          << " master_channel_map=rear-left remix=yes\n";
    REQUIRE(post("import", {{"names", {"desk"}}}).status == 200);
    REQUIRE(post("remap", remap("desk", {"rear-right"})).status == 200);
    REQUIRE(hardware.args.back().ends_with("remix=yes"));
    REQUIRE(list()["sinks"].front()["remix"] == true);
}

TEST_CASE_METHOD(Sinks, "Legacy import flags unsupported options without dropping active dependencies") {
    auto original = "load-module module-remap-sink sink_name=desk master=" + master +
        " master_channel_map=rear-left\nload-module module-combine-sink sink_name=all slaves=desk," +
        usb + " adjust_time=3\nload-module module-remap-sink sink_name=room master=" + master +
        " master_channel_map=rear-right rate=96000\nload-module module-combine-sink sink_name=wide slaves=" +
        master + "," + usb + " format=s32le\n";
    std::ofstream(legacy) << original;
    auto items = api.request("GET", "/api/sinks/import/scan", "").body["sinks"];
    REQUIRE(items.size() == 4);
    REQUIRE(items[0]["unsupported_option"] == "adjust_time");
    REQUIRE(items[1]["importable"] == true);
    REQUIRE(items[2]["unsupported_option"] == "rate");
    REQUIRE(items[3]["unsupported_option"] == "format");
    for (auto name : {"room", "wide", "all", "desk"})
        REQUIRE(post("import", {{"names", {name}}}).status == 400);
    REQUIRE(hardware.args.empty());
    REQUIRE(read_file(legacy) == original);
    REQUIRE_FALSE(fs::exists(dir / "custom-sinks.yaml"));
}

TEST_CASE_METHOD(Sinks, "Legacy imports protect references in non-importable entries") {
    auto original = "load-module module-remap-sink sink_name=desk master=" + master +
        " master_channel_map=rear-left\n";
    SECTION("reversed combine channel map") {
        original += "load-module module-combine-sink sink_name=all slaves=" + usb +
                    ",desk channel_map=front-right,front-left\n";
    }
    SECTION("unsupported remap layout") {
        original += "load-module module-remap-sink sink_name=left master=desk channel_map=front-left\n";
    }
    SECTION("other active module") {
        original += "load-module module-loopback sink=desk\n";
    }
    SECTION("default output") {
        original += "set-default-sink desk\n";
    }
    std::ofstream(legacy) << original;
    auto result = post("import", {{"names", {"desk"}}});
    REQUIRE(result.status == 400);
    REQUIRE(result.body["error"].get<std::string>().find("desk") != std::string::npos);
    REQUIRE(hardware.args.empty());
    REQUIRE_FALSE(fs::exists(dir / "custom-sinks.yaml"));
    REQUIRE(read_file(legacy) == original);
}

TEST_CASE_METHOD(Sinks, "Legacy imports cannot strand active combine or remap dependents") {
    auto original = "load-module module-remap-sink sink_name=desk master=" + master +
        " master_channel_map=rear-left\nload-module module-combine-sink sink_name=all slaves=desk," +
        usb + "\nload-module module-remap-sink sink_name=left master=all master_channel_map=front-left\n";
    std::ofstream(legacy) << original;
    REQUIRE(post("import", {{"names", {"desk"}}}).status == 400);
    REQUIRE(post("import", {{"names", {"desk", "all"}}}).status == 400);
    REQUIRE(hardware.args.empty());
    REQUIRE_FALSE(fs::exists(dir / "custom-sinks.yaml"));
    REQUIRE(read_file(legacy) == original);
    REQUIRE(post("import", {{"names", {"all", "left", "desk"}}}).status == 200);
    REQUIRE(list()["sinks"].size() == 3);
    REQUIRE(DefaultPa(legacy).sinks.empty());
}

TEST_CASE_METHOD(Sinks, "Legacy import comments only selected physical lines after saving YAML") {
    auto original = "load-module module-remap-sink sink_name=desk master=" + master + " \\\n"
        "  master_channel_map=rear-left channel_map=mono remix=yes sink_properties=\"device.description='My Desk'\"\n"
        "# untouched\nload-module module-combine-sink sink_name=all slaves=" + master + "," + usb + "\n";
    std::ofstream(legacy) << original;
    auto scan = [&] { return api.request("GET", "/api/sinks/import/scan", "").body["sinks"]; };
    REQUIRE(scan().size() == 2);
    REQUIRE(scan().back()["description"] == "My Desk");
    bool writable = true;
    SECTION("read only") { fs::permissions(legacy, fs::perms::owner_read); writable = false; }
    SECTION("writable") {}
    auto result = post("import", {{"names", {"desk"}}});
    REQUIRE(result.status == 200);
    REQUIRE(result.body["file_updated"] == writable);
    REQUIRE(list()["sinks"].front()["remix"] == true);
    REQUIRE(hardware.args.front().ends_with("remix=yes"));
    if (!writable) {
        REQUIRE(read_file(legacy) == original);
        REQUIRE(scan().back()["already_present"] == true);
        return;
    }
    REQUIRE(scan().size() == 1);
    REQUIRE(read_file(legacy).starts_with("# [MRA-IMPORTED] load-module"));
    REQUIRE(read_file(legacy).find("\n# [MRA-IMPORTED]   master_channel_map") != std::string::npos);
    REQUIRE(post("import", {{"names", {"all"}}}).status == 200);
    REQUIRE(read_file(legacy.string() + ".mra-backup") == original);
    REQUIRE(scan().empty());
}
