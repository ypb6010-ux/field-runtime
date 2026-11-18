// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#include "AsioModbusTcpClient.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

#include "nanomodbus.h"

namespace core::gateway {

namespace {

nmbs::Function functionForRead(core::RegisterTable table, std::string& error) {
    switch (table) {
        case core::RegisterTable::HoldingRegister:
            return nmbs::Function::ReadHoldingRegisters;
        case core::RegisterTable::InputRegister:
            return nmbs::Function::ReadInputRegisters;
        default:
            error = "unsupported Modbus read table";
            return nmbs::Function::ReadHoldingRegisters;
    }
}

} // namespace

AsioModbusTcpClient::AsioModbusTcpClient(config::TransportConfig cfg,
                                         gateway_asio::io_context& io)
    : m_cfg(std::move(cfg))
    , m_io(&io)
    , m_socket(std::make_shared<gateway_asio::ip::tcp::socket>(io))
    , m_reconnectTimer(std::make_unique<gateway_asio::steady_timer>(io))
    , m_connectTimer(std::make_unique<gateway_asio::steady_timer>(io)) {
    // This transport reads one complete exchange at a time. Transaction IDs
    // validate responses; they do not demultiplex simultaneous socket readers.
    m_cfg.scheduler.maxInflight = 1;
    m_scheduler = sched::makeScheduler(m_cfg.scheduler);
    m_scheduler->setDelayFn([this](int ms, std::function<void()> fn) {
        auto timer = std::make_shared<gateway_asio::steady_timer>(*m_io);
        timer->expires_after(std::chrono::milliseconds(ms));
        timer->async_wait([timer, fn = std::move(fn)](auto const& ec) mutable {
            if (!ec) fn();
        });
    });
}

AsioModbusTcpClient::~AsioModbusTcpClient() {
    m_lifetime.reset();
    disconnect();
}

std::string AsioModbusTcpClient::id() const {
    return m_cfg.id;
}

transport::TransportKind AsioModbusTcpClient::kind() const {
    return transport::TransportKind::ModbusTcpClient;
}

transport::ConnectionState AsioModbusTcpClient::state() const {
    return m_state.load(std::memory_order_acquire);
}

std::expected<void, std::string> AsioModbusTcpClient::connect() {
    if (m_scheduler) m_scheduler->startAsync();
    std::lock_guard lk(m_socketMtx);
    m_state.store(transport::ConnectionState::Connecting, std::memory_order_release);

    gateway_error_code ec;
    gateway_asio::ip::tcp::resolver resolver(*m_io);
    auto endpoints = resolver.resolve(m_cfg.host, std::to_string(m_cfg.port), ec);
    if (ec) {
        m_state.store(transport::ConnectionState::Error, std::memory_order_release);
        scheduleReconnect();
        return std::unexpected("resolve " + m_cfg.host + ":" + std::to_string(m_cfg.port)
            + " failed: " + ec.message());
    }

    closeSocketLocked();
    m_socket = std::make_shared<gateway_asio::ip::tcp::socket>(*m_io);
    gateway_asio::connect(*m_socket, endpoints, ec);
    if (ec) {
        m_state.store(transport::ConnectionState::Error, std::memory_order_release);
        scheduleReconnect();
        return std::unexpected("connect " + m_cfg.host + ":" + std::to_string(m_cfg.port)
            + " failed: " + ec.message());
    }

    m_socket->set_option(gateway_asio::ip::tcp::no_delay(true), ec);
    m_state.store(transport::ConnectionState::Connected, std::memory_order_release);
    return {};
}

void AsioModbusTcpClient::disconnect() {
    ++m_generation;
    if (m_reconnectTimer) {
        gateway_error_code ignored;
        m_reconnectTimer->cancel(ignored);
    }
    if (m_connectTimer) {
        gateway_error_code ignored;
        m_connectTimer->cancel(ignored);
    }
    m_reconnectPending = false;
    std::lock_guard lk(m_socketMtx);
    if (m_scheduler) m_scheduler->stopAsync();
    closeSocketLocked();
    // Disconnected (vs Error) marks a deliberate stop, so the reconnect chain
    // bails on its next hop and we don't fight a manual shutdown.
    m_state.store(transport::ConnectionState::Disconnected, std::memory_order_release);
}

sched::RequestScheduler& AsioModbusTcpClient::scheduler() {
    return *m_scheduler;
}

transport::ReadResult AsioModbusTcpClient::read(transport::ReadRequest const& req) {
    transport::ReadResult out;
    out.startAddress = req.startAddress;
    if (state() != transport::ConnectionState::Connected) {
        out.errorMessage = "Modbus TCP client is not connected";
        return out;
    }
    if (req.count <= 0 || req.count > 125 || req.startAddress < 0
        || std::int64_t(req.startAddress) + req.count > 65536) {
        out.errorMessage = "invalid Modbus read range";
        return out;
    }

    std::string error;
    auto const function = functionForRead(req.table, error);
    if (!error.empty()) {
        out.errorMessage = error;
        return out;
    }

    auto const tx = nextTransactionId();
    auto request = nmbs::buildReadRequest(nmbs::ReadRequest{
        tx,
        std::uint8_t(m_cfg.slaveId),
        function,
        std::uint16_t(req.startAddress),
        std::uint16_t(req.count)
    });
    auto response = transact(request, error);
    if (!error.empty()) {
        out.errorMessage = error;
        return out;
    }

    if (!nmbs::parseReadResponse(response, tx, function, out.values, error)) {
        out.errorMessage = error;
        return out;
    }

    out.ok = true;
    return out;
}

transport::WriteResult AsioModbusTcpClient::writeBatch(transport::WriteBatch const& batch) {
    if (state() != transport::ConnectionState::Connected) {
        return {false, "Modbus TCP client is not connected"};
    }
    if (batch.table != core::RegisterTable::HoldingRegister) {
        return {false, "unsupported Modbus write table"};
    }
    if (batch.startAddress < 0 || batch.values.empty()
        || batch.values.size() > 123
        || std::int64_t(batch.startAddress) + batch.values.size() > 65536) {
        return {false, "invalid Modbus write range"};
    }

    auto const tx = nextTransactionId();
    auto request = nmbs::buildWriteMultipleRegistersRequest(
        nmbs::WriteMultipleRegistersRequest{
            tx,
            std::uint8_t(m_cfg.slaveId),
            std::uint16_t(batch.startAddress),
            batch.values
        });

    std::string error;
    auto response = transact(request, error);
    if (!error.empty()) return {false, error};

    if (!nmbs::parseWriteMultipleRegistersResponse(
            response,
            tx,
            std::uint16_t(batch.startAddress),
            std::uint16_t(batch.values.size()),
            error)) {
        return {false, error};
    }
    return {true, {}};
}

std::vector<std::uint8_t> AsioModbusTcpClient::transact(
    std::vector<std::uint8_t> const& request,
    std::string& error) {
    std::lock_guard lk(m_socketMtx);
    if (m_transactionActive->exchange(true)) {
        error = "Modbus TCP transaction already in flight";
        return {};
    }
    struct Release {
        std::atomic_bool& active;
        ~Release() { active.store(false); }
    } release{*m_transactionActive};
    if (!m_socket->is_open()) {
        error = "Modbus TCP socket is closed";
        m_state.store(transport::ConnectionState::Disconnected, std::memory_order_release);
        return {};
    }

    gateway_error_code ec;
    gateway_asio::write(*m_socket, gateway_asio::buffer(request), ec);
    if (ec) {
        error = "Modbus TCP write failed: " + ec.message();
        closeSocketLocked();
        m_state.store(transport::ConnectionState::Error, std::memory_order_release);
        return {};
    }

    std::array<std::uint8_t, 7> header{};
    gateway_asio::read(*m_socket, gateway_asio::buffer(header), ec);
    if (ec) {
        error = "Modbus TCP read header failed: " + ec.message();
        closeSocketLocked();
        m_state.store(transport::ConnectionState::Error, std::memory_order_release);
        return {};
    }

    auto const length = std::uint16_t((std::uint16_t(header[4]) << 8) | header[5]);
    if (length < 2 || length > 260) {
        error = "invalid Modbus TCP response length";
        closeSocketLocked();
        m_state.store(transport::ConnectionState::Error, std::memory_order_release);
        return {};
    }

    std::vector<std::uint8_t> response(header.begin(), header.end());
    response.resize(6 + length);
    gateway_asio::read(*m_socket, gateway_asio::buffer(response.data() + 7, length - 1), ec);
    if (ec) {
        error = "Modbus TCP read payload failed: " + ec.message();
        closeSocketLocked();
        m_state.store(transport::ConnectionState::Error, std::memory_order_release);
        return {};
    }
    if (response[6] != request[6]) {
        error = "unexpected Modbus TCP unit id";
        return {};
    }
    return response;
}

void AsioModbusTcpClient::readAsync(transport::ReadRequest const& req, ReadDone done) {
    transport::ReadResult out;
    out.startAddress = req.startAddress;
    if (state() != transport::ConnectionState::Connected) {
        out.errorMessage = "Modbus TCP client is not connected";
        done(std::move(out));
        return;
    }
    if (req.count <= 0 || req.count > 125 || req.startAddress < 0
        || std::int64_t(req.startAddress) + req.count > 65536) {
        out.errorMessage = "invalid Modbus read range";
        done(std::move(out));
        return;
    }

    std::string error;
    auto const function = functionForRead(req.table, error);
    if (!error.empty()) {
        out.errorMessage = error;
        done(std::move(out));
        return;
    }

    auto const tx = nextTransactionId();
    auto request = std::make_shared<std::vector<std::uint8_t>>(
        nmbs::buildReadRequest(nmbs::ReadRequest{
            tx,
            std::uint8_t(m_cfg.slaveId),
            function,
            std::uint16_t(req.startAddress),
            std::uint16_t(req.count)
        }));

    transactAsync(std::move(request),
        [this, req, tx, function, done = std::move(done)](
            std::vector<std::uint8_t> response, std::string err) mutable {
            transport::ReadResult result;
            result.startAddress = req.startAddress;
            if (!err.empty()) {
                result.errorMessage = std::move(err);
                done(std::move(result));
                return;
            }
            std::string parseError;
            if (!nmbs::parseReadResponse(response, tx, function, result.values, parseError)) {
                result.errorMessage = parseError;
                done(std::move(result));
                return;
            }
            result.ok = true;
            if (req.table == core::RegisterTable::HoldingRegister) {
                cacheHoldingRegisters(req.startAddress, result.values);
            }
            done(std::move(result));
        });
}

void AsioModbusTcpClient::writeAsync(transport::WriteBatch const& batch, WriteDone done) {
    if (state() != transport::ConnectionState::Connected) {
        done({false, "Modbus TCP client is not connected"});
        return;
    }
    if (batch.table != core::RegisterTable::HoldingRegister) {
        done({false, "unsupported Modbus write table"});
        return;
    }
    if (batch.startAddress < 0 || batch.values.empty()
        || batch.values.size() > 123
        || std::int64_t(batch.startAddress) + batch.values.size() > 65536) {
        done({false, "invalid Modbus write range"});
        return;
    }

    auto const tx = nextTransactionId();
    auto request = std::make_shared<std::vector<std::uint8_t>>(
        nmbs::buildWriteMultipleRegistersRequest(
            nmbs::WriteMultipleRegistersRequest{
                tx,
                std::uint8_t(m_cfg.slaveId),
                std::uint16_t(batch.startAddress),
                batch.values
            }));

    auto const startAddress = std::uint16_t(batch.startAddress);
    auto const count = std::uint16_t(batch.values.size());
    transactAsync(std::move(request),
        [tx, startAddress, count, done = std::move(done)](
            std::vector<std::uint8_t> response, std::string err) mutable {
            if (!err.empty()) {
                done({false, std::move(err)});
                return;
            }
            std::string parseError;
            if (!nmbs::parseWriteMultipleRegistersResponse(
                    response, tx, startAddress, count, parseError)) {
                done({false, parseError});
                return;
            }
            done({true, {}});
        });
}

// Fully async request/response on the single gateway io thread: async_write →
// async_read(header) → async_read(payload), bounded by a `requestTimeoutMs`
// deadline timer. Whichever of the I/O chain or the deadline fires first wins
// (guarded by `finished`); a timeout closes the socket so the next request
// starts clean. No call ever blocks the io thread waiting on the device.
void AsioModbusTcpClient::transactAsync(
    std::shared_ptr<std::vector<std::uint8_t>> request,
    TransactDone done) {
    std::shared_ptr<gateway_asio::ip::tcp::socket> socket;
    auto const generation = m_generation.load();
    {
        std::lock_guard lk(m_socketMtx);
        socket = m_socket;
    }
    if (!socket->is_open() || state() != transport::ConnectionState::Connected) {
        done({}, "Modbus TCP socket is closed");
        return;
    }

    struct Txn {
        std::shared_ptr<std::vector<std::uint8_t>> request;
        std::array<std::uint8_t, 7> header{};
        std::vector<std::uint8_t> response;
        TransactDone done;
        std::shared_ptr<gateway_asio::steady_timer> timer;
        bool finished = false;
    };

    auto txn = std::make_shared<Txn>();
    txn->request = std::move(request);
    txn->done = std::move(done);
    txn->timer = std::make_shared<gateway_asio::steady_timer>(*m_io);

    auto active = m_transactionActive;
    if (active->exchange(true)) {
        txn->done({}, "Modbus TCP transaction already in flight");
        return;
    }
    auto finish = [this, life = std::weak_ptr<int>(m_lifetime), generation, txn, active](
                      std::vector<std::uint8_t> response, std::string err) {
        if (txn->finished) return;
        txn->finished = true;
        gateway_error_code ignored;
        txn->timer->cancel(ignored);
        if (life.expired()) {
            active->store(false);
            txn->done({}, "Modbus TCP client stopped");
            return;
        }
        if (generation != m_generation) {
            active->store(false);
            txn->done({}, "Modbus TCP connection replaced");
            return;
        }
        if (!err.empty()) failSocketAsync(err);
        active->store(false);
        if (err.empty() && response[6] != (*txn->request)[6]) {
            txn->done({}, "unexpected Modbus TCP unit id");
            return;
        }
        txn->done(std::move(response), std::move(err));
    };

    auto const timeoutMs = m_cfg.requestTimeoutMs > 0 ? m_cfg.requestTimeoutMs : 1000;
    txn->timer->expires_after(std::chrono::milliseconds(timeoutMs));
    txn->timer->async_wait([finish](gateway_error_code const& ec) {
        if (ec) return;  // cancelled by completion
        finish({}, "Modbus TCP request timeout");
    });

    gateway_asio::async_write(*socket, gateway_asio::buffer(*txn->request),
        [socket, txn, finish](gateway_error_code ec, std::size_t) {
            if (txn->finished) return;
            if (ec) {
                finish({}, "Modbus TCP write failed: " + ec.message());
                return;
            }
            gateway_asio::async_read(*socket, gateway_asio::buffer(txn->header),
                [socket, txn, finish](gateway_error_code ec, std::size_t) {
                    if (txn->finished) return;
                    if (ec) {
                        finish({}, "Modbus TCP read header failed: " + ec.message());
                        return;
                    }
                    auto const length = std::uint16_t(
                        (std::uint16_t(txn->header[4]) << 8) | txn->header[5]);
                    if (length < 2 || length > 260) {
                        finish({}, "invalid Modbus TCP response length");
                        return;
                    }
                    txn->response.assign(txn->header.begin(), txn->header.end());
                    txn->response.resize(6 + length);
                    gateway_asio::async_read(*socket,
                        gateway_asio::buffer(txn->response.data() + 7, length - 1),
                        [socket, txn, finish](gateway_error_code ec, std::size_t) {
                            if (txn->finished) return;
                            if (ec) {
                                finish({}, "Modbus TCP read payload failed: " + ec.message());
                                return;
                            }
                            finish(std::move(txn->response), {});
                        });
                });
        });
}

void AsioModbusTcpClient::failSocketAsync(std::string const&) {
    {
        std::lock_guard lk(m_socketMtx);
        ++m_generation;
        closeSocketLocked();
        m_state.store(transport::ConnectionState::Error, std::memory_order_release);
    }
    m_scheduler->cancelModule("control.write." + m_cfg.id);
    scheduleReconnect();
}

void AsioModbusTcpClient::requestReconnect() {
    if (!m_io) return;
    if (m_scheduler) m_scheduler->startAsync();
    // Hop onto the io thread; never block the caller (control socket handler).
    // Unlike disconnect() this leaves the scheduler running, then attempts an
    // immediate async reconnect (falling back to the interval loop on failure).
    auto const generation = m_generation.load();
    auto reconnect = [this, life = std::weak_ptr<int>(m_lifetime), generation] {
        if (life.expired() || generation != m_generation
            || state() == transport::ConnectionState::Connecting) return;
        ++m_generation;
        m_reconnectFailures = 0;
        {
            std::lock_guard lk(m_socketMtx);
            closeSocketLocked();
            m_state.store(transport::ConnectionState::Error, std::memory_order_release);
        }
        m_scheduler->cancelModule("control.write." + m_cfg.id);
        if (m_reconnectTimer) {
            gateway_error_code ignored;
            m_reconnectTimer->cancel(ignored);
        }
        if (m_connectTimer) {
            gateway_error_code ignored;
            m_connectTimer->cancel(ignored);
        }
        m_reconnectPending = false;
        attemptReconnect();
    };
    if (m_io->get_executor().running_in_this_thread()) reconnect();
    else gateway_asio::post(*m_io, std::move(reconnect));
}

void AsioModbusTcpClient::scheduleReconnect() {
    if (!m_io || m_cfg.reconnectIntervalMs == 0) return;
    // Always hop onto the io thread so the timer/flag are touched single-threaded.
    auto const generation = m_generation.load();
    auto const life = std::weak_ptr<int>(m_lifetime);
    gateway_asio::post(*m_io, [this, life, generation] {
        if (life.expired() || generation != m_generation) return;
        if (m_reconnectPending) return;
        if (state() != transport::ConnectionState::Error) return;
        auto const base = std::int64_t(m_cfg.reconnectIntervalMs);
        auto const interval = std::min(base << m_reconnectFailures,
                                       std::max<std::int64_t>(base, 60000));
        m_reconnectFailures = std::min(4, m_reconnectFailures + 1);
        m_reconnectPending = true;
        // Spread similar retry intervals across transports without retrying
        // earlier than the configured base or exceeding the backoff ceiling.
        auto const extra = std::hash<std::string>{}(m_cfg.id) % (interval / 10 + 1);
        auto const delay = std::min(interval + std::int64_t(extra),
                                    std::max<std::int64_t>(base, 60000));
        m_reconnectTimer->expires_after(std::chrono::milliseconds(delay));
        m_reconnectTimer->async_wait([this, life, generation](gateway_error_code const& ec) {
            if (ec || life.expired() || generation != m_generation) return;
            m_reconnectPending = false;
            attemptReconnect();
        });
    });
}

void AsioModbusTcpClient::attemptReconnect() {
    if (state() != transport::ConnectionState::Error) return;  // manual stop / already up
    m_state.store(transport::ConnectionState::Connecting, std::memory_order_release);
    auto const generation = ++m_generation;
    auto const life = std::weak_ptr<int>(m_lifetime);
    auto socket = std::make_shared<gateway_asio::ip::tcp::socket>(*m_io);
    {
        std::lock_guard lk(m_socketMtx);
        closeSocketLocked();
        m_socket = socket;
    }
    auto resolver = std::make_shared<gateway_asio::ip::tcp::resolver>(*m_io);
    int const timeoutMs =
        m_cfg.connectTimeoutMs > 0 ? m_cfg.connectTimeoutMs : 3000;
    m_connectTimer->expires_after(std::chrono::milliseconds(timeoutMs));
    m_connectTimer->async_wait([this, life, generation, resolver](gateway_error_code const& ec) {
        if (ec || life.expired() || generation != m_generation
            || state() != transport::ConnectionState::Connecting) return;
        resolver->cancel();
        {
            std::lock_guard lk(m_socketMtx);
            closeSocketLocked();
            m_state.store(
                transport::ConnectionState::Error,
                std::memory_order_release);
        }
        scheduleReconnect();
    });
    resolver->async_resolve(m_cfg.host, std::to_string(m_cfg.port),
        [this, life, generation, resolver, socket](gateway_error_code const& ec,
                         gateway_asio::ip::tcp::resolver::results_type endpoints) {
            if (life.expired() || generation != m_generation
                || state() != transport::ConnectionState::Connecting) return;
            if (ec) {
                gateway_error_code ignored;
                m_connectTimer->cancel(ignored);
                m_state.store(transport::ConnectionState::Error, std::memory_order_release);
                scheduleReconnect();
                return;
            }
            gateway_asio::async_connect(*socket, endpoints,
                [this, life, generation, socket](gateway_error_code const& cec,
                       gateway_asio::ip::tcp::endpoint const&) {
                    if (life.expired() || generation != m_generation
                        || state() != transport::ConnectionState::Connecting) return;
                    if (cec) {
                        gateway_error_code ignored;
                        m_connectTimer->cancel(ignored);
                        m_state.store(transport::ConnectionState::Error, std::memory_order_release);
                        scheduleReconnect();
                        return;
                    }
                    gateway_error_code ignored;
                    m_connectTimer->cancel(ignored);
                    socket->set_option(gateway_asio::ip::tcp::no_delay(true), ignored);
                    m_reconnectFailures = 0;
                    m_state.store(transport::ConnectionState::Connected, std::memory_order_release);
                });
        });
}

void AsioModbusTcpClient::cacheHoldingRegisters(int startAddress,
                                                core::RegisterWords const& values) {
    std::lock_guard lk(m_cacheMtx);
    for (std::size_t i = 0; i < values.size(); i++) {
        m_hrCache[startAddress + int(i)] = values[i];
    }
}

core::RegisterWords AsioModbusTcpClient::snapshotHoldingRegisters(int start, int count) const {
    core::RegisterWords out(count > 0 ? std::size_t(count) : 0, 0);
    if (count <= 0) return out;
    std::lock_guard lk(m_cacheMtx);
    for (int i = 0; i < count; i++) {
        auto it = m_hrCache.find(start + i);
        if (it != m_hrCache.end()) out[std::size_t(i)] = it->second;
    }
    return out;
}

std::uint16_t AsioModbusTcpClient::nextTransactionId() {
    auto next = m_transactionId.fetch_add(1, std::memory_order_acq_rel);
    if (next == 0) next = m_transactionId.fetch_add(1, std::memory_order_acq_rel);
    return next;
}

void AsioModbusTcpClient::closeSocketLocked() {
    gateway_error_code ignored;
    if (m_socket->is_open()) {
        m_socket->shutdown(gateway_asio::ip::tcp::socket::shutdown_both, ignored);
        m_socket->close(ignored);
    }
}

} // namespace core::gateway
