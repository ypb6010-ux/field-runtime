// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <memory>
#include <optional>
#include <utility>

#include <QDeadlineTimer>
#include <QMetaObject>
#include <QObject>
#include <QSemaphore>
#include <QThread>

namespace core::transport::detail {

// BlockingQueuedConnection deadlocks when called from the receiver's thread.
// Execute inline in that case and retain the synchronous hop otherwise.
template <typename Fn>
bool invokeBlocking(QObject* context, Fn&& fn) {
    if (!context) return false;
    if (QThread::currentThread() == context->thread()) {
        std::forward<Fn>(fn)();
        return true;
    }
    return QMetaObject::invokeMethod(
        context, std::forward<Fn>(fn), Qt::BlockingQueuedConnection);
}

// Synchronous public I/O uses a deadline covering both dispatch and reply.
// A Qt event that misses the deadline must not start a stale write.
template<typename Fn>
bool invokeBefore(QObject* context, QDeadlineTimer deadline, Fn&& fn) {
    if (!context) return false;
    auto work = [deadline, fn = std::forward<Fn>(fn)]() mutable {
        if (!deadline.hasExpired()) fn();
    };
    if (QThread::currentThread() == context->thread()) {
        work();
        return true;
    }
    return QMetaObject::invokeMethod(context, std::move(work), Qt::QueuedConnection);
}

template<typename Result, typename Fn>
std::optional<Result> callBefore(QObject* context, QDeadlineTimer deadline, Fn&& fn) {
    struct Pending {
        Result result;
        QSemaphore ready;
    };
    auto pending = std::make_shared<Pending>();
    if (!invokeBefore(context, deadline,
            [pending, fn = std::forward<Fn>(fn)]() mutable {
                fn(pending->result);
                pending->ready.release();
            }) || !pending->ready.tryAcquire(1, deadline)) return std::nullopt;
    return std::move(pending->result);
}

} // namespace core::transport::detail
