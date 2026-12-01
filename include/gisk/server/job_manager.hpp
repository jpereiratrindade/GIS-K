#pragma once

#include "gisk/core/error.hpp"

#include <nlohmann/json.hpp>

#include <condition_variable>
#include <deque>
#include <flat_map>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace gisk::server {

enum class JobState {
    Queued,
    Running,
    Succeeded,
    Failed,
    Cancelled,
};

[[nodiscard]] constexpr std::string_view to_string(JobState s) noexcept {
    switch (s) {
        case JobState::Queued:    return "queued";
        case JobState::Running:   return "running";
        case JobState::Succeeded: return "succeeded";
        case JobState::Failed:    return "failed";
        case JobState::Cancelled: return "cancelled";
    }
    return "unknown";
}

struct JobRecord {
    std::string id;
    std::string operation;
    JobState state = JobState::Queued;
    std::string created_at_utc;
    std::string started_at_utc;
    std::string finished_at_utc;
    nlohmann::json result;
    std::string error_message;

    [[nodiscard]] nlohmann::json to_json() const;
};

/// Bounded asynchronous job manager with cooperative cancellation (std::stop_token).
class JobManager {
public:
    using TaskFn = std::function<Result<nlohmann::json>(std::stop_token)>;

    explicit JobManager(std::size_t worker_count = 2, std::size_t max_queued = 64);
    ~JobManager();

    JobManager(const JobManager&) = delete;
    JobManager& operator=(const JobManager&) = delete;

    [[nodiscard]] Result<std::string> submit(std::string operation, TaskFn fn);
    [[nodiscard]] std::optional<JobRecord> get(const std::string& id) const;
    [[nodiscard]] std::vector<JobRecord> list() const;
    [[nodiscard]] bool cancel(const std::string& id);

private:
    struct Entry {
        JobRecord record;
        TaskFn fn;
        std::stop_source stop_source;
    };

    void worker_loop(std::stop_token worker_stop);

    mutable std::mutex mutex_;
    std::condition_variable_any cv_;
    std::size_t max_queued_;
    std::flat_map<std::string, std::shared_ptr<Entry>> jobs_;
    std::deque<std::shared_ptr<Entry>> queue_;
    std::vector<std::jthread> workers_;
};

} // namespace gisk::server
