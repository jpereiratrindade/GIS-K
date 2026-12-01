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

JobState parse_state(std::string_view s) {
    if (s == "QUEUED") return JobState::Queued;
    if (s == "RUNNING") return JobState::Running;
    if (s == "SUCCEEDED") return JobState::Succeeded;
    if (s == "CANCELLED") return JobState::Cancelled;
    return JobState::Failed;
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

JobManager::JobManager(std::size_t worker_count,
                       std::size_t max_queued,
                       std::optional<std::filesystem::path> state_dir)
    : max_queued_(max_queued) {
    if (state_dir) {
        init_persistence(*state_dir);
    }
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
    workers_.clear();

    std::lock_guard lock(mutex_);
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

void JobManager::init_persistence(const std::filesystem::path& state_dir) {
    std::error_code ec;
    std::filesystem::create_directories(state_dir, ec);
    const auto db_path = state_dir / "gisk_state.db";
    if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
        if (db_ != nullptr) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        return;
    }

    const char* schema = R"sql(
        PRAGMA journal_mode=WAL;
        CREATE TABLE IF NOT EXISTS jobs (
            id TEXT PRIMARY KEY,
            operation TEXT NOT NULL,
            state TEXT NOT NULL,
            created_at_utc TEXT NOT NULL,
            started_at_utc TEXT NOT NULL,
            finished_at_utc TEXT NOT NULL,
            result_json TEXT NOT NULL,
            error_message TEXT NOT NULL
        );
    )sql";
    sqlite3_exec(db_, schema, nullptr, nullptr, nullptr);

    // Explicitly mark interrupted QUEUED/RUNNING jobs from previous runs as FAILED (§8).
    const std::string now = core::current_utc_iso8601();
    const char* recover_sql = R"sql(
        UPDATE jobs
        SET state = 'FAILED',
            finished_at_utc = ?,
            error_message = 'Interrupted by server restart'
        WHERE state IN ('QUEUED', 'RUNNING');
    )sql";
    sqlite3_stmt* rstmt = nullptr;
    if (sqlite3_prepare_v2(db_, recover_sql, -1, &rstmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(rstmt, 1, now.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(rstmt);
        sqlite3_finalize(rstmt);
    }

    const char* load_sql = R"sql(
        SELECT id, operation, state, created_at_utc, started_at_utc, finished_at_utc, result_json, error_message
        FROM jobs;
    )sql";
    sqlite3_stmt* lstmt = nullptr;
    if (sqlite3_prepare_v2(db_, load_sql, -1, &lstmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(lstmt) == SQLITE_ROW) {
            auto col = [&](int c) -> std::string {
                const unsigned char* t = sqlite3_column_text(lstmt, c);
                return t ? reinterpret_cast<const char*>(t) : "";
            };
            auto entry = std::make_shared<Entry>();
            entry->record.id = col(0);
            entry->record.operation = col(1);
            entry->record.state = parse_state(col(2));
            entry->record.created_at_utc = col(3);
            entry->record.started_at_utc = col(4);
            entry->record.finished_at_utc = col(5);
            try {
                const std::string rj = col(6);
                if (!rj.empty() && rj != "null") {
                    entry->record.result = nlohmann::json::parse(rj);
                }
            } catch (...) {}
            entry->record.error_message = col(7);
            jobs_.emplace(entry->record.id, std::move(entry));
        }
        sqlite3_finalize(lstmt);
    }
}

void JobManager::persist_record(const JobRecord& rec) {
    if (db_ == nullptr) {
        return;
    }
    const char* sql = R"sql(
        INSERT OR REPLACE INTO jobs
        (id, operation, state, created_at_utc, started_at_utc, finished_at_utc, result_json, error_message)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?);
    )sql";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return;
    }
    const std::string state_str(to_string(rec.state));
    const std::string res_str = rec.result.is_null() ? "null" : rec.result.dump();
    sqlite3_bind_text(stmt, 1, rec.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, rec.operation.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, state_str.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, rec.created_at_utc.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, rec.started_at_utc.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, rec.finished_at_utc.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, res_str.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 8, rec.error_message.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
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
    persist_record(entry->record);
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
        persist_record(entry->record);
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
                persist_record(entry->record);
                continue;
            }
            entry->record.state = JobState::Running;
            entry->record.started_at_utc = core::current_utc_iso8601();
            persist_record(entry->record);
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
        persist_record(entry->record);
    }
}

} // namespace gisk::server
