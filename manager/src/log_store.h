#pragma once
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <vector>
#include <nlohmann/json.hpp>

namespace manager {
struct LogEntry {
    std::string timestamp, level, category, source, message;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(LogEntry, timestamp, level, category, source, message)

struct LogFilter {
    std::string level, category, search;
    size_t limit = 2000;
    bool matches(const LogEntry& entry) const;
};

class LogStore {
public:
    using Callback = std::function<void(const LogEntry&)>;
    explicit LogStore(std::filesystem::path file = {}) : file_(std::move(file)) {}
    void append(LogEntry entry);
    void clear();
    std::vector<LogEntry> recent(const LogFilter& filter = {}) const;
    size_t subscribe(Callback callback);
    void unsubscribe(size_t id);

private:
    void persist(const LogEntry& entry);
    std::filesystem::path file_;
    mutable std::mutex mutex_;
    std::deque<LogEntry> entries_;
    size_t next_id_ = 0;
    std::map<size_t, Callback> subscribers_;
};
}
