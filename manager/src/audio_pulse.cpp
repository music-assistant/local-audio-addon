#include "audio_backend.h"
#include "log_store.h"
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <pulse/pulseaudio.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <stdexcept>

namespace manager {
namespace {
using namespace std::chrono_literals;

const char* text(const char* value) { return value ? value : ""; }

Properties properties(pa_proplist* list) {
    Properties result;
    if (list) {
        void* cursor = nullptr;
        while (auto key = pa_proplist_iterate(list, &cursor))
            if (auto value = pa_proplist_gets(list, key)) result.emplace(key, value);
    }
    return result;
}

Card convert(const pa_card_info& info) {
    Card card;
    card.index = info.index;
    card.name = text(info.name);
    card.driver = text(info.driver);
    card.properties = properties(info.proplist);
    if (info.active_profile2) card.active_profile = text(info.active_profile2->name);
    else if (info.active_profile) card.active_profile = text(info.active_profile->name);
    for (uint32_t i = 0; i < info.n_profiles; ++i) {
        if (info.profiles2) {
            const auto& p = *info.profiles2[i];
            card.profiles.push_back({text(p.name), text(p.description), p.available != 0});
        } else if (info.profiles) {
            const auto& p = info.profiles[i];
            card.profiles.push_back({text(p.name), text(p.description), true});
        }
    }
    for (uint32_t i = 0; i < info.n_ports; ++i)
        card.ports.emplace_back(text(info.ports[i]->name));
    return card;
}

Sink convert(const pa_sink_info& info) {
    Sink sink;
    sink.card = info.card;
    sink.owner_module = info.owner_module;
    sink.name = text(info.name);
    sink.description = text(info.description);
    sink.driver = text(info.driver);
    sink.properties = properties(info.proplist);
    if (info.active_port) sink.active_port = text(info.active_port->name);
    sink.format = text(pa_sample_format_to_string(info.sample_spec.format));
    sink.rate = info.sample_spec.rate;
    for (unsigned i = 0; i < info.channel_map.channels; ++i)
        sink.channels.emplace_back(text(pa_channel_position_to_string(info.channel_map.map[i])));
    sink.muted = info.mute != 0;
    sink.volume = (pa_cvolume_max(&info.volume) * 100ULL + PA_VOLUME_NORM / 2) / PA_VOLUME_NORM;
    switch (info.state) {
        case PA_SINK_RUNNING: sink.state = "RUNNING"; break;
        case PA_SINK_IDLE: sink.state = "IDLE"; break;
        case PA_SINK_SUSPENDED: sink.state = "SUSPENDED"; break;
        default: sink.state = "UNKNOWN"; break;
    }
    return sink;
}

Source convert(const pa_source_info& info) {
    return {text(info.name), text(info.description),
            info.monitor_of_sink != PA_INVALID_INDEX, properties(info.proplist), info.index};
}

using Module = std::pair<uint32_t, std::string>;
Module convert(const pa_module_info& info) {
    return {info.index, text(info.name)};
}

// Expose the Pulse lock to condition_variable_any for deadline-bounded waits.
struct Mainloop {
    pa_threaded_mainloop* loop = pa_threaded_mainloop_new();
    void lock() { if (loop) pa_threaded_mainloop_lock(loop); }
    void unlock() { if (loop) pa_threaded_mainloop_unlock(loop); }
    ~Mainloop() { if (loop) pa_threaded_mainloop_free(loop); }
};
using Lock = std::unique_lock<Mainloop>;

template<class Item>
struct List {
    std::vector<Item> items;
    bool complete = false;
};

template<class Info, class Item>
void collect(pa_context*, const Info* info, int end, void* data) {
    auto& list = *static_cast<List<Item>*>(data);
    if (end) list.complete = end > 0;
    else if (info) list.items.push_back(convert(*info));
}

void success(pa_context*, int ok, void* data) {
    *static_cast<bool*>(data) = ok != 0;
}

class PulseAudioBackend final : public IAudioBackend {
public:
    PulseAudioBackend(boost::asio::thread_pool& worker, std::shared_ptr<LogStore> logs,
                      std::function<void()> changed)
        : worker_(worker), retry_(worker), logs_(std::move(logs)), changed_(std::move(changed)) {
        if (main_.loop && pa_threaded_mainloop_start(main_.loop) == 0) {
            started_ = true;
            Lock lock(main_);
            if (try_connect(lock)) return;
        }
        warn();
    }

    ~PulseAudioBackend() override {
        if (!started_) return;
        {
            Lock lock(main_);
            disconnect();
        }
        pa_threaded_mainloop_stop(main_.loop);
    }

    AudioSnapshot snapshot() override {
        Lock lock(main_);
        if (!ready()) return {};
        List<Card> cards;
        List<Sink> sinks;
        List<Source> sources;
        if (!wait(lock, pa_context_get_card_info_list(context_, collect<pa_card_info, Card>, &cards))
            || !cards.complete
            || !wait(lock, pa_context_get_sink_info_list(context_, collect<pa_sink_info, Sink>, &sinks))
            || !sinks.complete
            || !wait(lock, pa_context_get_source_info_list(context_, collect<pa_source_info, Source>, &sources))
            || !sources.complete) return {};
        List<Module> modules;
        if (!wait(lock, pa_context_get_module_info_list(context_, collect<pa_module_info, Module>, &modules))
            || !modules.complete) modules.items.clear();
        std::string default_sink;
        wait(lock, pa_context_get_server_info(context_,
            [](pa_context*, const pa_server_info* info, void* data) {
                if (info) *static_cast<std::string*>(data) = text(info->default_sink_name);
            }, &default_sink));
        return {std::move(cards.items), std::move(sinks.items), std::move(sources.items), true,
                std::move(default_sink), {modules.items.begin(), modules.items.end()}};
    }

    std::optional<uint32_t> load_module(const std::string& name, const std::string& args) override {
        Lock lock(main_);
        uint32_t index = PA_INVALID_INDEX;
        auto loaded = [](pa_context*, uint32_t value, void* data) {
            *static_cast<uint32_t*>(data) = value;
        };
        if (!ready() || !wait(lock, pa_context_load_module(context_, name.c_str(), args.c_str(),
                                                          loaded, &index))
            || index == PA_INVALID_INDEX) return std::nullopt;
        return index;
    }

    bool unload_module(uint32_t index) override {
        Lock lock(main_);
        bool ok = false;
        return ready() && wait(lock, pa_context_unload_module(context_, index, success, &ok)) && ok;
    }

    bool set_card_profile(const std::string& card, const std::string& profile) override {
        Lock lock(main_);
        bool ok = false;
        return ready() && wait(lock, pa_context_set_card_profile_by_name(
            context_, card.c_str(), profile.c_str(), success, &ok)) && ok;
    }

    bool set_sink_mute(const std::string& sink, bool muted) override {
        Lock lock(main_);
        bool ok = false;
        return ready() && wait(lock, pa_context_set_sink_mute_by_name(
            context_, sink.c_str(), muted, success, &ok)) && ok;
    }

    bool set_sink_volume(const std::string& sink, unsigned percent) override {
        return scale_volume(sink, percent, false);
    }

    bool limit_sink_volume(const std::string& sink, unsigned percent) override {
        return scale_volume(sink, percent, true);
    }

    bool scale_volume(const std::string& sink, unsigned percent, bool limit) {
        Lock lock(main_);
        if (percent > 100 || !ready()) return false;
        pa_cvolume volume{};
        auto read_volume = [](pa_context*, const pa_sink_info* info, int end, void* data) {
            if (!end && info) *static_cast<pa_cvolume*>(data) = info->volume;
        };
        if (!wait(lock, pa_context_get_sink_info_by_name(context_, sink.c_str(), read_volume, &volume))
            || !pa_cvolume_valid(&volume)) return false;
        // A mixer may have lowered the volume since the snapshot.
        auto target = PA_VOLUME_NORM * percent / 100;
        if (limit && pa_cvolume_max(&volume) <= target) return true;
        pa_cvolume_scale(&volume, target);
        bool ok = false;
        return wait(lock, pa_context_set_sink_volume_by_name(
            context_, sink.c_str(), &volume, success, &ok)) && ok;
    }

    bool suspend_sink(const std::string& sink, bool suspended) override {
        Lock lock(main_);
        bool ok = false;
        return ready() && wait(lock, pa_context_suspend_sink_by_name(
            context_, sink.c_str(), suspended, success, &ok)) && ok;
    }

    ToneResult play_test_tone(const Sink& sink, const Tone& tone) override {
        if (sink.name.empty() || std::count(sink.channels.begin(), sink.channels.end(), tone.channel) != 1)
            return ToneResult::Unavailable;
        pa_channel_map map;
        pa_channel_map_init_mono(&map);
        map.map[0] = pa_channel_position_from_string(tone.channel.c_str());
        if (!pa_channel_map_valid(&map)) return ToneResult::Unavailable;
        std::vector<int16_t> pcm;
        try {
            pcm = tone_pcm(tone);
        } catch (const std::invalid_argument&) {
            return ToneResult::Unavailable;
        }

        Lock lock(main_);
        if (!ready()) return ToneResult::Unavailable;
        if (tones_.contains(sink.name)) return ToneResult::Busy;
        const pa_sample_spec spec{PA_SAMPLE_S16NE, 44100, 1};
        auto stream = pa_stream_new(context_, "Speaker test", &spec, &map);
        if (!stream) return ToneResult::Unavailable;
        auto& playing = tones_.emplace(sink.name,
            Playback{this, sink.name, stream, std::move(pcm)}).first->second;
        pa_stream_set_state_callback(stream, [](pa_stream*, void* data) {
            static_cast<PulseAudioBackend*>(data)->wake_.notify_all();
        }, this);
        constexpr auto flags = static_cast<pa_stream_flags_t>(
            PA_STREAM_NO_REMIX_CHANNELS | PA_STREAM_DONT_MOVE);
        auto target = static_cast<uint32_t>(pa_usec_to_bytes(200 * PA_USEC_PER_MSEC, &spec));
        const pa_buffer_attr buffer{UINT32_MAX, target, UINT32_MAX, UINT32_MAX, UINT32_MAX};
        if (pa_stream_connect_playback(stream, sink.name.c_str(), &buffer, flags, nullptr, nullptr) < 0
            || !wake_.wait_for(lock, 1s, [&] {
                return pa_stream_get_state(stream) != PA_STREAM_CREATING;
            })
            || pa_stream_get_state(stream) != PA_STREAM_READY
            || text(pa_stream_get_device_name(stream)) != sink.name
            || !pa_channel_map_equal(pa_stream_get_channel_map(stream), &map)) {
            finish(playing);
            return ToneResult::Unavailable;
        }
        pa_stream_set_state_callback(stream, nullptr, nullptr);
        pa_stream_set_write_callback(stream, [](pa_stream*, size_t bytes, void* data) {
            auto& playback = *static_cast<Playback*>(data);
            if (!feed(playback, bytes)) playback.owner->finish(playback, "Test tone write failed");
        }, &playing);
        playing.timeout = pa_context_rttime_new(context_,
            pa_rtclock_now() + (tone.duration_ms + 2000) * PA_USEC_PER_MSEC,
            [](pa_mainloop_api*, pa_time_event*, const timeval*, void* data) {
                auto& playback = *static_cast<Playback*>(data);
                playback.owner->finish(playback, "Test tone playback timed out");
            }, &playing);
        // READY may have delivered the first writable notification before we installed the callback.
        if (!playing.timeout || !feed(playing, pa_stream_writable_size(stream))) {
            finish(playing);
            return ToneResult::Unavailable;
        }
        return ToneResult::Ok;
    }

private:
    struct Playback {
        PulseAudioBackend* owner;
        std::string sink;
        pa_stream* stream;
        std::vector<int16_t> pcm;
        size_t offset = 0;
        pa_operation* drain = nullptr;
        pa_time_event* timeout = nullptr;
    };

    static bool feed(Playback& playing, size_t bytes) {
        if (bytes == size_t(-1)) return false;
        auto count = std::min(bytes / sizeof(int16_t), playing.pcm.size() - playing.offset);
        if (!count) return true;
        if (pa_stream_write(playing.stream, playing.pcm.data() + playing.offset,
                            count * sizeof(int16_t), nullptr, 0, PA_SEEK_RELATIVE) < 0) return false;
        playing.offset += count;
        if (playing.offset < playing.pcm.size()) return true;
        pa_stream_set_write_callback(playing.stream, nullptr, nullptr);
        playing.drain = pa_stream_drain(playing.stream, [](pa_stream*, int ok, void* data) {
            auto& playback = *static_cast<Playback*>(data);
            pa_operation_unref(playback.drain);
            playback.drain = nullptr;
            playback.owner->finish(playback, ok ? nullptr : "Test tone drain failed");
        }, &playing);
        return playing.drain != nullptr;
    }

    void finish(Playback& playing, const char* error = nullptr) {
        if (error && logs_) boost::asio::post(worker_, [logs = logs_, message = std::string(error)] {
            logs->append({{}, "error", "audio", "manager", message});
        });
        if (playing.timeout) pa_threaded_mainloop_get_api(main_.loop)->time_free(playing.timeout);
        if (playing.drain) {
            pa_operation_cancel(playing.drain);
            pa_operation_unref(playing.drain);
        }
        pa_stream_set_state_callback(playing.stream, nullptr, nullptr);
        pa_stream_set_write_callback(playing.stream, nullptr, nullptr);
        pa_stream_disconnect(playing.stream);
        pa_stream_unref(playing.stream);
        tones_.erase(playing.sink);
    }

    bool ready() const {
        return context_ && pa_context_get_state(context_) == PA_CONTEXT_READY;
    }

    bool wait(Lock& lock, pa_operation* operation) {
        if (!operation) return false;
        pa_operation_set_state_callback(operation, [](pa_operation*, void* data) {
            static_cast<PulseAudioBackend*>(data)->wake_.notify_all();
        }, this);
        wake_.wait_for(lock, 1s, [&] {
            return !ready() || pa_operation_get_state(operation) != PA_OPERATION_RUNNING;
        });
        bool done = pa_operation_get_state(operation) == PA_OPERATION_DONE;
        // Callbacks reference the caller's stack; detach them before returning on timeout.
        if (!done) pa_operation_cancel(operation);
        pa_operation_unref(operation);
        return done;
    }

    void debounce() {
        if (!changed_) return;
        auto deadline = pa_rtclock_now() + 1500 * PA_USEC_PER_MSEC;
        if (event_) pa_context_rttime_restart(context_, event_, deadline);
        else event_ = pa_context_rttime_new(context_, deadline,
            [](pa_mainloop_api*, pa_time_event*, const timeval*, void* data) {
                auto& self = *static_cast<PulseAudioBackend*>(data);
                boost::asio::post(self.worker_, self.changed_);
            }, this);
    }

    void warn() {
        if (logs_) logs_->append({{}, "warn", "audio", "manager", "PulseAudio unavailable"});
    }

    void schedule_retry() {
        retry_.expires_after(retry_delay_);
        retry_delay_ = std::min(30s, retry_delay_ * 2);
        retry_.async_wait([this](boost::system::error_code error) {
            if (error) return;
            Lock lock(main_);
            if (!try_connect(lock)) return;
            lock.unlock();
            if (logs_) logs_->append({{}, "info", "audio", "manager", "PulseAudio reconnected"});
            if (changed_) changed_();
        });
    }

    bool try_connect(Lock& lock) {
        disconnect();
        context_ = pa_context_new(pa_threaded_mainloop_get_api(main_.loop), "local-audio-manager");
        if (!context_ || !connect(lock)) {
            disconnect();
            schedule_retry();
            return false;
        }
        retry_delay_ = 5s;
        return true;
    }

    bool connect(Lock& lock) {
        pa_context_set_state_callback(context_, [](pa_context* context, void* data) {
            auto& self = *static_cast<PulseAudioBackend*>(data);
            self.wake_.notify_all();
            if (self.subscribed_ && !PA_CONTEXT_IS_GOOD(pa_context_get_state(context))) {
                self.subscribed_ = false;
                self.schedule_retry();
                self.debounce();
                boost::asio::post(self.worker_, [logs = self.logs_] {
                    if (logs) logs->append({{}, "warn", "audio", "manager", "PulseAudio disconnected"});
                });
            }
        }, this);
        const char* server = std::getenv("PULSE_SERVER");
        if (!server || !*server) server = "unix:/run/audio/pulse.sock";
        if (pa_context_connect(context_, server, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0
            || !wake_.wait_for(lock, 1s, [&] {
                return ready() || !PA_CONTEXT_IS_GOOD(pa_context_get_state(context_));
            }) || !ready()) return false;
        pa_context_set_subscribe_callback(context_,
            [](pa_context*, pa_subscription_event_type_t event, uint32_t, void* data) {
                auto& self = *static_cast<PulseAudioBackend*>(data);
                // Let the instance manager see removals even on a quick unplug/replug.
                // It debounces the restart, not the transition to WaitingForDevice.
                auto facility = event & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
                bool topology = (facility == PA_SUBSCRIPTION_EVENT_SINK ||
                                 facility == PA_SUBSCRIPTION_EVENT_SOURCE) &&
                                (event & PA_SUBSCRIPTION_EVENT_TYPE_MASK) != PA_SUBSCRIPTION_EVENT_CHANGE;
                if ((topology || facility == PA_SUBSCRIPTION_EVENT_SERVER) && self.changed_)
                    boost::asio::post(self.worker_, self.changed_);
                else self.debounce();
            }, this);
        constexpr auto mask = static_cast<pa_subscription_mask_t>(
            PA_SUBSCRIPTION_MASK_CARD | PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SOURCE |
            PA_SUBSCRIPTION_MASK_SERVER);
        bool ok = false;
        subscribed_ = wait(lock, pa_context_subscribe(context_, mask, success, &ok)) && ok && ready();
        return subscribed_;
    }

    void disconnect() {
        if (!context_) return;
        if (event_) pa_threaded_mainloop_get_api(main_.loop)->time_free(event_);
        event_ = nullptr;
        while (!tones_.empty()) finish(tones_.begin()->second);
        pa_context_set_state_callback(context_, nullptr, nullptr);
        pa_context_set_subscribe_callback(context_, nullptr, nullptr);
        pa_context_disconnect(context_);
        pa_context_unref(context_);
        context_ = nullptr;
    }

    boost::asio::thread_pool& worker_;
    boost::asio::steady_timer retry_;
    std::shared_ptr<LogStore> logs_;
    std::function<void()> changed_;
    Mainloop main_;
    std::condition_variable_any wake_;
    bool started_ = false, subscribed_ = false;
    std::chrono::seconds retry_delay_ = 5s;
    pa_context* context_ = nullptr;
    pa_time_event* event_ = nullptr;
    std::map<std::string, Playback> tones_;
};
}

std::unique_ptr<IAudioBackend> pulse_backend(boost::asio::thread_pool& worker,
    std::shared_ptr<LogStore> logs, std::function<void()> changed) {
    return std::make_unique<PulseAudioBackend>(worker, std::move(logs), std::move(changed));
}
}
