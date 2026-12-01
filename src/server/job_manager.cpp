#include "gisk/server/job_manager.hpp"
#include "gisk/core/provenance.hpp"

#include <openssl/rand.h>

#include <array>
#include <format>

namespace gisk::server {

namespace {

std::string generate_job_id() {
    std::array<unsigned char, 12> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        return "job_fallback";
    }
    std::string out = "job_";
    for (const unsigned char b : bytes) {
        std::format_to(std::back_inserter(out), "{:02x}", b);
    }
    return out;
}

} // namespace

nlohmann::json JobRecord::to_json() const {
    nlohmann::json j{
        {"id", id},
        {"operation", operation},
        {"state", to_string(state)},
        {"created_at_utc", created_at_utc},
    };
    if (!started_at_utc.empty()) {
        j["started_at_utc"] = started_at_utc;
    }
    if (!finished_at_utc.empty()) {
        j["finished_at_utc"] = finished_at_utc;
    }
    if (!result.is_null()) {
        j["result"] = result;
    }
    if (!error_message.empty()) {
        j["error_message"] = error_message;
    }
    return j;
}

JobManager::JobManager(std::size_t worker_count, std::size_t max_queued)
    : max_queued_(max_queued) {
    const std::size_t n = worker_count > 0 ? worker_count : 1;
    workers_.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        workers_.emplace_back([this](std::stop_token st) { worker_loop(st); });
    }
}

JobManager::~JobManager() {
    for (auto& w : workers_) {
        w.request_stop();
    }
    {
        std::lock_guard lock(mutex_);
        for (const auto& [_, entry] : jobs_) {
            entry->stop_source.request_stop();
        }
    }
    cv_.notify_all();
}

Result<std::string> JobManager::submit(std::string operation, TaskFn fn) {
    std::lock_guard lock(mutex_);
    if (queue_.size() >= max_queued_) {
        return make_error(ErrorCode::ResourceLimitExceeded,
                          "Job queue is full; try again later");
    }

    auto entry = std::make_shared<Entry>();
    entry->record.id = generate_job_id();
    entry->record.operation = std::move(operation);
    entry->record.state = JobState::Queued;
    entry->record.created_at_utc = core::current_utc_iso8601();
    entry->fn = std::move(fn);

    const std::string id = entry->record.id;
    jobs_.emplace(id, entry);
    queue_.push_back(entry);
    cv_.notify_one();
    return id;
}

std::optional<JobRecord> JobManager::get(const std::string& id) const {
    std::lock_guard lock(mutex_);
    if (auto it = jobs_.find(id); it != jobs_.end()) {
        return it->second->record;
    }
    return std::nullopt;
}

std::vector<JobRecord> JobManager::list() const {
    std::lock_guard lock(mutex_);
    std::vector<JobRecord> out;
    out.reserve(jobs_.size());
    for (const auto& [_, entry] : jobs_) {
        out.push_back(entry->record);
    }
    return out;
}

bool JobManager::cancel(const std::string& id) {
    std::lock_guard lock(mutex_);
    auto it = jobs_.find(id);
    if (it == jobs_.end()) {
        return false;
    }
    auto& entry = it->second;
    if (entry->record.state == JobState::Queued) {
        entry->record.state = JobState::Cancelled;
        entry->record.finished_at_utc = core::current_utc_iso8601();
        entry->stop_source.request_stop();
        return true;
    }
    if (entry->record.state == JobState::Running) {
        entry->stop_source.request_stop();
        return true;
    }
    return false;
}

void JobManager::worker_loop(std::stop_token worker_stop) {
    while (!worker_stop.stop_requested()) {
        std::shared_ptr<Entry> entry;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, worker_stop, [this]() { return !queue_.empty(); });
            if (worker_stop.stop_requested()) {
                return;
            }
            if (queue_.empty()) {
                continue;
            }
            entry = std::move(queue_.front());
            queue_.pop_front();
            if (entry->record.state == JobState::Cancelled ||
                entry->stop_source.stop_requested()) {
                entry->record.state = JobState::Cancelled;
                entry->record.finished_at_utc = core::current_utc_iso8601();
                continue;
            }
            entry->record.state = JobState::Running;
            entry->record.started_at_utc = core::current_utc_iso8601();
        }

        auto res = entry->fn(entry->stop_source.get_token());

        std::lock_guard lock(mutex_);
        entry->record.finished_at_utc = core::current_utc_iso8601();
        if (entry->stop_source.stop_requested()) {
            entry->record.state = JobState::Cancelled;
            entry->record.error_message = "Cancelled by request";
        } else if (res) {
            entry->record.state = JobState::Succeeded;
            entry->record.result = std::move(*res);
        } else {
            entry->record.state = JobState::Failed;
            entry->record.error_message = res.error().format();
        }
    }
}

} // namespace gisk::server
