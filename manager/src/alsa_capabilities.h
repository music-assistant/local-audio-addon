#pragma once
#include "audio_backend.h"
#include <filesystem>
#include <set>

namespace manager {
struct Capabilities {
    std::set<unsigned> rates, bit_depths;
    size_t channels;
    bool inferred;
};
// Compose can mount /proc/asound read-only at /host/asound; HAOS may only expose the sink spec.
Capabilities probe(const Sink& sink, const std::filesystem::path& host = "/host/asound",
                   const std::filesystem::path& local = "/proc/asound");
}
