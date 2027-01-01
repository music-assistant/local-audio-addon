#pragma once
#include <filesystem>
#include <yaml-cpp/yaml.h>

namespace manager {
struct AtomicYaml {
    static bool advanced(const std::filesystem::path& path);
    static void write(const std::filesystem::path& path, const YAML::Node& node,
                      bool sensitive = false);
};
}
