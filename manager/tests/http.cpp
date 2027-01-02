#include "http_server.h"
#include "atomic_yaml.h"
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>
#include <future>
#include <fstream>
#include <sstream>
#include <thread>
#include <zlib.h>

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using asio::ip::tcp;
using nlohmann::json;

template<bool Ingress, bool Token = false, bool Local = false>
struct HttpFixture {
    using Setup = std::function<void(const std::filesystem::path&)>;
    explicit HttpFixture(Setup setup = {}) : setup(std::move(setup)) {}
    Setup setup;
    asio::io_context io, client;
    std::shared_ptr<manager::LogStore> logs = std::make_shared<manager::LogStore>();
    char data[32] = "/tmp/manager-http-XXXXXX";
    std::shared_ptr<manager::ProcessSupervisor> supervisor =
        std::make_shared<manager::ProcessSupervisor>(io, logs, [](int) {});
    manager::ManagedProcessSpec player() {
        if (setup) setup(data);
        if (Token) manager::AtomicYaml::write_text(std::filesystem::path(data) / "token", "test-admin", 0600);
        manager::ManagedProcessSpec spec;
        spec.id = spec.name = "basic";
        spec.executable = std::string(data) + "/fake-player";
        manager::AtomicYaml::write_text(spec.executable,
            "#!/bin/sh\necho 'Pairing code: 012345' >&2\nexec sleep 60\n", 0700);
        spec.state_dir = std::filesystem::path(data) / "state";
        spec.control_socket = std::filesystem::path(data) / "run/socket/control.sock";
        return spec;
    }
    manager::HttpServer server{io, {.port = 0, .data = mkdtemp(data), .run = std::filesystem::path(data) / "run",
                                    .default_pa = std::filesystem::path(data) / "legacy.pa",
                                    .ingress_only = Ingress,
                                    .mock_hardware = true,
                                    .allow_local_admin = Local,
                                    .web_token_file = Token ? std::filesystem::path(data) / "token" : std::filesystem::path{},
                                    .basic_conf = std::filesystem::path(data) / "basic.conf",
                                    .basic = player()}, logs, supervisor};
    tcp::endpoint endpoint{asio::ip::address_v4::loopback(), server.port()};
    std::jthread worker{[this] { io.run(); }};
    std::string authorization, cookie, origin;
    ~HttpFixture() {
        io.stop();
        worker.join();
        std::filesystem::remove_all(data);
    }

    http::response<http::string_body> get(std::string_view path, bool denied = false,
                                          http::verb method = http::verb::get, std::string body = {}) {
        tcp::socket socket(client);
        if (denied) {
            socket.open(tcp::v4());
            socket.bind({asio::ip::make_address("127.0.0.2"), 0});
        }
        socket.connect(endpoint);
        http::request<http::string_body> request(method, path, 11);
        request.body() = std::move(body);
        request.prepare_payload();
        request.set(http::field::host, "localhost");
        if (!authorization.empty()) request.set(http::field::authorization, authorization);
        if (!cookie.empty()) request.set(http::field::cookie, cookie);
        if (!origin.empty()) request.set(http::field::origin, origin);
        request.set("X-Ingress-Path", "/api/hassio_ingress/example");
        request.set("X-Forwarded-For", "172.30.32.2");
        http::write(socket, request);
        beast::flat_buffer buffer;
        http::response<http::string_body> response;
        http::read(socket, buffer, response);
        return response;
    }
};
using Fixture = HttpFixture<true>;
using Standalone = HttpFixture<false>;
using Locked = HttpFixture<false, true>;
using LocalAdmin = HttpFixture<false, false, true>;

TEST_CASE_METHOD(Locked, "Standalone Bearer access is per request and protects diagnostics and scans") {
    auto status = json::parse(get("/api/status").body());
    REQUIRE(status["read_only"] == true);
    REQUIRE(status["auth_required"] == true);
    REQUIRE(status["authenticated"] == false);
    REQUIRE(get("/api/health").result_int() == 200);
    REQUIRE(get("/").result_int() == 200);
    for (auto path : {"/api/diagnostics/download?id=1", "/api/diagnostics/stream",
                      "/api/sinks/import/scan", "/api/sinks/import%2Fscan"})
        REQUIRE(get(path).result_int() == 401);
    for (auto method : {http::verb::post, http::verb::put, http::verb::delete_})
        REQUIRE(get("/api/players", false, method).result_int() == 401);
    for (auto wrong : {"Bearer test-admi", "Bearer test-admin1", "Basic test-admin", "Bearer test-admiN"}) {
        authorization = wrong;
        REQUIRE(get("/api/logs", false, http::verb::delete_).result_int() == 401);
    }
    authorization = "Bearer test-admin";
    REQUIRE(get("/api/logs", false, http::verb::delete_).result_int() == 200);
    REQUIRE(json::parse(get("/api/status").body())["read_only"] == false);
    auto report = get("/api/diagnostics/download");
    REQUIRE(report.result_int() == 200);
    REQUIRE(report.body().find("test-admin") == std::string::npos);
    authorization.clear();
    REQUIRE(get("/api/diagnostics/download").result_int() == 401);
}

TEST_CASE_METHOD(Locked, "Standalone session cookies are opaque and revoked on logout") {
    REQUIRE(get("/api/auth/login", false, http::verb::post, R"({"token":"wrong"})").result_int() == 401);
    auto login = get("/api/auth/login", false, http::verb::post, R"({"token":"test-admin"})");
    REQUIRE(login.result_int() == 200);
    std::string header(login[http::field::set_cookie]);
    REQUIRE(header.find("HttpOnly") != std::string::npos);
    REQUIRE(header.find("SameSite=Strict") != std::string::npos);
    REQUIRE(header.find("test-admin") == std::string::npos);
    cookie = "unrelated=a; " + header.substr(0, header.find(';'));
    REQUIRE(json::parse(get("/api/auth/status").body())["authenticated"] == true);
    REQUIRE(get("/api/logs/download").body().find("test-admin") == std::string::npos);
    REQUIRE(get("/api/logs", false, http::verb::delete_).result_int() == 200);
    REQUIRE(get("/api/auth/logout", false, http::verb::post).result_int() == 200);
    REQUIRE(get("/api/logs", false, http::verb::delete_).result_int() == 401);
}

TEST_CASE_METHOD(LocalAdmin, "Local admin enables standalone writes but not cross-origin posts") {
    auto status = json::parse(get("/api/status").body());
    REQUIRE(status["auth_required"] == false);
    REQUIRE(status["read_only"] == false);
    REQUIRE(get("/api/logs", false, http::verb::delete_).result_int() == 200);
    origin = "http://other.example";
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 403);
}

TEST_CASE("Standalone local admin requires an explicit loopback bind unless token protected") {
    char app[] = "manager", local[] = "--allow-local-admin", host[] = "--listen-host";
    char any[] = "0.0.0.0", ipv6[] = "::1", flag[] = "--web-token-file", file[] = "/run/token";
    char* args[] = {app, local, host, any, flag, file};
    REQUIRE(manager::ConfigPaths::parse(2, args).writable());
    REQUIRE_THROWS_AS(manager::ConfigPaths::parse(4, args), std::invalid_argument);
    REQUIRE(manager::ConfigPaths::parse(6, args).token_required());
    args[3] = ipv6;
    REQUIRE(manager::ConfigPaths::parse(4, args).writable());
}

TEST_CASE_METHOD(Fixture, "Broken trigger configuration does not abort player startup") {
    auto root = std::filesystem::path(data);
    std::ofstream(root / "basic.conf") << "name = Lounge\n";
    std::filesystem::create_directories(root / "advanced");
    std::ofstream(root / "advanced/triggers.yaml") << "boards: [https://private.example/token";
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    auto status = json::parse(get("/api/status").body());
    REQUIRE(status["startup"].back() == "mqtt");
    REQUIRE(status["triggers_ready"] == false);
    REQUIRE(status["trigger_error"].get<std::string>().find("triggers.yaml") != std::string::npos);
    REQUIRE(json::parse(get("/api/players").body()).front()["running"] == true);
    auto response = get("/api/triggers");
    REQUIRE(response.result_int() == 503);
    REQUIRE(json::parse(response.body())["error"] == status["trigger_error"]);
    REQUIRE(get("/api/logs").body().find("private.example") == std::string::npos);
    REQUIRE(get("/api/mode/reset", false, http::verb::post).result_int() == 200);
}

TEST_CASE_METHOD(Standalone, "All relay mutations require ingress") {
    for (auto path : {"/api/triggers/enabled", "/api/triggers/boards/VIRTUAL:12345678",
                      "/api/triggers/boards/VIRTUAL:12345678/1/override"})
        REQUIRE(get(path, false, http::verb::put, "{}").result_int() == 403);
    for (auto path : {"/api/triggers/boards", "/api/triggers/boards/VIRTUAL:12345678/reconnect",
                      "/api/triggers/boards/VIRTUAL:12345678/1/test"})
        REQUIRE(get(path, false, http::verb::post, "{}").result_int() == 403);
    REQUIRE(get("/api/triggers/boards/VIRTUAL:12345678", false, http::verb::delete_).result_int() == 403);
}

TEST_CASE_METHOD(Fixture, "Trigger API drives mock boards without publishing webhook secrets") {
    std::ofstream(std::filesystem::path(data) / "basic.conf") << "name = Lounge\n";
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    REQUIRE(get("/api/triggers/enabled", false, http::verb::put, R"({"enabled":true})").result_int() == 200);
    auto added = get("/api/triggers/boards", false, http::verb::post,
        R"({"type":"virtual","channel_count":1,"channels":[{"webhook_on_url":"https://user:secret@example.org/key?token=private"}]})");
    REQUIRE(added.result_int() == 200);
    auto id = json::parse(added.body())["boards"][0]["id"].get<std::string>();
    id.replace(id.find(':'), 1, "%3A");
    auto path = "/api/triggers/boards/" + id;
    REQUIRE(get(path + "/1/test", false, http::verb::post, R"({"on":true})").result_int() == 200);
    auto status = get("/api/status").body();
    REQUIRE(json::parse(status)["triggers"]["boards"][0]["channels"][0]["power"] == true);
    REQUIRE(status.find("secret") == std::string::npos);
    REQUIRE(status.find("private") == std::string::npos);
    auto diagnostics = get("/api/diagnostics/download").body();
    REQUIRE(json::parse(diagnostics)["triggers"]["boards"][0]["type"] == "virtual");
    REQUIRE(diagnostics.find("example.org") == std::string::npos);
    REQUIRE(get(path, false, http::verb::delete_).result_int() == 200);
    REQUIRE(get("/api/mode/reset", false, http::verb::post).result_int() == 200);
}

TEST_CASE_METHOD(Fixture, "Playback datagrams drive timers and sink deletion removes the mapping") {
    auto root = std::filesystem::path(data);
    std::ofstream(root / "basic.conf") << "name = Lounge\noutput = pulse:desk\n";
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    auto master = json::parse(get("/api/devices").body()).back()["sink"]["name"];
    json sink{{"name", "desk"}, {"master_sink", master}, {"master_channel_map", {"rear-left"}}};
    REQUIRE(get("/api/sinks/remap", false, http::verb::post, sink.dump()).result_int() == 200);
    auto ready = [&] {
        for (int i = 0; i < 100; ++i) {
            if (get("/api/triggers/enabled", false, http::verb::put, R"({"enabled":true})").result_int() == 200)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    REQUIRE(ready());
    REQUIRE(get("/api/triggers/boards", false, http::verb::post,
        R"({"type":"virtual","channel_count":1,"channels":[{"custom_sink_names":["desk"],"on_delay_seconds":0.1,"off_delay_seconds":0}]})").result_int() == 200);
    auto channel = [&] { return json::parse(get("/api/triggers").body())["boards"][0]["channels"][0]; };
    auto event = [&](std::string action, bool expected) {
        manager::TriggerEvents::send(root / "run/trigger-events.sock", "basic", action);
        for (int i = 0; i < 100; ++i) {
            if (channel()["power"] == expected) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    REQUIRE(event("start", true));
    REQUIRE(event("stop", false));
    REQUIRE(get("/api/sinks/desk", false, http::verb::delete_).result_int() == 200);
    REQUIRE(channel()["custom_sink_names"].empty());
}

TEST_CASE_METHOD(Standalone, "Observability and settings mutations require ingress") {
    REQUIRE(get("/api/devices/dac/hid-buttons", false, http::verb::put, R"({"enabled":true})").result_int() == 403);
    for (auto path : {"/api/settings", "/api/mqtt"}) {
        REQUIRE(get(path).result_int() == 200);
        REQUIRE(get(path, false, http::verb::put, "{}").result_int() == 403);
    }
    REQUIRE(get("/api/logs", false, http::verb::delete_).result_int() == 403);
}

TEST_CASE_METHOD(Fixture, "Log download redacts credentials and clearing removes history") {
    logs->append({{}, "info", "audio", "manager", "Connected to 192.168.0.15"});
    for (auto secret : {"mqtt://alice:private@host", "password: private word",
                        "Pairing code: 012345", "pending_pin=012345", "PSK=private", "token private"})
        logs->append({{}, "warn", "player", "desk", secret});
    REQUIRE(json::parse(get("/api/logs").body()).size() >= 7);
    auto download = get("/api/logs/download");
    REQUIRE(download[http::field::content_type].starts_with("text/plain"));
    REQUIRE(download[http::field::content_disposition].starts_with("attachment"));
    REQUIRE(download.body().find("Connected to [IPv4]") != std::string::npos);
    for (auto value : {"alice", "private", "012345", "192.168.0.15"})
        REQUIRE(download.body().find(value) == std::string::npos);
    REQUIRE(get("/api/logs", false, http::verb::delete_).result_int() == 200);
    REQUIRE(json::parse(get("/api/logs").body()).empty());
}

TEST_CASE_METHOD(Fixture, "Settings persist without promoting Basic or discarding advanced keys") {
    auto path = std::filesystem::path(data) / "advanced/config.yaml";
    auto put = [&](std::string body) { return get("/api/settings", false, http::verb::put, body); };
    REQUIRE(json::parse(get("/api/settings").body()).at("buffer_ms").is_null());
    for (auto invalid : {R"({"buffer_seconds":1})", R"({"reset_sinks":1})",
                         R"({"buffer_ms":9})", R"({"buffer_ms":2001})", R"({"buffer_ms":10.5})",
                         R"({"base_source_port":65536})", R"({"base_player_port":22})",
                         R"({"advanced_mode":true})", R"({"base_source_port":8928})"})
        REQUIRE(put(invalid).result_int() == 400);
    REQUIRE_FALSE(std::filesystem::exists(path));
    json settings = {{"buffer_ms", 10}, {"reset_sinks", false},
                     {"base_player_port", 9000}, {"base_source_port", 9100}};
    REQUIRE(put(settings.dump()).result_int() == 200);
    REQUIRE_FALSE(manager::AtomicYaml::advanced(path));
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    REQUIRE(json::parse(get("/api/settings").body()) == settings);
    REQUIRE(put(R"({"buffer_ms":2000})").result_int() == 200);
    REQUIRE(manager::AtomicYaml::advanced(path));
    REQUIRE(YAML::LoadFile(path)["base_player_port"].as<int>() == 9000);
    REQUIRE(json::parse(get("/api/players/basic/stats").body())["buffer_ms"] == 2000);
}

TEST_CASE_METHOD(Fixture, "Changing buffer-ms restarts only inheriting players and preserves overrides") {
    auto root = std::filesystem::path(data);
    auto stats = [&](std::string id) { return json::parse(get("/api/players/" + id + "/stats").body()); };
    auto conf = [&](std::string id) {
        std::ifstream input(root / "run/players" / (id + ".conf"));
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    std::ofstream(root / "basic.conf") << "buffer-ms = 150\n";
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    REQUIRE(stats("basic")["buffer_ms"] == 150);
    REQUIRE(get("/api/players", false, http::verb::post,
                R"({"id":"desk","name":"Desk","buffer_ms":300})").result_int() == 201);
    REQUIRE(get("/api/players", false, http::verb::post,
                R"({"id":"hall","name":"Hall"})").result_int() == 201);
    REQUIRE(conf("hall").find("buffer-ms") == std::string::npos);
    auto basic = stats("basic"), desk = stats("desk"), hall = stats("hall");
    REQUIRE(get("/api/settings", false, http::verb::put, R"({"buffer_ms":800})").result_int() == 200);
    REQUIRE(stats("basic")["pid"] != basic["pid"]);
    REQUIRE(stats("hall")["pid"] != hall["pid"]);
    REQUIRE(stats("desk")["pid"] == desk["pid"]);
    REQUIRE(conf("basic").find("buffer-ms = 800\n") != std::string::npos);
    REQUIRE(conf("hall").find("buffer-ms = 800\n") != std::string::npos);
    REQUIRE(conf("desk").find("buffer-ms = 300\n") != std::string::npos);
    REQUIRE(stats("desk")["buffer_ms"] == 300);
    manager::InstanceStore saved({.data = root});
    REQUIRE(saved.load().at("desk").buffer_ms == 300);
    REQUIRE(get("/api/settings", false, http::verb::put, R"({"buffer_ms":null})").result_int() == 200);
    REQUIRE(conf("hall").find("buffer-ms") == std::string::npos);
    REQUIRE(stats("hall").at("buffer_ms").is_null());
    REQUIRE(conf("basic").find("buffer-ms = 150\n") != std::string::npos);
    REQUIRE(get("/api/players/desk", false, http::verb::put, R"({"buffer_ms":9})").result_int() == 400);
    REQUIRE(get("/api/players/desk", false, http::verb::put, R"({"buffer_ms":null})").result_int() == 200);
    REQUIRE(conf("desk").find("buffer-ms") == std::string::npos);
}

TEST_CASE_METHOD(Fixture, "Only supported legacy seconds migrate to milliseconds") {
    auto path = std::filesystem::path(data) / "advanced/config.yaml";
    manager::AtomicYaml::write(path, YAML::Load("advanced_mode: false\nbuffer_seconds: 30"));
    REQUIRE(json::parse(get("/api/settings").body()).at("buffer_ms").is_null());
    manager::AtomicYaml::write(path, YAML::Load("advanced_mode: false\nbuffer_seconds: 1"));
    REQUIRE(json::parse(get("/api/settings").body()).at("buffer_ms") == 1000);
    REQUIRE(get("/api/settings", false, http::verb::put, R"({"buffer_ms":null})").result_int() == 200);
    REQUIRE_FALSE(YAML::LoadFile(path)["buffer_seconds"].IsDefined());
}

TEST_CASE_METHOD(Fixture, "Configuration failures log safe causes without exposing YAML or credentials") {
    auto dir = std::filesystem::path(data) / "advanced";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "mqtt.yaml") << "password: private-password\nport: private-value\n";
    auto read = get("/api/mqtt");
    REQUIRE(read.result_int() == 503);
    REQUIRE(read.body().find("private") == std::string::npos);
    REQUIRE(logs->recent({"error", "config", "mqtt.yaml: Invalid YAML at line 2"}).size() == 1);
    std::filesystem::create_directory(dir / "config.yaml");
    auto write = get("/api/settings", false, http::verb::put, R"({"buffer_ms":500})");
    REQUIRE(write.result_int() == 503);
    REQUIRE(write.body() == read.body());
    REQUIRE(logs->recent({"error", "config", "Cannot update config.yaml: Not a regular file"}).size() == 1);
    std::filesystem::remove_all(dir);
    std::ofstream(dir) << "not a directory";
    REQUIRE(get("/api/mqtt", false, http::verb::put, R"({"password":"private-input"})").result_int() == 503);
    REQUIRE(logs->recent({"error", "config", std::make_error_code(std::errc::not_a_directory).message()}).size() == 1);
    REQUIRE(logs->recent({"", "", "private"}).empty());
}

TEST_CASE_METHOD(Fixture, "MQTT password survives masked and omitted updates") {
    auto status = [&] { return json::parse(get("/api/mqtt/status").body()).at("status"); };
    auto put = [&](json body) { return get("/api/mqtt", false, http::verb::put, body.dump()); };
    REQUIRE(status() == "disabled");
    REQUIRE(put({{"enabled", true}}).result_int() == 400);
    REQUIRE(put({{"port", 0}}).result_int() == 400);
    auto result = put({{"host", "127.0.0.1"}, {"enabled", true}, {"username", "alice"},
                       {"password", "secret word"}, {"port", 8883}, {"use_tls", true},
                       {"discovery_prefix", "ha"}, {"base_topic", "audio"}});
    REQUIRE(result.result_int() == 200);
    REQUIRE(result.body().find("secret word") == std::string::npos);
    auto saved = json::parse(get("/api/mqtt").body());
    REQUIRE_FALSE(saved.contains("password"));
    REQUIRE(saved["password_set"] == true);
    REQUIRE(saved["base_topic"] == "audio");
    auto live = json::parse(get("/api/mqtt/status").body());
    REQUIRE((live["status"] == "connecting" || live["status"] == "error"));
    REQUIRE(live["broker"] == "127.0.0.1:8883");
    REQUIRE(live.dump().find("secret word") == std::string::npos);
    REQUIRE(json::parse(get("/api/status").body())["mqtt"]["broker"] == "127.0.0.1:8883");
    REQUIRE(put(saved).result_int() == 200);
    REQUIRE(put({{"password", "********"}, {"port", 1883}}).result_int() == 200);
    auto path = std::filesystem::path(data) / "advanced/mqtt.yaml";
    REQUIRE(YAML::LoadFile(path)["password"].as<std::string>() == "secret word");
    REQUIRE((std::filesystem::status(path).permissions() & std::filesystem::perms::others_read)
            == std::filesystem::perms::none);
    REQUIRE(put({{"enabled", false}}).result_int() == 200);
    REQUIRE(status() == "disabled");
}

TEST_CASE_METHOD(Fixture, "Ten live diagnostic phases export only safe configuration and stats") {
    namespace fs = std::filesystem;
    auto root = fs::path(data);
    fs::create_directories(root / "state");
    fs::create_directories(root / "advanced");
    for (auto file : {"noise.key", "pairings.json", "lockout.json"})
        std::ofstream(root / "state" / file) << "name: private-state";
    fs::create_symlink(root / "state/noise.key", root / "advanced/line-ins.yaml");
    std::ofstream(root / "advanced/mqtt.yaml") <<
        "host: 10.2.3.4\npassword: &credential private-password\nbase_topic: *credential\n";
    REQUIRE(get("/api/mqtt").result_int() == 503);
    std::ofstream(root / "advanced/players.yaml") <<
        "- name: Kitchen\n  server: http://alice:private@10.2.3.4\n  pending_pin: 012345\n"
        "  pairing_token: private-token\n  psk: private-psk\n  code: 012345\n";
    auto stream = get("/api/diagnostics/stream");
    REQUIRE(stream[http::field::content_type] == "text/event-stream");
    std::istringstream events(stream.body());
    auto event = [&](std::string name) {
        std::string line;
        std::getline(events, line);
        REQUIRE(line == "event: " + name);
        std::getline(events, line);
        REQUIRE(line.starts_with("data: "));
        auto payload = json::parse(line.substr(6));
        std::getline(events, line);
        REQUIRE(line.empty());
        return payload;
    };
    for (int i = 1; i <= 10; ++i) REQUIRE(event("progress")["phase"] == i);
    auto id = event("complete").at("id").get<std::string>();
    fs::remove(root / "advanced/players.yaml");
    REQUIRE(get("/api/diagnostics/stream").result_int() == 200);
    auto download = get("/api/diagnostics/download?id=" + id);
    REQUIRE(download[http::field::content_disposition].starts_with("attachment"));
    auto report = json::parse(download.body());
    REQUIRE(report["configs"]["players.yaml"][0]["name"] == "Kitchen");
    REQUIRE(report["configs"]["mqtt.yaml"]["host"] == "[IPv4]");
    REQUIRE_FALSE(report["configs"].contains("line-ins.yaml"));
    REQUIRE(report["pulse"]["available"] == true);
    for (auto value : {"private", "alice", "012345", "10.2.3.4", "pairings.json", "lockout.json"})
        REQUIRE(download.body().find(value) == std::string::npos);
    REQUIRE_FALSE(json::parse(get("/api/diagnostics/download").body())["configs"].contains("players.yaml"));
}

TEST_CASE("Invalid startup files block promotion and writes without replacing saved players") {
    namespace fs = std::filesystem;
    std::string config = "advanced_mode: true\n";
    std::string players = "- id: existing\n  name: Room\n  identity_guid: saved\n";
    std::string expected = "config.yaml";
    SECTION("unparseable config") { config = "advanced_mode: [\n"; }
    SECTION("invalid mode") { config = "advanced_mode: unknown\n"; }
    SECTION("config is not readable as a file") { config.clear(); }
    SECTION("unparseable players") {
        players += "- id: [\n";
        expected = "players.yaml";
    }
    SECTION("incomplete player after a valid one") {
        players += "- id: broken\n";
        expected = "players.yaml";
    }
    SECTION("invalid saved port") {
        players += "  port: invalid\n";
        expected = "players.yaml";
    }
    Fixture fixture([&](const fs::path& root) {
        fs::create_directories(root / "advanced");
        auto file = root / "advanced/config.yaml";
        if (config.empty()) fs::create_directory(file);
        else std::ofstream(file) << config;
        std::ofstream(root / "advanced/players.yaml") << players;
    });
    auto status = json::parse(fixture.get("/api/status").body());
    REQUIRE(status["mode"] == "error");
    REQUIRE(status["startup"].back() == "failed");
    REQUIRE(status["startup_error"].get<std::string>().find(expected) != std::string::npos);
    REQUIRE_FALSE(fixture.logs->recent({"error", "advanced", ""}).empty());
    for (auto path : {"/api/mode/promote", "/api/mode/reset", "/api/players", "/api/line-ins"}) {
        auto result = fixture.get(path, false, http::verb::post);
        REQUIRE(result.result_int() == 503);
        REQUIRE(json::parse(result.body())["error"] == status["startup_error"]);
    }
    std::ifstream original(fs::path(fixture.data) / "advanced/players.yaml");
    REQUIRE(std::string(std::istreambuf_iterator<char>(original), {}) == players);
}

TEST_CASE_METHOD(Fixture, "Failed launches report the instance id and the underlying filesystem error") {
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    for (std::string id : {"desk", "turntable"}) {
        std::filesystem::create_directory(std::filesystem::path(data) / "run/players" / (id + ".conf"));
        json body = {{"name", "Room"}, {"id", id}};
        bool source = id == "turntable";
        if (source) body["source"] = "alsa_input.usb-LineIn";
        auto result = get(source ? "/api/line-ins" : "/api/players", false, http::verb::post, body.dump());
        REQUIRE(result.result_int() == 503);
        auto errors = logs->recent({"error", "advanced", id});
        REQUIRE(errors.size() == 1);
        REQUIRE(errors.front().source == id);
        REQUIRE(errors.front().message.find("rename") != std::string::npos);
    }
}

TEST_CASE_METHOD(Standalone, "Standalone cannot mutate modes, players or line-ins") {
    for (auto path : {"/api/mode/promote", "/api/mode/reset", "/api/players",
                      "/api/players/desk/start", "/api/line-ins", "/api/line-ins/usb/pair"})
        REQUIRE(get(path, false, http::verb::post).result_int() == 403);
    REQUIRE(get("/api/players/desk/mute", false, http::verb::put).result_int() == 403);
    REQUIRE(get("/api/line-ins/usb", false, http::verb::delete_).result_int() == 403);
}

TEST_CASE_METHOD(Fixture, "Promotion, private instances, and reset preserve Basic identity") {
    namespace fs = std::filesystem;
    auto root = fs::path(data);
    auto state = root / "state";
    auto config = root / "advanced/config.yaml";
    fs::create_directories(state);
    std::ofstream(state / "identity") << "existing";
    std::ofstream(root / "basic.conf") << "name = Lounge\noutput = pulse\nhook-start = echo hello\n";
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    REQUIRE(manager::AtomicYaml::advanced(config));
    REQUIRE(json::parse(get("/api/startup").body()) ==
        json::array({"profiles","sinks","sinkreset","devices","players","lineins","triggers","hidbuttons","mqtt"}));
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 409);
    auto saved = YAML::LoadFile(root / "advanced/players.yaml");
    REQUIRE(saved[0]["state_dir_override"].as<std::string>() == state.string());
    REQUIRE(saved[0]["name"].as<std::string>() == "Lounge");
    std::ifstream conf(root / "run/players/basic.conf");
    std::string contents(std::istreambuf_iterator<char>(conf), {});
    REQUIRE(contents.find("--trigger basic start; echo hello") != contents.npos);
    REQUIRE(contents.find("manufacturer = Open Home Foundation") != contents.npos);
    REQUIRE(contents.find("product-name = Local Audio") != contents.npos);
    auto created = get("/api/players", false, http::verb::post,
        R"({"id":"desk","name":"Desk","server":"ws://override"})");
    REQUIRE(created.result_int() == 201);
    REQUIRE(created.body().find("ws://override") == std::string::npos);
    std::ifstream desk_conf(root / "run/players/desk.conf");
    REQUIRE(std::string(std::istreambuf_iterator<char>(desk_conf), {}).find("server = ws://override")
            != std::string::npos);
    auto desk = json::parse(created.body());
    auto dir = state / "players" / desk["identity_guid"].get<std::string>();
    REQUIRE(fs::status(dir).permissions() == fs::perms::owner_all);
    REQUIRE(fs::status(root / "run/players/desk.conf").permissions() ==
            (fs::perms::owner_read | fs::perms::owner_write));
    REQUIRE(desk["port"] == 8929);
    REQUIRE_FALSE(desk.contains("pairing_port"));
    REQUIRE_FALSE(saved[0]["pairing_port"].IsDefined());
    REQUIRE(get("/api/players", false, http::verb::post,
                R"({"name":"Injected\nhook-start = echo bad"})").result_int() == 400);
    REQUIRE(get("/api/players/desk", false, http::verb::put,
                R"({"name":"Room","auto_resume":true})").result_int() == 200);
    auto stats = json::parse(get("/api/players/desk/stats").body());
    REQUIRE(stats["name"] == "Room");
    REQUIRE(stats["identity_guid"] == desk["identity_guid"]);
    REQUIRE(get("/api/players/desk/stop", false, http::verb::post).result_int() == 200);
    REQUIRE_FALSE(json::parse(get("/api/players/desk/stats").body())["running"].get<bool>());
    REQUIRE(get("/api/players/desk/start", false, http::verb::post).result_int() == 200);
    REQUIRE(get("/api/players/desk", false, http::verb::delete_).result_int() == 200);
    REQUIRE_FALSE(fs::exists(dir));
    REQUIRE(get("/api/players/basic", false, http::verb::delete_).result_int() == 200);
    REQUIRE(fs::exists(state / "identity"));
    bool archive = true;
    SECTION("archives by default") {}
    SECTION("removes on request") { archive = false; }
    REQUIRE(get("/api/mode/reset", false, http::verb::post,
                archive ? "" : R"({"archive":false})").result_int() == 200);
    REQUIRE_FALSE(fs::exists(config.parent_path()));
    REQUIRE(fs::exists(state / "identity"));
    bool found = false;
    for (auto& entry : fs::directory_iterator(root))
        if (entry.path().filename().string().starts_with("advanced-")) found = true;
    REQUIRE(found == archive);
    REQUIRE(json::parse(get("/api/status").body())["basic_player"]["running"] == true);
}

struct FakeControl {
    using Local = asio::local::stream_protocol;
    asio::io_context io;
    Local::acceptor listener;
    std::atomic<bool> pending{true}, played{};
    std::mutex mutex;
    std::vector<std::string> commands;
    std::string state;
    std::jthread thread;
    explicit FakeControl(std::string path, std::string state = "unknown")
        : listener(io, Local::endpoint(path)), state(std::move(state)) {
        accept();
        thread = std::jthread([this] { io.run(); });
    }
    ~FakeControl() { io.stop(); thread.join(); }
    void accept() {
        listener.async_accept([this](auto ec, Local::socket peer) {
            if (ec) return;
            std::string request;
            boost::system::error_code error;
            asio::read_until(peer, asio::dynamic_buffer(request), '\n', error);
            std::string reply = "ok\n";
            if (request == "pair confirm\n") pending = false;
            if (request == "play\n") played = true;
            if (request == "status-kv\n") {
                reply += "connected=1\npairing_psk=secret\npairing_token=secret\n";
                reply += "state=" + state + "\n";
                reply += pending ? "pairing_code=012345\npaired_servers=0\n" : "paired_servers=1\n";
            } else {
                std::lock_guard lock(mutex);
                commands.push_back(request);
            }
            asio::write(peer, asio::buffer(reply), error);
            accept();
        });
    }
};

TEST_CASE_METHOD(Fixture, "Setup wizard autostart controls player launch and persisted enabled state") {
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    auto device = json::parse(get("/api/devices").body()).front()["sink"]["name"];
    json body{{"name", "Desk"}, {"device", device}, {"autostart", true}, {"auto_resume", false}};
    SECTION("start immediately") {}
    SECTION("save stopped") { body["autostart"] = false; }
    SECTION("reject non-boolean") {
        body["autostart"] = "false";
        REQUIRE(get("/api/players", false, http::verb::post, body.dump()).result_int() == 400);
        return;
    }
    auto response = get("/api/players", false, http::verb::post, body.dump());
    REQUIRE(response.result_int() == 201);
    auto player = json::parse(response.body());
    auto id = player.at("id").get<std::string>();
    bool start = body.at("autostart");
    REQUIRE(player["running"] == start);
    REQUIRE(player["enabled"] == start);
    auto saved = YAML::LoadFile(std::filesystem::path(data) / "advanced/players.yaml");
    bool found = false;
    for (auto entry : saved) {
        if (entry["id"].as<std::string>() != id) continue;
        found = true;
        REQUIRE(entry["enabled"].as<bool>() == start);
    }
    REQUIRE(found);
    auto updated = get("/api/players/" + id, false, http::verb::put, json{{"autostart", !start}}.dump());
    REQUIRE(updated.result_int() == 200);
    REQUIRE(json::parse(updated.body())["running"] == !start);
}

TEST_CASE_METHOD(Fixture, "Line-ins accept autostart and enabled without opening other update fields") {
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    auto created = get("/api/line-ins", false, http::verb::post,
        R"({"id":"usb","name":"Turntable","source":"alsa_input.usb-LineIn","autostart":false})");
    REQUIRE(created.result_int() == 201);
    REQUIRE(json::parse(created.body())["running"] == false);
    auto put = [&](std::string body) { return get("/api/line-ins/usb", false, http::verb::put, body); };
    REQUIRE(put(R"({"autostart":1})").result_int() == 400);
    REQUIRE(put(R"({"name":"Other"})").result_int() == 400);
    REQUIRE(put(R"({"enabled":true,"autostart":false})").result_int() == 400);
    REQUIRE(json::parse(put(R"({"autostart":true})").body())["running"] == true);
    REQUIRE(json::parse(put(R"({"enabled":false})").body())["running"] == false);
}

TEST_CASE_METHOD(Fixture, "Player controls use v1.0.1 commands and ordered device preferences") {
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    FakeControl control(std::string(data) + "/run/socket/desk.sock");
    auto key = json::parse(get("/api/devices").body()).front()["key"].get<std::string>();
    auto formats = json::parse(get("/api/players/formats?device=" + key).body());
    REQUIRE(std::find(formats.begin(), formats.end(), "flac:48000:24:2") != formats.end());
    auto created = get("/api/players", false, http::verb::post,
                       R"({"id":"desk","name":"Desk"})");
    REQUIRE(created.result_int() == 201);
    REQUIRE(json::parse(created.body())["auto_resume"] == false);
    auto put = [&](std::string action, json body) {
        return get("/api/players/desk/" + action, false, http::verb::put, body.dump());
    };
    REQUIRE(put("device", {{"device", key}}).result_int() == 200);
    REQUIRE(put("format", {{"format", "opus:44100:16:2"}}).result_int() == 400);
    auto ordered = put("format", {{"format", {"flac:48000:24:2","pcm:48000:16:2"}}});
    REQUIRE(ordered.result_int() == 200);
    REQUIRE(json::parse(ordered.body())["format"] == "flac:48000:24:2,pcm:48000:16:2");
    REQUIRE(put("auto-resume", {{"auto_resume",true}}).result_int() == 200);
    REQUIRE(put("volume", {{"volume",101}}).result_int() == 400);
    REQUIRE(put("volume", {{"volume",34}}).result_int() == 200);
    REQUIRE(put("mute", {{"muted",true}}).result_int() == 200);
    REQUIRE(put("offset", {{"offset",123}}).result_int() == 200);
    REQUIRE(get("/api/players/desk/pause", false, http::verb::post).result_int() == 200);
    REQUIRE(get("/api/players/desk/resume", false, http::verb::post).result_int() == 200);
    REQUIRE(get("/api/players/desk/restart", false, http::verb::post).result_int() == 200);
    std::lock_guard lock(control.mutex);
    REQUIRE(control.commands == std::vector<std::string>{
        "player-vol 34\n","player-mute on\n","delay 123\n","pause\n","play\n"});
}

TEST_CASE_METHOD(Fixture, "Line-in PIN is private, temporary and only pending responses bypass caches") {
    namespace fs = std::filesystem;
    auto root = fs::path(data);
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    FakeControl control((root / "run/socket/usb.sock").string());
    auto inputs = json::parse(get("/api/line-ins/devices").body());
    REQUIRE(inputs.front()["name"] == "alsa_input.usb-LineIn");
    auto created = get("/api/line-ins", false, http::verb::post,
        R"({"id":"usb","name":"Turntable","source":"alsa_input.usb-LineIn"})");
    REQUIRE(created.result_int() == 201);
    auto source = json::parse(created.body());
    REQUIRE(source["port"] == 8950);
    auto dir = root / "state/sources" / source["identity_guid"].get<std::string>();
    REQUIRE(fs::status(dir).permissions() == fs::perms::owner_all);
    auto pending = get("/api/line-ins");
    REQUIRE(pending[http::field::cache_control] == "no-store");
    REQUIRE(json::parse(pending.body())[0]["pin"] == "012345");
    REQUIRE(pending.body().find("secret") == std::string::npos);
    REQUIRE(get("/api/line-ins/usb/pair", false, http::verb::post).result_int() == 200);
    REQUIRE_FALSE(control.pending.load());
    auto paired = get("/api/line-ins");
    REQUIRE(paired[http::field::cache_control].empty());
    REQUIRE_FALSE(json::parse(paired.body())[0].contains("pin"));
    for (auto path : {"/api/status", "/api/logs", "/api/players"}) {
        auto response = get(path);
        REQUIRE(response.body().find("012345") == std::string::npos);
        REQUIRE(response.body().find("secret") == std::string::npos);
    }
    for (auto path : {"/ws/status", "/ws/logs"}) {
        ws::stream<tcp::socket> socket(client);
        socket.next_layer().connect(endpoint);
        socket.handshake("localhost", path);
        beast::flat_buffer frame;
        socket.read(frame);
        auto message = beast::buffers_to_string(frame.data());
        REQUIRE(message.find("012345") == message.npos);
        REQUIRE(message.find("secret") == message.npos);
        socket.close(ws::close_code::normal);
    }
    REQUIRE(get("/api/line-ins/usb", false, http::verb::delete_).result_int() == 200);
    REQUIRE_FALSE(fs::exists(dir));
}

TEST_CASE_METHOD(Fixture, "Hotplug resumes only previously playing players that opted in") {
    using namespace std::chrono_literals;
    std::ofstream(std::filesystem::path(data) / "basic.conf") <<
        "pairing-token-endpoint = 127.0.0.1:8931\n";
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 200);
    auto device = json::parse(get("/api/devices").body()).front();
    auto path = "/api/cards/" + device["key"].get<std::string>() + "/profile";
    auto dir = std::string(data) + "/run/socket/";
    FakeControl playing(dir + "music.sock", "playing"), paused(dir + "paused.sock", "paused"),
        idle(dir + "idle.sock"), disabled(dir + "disabled.sock", "playing");
    playing.pending = false;
    auto stats = [&](const std::string& id) {
        return json::parse(get("/api/players/" + id + "/stats").body());
    };
    auto create = [&](std::string id) {
        json request = {{"name",id},{"id",id},{"device",device["key"]},{"auto_resume",id != "disabled"}};
        REQUIRE(get("/api/players", false, http::verb::post, request.dump()).result_int() == 201);
    };
    for (auto id : {"music", "paused", "idle", "disabled"}) create(id);
    auto wait = [](auto condition) {
        for (int i = 0; i < 60 && !condition(); ++i) std::this_thread::sleep_for(25ms);
        REQUIRE(condition());
    };
    for (auto id : {"music", "paused", "idle", "disabled"})
        wait([&] { return stats(id)["connected"] == true; });
    REQUIRE_FALSE(stats("music").contains("pairing_port"));
    REQUIRE(get(path, false, http::verb::put, R"({"profile_name":"off"})").result_int() == 200);
    wait([&] { return stats("paused")["running"] == false; });
    FakeControl cold(dir + "cold.sock");
    create("cold");
    REQUIRE(stats("cold")["state"] == "WaitingForDevice");
    REQUIRE(get(path, false, http::verb::put, R"({"profile_name":"output:analog-stereo"})").result_int() == 200);
    std::this_thread::sleep_for(1100ms);
    REQUIRE(stats("music")["running"] == false);
    for (auto id : {"music", "paused", "idle", "disabled", "cold"})
        wait([&] { return stats(id)["connected"] == true; });
    wait([&] { return playing.played.load(); });
    REQUIRE_FALSE(paused.played.load());
    REQUIRE_FALSE(idle.played.load());
    REQUIRE_FALSE(disabled.played.load());
    REQUIRE_FALSE(cold.played.load());
}

TEST_CASE_METHOD(Standalone, "Standalone denies custom sink mutations and legacy scans") {
    REQUIRE(get("/api/sinks").result_int() == 200);
    REQUIRE(get("/api/sinks/import/scan").result_int() == 403);
    for (auto path : {"remap", "combine", "remap-batch", "import", "desk/reload", "desk/test-tone"})
        REQUIRE(get(std::string("/api/sinks/") + path, false, http::verb::post).result_int() == 403);
    REQUIRE(get("/api/sinks/desk/volume", false, http::verb::put).result_int() == 403);
    REQUIRE(get("/api/sinks/desk", false, http::verb::delete_).result_int() == 403);
}

TEST_CASE_METHOD(Fixture, "Ingress scans the configured legacy file, not the container default") {
    REQUIRE(get("/api/sinks/import/scan").result_int() == 404);
    std::ofstream(std::filesystem::path(data) / "legacy.pa")
        << "load-module module-combine-sink sink_name=rooms slaves=left,right\n";
    auto result = get("/api/sinks/import/scan");
    REQUIRE(result.result_int() == 200);
    REQUIRE(json::parse(result.body())["sinks"].front()["name"] == "rooms");
}

TEST_CASE_METHOD(Fixture, "Ingress manages live sinks only in Advanced Mode") {
    auto post = [&](std::string path, std::string body = "") {
        return get("/api/sinks/" + path, false, http::verb::post, body).result_int();
    };
    auto name = json::parse(get("/api/devices").body()).back()["sink"]["name"];
    auto body = json{{"name", "desk"}, {"master_sink", name}, {"master_channel_map", {"rear-left"}}}.dump();
    REQUIRE(post("remap", body) == 409);
    auto dir = std::filesystem::path(data) / "advanced";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "config.yaml") << "{}";
    REQUIRE(post("remap", body) == 200);
    REQUIRE(post("desk/test-tone") == 200);
    REQUIRE(post("desk/reload") == 200);
    REQUIRE(post("absent/reload") == 404);
    REQUIRE(get("/api/sinks/desk/volume", false, http::verb::put, R"({"volume":2.5})").result_int() == 400);
    REQUIRE(get("/api/sinks/desk/volume", false, http::verb::put, R"({"volume":42})").result_int() == 200);
    auto desk = json::parse(get("/api/sinks").body())["sinks"].front();
    REQUIRE(desk["loaded"] == true);
    REQUIRE(desk["live_volume"] == 42);
    REQUIRE(get("/api/sinks/desk", false, http::verb::delete_).result_int() == 200);
    REQUIRE(json::parse(get("/api/sinks").body())["sinks"].empty());
}

TEST_CASE_METHOD(Standalone, "Standalone audio discovery is read-only even with ingress headers") {
    REQUIRE(json::parse(get("/api/status").body())["read_only"] == true);
    for (auto path : {"/api/devices", "/api/cards"}) {
        auto result = json::parse(get(path).body());
        REQUIRE(result.size() == 2);
        auto target = std::string(path) + "/" + result.at(0).at("key").get<std::string>();
        for (auto method : {http::verb::put, http::verb::post, http::verb::delete_})
            REQUIRE(get(target, false, method).result_int() == 403);
        for (auto suffix : {"/profile", "/mute", "/boot-mute", "/max-volume"})
            REQUIRE(get(target + suffix, false, http::verb::put).result_int() == 403);
        REQUIRE(get(target + "/test-tone", false, http::verb::post).result_int() == 403);
    }
    REQUIRE_FALSE(std::filesystem::exists(std::filesystem::path(data) / "advanced"));
}

TEST_CASE_METHOD(Fixture, "USB HID opt-in persists through other device edits") {
    auto key = json::parse(get("/api/devices").body()).front().at("key").get<std::string>();
    auto device = "/api/devices/" + key;
    auto status = [&] { return json::parse(get(device + "/hid-status").body()); };
    REQUIRE(status().at("enabled") == false);
    auto toggle = device + "/hid-buttons";
    REQUIRE(get(toggle, false, http::verb::put, R"({"enabled":1})").result_int() == 400);
    REQUIRE(get(toggle, false, http::verb::put, R"({"enabled":true})").result_int() == 200);
    REQUIRE(get(device, false, http::verb::put, R"({"alias":"Desk"})").result_int() == 200);
    REQUIRE(status().at("enabled") == true);
    REQUIRE(status().at("connected") == false);
    REQUIRE(get(toggle, false, http::verb::put, R"({"enabled":false})").result_int() == 200);
    REQUIRE(status().at("enabled") == false);
}

TEST_CASE_METHOD(Fixture, "Saving card and device limits reports whether they are enforced") {
    bool advanced = false;
    SECTION("Basic saves limits without changing the volume") {}
    SECTION("Advanced enforces limits immediately") {
        auto dir = std::filesystem::path(data) / "advanced";
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "config.yaml") << "{}";
        advanced = true;
    }
    auto devices = [&] { return json::parse(get("/api/devices").body()); };
    auto key = devices().front()["key"].get<std::string>();
    for (const auto& path : {"/api/cards/" + key + "/max-volume", "/api/devices/" + key}) {
        auto response = get(path, false, http::verb::put, R"({"max_volume":30})");
        REQUIRE(response.result_int() == 200);
        REQUIRE(json::parse(response.body()).at("enforced") == advanced);
    }
    REQUIRE(devices().front()["max_volume"] == 30);
    REQUIRE(devices().front()["sink"]["volume"] == (advanced ? 30 : 75));
}

TEST_CASE_METHOD(Fixture, "Ingress device settings, test tones and card controls") {
    auto advanced = std::filesystem::path(data) / "advanced";
    std::filesystem::create_directories(advanced);
    std::ofstream(advanced / "config.yaml") << "{}";
    auto devices = [&] { return json::parse(get("/api/devices").body()); };
    auto cards = [&] { return json::parse(get("/api/cards").body()); };
    auto device = "/api/devices/" + devices()[1]["key"].get<std::string>();
    auto card = "/api/cards/" + cards()[1]["key"].get<std::string>();
    auto put = [&](const std::string& path, const std::string& body) {
        return get(path, false, http::verb::put, body).result_int();
    };
    REQUIRE(devices()[1]["capabilities"]["channels"] == 8);
    REQUIRE(devices()[0]["capabilities"]["rates"].back() == 192000);
    REQUIRE(get(device, true, http::verb::put, R"({"hidden":true})").result_int() == 403);
    REQUIRE(put(device, R"({"max_volume":101})") == 400);
    REQUIRE(put(device, R"({"hidden":"yes"})") == 400);
    REQUIRE(put(device, "{") == 400);
    REQUIRE(put("/api/devices/unknown", "{}") == 404);
    REQUIRE(put(card + "/profile", R"({"profile_name":"missing"})") == 400);
    REQUIRE(put(card + "/boot-mute", R"({"boot_muted":"yes"})") == 400);
    REQUIRE(put(card + "/mute", R"({"muted":1})") == 400);
    auto tone = [&](std::string body) {
        return get(device + "/test-tone", false, http::verb::post, body).result_int();
    };
    REQUIRE(tone("") == 200);
    REQUIRE(tone(R"({"channel":"side-left"})") == 200);
    REQUIRE(tone(R"({"channel":"missing"})") == 400);
    REQUIRE(tone(R"({"frequency_hz":4294968296})") == 400);
    REQUIRE(tone(R"({"amplitude":1.1})") == 400);
    ws::stream<tcp::socket> socket(client);
    socket.next_layer().connect(endpoint);
    socket.handshake("localhost", "/ws/status");
    beast::flat_buffer initial, event;
    socket.read(initial);
    REQUIRE(put(device, R"({"alias":"Den","hidden":true,"max_volume":45})") == 200);
    REQUIRE(devices()[1]["sink"]["volume"] == 45);
    socket.read(event);
    REQUIRE(json::parse(beast::buffers_to_string(event.data()))["type"] == "devices_changed");
    socket.close(ws::close_code::normal);
    REQUIRE(put(card + "/boot-mute", R"({"boot_muted":"muted"})") == 200);
    REQUIRE(put(card + "/profile", R"({"profile_name":"output:analog-surround-51"})") == 200);
    REQUIRE(devices()[1]["capabilities"]["channels"] == 6);
    REQUIRE(devices()[1]["sink"]["volume"] == 45);
    REQUIRE(devices()[1]["alias"] == "Den");
    REQUIRE(devices()[1]["hidden"] == true);
    REQUIRE(cards()[1]["boot_muted"] == "muted");
    REQUIRE(put(card + "/mute", R"({"muted":true})") == 200);
    REQUIRE(cards()[1]["muted"] == true);
    REQUIRE(put(card + "/max-volume", R"({"max_volume":-5})") == 400);
    REQUIRE(put(card + "/max-volume", R"({"max_volume":150})") == 400);
    REQUIRE(put(card + "/max-volume", R"({"max_volume":1.5})") == 400);
    REQUIRE(devices()[1]["max_volume"] == 45);
    REQUIRE(put(card + "/max-volume", R"({"max_volume":0})") == 200);
    REQUIRE(devices()[1]["sink"]["volume"] == 0);
    REQUIRE(cards()[1]["max_volume"] == 0);
    REQUIRE(devices()[1]["max_volume"] == 45);
    REQUIRE(put(card + "/profile", R"({"profile_name":"off"})") == 200);
    REQUIRE(cards()[1]["off"] == true);
    REQUIRE(devices().size() == 1);
    REQUIRE(put(card + "/profile", R"({"profile_name":"output:analog-stereo"})") == 200);
    REQUIRE(devices()[1]["sink"]["volume"] == 0);
}

TEST_CASE_METHOD(Fixture, "Basic Mode protects player mutations until ingress promotion") {
    REQUIRE(json::parse(get("/api/players").body()).empty());
    asio::post(io, [this] {
        manager::ManagedProcessSpec spec;
        spec.id = "basic";
        spec.port = 8930;
        spec.executable = "/bin/sleep";
        spec.args = {"10"};
        supervisor->start(spec);
    });
    auto players = json::parse(get("/api/players").body());
    REQUIRE(players[0]["id"] == "basic");
    REQUIRE(players[0]["port"] == 8930);
    REQUIRE(players[0]["running"] == true);
    REQUIRE(players[0]["pid"] > 0);
    REQUIRE(json::parse(get("/api/status").body())["players_count"] == 1);
    REQUIRE(get("/api/players", false, http::verb::post).result_int() == 409);
    REQUIRE(get("/api/mode/promote").result_int() == 404);
    REQUIRE(get("/api/mode/promote", true, http::verb::post).result_int() == 403);
    REQUIRE(json::parse(get("/api/status").body())["mode"] == "basic");
    REQUIRE_FALSE(std::filesystem::exists(std::filesystem::path(data) / "advanced/config.yaml"));
}

TEST_CASE("Dual-stack ingress checks the mapped IPv4 address") {
    using asio::ip::make_address;
    REQUIRE(manager::IngressGuard::allows(make_address("::ffff:172.30.32.2")));
    REQUIRE(manager::IngressGuard::allows(make_address("::ffff:127.0.0.1")));
    REQUIRE_FALSE(manager::IngressGuard::allows(make_address("::ffff:192.168.1.10")));
}

TEST_CASE_METHOD(Fixture, "Ingress keeps serving after a client resets before dispatch") {
    io.stop();
    worker.join();
    tcp::socket socket(client);
    socket.connect(endpoint);
    socket.set_option(asio::socket_base::linger(true, 0));
    socket.close();

    io.restart();
    worker = std::jthread([this] { io.run(); });
    REQUIRE(get("/api/health").result_int() == 200);
}

TEST_CASE_METHOD(Fixture, "HTTP health, status, startup and filtered log history") {
    for (auto path : {"/api/health", "/api/health/live", "/api/health/ready"})
        REQUIRE(get(path).result_int() == 200);
    REQUIRE(get("/api/status", true).result_int() == 403);
    auto status = json::parse(get("/api/status").body());
    REQUIRE(status["mode"] == "basic");
    REQUIRE(status["mock_hardware"] == true);
    REQUIRE(status["read_only"] == false);
    REQUIRE(status["rss_bytes"] > 0);
    REQUIRE(json::parse(get("/api/startup").body()).is_array());
    logs->append({{}, "info", "audio", "test", "new sink"});
    logs->append({{}, "warn", "audio", "test", "new sink"});
    auto history = json::parse(get("/api/logs?category=audio&level=info&search=new%20sink&limit=1").body());
    REQUIRE(history.size() == 1);
    REQUIRE(history[0]["level"] == "info");
    REQUIRE(get("/api/logs?limit=-1").result_int() == 400);
    REQUIRE(get("/api/missing").result_int() == 404);
}

TEST_CASE_METHOD(Fixture, "Embedded SPA is valid gzip at root and nested routes") {
    auto page = get("/");
    REQUIRE(page[http::field::content_encoding] == "gzip");
    REQUIRE_FALSE(page[http::field::etag].empty());
    REQUIRE(get("/players/one").body() == page.body());
    unsigned char output[4096]{};
    z_stream stream{};
    stream.next_in = reinterpret_cast<unsigned char*>(page.body().data());
    stream.avail_in = page.body().size();
    stream.next_out = output;
    stream.avail_out = sizeof(output);
    REQUIRE(inflateInit2(&stream, 16 + MAX_WBITS) == Z_OK);
    REQUIRE(inflate(&stream, Z_FINISH) == Z_STREAM_END);
    inflateEnd(&stream);
    std::string html(reinterpret_cast<char*>(output), stream.total_out);
    REQUIRE(html.find("Local Audio") != html.npos);
    REQUIRE(page[http::field::content_type].starts_with("text/html"));
    auto css = html.find(".css\"");
    REQUIRE(css != html.npos);
    auto start = html.rfind("/assets/", css);
    REQUIRE(start != html.npos);
    auto style = get(html.substr(start, css + 4 - start));
    REQUIRE(style[http::field::content_type] == "text/css");
    REQUIRE(style[http::field::content_encoding] == "gzip");
    auto js = html.find(".js\"");
    if (js != html.npos) {
        auto script = html.rfind("/assets/", js);
        REQUIRE(script != html.npos);
        REQUIRE(get(html.substr(script, js + 3 - script))[http::field::content_type] == "application/javascript");
        REQUIRE(get("/favicon.svg")[http::field::content_type] == "image/svg+xml");
    }
    REQUIRE(get("/assets/missing.js").result_int() == 404);
    REQUIRE(get("/assets/missing").result_int() == 404);
    REQUIRE(get("/missing.png").result_int() == 404);
}

static json read_message(ws::stream<tcp::socket>& socket) {
    beast::flat_buffer buffer;
    socket.read(buffer);
    return json::parse(beast::buffers_to_string(buffer.data()));
}

TEST_CASE_METHOD(Fixture, "A non-string WebSocket log filter records a session error") {
    ws::stream<tcp::socket> socket(client);
    socket.next_layer().connect(endpoint);
    socket.handshake("localhost", "/ws/logs");
    REQUIRE(read_message(socket).empty());

    auto notification = std::make_shared<std::promise<manager::LogEntry>>();
    auto entry = notification->get_future();
    auto id = logs->subscribe([notification](const manager::LogEntry& log) {
        notification->set_value(log);
    });
    socket.write(asio::buffer(std::string(R"({"level":123})")));
    REQUIRE(entry.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    logs->unsubscribe(id);
    auto error = entry.get();
    REQUIRE(error.level == "error");
    REQUIRE(error.message.find("type_error") != std::string::npos);
}

TEST_CASE_METHOD(Fixture, "WebSockets send status updates and filtered live logs") {
    ws::stream<tcp::socket> socket(client);
    socket.next_layer().connect(endpoint);
    SECTION("status") {
        socket.handshake("localhost", "/ws/status");
        auto status = read_message(socket);
        REQUIRE(status["mode"] == "basic");
        REQUIRE(status["mqtt"]["status"] == "disabled");
        REQUIRE(status["players"].is_array());
        REQUIRE(read_message(socket)["uptime_seconds"] >= 1);
    }
    SECTION("logs") {
        logs->append({{}, "info", "audio", "test", "history"});
        socket.handshake("localhost", "/ws/logs");
        REQUIRE(read_message(socket)[0]["message"] == "history");
        socket.write(asio::buffer(std::string(R"({"type":"subscribe","level":"warn"})")));
        REQUIRE(read_message(socket)["type"] == "subscribed");
        logs->append({{}, "info", "audio", "test", "ignored"});
        logs->append({{}, "warn", "audio", "test", "live"});
        REQUIRE(read_message(socket)["message"] == "live");
    }
    socket.close(ws::close_code::normal);
}
