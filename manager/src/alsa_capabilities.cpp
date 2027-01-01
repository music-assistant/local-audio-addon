#include "alsa_capabilities.h"
#include <charconv>
#include <fstream>

namespace manager {
static void numbers(std::string_view text, std::set<unsigned>& result) {
    while (true) {
        auto start = text.find_first_of("0123456789");
        if (start == text.npos) return;
        text.remove_prefix(start);
        unsigned value{};
        auto end = text.data() + text.size();
        auto parsed = std::from_chars(text.data(), end, value);
        if (parsed.ec == std::errc{} && value) result.insert(value);
        text.remove_prefix(parsed.ptr - text.data());
    }
}

static void depths(std::string_view text, std::set<unsigned>& bits) {
    while (!text.empty()) {
        auto end = text.find_first_of(" ,/\t");
        auto token = text.substr(0, end);
        auto start = token.find_first_of("0123456789");
        if (start != token.npos) {
            unsigned depth{};
            auto parsed = std::from_chars(token.data() + start, token.data() + token.size(), depth);
            if (parsed.ec == std::errc{} && depth >= 8 && depth <= 64) bits.insert(depth);
        } else if (token.starts_with("FLOAT")) bits.insert(32);
        if (end == text.npos) break;
        text.remove_prefix(end + 1);
    }
}

static bool pcm_matches(std::string_view line, std::string_view device, bool output) {
    if (device.empty() || line.find("Capture") != line.npos) return false;
    // HDA lists PCM devices on Device lines and in HDMI/DP jack names.
    // The device= field on Control lines is a control index, not a PCM.
    auto first = line.find_first_not_of(" \t");
    if (first == line.npos) return false;
    line.remove_prefix(first);
    std::string_view field;
    if (output && line.starts_with("Device:")) field = "device=";
    else if (line.find("HDMI/DP,pcm=") != line.npos) field = "pcm=";
    else return false;
    auto pos = line.find(field);
    if (pos == line.npos) return false;
    line.remove_prefix(pos + field.size());
    return line.substr(0, line.find_first_not_of("0123456789")) == device;
}

static void probe_hda(const std::filesystem::path& dir, const Sink& sink, Capabilities& result) {
    auto pcm = sink.properties.find("alsa.device");
    std::string_view device;
    if (pcm != sink.properties.end()) device = pcm->second;
    std::error_code ec;
    unsigned codecs = 0, matches = 0;
    Capabilities selected{};
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        auto name = it->path().filename().string();
        if (!name.starts_with("codec#") || name.size() == 6 ||
            name.find_first_not_of("0123456789", 6) != name.npos) continue;
        ++codecs;
        std::ifstream file(it->path());
        Capabilities playback{};
        bool output = false, matched = false;
        std::string line;
        while (std::getline(file, line)) {
            if (line.starts_with("Node ")) output = line.find("[Audio Output]") != line.npos;
            if (pcm_matches(line, device, output)) matched = true;
            if (!output) continue;
            auto pos = line.find(']');
            if (pos == line.npos) continue;
            if (line.find("rates [") != line.npos) numbers(line.substr(pos + 1), playback.rates);
            if (line.find("bits [") != line.npos) numbers(line.substr(pos + 1), playback.bit_depths);
        }
        if (matched) ++matches;
        if (matched || codecs == 1) selected = std::move(playback);
    }
    if (ec || (codecs != 1 && matches != 1)) return;
    result.rates = std::move(selected.rates);
    result.bit_depths = std::move(selected.bit_depths);
}

static void probe_card(const std::filesystem::path& dir, const Sink& sink, Capabilities& result) {
    auto device = sink.properties.find("alsa.device");
    std::filesystem::path stream;
    std::error_code ec;
    bool has_streams = false;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        auto name = it->path().filename().string();
        if (!name.starts_with("stream") || name.size() == 6 ||
            name.find_first_not_of("0123456789", 6) != name.npos) continue;
        has_streams = true;
        if (device != sink.properties.end() && name.substr(6) != device->second) continue;
        if (!stream.empty()) return;
        stream = it->path();
    }
    if (ec) return;
    if (!has_streams) return probe_hda(dir, sink, result);
    if (stream.empty()) return;

    std::ifstream usb(stream);
    std::string line;
    while (std::getline(usb, line)) {
        if (line.starts_with("Capture:")) break;
        if (auto pos = line.find("Rates:"); pos != line.npos)
            numbers(line.substr(pos + 6), result.rates);
        if (auto pos = line.find("Format:"); pos != line.npos)
            depths(line.substr(pos + 7), result.bit_depths);
    }
}

Capabilities probe(const Sink& sink, const std::filesystem::path& host,
                   const std::filesystem::path& local) {
    Capabilities result{{}, {}, sink.channels.size(), false};
    auto id = sink.properties.find("alsa.card");
    if (id != sink.properties.end() && !id->second.empty() &&
        id->second.find_first_not_of("0123456789") == std::string::npos) {
        auto card = "card" + id->second;
        std::error_code ec;
        auto dir = std::filesystem::is_directory(host / card, ec) ? host / card : local / card;
        probe_card(dir, sink, result);
    }
    result.inferred = result.rates.empty() || result.bit_depths.empty();
    if (result.rates.empty() && sink.rate) result.rates.insert(sink.rate);
    if (result.bit_depths.empty()) depths(sink.format, result.bit_depths);
    return result;
}
}
