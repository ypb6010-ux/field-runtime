// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>

#include <QMetaObject>
#include <QObject>
#include <QThread>

#include "core/transport/TransportTypes.h"

namespace core::transport::detail {

template<class Fn>
bool invokeQueued(QObject* object, Fn&& fn) {
    if (!object) return false;
    if (QThread::currentThread() == object->thread()) {
        std::forward<Fn>(fn)();
        return true;
    }
    return QMetaObject::invokeMethod(object, std::forward<Fn>(fn), Qt::QueuedConnection);
}

// Keep state queries cheap. A synchronous waiter sees a transition once the
// transport has also published its error/revision snapshot for that state.
class QtConnectionState {
public:
    using Clock = std::chrono::steady_clock;

    ConnectionState load(std::memory_order order = std::memory_order_acquire) const {
        return m_state.load(order);
    }

    ConnectionState exchange(ConnectionState next, std::memory_order order) {
        return m_state.exchange(next, order);
    }

    void store(ConnectionState next, std::memory_order order) {
        m_state.store(next, order);
    }

    void markReported() {
        {
            std::lock_guard lock(m_mutex);
            m_reported = load();
        }
        m_changed.notify_all();
    }

    template<class Predicate>
    std::optional<ConnectionState> waitUntil(std::stop_token cancel,
                                            Clock::time_point deadline,
                                            Predicate isDone) {
        std::unique_lock lock(m_mutex);
        if (!m_changed.wait_until(lock, cancel, deadline,
                                  [&] { return isDone(m_reported); })) {
            return std::nullopt;
        }
        return m_reported;
    }

    // One synchronous connection attempt at a time per transport. Shutdown
    // first cancels the waiter and then disconnects on the Qt worker.
    std::mutex attemptMutex;

private:
    std::atomic<ConnectionState> m_state{ConnectionState::Disconnected};
    ConnectionState m_reported = ConnectionState::Disconnected;
    std::mutex m_mutex;
    std::condition_variable_any m_changed;
};

inline bool connectFinished(ConnectionState state) {
    return state == ConnectionState::Connected || state == ConnectionState::Error;
}

} // namespace core::transport::detail
