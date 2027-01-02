#include "log_store.h"
#include <algorithm>
#include <ctime>
#include <fstream>

namespace manager {
bool LogFilter::matches(const LogEntry& entry) const {
    return (level.empty() || level == entry.level) &&
           (category.empty() || category == entry.category) &&
           entry.message.find(search) != std::string::npos;
}

void LogStore::persist(const LogEntry& entry) {
    auto line = nlohmann::json(entry).dump() + '\n';
    if (std::filesystem::exists(file_) &&
        std::filesystem::file_size(file_) + line.size() > 10 * 1024 * 1024) {
        auto generation = [&](int i) {
            return i ? file_.string() + "." + std::to_string(i) : file_.string();
        };
        for (int i = 4; i > 0; --i) {
            if (std::filesystem::exists(generation(i - 1)))
                std::filesystem::rename(generation(i - 1), generation(i));
        }
    }
    std::ofstream out(file_, std::ios::app);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out << line;
    out.close();
}

void LogStore::append(LogEntry entry) {
    if (entry.timestamp.empty()) {
        auto now = std::time(nullptr);
        std::tm utc{};
        char timestamp[32];
        std::strftime(timestamp, sizeof(timestamp), "%FT%TZ", gmtime_r(&now, &utc));
        entry.timestamp = timestamp;
    }
    std::vector<Callback> callbacks;
    {
        std::lock_guard lock(mutex_);
        if (!file_.empty()) persist(entry);
        if (entries_.size() == 2000) entries_.pop_front();
        entries_.push_back(entry);
        for (const auto& [id, callback] : subscribers_) callbacks.push_back(callback);
    }
    for (auto& callback : callbacks) callback(entry);
}

std::vector<LogEntry> LogStore::recent(const LogFilter& filter) const {
    std::lock_guard lock(mutex_);
    std::vector<LogEntry> result;
    for (auto it = entries_.rbegin(); it != entries_.rend() && result.size() < filter.limit; ++it)
        if (filter.matches(*it)) result.push_back(*it);
    std::reverse(result.begin(), result.end());
    return result;
}

void LogStore::clear() {
    std::lock_guard lock(mutex_);
    entries_.clear();
}

size_t LogStore::subscribe(Callback callback) {
    std::lock_guard lock(mutex_);
    subscribers_[++next_id_] = std::move(callback);
    return next_id_;
}

void LogStore::unsubscribe(size_t id) {
    std::lock_guard lock(mutex_);
    subscribers_.erase(id);
}
}
