#include "audio_backend.h"
#include "default_pa_parser.h"
#include <algorithm>
#include <cmath>
#include <numbers>
#include <thread>

namespace manager {
std::vector<int16_t> tone_pcm(const Tone& tone) {
    if (tone.frequency_hz < 20 || tone.frequency_hz > 20000 ||
        tone.duration_ms < 20 || tone.duration_ms > 5000 ||
        !std::isfinite(tone.amplitude) || tone.amplitude < 0 || tone.amplitude > 1)
        throw std::invalid_argument("Invalid tone parameters");
    std::vector<int16_t> samples(44100 * tone.duration_ms / 1000);
    const double step = 2 * std::numbers::pi * tone.frequency_hz / 44100;
    for (size_t i = 0; i < samples.size(); ++i) {
        double gain = std::min<size_t>({441, i, samples.size() - 1 - i}) / 441.0;
        samples[i] = std::lround(32767 * tone.amplitude * gain * std::sin(step * i));
    }
    return samples;
}

bool apply_sink_reset(IAudioBackend& backend) {
    using namespace std::chrono_literals;
    bool ok = true;
    auto devices = backend.snapshot();
    if (!devices.available) return false;
    for (const auto& sink : devices.sinks) {
        if (sink.driver != "module-alsa-card.c" || sink.state == "SUSPENDED") continue;
        if (!backend.suspend_sink(sink.name, true)) {
            ok = false;
            continue;
        }
        std::this_thread::sleep_for(250ms);
        for (int attempt = 1; !backend.suspend_sink(sink.name, false); ++attempt) {
            if (attempt == 3) {
                ok = false;
                break;
            }
            std::this_thread::sleep_for(50ms);
        }
    }
    return ok;
}

static Sink mock_sink(const Card& card) {
    Sink sink;
    sink.card = card.index;
    sink.description = card.properties.at("device.description");
    sink.driver = card.driver;
    sink.properties = card.properties;
    sink.name = "alsa_output." + card.name.substr(10) + "." + card.active_profile.substr(7);
    sink.active_port = card.ports.front();
    sink.state = "IDLE";
    sink.format = "s32le";
    sink.rate = 48000;
    sink.volume = 75;
    sink.channels = {"front-left", "front-right", "rear-left", "rear-right",
                     "front-center", "lfe", "side-left", "side-right"};
    if (card.active_profile.ends_with("stereo")) sink.channels.resize(2);
    if (card.active_profile.ends_with("51")) sink.channels.resize(6);
    return sink;
}

MockAudioBackend::MockAudioBackend() {
    data_.available = true;
    data_.cards = {
        {0, "alsa_card.usb-Topping", "module-alsa-card.c", "output:analog-stereo",
         {{"device.description","Topping E30 II"}, {"device.bus","usb"},
          {"device.bus_path","pci-0000:00:14.0-usb-0:2:1.0"}, {"device.serial","E30II-001"},
          {"device.vendor.id","152a"}, {"device.product.id","8750"}, {"alsa.card","0"},
          {"device.hid","/dev/hidraw0"}},
         {{"output:analog-stereo","Stereo"}, {"off","Off"}}, {"analog-output"}},
        {1, "alsa_card.pci-XFi", "module-alsa-card.c", "output:analog-surround-71",
         {{"device.description","Creative X-Fi 7.1"}, {"device.bus","pci"},
          {"device.bus_path","pci-0000:04:00.0"}, {"alsa.card","1"}},
         {{"output:analog-stereo","Stereo"}, {"output:analog-surround-51","5.1"},
          {"output:analog-surround-71","7.1"}, {"off","Off"}}, {"analog-output-lineout"}}
    };
    for (const auto& card : data_.cards) data_.sinks.push_back(mock_sink(card));
    data_.default_sink = data_.sinks.front().name;
    data_.sources.push_back({"alsa_input.usb-LineIn", "USB Line In", false, {{"device.bus","usb"}}});
}

Sink* MockAudioBackend::find(const std::string& name) {
    auto it = std::ranges::find(data_.sinks, name, &Sink::name);
    return it == data_.sinks.end() ? nullptr : &*it;
}

std::optional<uint32_t> MockAudioBackend::load_module(const std::string& module, const std::string& args) {
    auto definition = parse_module(module, args);
    if (!definition || find(definition->name)) return {};
    for (const auto& name : definition->dependencies())
        if (!find(name)) return {};
    Sink sink;
    sink.name = definition->name;
    sink.description = definition->description;
    sink.channels = definition->channels();
    sink.owner_module = next_module_++;
    sink.driver = module + ".c";
    sink.rate = 48000;
    sink.format = "s16le";
    sink.state = "IDLE";
    sink.volume = 100;
    data_.sinks.push_back(sink);
    data_.modules.emplace(sink.owner_module, module);
    return sink.owner_module;
}

bool MockAudioBackend::unload_module(uint32_t index) {
    if (!data_.modules.erase(index)) return false;
    std::erase_if(data_.sinks, [&](const Sink& sink) {
        return sink.owner_module == index;
    });
    return true;
}

bool MockAudioBackend::set_card_profile(const std::string& name, const std::string& profile) {
    auto card = std::ranges::find(data_.cards, name, &Card::name);
    if (card == data_.cards.end()) return false;
    auto match = std::ranges::find(card->profiles, profile, &Profile::name);
    if (match == card->profiles.end() || !match->available) return false;
    if (card->active_profile == profile) return true;
    card->active_profile = profile;
    std::erase_if(data_.sinks, [&](const Sink& s) { return s.card == card->index; });
    if (profile != "off") data_.sinks.push_back(mock_sink(*card));
    if (!find(data_.default_sink))
        data_.default_sink = data_.sinks.empty() ? "" : data_.sinks.front().name;
    return true;
}

bool MockAudioBackend::set_sink_mute(const std::string& name, bool value) {
    auto sink = find(name);
    if (!sink) return false;
    sink->muted = value;
    return true;
}

bool MockAudioBackend::set_sink_volume(const std::string& name, unsigned value) {
    auto sink = find(name);
    if (!sink || value > 100) return false;
    sink->volume = value;
    return true;
}

bool MockAudioBackend::suspend_sink(const std::string& name, bool value) {
    auto sink = find(name);
    if (!sink) return false;
    sink->state = value ? "SUSPENDED" : "IDLE";
    return true;
}

ToneResult MockAudioBackend::play_test_tone(const Sink& sink, const Tone& tone) {
    auto target = find(sink.name);
    if (!target || std::ranges::find(target->channels, tone.channel) == target->channels.end())
        return ToneResult::Unavailable;
    return tone_pcm(tone).empty() ? ToneResult::Unavailable : ToneResult::Ok;
}
}
