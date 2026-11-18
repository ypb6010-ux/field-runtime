// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#include "core/transport/ModbusTcpClientTransport.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <QDateTime>
#include <QMetaObject>
#include <QSemaphore>
#include <QThread>
#include <QTimer>
#include <QtSerialBus/QModbusReply>
#include <QtSerialBus/QModbusTcpClient>

#include "core/bus/BusEvents.h"
#include "core/bus/EventBus.h"
#include "core/sched/SerialScheduler.h"

#include "ModbusReplyAsync.h"
#include "QtThreadInvoke.h"
#include "QtConnectionState.h"
#include "TransportStatusTracker.h"

namespace core::transport {

namespace {

QString errorStringFor(QModbusDevice::Error e) {
    switch (e) {
        case QModbusDevice::NoError:               return QStringLiteral("no error");
        case QModbusDevice::ReadError:             return QStringLiteral("read error");
        case QModbusDevice::WriteError:            return QStringLiteral("write error");
        case QModbusDevice::ConnectionError:       return QStringLiteral("connection error");
        case QModbusDevice::ConfigurationError:    return QStringLiteral("configuration error");
        case QModbusDevice::TimeoutError:          return QStringLiteral("timeout");
        case QModbusDevice::ProtocolError:         return QStringLiteral("protocol error");
        case QModbusDevice::ReplyAbortedError:     return QStringLiteral("reply aborted");
        case QModbusDevice::UnknownError:          return QStringLiteral("unknown error");
    }
    return QStringLiteral("unknown");
}

ConnectionState stateFromQt(QModbusDevice::State s) {
    switch (s) {
        case QModbusDevice::UnconnectedState: return ConnectionState::Disconnected;
        case QModbusDevice::ConnectingState:  return ConnectionState::Connecting;
        case QModbusDevice::ConnectedState:   return ConnectionState::Connected;
        case QModbusDevice::ClosingState:     return ConnectionState::Disconnected;
    }
    return ConnectionState::Disconnected;
}

QString qs(std::string const& s) {
    return QString::fromStdString(s);
}

struct PendingRead {
    QSemaphore done{0};
    ReadResult result;
};

struct PendingWrite {
    QSemaphore done{0};
    WriteResult result;
};

} // namespace

class ModbusTcpClientTransport::Impl {
public:
    Impl(Config c, bus::EventBus* b)
        : cfg(std::move(c))
        , busPtr(b)
        , statusTracker(cfg.id, TransportKind::ModbusTcpClient, b, {},
                        EndpointInfo{cfg.host, cfg.port})
        , scheduler(std::make_unique<sched::SerialScheduler>(cfg.scheduler))
        , thread(new QThread)
        , client(new QModbusTcpClient) {

        client->moveToThread(thread);
        thread->start();

        // Install the deferred-pump hook so the async scheduler can honour
        // inter_request_gap without sleeping: it asks us to re-pump after `ms`,
        // and we run that on the client's own thread via a one-shot timer
        // (context = client, so a pending timer is dropped if the client is
        // torn down). Posted to the client thread first so the timer is created
        // there regardless of which thread completed the previous request.
        {
            auto* cl = client;
            scheduler->setDelayFn([cl](int ms, std::function<void()> fn) {
                QMetaObject::invokeMethod(cl, [cl, ms, fn = std::move(fn)]() mutable {
                    QTimer::singleShot(ms, cl, [fn = std::move(fn)]() mutable { fn(); });
                });
            });
        }

        // The state and error signals are emitted from the client's thread;
        // each handler updates atomics so any thread reading state() sees a
        // current view without locking.
        QObject::connect(client, &QModbusDevice::stateChanged,
                         client, [this](QModbusDevice::State s) {
            auto const cur = stateFromQt(s);
            if (cur == ConnectionState::Connected) setLastError({});
            auto const error = getLastError();
            auto const effective =
                cur == ConnectionState::Disconnected && !error.empty()
                ? ConnectionState::Error : cur;
            auto const prev =
                state.exchange(effective, std::memory_order_acq_rel);
            statusTracker.update(
                effective,
                effective == ConnectionState::Error ? error : std::string{});
            state.markReported();
            if (busPtr) {
                if (effective == ConnectionState::Connected
                    && prev != ConnectionState::Connected) {
                    busPtr->publish(bus::TransportEvent{
                        cfg.id, bus::TransportEventKind::Connected, {}});
                } else if (effective != ConnectionState::Connected
                           && prev == ConnectionState::Connected) {
                    busPtr->publish(bus::TransportEvent{
                        cfg.id, bus::TransportEventKind::Disconnected, error});
                }
            }
        });
        QObject::connect(client, &QModbusDevice::errorOccurred,
                         client, [this](QModbusDevice::Error e) {
            if (e != QModbusDevice::NoError) {
                auto const prev = state.exchange(ConnectionState::Error,
                                                  std::memory_order_acq_rel);
                QString msg = client->errorString();
                if (msg.isEmpty()) msg = errorStringFor(e);
                setLastError(msg.toStdString());
                statusTracker.update(
                    ConnectionState::Error, msg.toStdString());
                state.markReported();
                if (busPtr && prev == ConnectionState::Connected) {
                    busPtr->publish(bus::TransportEvent{
                        cfg.id, bus::TransportEventKind::Disconnected, msg.toStdString()});
                }
            }
        });
    }

    ~Impl() {
        autoReconnect.store(false, std::memory_order_release);
        // Halt the async scheduler first: any completion that fires while we
        // join the worker thread below must NOT pump the next queued module
        // request into this half-destroyed transport.
        if (scheduler) scheduler->stopAsync();
        if (reconnectTimer) {
            detail::invokeBlocking(reconnectTimer, [this] {
                reconnectTimer->stop();
                delete reconnectTimer;
                reconnectTimer = nullptr;
            });
        }
        // Tear down the QObject that lives on the worker thread *while that
        // thread is still spinning its event loop*, so any in-flight Modbus
        // replies disconnect cleanly. Destroying the client from the test
        // thread after the worker has stopped is a known segfault source —
        // pending QModbusReply::finished callbacks would fire into freed
        // memory.
        if (client) {
            detail::invokeBlocking(client, [this] {
                client->disconnectDevice();
                delete client;
                client = nullptr;
            });
        }
        thread->quit();
        thread->wait();
        delete thread;
    }

    void setLastError(std::string message) {
        std::lock_guard lock(errorMutex);
        lastError = std::move(message);
    }

    std::string getLastError() const {
        std::lock_guard lock(errorMutex);
        return lastError;
    }

    Config                                            cfg;
    bus::EventBus*                                    busPtr = nullptr;
    detail::TransportStatusTracker                    statusTracker;
    std::unique_ptr<sched::SerialScheduler>            scheduler;
    QThread*                                           thread = nullptr;
    QModbusTcpClient*                                  client = nullptr;
    QTimer*                                            reconnectTimer = nullptr;
    std::atomic<bool>                                  autoReconnect{false};
    detail::QtConnectionState                         state;
    mutable std::mutex                                 errorMutex;
    std::string                                        lastError;
};

ModbusTcpClientTransport::ModbusTcpClientTransport(Config cfg, bus::EventBus* bus)
    : m_impl(std::make_unique<Impl>(std::move(cfg), bus)) {}

ModbusTcpClientTransport::~ModbusTcpClientTransport() = default;

std::string           ModbusTcpClientTransport::id()    const { return m_impl->cfg.id; }
TransportKind         ModbusTcpClientTransport::kind()  const { return TransportKind::ModbusTcpClient; }
ConnectionState       ModbusTcpClientTransport::state() const { return m_impl->state.load(std::memory_order_acquire); }
TransportStatus       ModbusTcpClientTransport::status() const {
    return m_impl->statusTracker.snapshot();
}

sched::RequestScheduler& ModbusTcpClientTransport::scheduler() { return *m_impl->scheduler; }

std::expected<void, std::string>
ModbusTcpClientTransport::connect() {
    return connect(std::stop_token{});
}

std::expected<void, std::string>
ModbusTcpClientTransport::connect(std::stop_token cancel) {
    if (QThread::currentThread() == m_impl->client->thread()) {
        return std::unexpected(
            std::string("connect() cannot block the Modbus TCP worker thread"));
    }
    std::unique_lock attempt(m_impl->state.attemptMutex, std::try_to_lock);
    if (!attempt) return std::unexpected("connection already in progress");
    if (cancel.stop_requested()) return std::unexpected("connection cancelled");
    if (state() == ConnectionState::Connected) return {};

    auto const deadline = detail::QtConnectionState::Clock::now()
                        + std::chrono::milliseconds(m_impl->cfg.connectTimeoutMs);
    auto const pending = std::make_shared<std::atomic_bool>(true);
    auto const started = std::make_shared<std::atomic_bool>(false);
    if (!detail::invokeQueued(m_impl->client, [this, pending, started, cancel, deadline] {
        if (!pending->load(std::memory_order_acquire) || cancel.stop_requested()
            || detail::QtConnectionState::Clock::now() >= deadline) return;
        m_impl->setLastError({});
        m_impl->state.store(ConnectionState::Connecting, std::memory_order_release);
        m_impl->statusTracker.update(ConnectionState::Connecting);
        m_impl->state.markReported();
        started->store(true, std::memory_order_release);
        m_impl->client->setConnectionParameter(
            QModbusDevice::NetworkAddressParameter, qs(m_impl->cfg.host));
        m_impl->client->setConnectionParameter(
            QModbusDevice::NetworkPortParameter, m_impl->cfg.port);
        m_impl->client->setTimeout(m_impl->cfg.requestTimeoutMs);
        m_impl->client->setNumberOfRetries(0);
        bool const kicked = m_impl->client->connectDevice();
        if (!kicked) {
            auto message = m_impl->client->errorString().toStdString();
            if (message.empty()) message = "connectDevice() returned false";
            m_impl->setLastError(message);
            m_impl->state.store(ConnectionState::Error, std::memory_order_release);
            m_impl->statusTracker.update(ConnectionState::Error, std::move(message));
            m_impl->state.markReported();
        }
    })) {
        auto const message = "connection dispatch failed";
        m_impl->state.store(ConnectionState::Error, std::memory_order_release);
        m_impl->statusTracker.update(ConnectionState::Error, message);
        m_impl->state.markReported();
        return std::unexpected(message);
    }

    auto const observed = m_impl->state.waitUntil(cancel, deadline, [started](ConnectionState state) {
        return started->load(std::memory_order_acquire) && detail::connectFinished(state);
    });
    pending->store(false, std::memory_order_release);
    if (cancel.stop_requested()) {
        detail::invokeQueued(m_impl->client, [this] { disconnect(); });
        return std::unexpected("connection cancelled");
    }
    if (!observed) {
        // Cancel the underlying attempt on its owning thread before a later
        // connect/auto-reconnect can start. No waiter or stack data is captured.
        detail::invokeQueued(m_impl->client, [this] {
            m_impl->client->disconnectDevice();
            auto const message = "connection timed out";
            m_impl->setLastError(message);
            m_impl->state.store(ConnectionState::Error, std::memory_order_release);
            m_impl->statusTracker.update(ConnectionState::Error, message);
            m_impl->state.markReported();
        });
    }
    armReconnectIfConfigured();
    if (observed == ConnectionState::Connected) return {};
    if (!observed) return std::unexpected("connection timed out");
    auto message = m_impl->getLastError();
    if (message.empty()) message = "connectDevice() returned false";
    return std::unexpected(std::move(message));
}

void ModbusTcpClientTransport::armReconnectIfConfigured() {
    if (m_impl->cfg.reconnectIntervalMs <= 0) return;
    if (m_impl->autoReconnect.load(std::memory_order_acquire)) return;
    m_impl->autoReconnect.store(true, std::memory_order_release);

    auto* impl = m_impl.get();
    int const intervalMs = m_impl->cfg.reconnectIntervalMs;

    detail::invokeQueued(m_impl->client, [impl, intervalMs] {
        if (!impl->autoReconnect.load(std::memory_order_acquire)) return;
        if (impl->reconnectTimer) {
            if (!impl->reconnectTimer->isActive()) {
                impl->reconnectTimer->start();
            }
            return;
        }
        impl->reconnectTimer = new QTimer(impl->client);
        impl->reconnectTimer->setInterval(intervalMs);
        impl->reconnectTimer->setSingleShot(false);
        QObject::connect(impl->reconnectTimer, &QTimer::timeout, impl->client,
            [impl] {
                if (!impl->autoReconnect.load(std::memory_order_acquire)) return;
                auto const s = impl->state.load(std::memory_order_acquire);
                if (s == ConnectionState::Connected) return;
                if (s == ConnectionState::Connecting) return;
                // Re-issue connectDevice on the client's own thread.
                impl->client->disconnectDevice();
                impl->client->setConnectionParameter(
                    QModbusDevice::NetworkAddressParameter, qs(impl->cfg.host));
                impl->client->setConnectionParameter(
                    QModbusDevice::NetworkPortParameter, impl->cfg.port);
                impl->client->setTimeout(impl->cfg.requestTimeoutMs);
                impl->client->setNumberOfRetries(0);
                impl->client->connectDevice();
            });
        impl->reconnectTimer->start();
    });
}

void ModbusTcpClientTransport::disconnect() {
    m_impl->autoReconnect.store(false, std::memory_order_release);
    m_impl->setLastError({});
    detail::invokeBlocking(m_impl->client, [this] {
        if (m_impl->reconnectTimer) m_impl->reconnectTimer->stop();
        m_impl->client->disconnectDevice();
    });

    m_impl->state.store(ConnectionState::Disconnected,
                        std::memory_order_release);
    m_impl->statusTracker.update(ConnectionState::Disconnected);
    m_impl->state.markReported();
}

ReadResult ModbusTcpClientTransport::read(ReadRequest const& req) {
    ReadResult result;
    result.startAddress = req.startAddress;

    if (QThread::currentThread() == m_impl->client->thread()) {
        result.errorMessage =
            "synchronous read cannot run on the Modbus TCP worker thread";
        return result;
    }
    if (state() != ConnectionState::Connected) {
        result.ok           = false;
        result.errorMessage = "not connected";
        return result;
    }

    auto pending = std::make_shared<PendingRead>();
    pending->result.startAddress = req.startAddress;
    QDeadlineTimer const deadline(m_impl->cfg.requestTimeoutMs * 2LL + 500, Qt::PreciseTimer);
    if (!detail::invokeBefore(m_impl->client, deadline, [this, req, pending] {
        QModbusDataUnit unit(core::toQModbus(req.table), req.startAddress, req.count);
        auto* reply = m_impl->client->sendReadRequest(unit, m_impl->cfg.slaveId);
        if (!reply) {
            pending->result.ok = false;
            QString err = m_impl->client->errorString();
            if (err.isEmpty()) err = QStringLiteral("sendReadRequest failed");
            pending->result.errorMessage = err.toStdString();
            pending->done.release();
            return;
        }
        if (reply->isFinished()) {
            if (reply->error() != QModbusDevice::NoError) {
                pending->result.ok = false;
                pending->result.errorMessage =
                    reply->errorString().toStdString();
            } else {
                pending->result.ok = true;
                pending->result.values =
                    core::fromQtWords(reply->result().values());
            }
            reply->deleteLater();
            pending->done.release();
            return;
        }
        QObject::connect(reply, &QModbusReply::finished, m_impl->client,
            [reply, pending] {
                if (reply->error() != QModbusDevice::NoError) {
                    pending->result.ok = false;
                    pending->result.errorMessage =
                        reply->errorString().toStdString();
                } else {
                    pending->result.ok = true;
                    pending->result.values =
                        core::fromQtWords(reply->result().values());
                }
                reply->deleteLater();
                pending->done.release();
            });
    }) || !pending->done.tryAcquire(1, deadline)) {
        result.ok           = false;
        result.errorMessage = "read timeout";
        return result;
    }
    return std::move(pending->result);
}

WriteResult ModbusTcpClientTransport::writeBatch(WriteBatch const& batch) {
    WriteResult result;
    if (QThread::currentThread() == m_impl->client->thread()) {
        result.errorMessage =
            "synchronous write cannot run on the Modbus TCP worker thread";
        return result;
    }
    if (state() != ConnectionState::Connected) {
        result.ok           = false;
        result.errorMessage = "not connected";
        return result;
    }
    if (batch.values.empty()) {
        result.ok = true;
        return result;
    }

    auto pending = std::make_shared<PendingWrite>();
    QDeadlineTimer const deadline(m_impl->cfg.requestTimeoutMs * 2LL + 500, Qt::PreciseTimer);
    if (!detail::invokeBefore(m_impl->client, deadline, [this, batch, pending] {
        int const valueCount = int(batch.values.size());
        QModbusDataUnit unit(core::toQModbus(batch.table), batch.startAddress, quint16(valueCount));
        for (int i = 0; i < valueCount; ++i) {
            unit.setValue(i, batch.values.at(i));
        }
        auto* reply = m_impl->client->sendWriteRequest(unit, m_impl->cfg.slaveId);
        if (!reply) {
            pending->result.ok = false;
            QString err = m_impl->client->errorString();
            if (err.isEmpty()) err = QStringLiteral("sendWriteRequest failed");
            pending->result.errorMessage = err.toStdString();
            pending->done.release();
            return;
        }
        if (reply->isFinished()) {
            if (reply->error() != QModbusDevice::NoError) {
                pending->result.ok = false;
                pending->result.errorMessage =
                    reply->errorString().toStdString();
            } else {
                pending->result.ok = true;
            }
            reply->deleteLater();
            pending->done.release();
            return;
        }
        QObject::connect(reply, &QModbusReply::finished, m_impl->client,
            [reply, pending] {
                if (reply->error() != QModbusDevice::NoError) {
                    pending->result.ok = false;
                    pending->result.errorMessage =
                        reply->errorString().toStdString();
                } else {
                    pending->result.ok = true;
                }
                reply->deleteLater();
                pending->done.release();
            });
    }) || !pending->done.tryAcquire(1, deadline)) {
        result.ok           = false;
        result.errorMessage = "write timeout";
        return result;
    }
    return std::move(pending->result);
}

// Async I/O — non-blocking; the shared QModbusReply helper posts the request to
// the client thread and delivers `done` on finished (see ModbusReplyAsync.h).
void ModbusTcpClientTransport::readAsync(ReadRequest const& req, ReadDone done) {
    if (state() != ConnectionState::Connected) {
        ReadResult r;
        r.startAddress = req.startAddress;
        r.ok = false;
        r.errorMessage = "not connected";
        done(std::move(r));
        return;
    }
    detail::modbusReadAsync(m_impl->client, m_impl->cfg.slaveId, req, std::move(done));
}

void ModbusTcpClientTransport::writeAsync(WriteBatch const& batch, WriteDone done) {
    if (state() != ConnectionState::Connected) {
        done(WriteResult{false, "not connected"});
        return;
    }
    detail::modbusWriteAsync(m_impl->client, m_impl->cfg.slaveId, batch, std::move(done));
}

} // namespace core::transport
