#include "atomic_yaml.h"
#include "http_server.h"
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <sys/wait.h>

using namespace manager;
namespace fs = std::filesystem;

struct TempDir {
    char pattern[32] = "/tmp/manager-XXXXXX";
    fs::path path = mkdtemp(pattern);
    ~TempDir() { fs::remove_all(path); }
};

TEST_CASE_METHOD(TempDir, "Instance ports survive reload, avoid collisions and release paired endpoints") {
    InstanceStore store{{.data = path, .run = path / "run"}};
    AtomicYaml::write(store.paths.config(), YAML::Load(
        "advanced_mode: true\nbase_player_port: 8950\nbase_source_port: 8950"));
    auto items = store.load();
    for (std::string id : {"desk", "usb", "room"}) {
        auto& item = items[id];
        item.id = item.name = id;
        item.identity_guid = new_guid();
        item.source = id == "usb";
        store.allocate(items);
    }
    REQUIRE(items.at("desk").port == 8950);
    REQUIRE(items.at("usb").port == 8951);
    REQUIRE(items.at("room").port == 8952);
    REQUIRE(items.at("room").pairing_port != items.at("desk").pairing_port);
    REQUIRE(items.at("usb").pairing_port == 0);
    store.save(items, false);
    store.save(items, true);
    auto restored = store.load();
    REQUIRE(restored.at("room").port == 8952);
    REQUIRE(restored.at("room").pairing_port == items.at("room").pairing_port);
    auto& desk = restored.at("desk");
    auto spec = store.render(desk, "test");
    auto endpoint = "172.30.32.1:" + std::to_string(desk.pairing_port);
    REQUIRE(std::ranges::find(spec.args, endpoint) != spec.args.end());
    auto released = desk.pairing_port;
    desk.paired = true;
    store.base_player_port = released;
    store.allocate(restored);
    REQUIRE(desk.pairing_port == 0);
    restored["extra"].id = "extra";
    store.allocate(restored);
    REQUIRE(restored.at("extra").port == released);
    spec = store.render(desk, "test");
    REQUIRE(std::ranges::find(spec.args, "--pairing-token-endpoint") == spec.args.end());
    auto& usb = restored.at("usb");
    usb.device = "turntable";
    spec = store.render(usb, "");
    REQUIRE(spec.state_dir == store.paths.state() / "sources" / usb.identity_guid);
    REQUIRE(std::vector<std::string>(spec.args.end() - 4, spec.args.end()) ==
            std::vector<std::string>{"-o", "null", "--input", "pulse:turntable"});
}

TEST_CASE_METHOD(TempDir, "The trigger datagram fast path only dispatches validated start and stop") {
    boost::asio::io_context io;
    auto socket = path / "trigger-events.sock";
    std::vector<std::string> events;
    auto listener = std::make_shared<TriggerEvents>(io, socket, std::nullopt,
        [&](std::string id, bool playing) { events.push_back(id + (playing ? "+" : "-")); });
    listener->listen();
    TriggerEvents::send(socket, "desk", "start");
    TriggerEvents::send(socket, "bad;id", "start");
    TriggerEvents::send(socket, "desk", "other");
    TriggerEvents::send(socket, "desk", "stop");
    io.run_for(std::chrono::milliseconds(100));
    REQUIRE(events == std::vector<std::string>{"desk+", "desk-"});
    listener->close();
    REQUIRE_FALSE(fs::exists(socket));
}

TEST_CASE_METHOD(TempDir, "An offline boot holds default players and retries the hardware phases") {
    using namespace std::chrono_literals;
    struct Backend : MockAudioBackend {
        std::atomic<bool> online{};
        AudioSnapshot snapshot() override {
            return online ? MockAudioBackend::snapshot() : AudioSnapshot{};
        }
    };
    boost::asio::io_context io;
    boost::asio::thread_pool worker(1);
    auto logs = std::make_shared<LogStore>();
    ProcessSupervisor supervisor(io, logs, [](int) {});
    ConfigPaths paths{.data = path, .run = path / "run", .mock_hardware = true};
    paths.basic.executable = path / "fake-player";
    AtomicYaml::write_text(paths.basic.executable, "#!/bin/sh\nexec sleep 60\n", 0700);
    InstanceStore store{paths};
    store.reset_sinks = false;
    store.promote();
    auto backend = std::make_unique<Backend>();
    auto& hardware = *backend;
    std::optional<AudioApi> audio;
    audio.emplace(paths.config(), std::move(backend), true, [] {}, logs);
    Advanced manager(io, paths, supervisor, worker, audio, logs);
    manager.start([] {});
    io.run_for(200ms);
    REQUIRE(manager.startup().back() == "unavailable");
    REQUIRE(manager.players().front()["state"] == "WaitingForDevice");
    REQUIRE_FALSE(supervisor.managed("basic"));
    hardware.online = true;
    manager.changed(true);
    io.run_for(1800ms);
    REQUIRE(manager.startup().size() == 9);
    REQUIRE(manager.startup().back() == "mqtt");
    REQUIRE(supervisor.managed("basic"));
    worker.join();
}

TEST_CASE("A busy optional HTTP port and an old advanced marker do not prevent playback") {
    using boost::asio::ip::tcp;
    boost::asio::io_context io;
    tcp::acceptor busy(io, {boost::asio::ip::address_v4::loopback(), 0});
    auto port = std::to_string(busy.local_endpoint().port());
    TempDir dir;
    AtomicYaml::write(dir.path / "advanced/config.yaml", YAML::Load("advanced_mode: true"));
    auto manager = fs::canonical("/proc/self/exe").parent_path() / "local-audio-manager";
    const char* mode = "--optional-http";
    int expected = 0;
    SECTION("standalone runs the player to completion") {}
    SECTION("ingress requires the listener") {
        mode = "--ingress-only";
        expected = 1;
    }
    auto pid = fork();
    if (pid == 0) {
        execl(manager.c_str(), manager.c_str(), mode, "--listen-port", port.c_str(),
              "--data-dir", dir.path.c_str(), "--basic-conf", "/dev/null",
              "--basic-player-bin", "/bin/echo", nullptr);
        _exit(127);
    }
    REQUIRE(pid > 0);
    int status;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == expected);
}

TEST_CASE("The manager accepts a mounted default.pa path") {
    char app[] = "manager", flag[] = "--default-pa-path", file[] = "/host/pulse/default.pa";
    char* args[] = {app, flag, file};
    REQUIRE(ConfigPaths::parse(3, args).default_pa == file);
}

TEST_CASE("Replacing YAML publishes a new inode with private permissions") {
    TempDir dir;
    ConfigPaths paths;
    paths.data = dir.path;
    auto file = paths.config();
    REQUIRE_FALSE(AtomicYaml::advanced(file));
    AtomicYaml::write(file, YAML::Load("name: first"));
    REQUIRE(AtomicYaml::advanced(file));
    std::ifstream old(file);
    AtomicYaml::write(file, YAML::Load("name: second"), true);
    REQUIRE(YAML::Load(old)["name"].as<std::string>() == "first");
    REQUIRE(YAML::LoadFile(file)["name"].as<std::string>() == "second");
    REQUIRE(fs::status(file).permissions() == (fs::perms::owner_read | fs::perms::owner_write));
    REQUIRE_THROWS_AS(AtomicYaml::write(dir.path / "advanced", YAML::Node()), std::system_error);
    REQUIRE(std::distance(fs::directory_iterator(dir.path), fs::directory_iterator{}) == 1);
}

TEST_CASE("Logs retain the last 2000, filter before limiting and notify outside the lock") {
    LogStore logs;
    for (int i = 0; i <= 2000; ++i)
        logs.append({{}, "info", "player", "test", std::to_string(i)});
    auto entries = logs.recent();
    REQUIRE(entries.size() == 2000);
    REQUIRE(entries.front().message == "1");
    int calls = 0;
    auto id = logs.subscribe([&](const LogEntry& entry) {
        ++calls;
        REQUIRE_FALSE(entry.timestamp.empty());
        REQUIRE(logs.recent().back().message == entry.message);
    });
    logs.append({{}, "warn", "audio", "test", "sink missing"});
    logs.unsubscribe(id);
    logs.append({{}, "info", "audio", "test", "sink found"});
    REQUIRE(calls == 1);
    auto result = logs.recent({"warn", "audio", "sink", 1});
    REQUIRE(result.size() == 1);
    REQUIRE(result.front().message == "sink missing");
    REQUIRE(logs.recent({"warn", "other", ""}).empty());
}

TEST_CASE("File logging rotates out the oldest of five generations") {
    TempDir dir;
    auto path = dir.path / "logs";
    LogStore logs(path);
    for (int i = 0; i < 6; ++i) {
        if (i) fs::resize_file(path, 10 * 1024 * 1024);
        logs.append({{}, "info", "audio", "test", std::to_string(i)});
    }
    REQUIRE_FALSE(fs::exists(dir.path / "logs.5"));
    std::string line;
    std::getline(std::ifstream(dir.path / "logs.4"), line);
    REQUIRE(nlohmann::json::parse(line)["message"] == "1");
}

TEST_CASE("Ingress checks the exact transport peer") {
    using boost::asio::ip::make_address;
    for (auto ip : {"172.30.32.2", "127.0.0.1", "::1"})
        REQUIRE(IngressGuard::allows(make_address(ip)));
    for (auto ip : {"172.30.32.3", "127.0.0.2", "192.168.0.2", "fd00::1"})
        REQUIRE_FALSE(IngressGuard::allows(make_address(ip)));
}
