#include "mqtt_bridge.h"
#include "settings.h"
#include <catch2/catch_test_macros.hpp>
#include <fstream>

using nlohmann::json;
using namespace manager;

TEST_CASE("Retained messages are deduplicated, retried on failure and cleared on removal") {
    RetainedPublishCache cache;
    Publications sent;
    int mid = 0;
    auto publish = [&](auto& topic, auto& value) {
        sent.emplace(topic, value);
        return value == "failed" ? 0 : ++mid;
    };
    cache.update({{"state", "on"}, {"config", "old"}}, publish);
    REQUIRE(sent.size() == 2);
    sent.clear();
    cache.update({{"state", "on"}, {"config", "old"}}, publish);
    REQUIRE(sent.empty());
    cache.update({{"state", "failed"}}, publish);
    REQUIRE(sent.at("config").empty());
    cache.acknowledge(mid);
    sent.clear();
    cache.update({{"state", "failed"}}, publish);
    REQUIRE(sent == Publications{{"state", "failed"}});
}

TEST_CASE("MQTT reconnect replays active devices and retries unacknowledged removals") {
    RetainedPublishCache cache;
    Publications sent;
    int mid = 0;
    auto publish = [&](auto& topic, auto& payload) {
        sent[topic] = payload;
        return ++mid;
    };
    cache.update({{"bridge", "online"}, {"player", "desk"}}, publish);
    sent.clear();
    cache.invalidate();
    cache.update({{"bridge", "online"}}, publish);
    REQUIRE(sent == Publications{{"bridge", "online"}, {"player", ""}});
    sent.clear();
    cache.update({{"bridge", "online"}}, publish);
    REQUIRE(sent.empty());
    cache.invalidate();
    cache.update({{"bridge", "online"}}, publish);
    REQUIRE(sent.at("player").empty());
    int removal = mid - 1;
    cache.update({{"bridge", "online"}, {"player", "desk"}}, publish);
    REQUIRE(sent.at("player") == "desk");
    cache.acknowledge(removal);
    sent.clear();
    cache.update({}, publish);
    REQUIRE(sent == Publications{{"bridge", ""}, {"player", ""}});
    REQUIRE_FALSE(cache.empty());
    cache.acknowledge(mid - 1);
    cache.acknowledge(mid);
    REQUIRE(cache.empty());
}

TEST_CASE("MQTT topic changes and disabling clean up the previous installation's retained data") {
    auto state = json::parse(R"({"mode":"advanced","ready":true,"mock_hardware":true,
        "ingress_only":true,"read_only":false,"triggers":{"boards":[]}})");
    auto players = json::parse(R"([{"id":"desk"}])");
    MqttTopics topics{"ha", "audio", "kitchen"};
    RetainedPublishCache cache;
    Publications broker;
    int mid = 0;
    auto publish = [&](auto& topic, auto& payload) {
        if (payload.empty()) broker.erase(topic);
        else broker[topic] = payload;
        return ++mid;
    };
    cache.update(discover(topics, state, players).retained, publish);
    auto previous = broker;
    SECTION("discovery prefix changes") { topics.prefix = "new-ha"; }
    SECTION("base topic changes") { topics.base = "new-audio"; }
    SECTION("reset removes advanced players") {
        players.clear();
        state["mode"] = "basic";
    }
    SECTION("disabled while offline") {
        cache.invalidate();
        cache.update({}, publish);
        REQUIRE(broker.empty());
        return;
    }
    auto expected = discover(topics, state, players).retained;
    REQUIRE(previous != expected);
    cache.invalidate();
    cache.update(expected, publish);
    REQUIRE(broker == expected);
}

TEST_CASE("HA device discovery maps commands only to known players and trigger channels") {
    auto status = json::parse(R"({
        "ready":true,"mock_hardware":false,"ingress_only":true,"read_only":false,"mode":"advanced",
        "triggers":{"boards":[{"id":"HID:ABCDEF01","connected":true,"channels":[
            {"power":true,"override":false,"scheduled_off_time":123}]}]}})");
    auto players = json::parse(R"([{"id":"desk","name":"Desk","state":"playing",
        "server_name":"MA","raw":{"clock_synced":"1","reconnect_attempts":"2","pin":"private"},
        "output_delay_ms":55}])");
    MqttTopics topics{"ha", "test", "kitchen"};
    auto ha = discover(topics, status, players);
    auto components = [&](std::string id) {
        auto payload = json::parse(ha.retained.at("ha/device/kitchen_" + id + "/config"));
        REQUIRE(payload["device"]["identifiers"][0] == "kitchen_" + id);
        REQUIRE(payload["availability_topic"] == "test/kitchen/bridge/availability");
        return payload.at("components");
    };
    auto bridge = components("mra_bridge_addon");
    REQUIRE(bridge.size() == 5);
    REQUIRE(bridge.at("mra_bridge_addon_ready")["platform"] == "binary_sensor");
    auto player = components("mra_player_desk");
    REQUIRE(player.size() == 7);
    auto offset = player.at("mra_player_desk_offset");
    REQUIRE(offset["platform"] == "number");
    REQUIRE(offset["max"] == 5000);
    auto state = json::parse(ha.retained.at("test/kitchen/mra_player_desk/state"));
    REQUIRE(state["offset"] == 55);
    REQUIRE(state["clock_synced"] == "ON");
    REQUIRE(state.dump().find("private") == std::string::npos);
    auto topic = offset.at("command_topic").get<std::string>();
    auto delay = ha.command(topic, "5000").value();
    REQUIRE(delay.method == "PUT");
    REQUIRE(delay.path == "/api/players/desk/offset");
    REQUIRE(delay.body["offset"] == 5000);
    REQUIRE(ha.command(topic, "15.0").value().body["offset"] == 15);
    for (auto value : {"-1", "5001", "1x", "", "999999999999999"})
        REQUIRE_FALSE(ha.command(topic, value));
    auto restart = ha.command(player.at("mra_player_desk_restart").at("command_topic"), "PRESS").value();
    REQUIRE(restart.method == "POST");
    REQUIRE(restart.path == "/api/players/desk/restart");
    REQUIRE_FALSE(ha.command("test/kitchen/mra_player_missing/restart/set", "PRESS"));
    auto amp = components("mra_amp_HID_ABCDEF01_1");
    REQUIRE(amp.size() == 4);
    auto sw = amp.at("mra_amp_HID_ABCDEF01_1_override");
    REQUIRE(sw["platform"] == "switch");
    auto on = ha.command(sw.at("command_topic"), "ON").value();
    REQUIRE(on.path == "/api/triggers/boards/HID:ABCDEF01/1/override");
    REQUIRE(on.body["enabled"] == true);
    REQUIRE(ha.command(sw.at("command_topic"), "OFF").value().body["enabled"] == false);
    REQUIRE_FALSE(ha.command(sw.at("command_topic"), "toggle"));

    SECTION("Basic Mode keeps telemetry but cannot command players") {
        status["mode"] = "basic";
    }
    SECTION("standalone only publishes commands with write access") {
        status["ingress_only"] = false;
        REQUIRE_FALSE(discover(topics, status, players).routes.empty());
        status["read_only"] = true;
    }
    ha = discover(topics, status, players);
    REQUIRE(ha.routes.empty());
    auto sensors = components("mra_player_desk");
    REQUIRE(sensors.contains("mra_player_desk_state"));
    REQUIRE_FALSE(sensors.contains("mra_player_desk_offset"));
    REQUIRE_FALSE(sensors.contains("mra_player_desk_restart"));
    auto zone = components("mra_amp_HID_ABCDEF01_1");
    REQUIRE(zone.contains("mra_amp_HID_ABCDEF01_1_power"));
    REQUIRE_FALSE(zone.contains("mra_amp_HID_ABCDEF01_1_override"));
}

TEST_CASE("Installations sharing MQTT settings have disjoint discovery, state and controls") {
    char dir[] = "/tmp/mqtt-id-XXXXXX";
    std::filesystem::path root = mkdtemp(dir);
    MqttTopics first{"ha", "audio", mqtt_installation(root / "a")};
    MqttTopics second{"ha", "audio", mqtt_installation(root / "b")};
    REQUIRE(mqtt_installation(root / "a") == first.installation);
    std::filesystem::remove_all(root);
    auto status = json::parse(R"({"mode":"advanced","ready":true,"mock_hardware":true,
        "ingress_only":true,"read_only":false,"triggers":{"boards":[]}})");
    auto players = json::parse(R"([{"id":"basic"}])");
    auto a = discover(first, status, players);
    auto b = discover(second, status, players);
    for (const auto& [topic, value] : a.retained) {
        REQUIRE_FALSE(b.retained.contains(topic));
        if (!topic.ends_with("/config")) continue;
        auto other = topic;
        other.replace(other.find(first.installation), first.installation.size(), second.installation);
        auto left = json::parse(value);
        auto right = json::parse(b.retained.at(other));
        REQUIRE(left["device"]["identifiers"] != right["device"]["identifiers"]);
        for (auto& [key, component] : left["components"].items())
            REQUIRE(component["unique_id"] != right["components"].at(key)["unique_id"]);
    }
    for (const auto& [topic, path] : a.routes) REQUIRE_FALSE(b.routes.contains(topic));
}

TEST_CASE("MQTT environment overrides YAML without exposing credentials in status") {
    char dir[] = "/tmp/mqtt-XXXXXX";
    std::filesystem::path root = mkdtemp(dir);
    std::filesystem::create_directory(root / "advanced");
    auto file = root / "advanced/mqtt.yaml";
    std::ofstream(file) << "host: saved\nport: 1884\nusername: user\npassword: saved-password\n";
    struct Environment {
        std::map<std::string, std::optional<std::string>> previous;
        void set(const char* key, const char* value) {
            previous.emplace(key, std::getenv(key) ? std::optional<std::string>(std::getenv(key)) : std::nullopt);
            setenv(key, value, 1);
        }
        ~Environment() {
            for (auto& [key, value] : previous)
                if (value) setenv(key.c_str(), value->c_str(), 1);
                else unsetenv(key.c_str());
        }
    } env;
    env.set("MQTT_ENABLED", "true");
    env.set("MQTT_HOST", "localhost");
    env.set("MQTT_PASSWORD", "env-password");
    env.set("MQTT_USE_TLS", "1");
    auto config = mqtt_config(file);
    REQUIRE(config["port"] == 1884);
    REQUIRE(config["username"] == "user");
    REQUIRE(config["password"] == "env-password");
    REQUIRE(config["use_tls"] == true);
    env.set("MQTT_PORT", "8883");
    boost::asio::io_context io;
    MqttBridge bridge(io, {}, {});
    bridge.reload(file);
    REQUIRE(bridge.status()["broker"] == "localhost:8883");
    REQUIRE(bridge.status().dump().find("env-password") == std::string::npos);
    env.set("MQTT_HOST", "user:env-password@localhost");
    bridge.reload(file);
    REQUIRE(bridge.status()["status"] == "error");
    REQUIRE(bridge.status().dump().find("env-password") == std::string::npos);
    std::filesystem::remove_all(root);
}
