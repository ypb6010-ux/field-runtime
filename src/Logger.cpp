// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#include "core/log/Logger.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

namespace core::log {

const char* levelName(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Trace:    return "TRACE";
        case LogLevel::Debug:    return "DEBUG";
        case LogLevel::Info:     return "INFO";
        case LogLevel::Warn:     return "WARN";
        case LogLevel::Error:    return "ERROR";
        case LogLevel::Critical: return "CRIT";
    }
    return "INFO";
}

LogLevel levelFromString(std::string const& s) noexcept {
    auto const begin = s.find_first_not_of(" \t\r\n");
    auto const end   = s.find_last_not_of(" \t\r\n");
    std::string v = (begin == std::string::npos)
                  ? std::string{}
                  : s.substr(begin, end - begin + 1);
    for (auto& c : v) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (v == "trace")                       return LogLevel::Trace;
    if (v == "debug")                       return LogLevel::Debug;
    if (v == "info" || v == "log")          return LogLevel::Info;
    if (v == "warn" || v == "warning")      return LogLevel::Warn;
    if (v == "error")                       return LogLevel::Error;
    if (v == "crit" || v == "critical")     return LogLevel::Critical;
    return LogLevel::Info;
}

namespace {
using Entry = std::variant<LogRecord, OperationRecord>;

thread_local void const* dispatchingLogger = nullptr;
} // namespace

class Logger::Impl {
public:
    struct SinkSlot {
        std::shared_ptr<ILogSink> sink;
        SinkFailure failure;
    };

    explicit Impl(int maxQueueDepth)
        : cap(maxQueueDepth > 1 ? maxQueueDepth : 1),
          ordinaryLimit(cap - (cap > 1 ? std::max(1, cap / 8) : 0)),
          infoLimit(ordinaryLimit
                    - (ordinaryLimit > 1 ? std::max(1, ordinaryLimit / 8) : 0)) {
        worker = std::thread([this] { run(); });
    }

    ~Impl() { stop(); }

    void stop() {
        if (dispatchingLogger == this) return;
        std::lock_guard joinLock(joinMtx);
        {
            std::lock_guard lk(mtx);
            stopping = true;
        }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }

    bool enqueue(Entry e) {
        bool const audit = std::holds_alternative<OperationRecord>(e);
        {
            std::lock_guard lk(mtx);
            if (stopping) return false;
            int const limit = audit ? cap
                : std::get<LogRecord>(e).level >= LogLevel::Warn ? ordinaryLimit : infoLimit;
            if (int(queue.size()) >= limit) {
                dropped.fetch_add(1, std::memory_order_relaxed);
                if (audit) droppedOperations.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            queue.push_back(std::move(e));
            ++enqueued;
        }
        cv.notify_one();
        return true;
    }

    void run() {
        dispatchingLogger = this;
        std::deque<Entry> batch;
        for (;;) {
            {
                std::unique_lock lk(mtx);
                cv.wait(lk, [this] { return stopping || !queue.empty(); });
                if (queue.empty()) {
                    if (stopping) break;
                    continue;
                }
                batch.swap(queue);
            }

            auto const localSinks = sinkSnapshot();
            for (auto& entry : batch) {
                for (auto const& s : localSinks) {
                    try {
                        std::visit([&](auto const& rec) { s->sink->write(rec); }, entry);
                    } catch (std::exception const& error) {
                        recordFailure(*s, error.what());
                    } catch (...) {
                        recordFailure(*s, "unknown sink write failure");
                    }
                }
                bool notify;
                {
                    std::lock_guard lk(mtx);
                    ++delivered;
                    notify = flushing != 0;
                }
                if (notify) drainCv.notify_all();
            }
            batch.clear();
        }
        for (auto const& s : sinkSnapshot()) {
            try { s->sink->flush(); }
            catch (std::exception const& error) { recordFailure(*s, error.what()); }
            catch (...) { recordFailure(*s, "unknown sink flush failure"); }
        }
        dispatchingLogger = nullptr;
    }

    void flush() {
        if (dispatchingLogger == this) return;
        std::unique_lock lk(mtx);
        auto const target = enqueued;
        ++flushing;
        drainCv.wait(lk, [this, target] { return delivered >= target; });
        --flushing;
    }

    void recordFailure(SinkSlot& slot, char const* message) noexcept {
        sinkFailureTotal.fetch_add(1, std::memory_order_relaxed);
        try {
            std::lock_guard lk(sinkMtx);
            ++slot.failure.failures;
            slot.failure.lastError = std::string_view(message).substr(0, 512);
        } catch (...) {
            // The cumulative counter still reports the failure.
        }
    }

    std::vector<std::shared_ptr<SinkSlot>> sinkSnapshot() {
        std::lock_guard lk(sinkMtx);
        return sinks;
    }

    int                             cap;
    int                             ordinaryLimit;
    int                             infoLimit;
    std::mutex                      joinMtx;
    std::mutex                      mtx;
    std::condition_variable         cv;        // queue not empty
    std::condition_variable         drainCv;   // queue drained
    std::deque<Entry>               queue;
    bool                            stopping   = false;
    std::uint64_t                   enqueued = 0;
    std::uint64_t                   delivered = 0;
    std::size_t                     flushing = 0;
    std::atomic<std::uint64_t>      dropped{0};
    std::atomic<std::uint64_t>      droppedOperations{0};
    std::atomic<std::uint64_t>      sinkFailureTotal{0};

    mutable std::mutex              filterMtx;
    LogFilter                       coreFilter;    // gate, guarded by filterMtx
    std::mutex                      sinkMtx;
    std::vector<std::shared_ptr<SinkSlot>> sinks;  // guarded by sinkMtx
    std::uint64_t nextSinkId = 0;

    std::thread                     worker;
};

Logger::Logger(int maxQueueDepth)
    : m_impl(std::make_unique<Impl>(maxQueueDepth)) {}

Logger::~Logger() = default;

void Logger::setThreshold(LogLevel min) {
    std::lock_guard lk(m_impl->filterMtx);
    m_impl->coreFilter.setDefaultMinLevel(min);
}

void Logger::setCategoryThreshold(std::string const& category, LogLevel min) {
    std::lock_guard lk(m_impl->filterMtx);
    m_impl->coreFilter.setCategory(category, true, min);
}

LogLevel Logger::threshold() const {
    std::lock_guard lk(m_impl->filterMtx);
    return m_impl->coreFilter.defaultRule().minLevel;
}

void Logger::setFilter(LogFilter filter) {
    std::lock_guard lk(m_impl->filterMtx);
    m_impl->coreFilter = std::move(filter);
}

LogFilter Logger::filter() const {
    std::lock_guard lk(m_impl->filterMtx);
    return m_impl->coreFilter;
}

void Logger::addSink(std::shared_ptr<ILogSink> sink) {
    if (!sink) return;
    std::lock_guard lk(m_impl->sinkMtx);
    m_impl->sinks.push_back(std::make_shared<Impl::SinkSlot>(
        Impl::SinkSlot{std::move(sink), {++m_impl->nextSinkId, 0, {}}}));
}

void Logger::removeSink(ILogSink* sink) {
    std::vector<std::shared_ptr<Impl::SinkSlot>> removed;
    {
        std::lock_guard lk(m_impl->sinkMtx);
        std::erase_if(m_impl->sinks, [sink, &removed](auto const& s) {
            if (s->sink.get() != sink) return false;
            removed.push_back(s);
            return true;
        });
    }
}

void Logger::log(LogRecord rec) {
    if (rec.ts == LogTime{}) rec.ts = std::chrono::system_clock::now();
    {
        std::lock_guard lk(m_impl->filterMtx);
        if (!m_impl->coreFilter.passes(rec)) return;
    }
    m_impl->enqueue(Entry{std::move(rec)});
}

void Logger::logOperation(OperationRecord rec) {
    (void)tryLogOperation(std::move(rec));
}

bool Logger::tryLogOperation(OperationRecord rec) {
    if (rec.ts == LogTime{}) rec.ts = std::chrono::system_clock::now();
    if (rec.category.empty()) rec.category = "audit";
    {
        // Audit is gated on the category axis only (see LogFilter); a raised
        // level threshold never drops it, but disabling its category does.
        std::lock_guard lk(m_impl->filterMtx);
        if (!m_impl->coreFilter.passes(rec)) return true;
    }
    return m_impl->enqueue(Entry{std::move(rec)});
}

void Logger::logf(LogLevel level, std::string category, std::string source,
                  std::string message, std::map<std::string, dp::Value> fields) {
    LogRecord rec;
    rec.ts       = std::chrono::system_clock::now();
    rec.level    = level;
    rec.category = std::move(category);
    rec.source   = std::move(source);
    rec.message  = std::move(message);
    rec.fields   = std::move(fields);
    log(std::move(rec));
}

void Logger::flush()             { m_impl->flush(); }
void Logger::stop()              { m_impl->stop(); }
std::uint64_t Logger::droppedCount() const {
    return m_impl->dropped.load(std::memory_order_relaxed);
}

std::uint64_t Logger::droppedOperationCount() const {
    return m_impl->droppedOperations.load(std::memory_order_relaxed);
}

std::uint64_t Logger::sinkFailureCount() const {
    return m_impl->sinkFailureTotal.load(std::memory_order_relaxed);
}

std::vector<Logger::SinkFailure> Logger::sinkFailures() const {
    std::lock_guard lk(m_impl->sinkMtx);
    std::vector<SinkFailure> out;
    for (auto const& slot : m_impl->sinks) {
        if (slot->failure.failures) out.push_back(slot->failure);
    }
    return out;
}

} // namespace core::log
