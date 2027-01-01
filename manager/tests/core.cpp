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
