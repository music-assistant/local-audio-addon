#include "atomic_yaml.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace manager {
bool AtomicYaml::advanced(const std::filesystem::path& path) {
    if (!std::filesystem::exists(std::filesystem::symlink_status(path))) return false;
    if (!std::filesystem::is_regular_file(path))
        throw std::runtime_error("config.yaml is not a regular file");
    try {
        // Older installations used the file itself as the mode marker.
        const auto config = YAML::LoadFile(path);
        if (config.IsNull()) return true;
        if (!config.IsMap()) throw std::runtime_error("Expected a mapping in config.yaml");
        return !config["advanced_mode"] || config["advanced_mode"].as<bool>();
    } catch (const YAML::BadFile&) {
        throw std::runtime_error("Cannot read config.yaml");
    } catch (const YAML::Exception& error) {
        throw std::runtime_error("Invalid config.yaml at line " + std::to_string(error.mark.line + 1));
    }
}

void AtomicYaml::write(const std::filesystem::path& path, const YAML::Node& node,
                       bool sensitive) {
    write_text(path, YAML::Dump(node) + "\n", sensitive ? 0600 : 0644);
}

void AtomicYaml::write_text(const std::filesystem::path& path, std::string_view content, unsigned mode) {
    auto dir = path.has_parent_path() ? path.parent_path() : ".";
    std::filesystem::create_directories(dir);
    auto temp = path.string() + ".XXXXXX";
    int fd = mkstemp(temp.data());
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "mkstemp");
    auto fail = [&](const char* operation) {
        int error = errno;
        if (fd >= 0) close(fd);
        unlink(temp.c_str());
        throw std::system_error(error, std::generic_category(), operation);
    };
    std::string_view pending(content);
    while (!pending.empty()) {
        auto n = ::write(fd, pending.data(), pending.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) fail("write");
        pending.remove_prefix(n);
    }
    if (fchmod(fd, mode) || fsync(fd)) fail("sync file");
    int result = close(fd);
    fd = -1;
    if (result) fail("close");
    if (rename(temp.c_str(), path.c_str())) fail("rename");
    int parent = open(dir.c_str(), O_DIRECTORY | O_RDONLY);
    if (parent < 0) throw std::system_error(errno, std::generic_category(), "open directory");
    result = fsync(parent);
    int error = errno;
    close(parent);
    if (result) throw std::system_error(error, std::generic_category(), "sync directory");
}
}
