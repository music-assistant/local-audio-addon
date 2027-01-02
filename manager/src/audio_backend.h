#pragma once
#include <boost/asio/thread_pool.hpp>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace manager {
class LogStore;
using Properties = std::map<std::string, std::string>;
struct Profile {
    std::string name, description;
    bool available = true;
};
struct Card {
    uint32_t index{};
    std::string name, driver, active_profile;
    Properties properties;
    std::vector<Profile> profiles;
    std::vector<std::string> ports;
};
struct Sink {
    uint32_t card = UINT32_MAX;
    std::string name, description, driver, active_port, state, format;
    Properties properties;
    std::vector<std::string> channels;
    unsigned rate{}, volume{};
    bool muted{};
    uint32_t owner_module = UINT32_MAX;
};
struct Source {
    std::string name, description;
    bool monitor{};
    Properties properties;
    uint32_t index = UINT32_MAX;
};
struct AudioSnapshot {
    std::vector<Card> cards;
    std::vector<Sink> sinks;
    std::vector<Source> sources;
    bool available = false;
    std::string default_sink;
    std::map<uint32_t, std::string> modules;
};
enum class ToneResult { Ok, Busy, Unavailable };
struct Tone {
    std::string channel = "front-left";
    int frequency_hz = 1000, duration_ms = 1500;
    double amplitude = 0.4;
};
std::vector<int16_t> tone_pcm(const Tone& tone);

class IAudioBackend {
public:
    virtual ~IAudioBackend() = default;
    virtual AudioSnapshot snapshot() = 0;
    virtual std::optional<uint32_t> load_module(const std::string&, const std::string&) = 0;
    virtual bool unload_module(uint32_t) = 0;
    virtual bool set_card_profile(const std::string& card, const std::string& profile) = 0;
    virtual bool set_sink_mute(const std::string& sink, bool muted) = 0;
    virtual bool set_sink_volume(const std::string& sink, unsigned percent) = 0;
    virtual bool limit_sink_volume(const std::string& sink, unsigned percent) {
        return set_sink_volume(sink, percent);
    }
    virtual bool suspend_sink(const std::string& sink, bool suspended) = 0;
    virtual ToneResult play_test_tone(const Sink& sink, const Tone& tone) = 0;
};
// The owning worker serializes requests and retries and must join before backend destruction.
std::unique_ptr<IAudioBackend> pulse_backend(boost::asio::thread_pool& worker,
    std::shared_ptr<LogStore> logs, std::function<void()> changed);

class MockAudioBackend : public IAudioBackend {
    AudioSnapshot data_;
    uint32_t next_module_ = 1;
    Sink* find(const std::string& name);
public:
    MockAudioBackend();
    AudioSnapshot snapshot() override { return data_; }
    std::optional<uint32_t> load_module(const std::string&, const std::string&) override;
    bool unload_module(uint32_t) override;
    bool set_card_profile(const std::string&, const std::string&) override;
    bool set_sink_mute(const std::string&, bool) override;
    bool set_sink_volume(const std::string&, unsigned) override;
    bool suspend_sink(const std::string&, bool) override;
    ToneResult play_test_tone(const Sink&, const Tone&) override;
};

bool apply_sink_reset(IAudioBackend& backend);
}
