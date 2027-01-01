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

Capabilities probe(const Sink& sink, const std::filesystem::path& host,
                   const std::filesystem::path& local) {
    Capabilities result{{}, {}, sink.channels.size(), false};
    auto id = sink.properties.find("alsa.card");
    if (id != sink.properties.end() && !id->second.empty() &&
        id->second.find_first_not_of("0123456789") == std::string::npos) {
        auto card = "card" + id->second;
        std::error_code ec;
        auto dir = std::filesystem::is_directory(host / card, ec) ? host / card : local / card;
        std::ifstream usb(dir / "stream0"), hda(dir / "codec#0");
        std::string line;
        while (std::getline(usb, line)) {
            if (line.starts_with("Capture:")) break;
            if (auto pos = line.find("Rates:"); pos != line.npos)
                numbers(line.substr(pos + 6), result.rates);
            if (auto pos = line.find("Format:"); pos != line.npos)
                depths(line.substr(pos + 7), result.bit_depths);
        }
        while (std::getline(hda, line)) {
            auto pos = line.find(']');
            if (pos == line.npos) continue;
            if (line.find("rates [") != line.npos) numbers(line.substr(pos + 1), result.rates);
            if (line.find("bits [") != line.npos) numbers(line.substr(pos + 1), result.bit_depths);
        }
    }
    result.inferred = result.rates.empty() || result.bit_depths.empty();
    if (result.rates.empty() && sink.rate) result.rates.insert(sink.rate);
    if (result.bit_depths.empty()) depths(sink.format, result.bit_depths);
    return result;
}
}
