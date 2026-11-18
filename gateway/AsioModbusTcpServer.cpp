// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#include "AsioModbusTcpServer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <utility>

#include "nanomodbus.h"

#include "core/bus/BusEvents.h"

namespace core::gateway {

namespace {

std::uint16_t getU16(std::span<std::uint8_t const> data, std::size_t pos) {
    return std::uint16_t((std::uint16_t(data[pos]) << 8) | data[pos + 1]);
}

core::RegisterTable tableForReadFunction(std::uint8_t function) {
    return function == 0x04 ? core::RegisterTable::InputRegister
                            : core::RegisterTable::HoldingRegister;
}

} // namespace

AsioModbusTcpServer::AsioModbusTcpServer(config::TransportConfig cfg,
                                         gateway_asio::io_context& io,
                                         bus::EventBus& bus)
    : m_cfg(std::move(cfg))
    , m_io(&io)
    , m_bus(&bus)
    , m_scheduler(sched::makeScheduler(m_cfg.scheduler)) {
    m_scheduler->setDelayFn([this](int ms, std::function<void()> fn) {
        auto timer = std::make_shared<gateway_asio::steady_timer>(*m_io);
        timer->expires_after(std::chrono::milliseconds(ms));
        timer->async_wait([timer, fn = std::move(fn)](auto const& ec) mutable {
            if (!ec) fn();
        });
    });

    std::lock_guard lk(m_mtx);
    for (auto const& r : m_cfg.listenRanges) {
        ensureRangeLocked(r.table, r.startAddress, r.size);
    }
}

AsioModbusTcpServer::~AsioModbusTcpServer() {
    disconnect();
}

std::string AsioModbusTcpServer::id() const {
    return m_cfg.id;
}

transport::TransportKind AsioModbusTcpServer::kind() const {
    return transport::TransportKind::ModbusTcpServer;
}

transport::ConnectionState AsioModbusTcpServer::state() const {
    return m_state.load(std::memory_order_acquire);
}

std::expected<void, std::string> AsioModbusTcpServer::connect() {
    if (m_scheduler) m_scheduler->startAsync();
    std::lock_guard lk(m_mtx);
    gateway_error_code ec;
    auto const address = m_cfg.listenAddress.empty()
        ? gateway_asio::ip::address_v4::any()
        : gateway_asio::ip::make_address(m_cfg.listenAddress, ec);
    if (ec) {
        m_state.store(transport::ConnectionState::Error, std::memory_order_release);
        return std::unexpected("invalid listen address: " + ec.message());
    }

    gateway_asio::ip::tcp::endpoint endpoint(
        address,
        static_cast<gateway_asio::ip::port_type>(m_cfg.listenPort));
    m_acceptor = std::make_unique<gateway_asio::ip::tcp::acceptor>(*m_io);
    m_acceptor->open(endpoint.protocol(), ec);
    if (!ec) m_acceptor->set_option(gateway_asio::ip::tcp::acceptor::reuse_address(true), ec);
    if (!ec) m_acceptor->bind(endpoint, ec);
    if (!ec) m_acceptor->listen(m_cfg.maxClients > 0 ? m_cfg.maxClients : 1, ec);
    if (ec) {
        closeAllLocked();
        m_state.store(transport::ConnectionState::Error, std::memory_order_release);
        return std::unexpected("listen failed: " + ec.message());
    }

    m_state.store(transport::ConnectionState::Connected, std::memory_order_release);
    m_run = std::make_shared<int>(0);
    startAccept();
    return {};
}

void AsioModbusTcpServer::disconnect() {
    std::lock_guard lk(m_mtx);
    m_run.reset();
    if (m_scheduler) m_scheduler->stopAsync();
    closeAllLocked();
    m_state.store(transport::ConnectionState::Disconnected, std::memory_order_release);
}

sched::RequestScheduler& AsioModbusTcpServer::scheduler() {
    return *m_scheduler;
}

transport::ReadResult AsioModbusTcpServer::read(transport::ReadRequest const& req) {
    transport::ReadResult out;
    out.startAddress = req.startAddress;
    if (req.count <= 0 || req.startAddress < 0) {
        out.errorMessage = "invalid local server read range";
        return out;
    }
    out.values = readLocal(req.table, req.startAddress, req.count);
    if (int(out.values.size()) != req.count) {
        out.errorMessage = "local server read outside table";
        return out;
    }
    out.ok = true;
    return out;
}

transport::WriteResult AsioModbusTcpServer::writeBatch(transport::WriteBatch const& batch) {
    if (batch.startAddress < 0 || batch.values.empty()) {
        return {false, "invalid local server write range"};
    }
    if (!writeLocal(batch.table, batch.startAddress, batch.values, false)) {
        return {false, "local server write outside table"};
    }
    return {true, {}};
}

void AsioModbusTcpServer::setWriteAuthorizer(WriteAuthorizer authorizer) {
    m_writeAuthorizer = std::move(authorizer);
}

void AsioModbusTcpServer::startAccept() {
    if (!m_acceptor || state() != transport::ConnectionState::Connected) return;
    auto socket = std::make_shared<TcpSocket>(*m_io);
    m_acceptor->async_accept(*socket, [this, run = std::weak_ptr<int>(m_run), socket]
                             (gateway_error_code const& ec) {
        if (run.expired()) return;
        if (!ec) {
            bool accepted = false;
            {
                std::lock_guard lk(m_mtx);
                if (int(m_clients.size()) < std::max(1, m_cfg.maxClients)) {
                    m_clients.insert(socket);
                    m_sessionIds.emplace(
                        socket, m_cfg.id + ":" + std::to_string(m_nextSessionId++));
                    accepted = true;
                }
            }
            if (accepted) {
                startReadHeader(socket);
            } else {
                gateway_error_code ignored;
                socket->close(ignored);
            }
        }
        startAccept();
    });
}

void AsioModbusTcpServer::startReadHeader(std::shared_ptr<TcpSocket> socket) {
    auto header = std::make_shared<std::array<std::uint8_t, 7>>();
    gateway_asio::async_read(*socket, gateway_asio::buffer(*header),
        [this, run = std::weak_ptr<int>(m_run), socket, header]
        (gateway_error_code const& ec, std::size_t) {
            if (run.expired()) return;
            if (ec || state() != transport::ConnectionState::Connected) {
                removeClient(socket);
                return;
            }
            auto const length = getU16(*header, 4);
            if (length < 2 || length > 260) {
                removeClient(socket);
                return;
            }
            startReadBody(socket, header, length);
        });
}

void AsioModbusTcpServer::startReadBody(
    std::shared_ptr<TcpSocket> socket,
    std::shared_ptr<std::array<std::uint8_t, 7>> header,
    std::uint16_t length) {
    auto adu = std::make_shared<std::vector<std::uint8_t>>(header->begin(), header->end());
    adu->resize(6 + length);
    gateway_asio::async_read(*socket, gateway_asio::buffer(adu->data() + 7, length - 1),
        [this, run = std::weak_ptr<int>(m_run), socket, adu]
        (gateway_error_code const& ec, std::size_t) {
            if (run.expired()) return;
            if (ec || state() != transport::ConnectionState::Connected) {
                removeClient(socket);
                return;
            }
            auto response = std::make_shared<std::vector<std::uint8_t>>(
                handleRequest(socket, *adu));
            if (response->empty()) {
                startReadHeader(socket);
                return;
            }
            gateway_asio::async_write(*socket, gateway_asio::buffer(*response),
                [this, run, socket, response](gateway_error_code const& writeEc, std::size_t) {
                    if (run.expired()) return;
                    if (!writeEc) {
                        startReadHeader(socket);
                    } else {
                        removeClient(socket);
                    }
                });
        });
}

std::vector<std::uint8_t> AsioModbusTcpServer::handleRequest(
    std::shared_ptr<TcpSocket> const& socket,
    std::vector<std::uint8_t> const& adu) {
    nmbs::ResponseHeader header;
    std::span<std::uint8_t const> pdu;
    std::string error;
    if (!nmbs::parseRequestHeader(adu, header, pdu, error)) return {};
    if (pdu.empty()) return {};

    auto const function = pdu[0];
    if (header.unitId != m_cfg.slaveId) {
        return nmbs::buildExceptionResponse(
            header.transactionId, header.unitId, function, 0x0B);
    }
    if (function == 0x03 || function == 0x04) {
        if (pdu.size() != 5) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x03);
        }
        auto const start = getU16(pdu, 1);
        auto const count = getU16(pdu, 3);
        if (count == 0 || count > 125) {
            return nmbs::buildExceptionResponse(
                header.transactionId, header.unitId, function, 0x03);
        }
        auto values = readLocal(tableForReadFunction(function), start, count);
        if (values.size() != count) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x02);
        }
        return nmbs::buildReadRegistersResponse(
            header.transactionId,
            header.unitId,
            function == 0x03 ? nmbs::Function::ReadHoldingRegisters
                             : nmbs::Function::ReadInputRegisters,
            values);
    }

    if (function == 0x06) {
        if (pdu.size() != 5) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x03);
        }
        auto const address = getU16(pdu, 1);
        auto const value = getU16(pdu, 3);
        core::RegisterWords values{value};
        if (!rangeAllowed(core::RegisterTable::HoldingRegister, address, 1)) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x02);
        }
        auto event = makeWriteEvent(socket, header.unitId, address, values);
        std::string authorizationError;
        if (!authorizeAndPublish(event, authorizationError)) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x06);
        }
        if (!writeLocal(core::RegisterTable::HoldingRegister, address, values, false)) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x02);
        }
        if (m_bus) m_bus->publish(event);
        return nmbs::buildWriteSingleRegisterResponse(
            header.transactionId, header.unitId, address, value);
    }

    if (function == 0x10) {
        if (pdu.size() < 6) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x03);
        }
        auto const start = getU16(pdu, 1);
        auto const count = getU16(pdu, 3);
        auto const byteCount = pdu[5];
        if (count == 0 || count > 123
            || byteCount != count * 2
            || pdu.size() != std::size_t(6 + byteCount)) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x03);
        }

        core::RegisterWords values;
        values.reserve(count);
        for (std::uint16_t i = 0; i < count; i++) {
            values.push_back(getU16(pdu, 6 + i * 2));
        }
        if (!rangeAllowed(core::RegisterTable::HoldingRegister, start, count)) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x02);
        }
        auto event = makeWriteEvent(socket, header.unitId, start, values);
        std::string authorizationError;
        if (!authorizeAndPublish(event, authorizationError)) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x06);
        }
        if (!writeLocal(core::RegisterTable::HoldingRegister, start, values, false)) {
            return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x02);
        }
        if (m_bus) m_bus->publish(event);
        return nmbs::buildWriteMultipleRegistersResponse(
            header.transactionId, header.unitId, start, count);
    }

    return nmbs::buildExceptionResponse(header.transactionId, header.unitId, function, 0x01);
}

bus::ServerWriteEvent AsioModbusTcpServer::makeWriteEvent(
    std::shared_ptr<TcpSocket> const& socket,
    int unitId,
    int start,
    core::RegisterWords values) {
    bus::ServerWriteEvent event{id(), core::RegisterTable::HoldingRegister,
                                start, std::move(values)};
    {
        std::lock_guard lock(m_mtx);
        auto const it = m_sessionIds.find(socket);
        if (it != m_sessionIds.end()) event.sessionId = it->second;
    }
    gateway_error_code ec;
    auto const remote = socket->remote_endpoint(ec);
    if (!ec) event.sourceAddress = remote.address().to_string();
    event.unitId = unitId;
    return event;
}

bool AsioModbusTcpServer::authorizeAndPublish(
    bus::ServerWriteEvent const& event,
    std::string& error) {
    return !m_writeAuthorizer || m_writeAuthorizer(event, error);
}

core::RegisterWords AsioModbusTcpServer::readLocal(core::RegisterTable table, int start, int count) {
    if (!rangeAllowed(table, start, count)) return {};
    std::lock_guard lk(m_mtx);
    auto it = m_tables.find(table);
    if (it == m_tables.end() || start < 0 || count < 0
        || start + count > int(it->second.size())) {
        return {};
    }
    return core::RegisterWords(it->second.begin() + start, it->second.begin() + start + count);
}

bool AsioModbusTcpServer::writeLocal(core::RegisterTable table,
                                     int start,
                                     core::RegisterWords const& values,
                                     bool publishEvent) {
    if (!rangeAllowed(table, start, int(values.size()))) return false;
    {
        std::lock_guard lk(m_mtx);
        auto it = m_tables.find(table);
        if (it == m_tables.end()
            || start < 0
            || start + int(values.size()) > int(it->second.size())) {
            return false;
        }
        auto& target = it->second;
        std::copy(values.begin(), values.end(), target.begin() + start);
    }
    if (publishEvent && m_bus) {
        m_bus->publish(bus::ServerWriteEvent{id(), table, start, values});
    }
    return true;
}

bool AsioModbusTcpServer::rangeAllowed(
    core::RegisterTable table, int start, int count) const {
    if (start < 0 || count <= 0
        || std::int64_t(start) + count > 65536) {
        return false;
    }
    for (auto const& range : m_cfg.listenRanges) {
        if (range.table != table) continue;
        if (start >= range.startAddress
            && std::int64_t(start) + count
                <= std::int64_t(range.startAddress) + range.size) {
            return true;
        }
    }
    return false;
}

void AsioModbusTcpServer::removeClient(
    std::shared_ptr<TcpSocket> const& socket) {
    gateway_error_code ignored;
    if (socket && socket->is_open()) {
        socket->shutdown(
            gateway_asio::ip::tcp::socket::shutdown_both, ignored);
        socket->close(ignored);
    }
    std::lock_guard lk(m_mtx);
    m_clients.erase(socket);
    m_sessionIds.erase(socket);
}

void AsioModbusTcpServer::ensureRangeLocked(core::RegisterTable table, int start, int count) {
    if (start < 0 || count < 0) return;
    auto& words = m_tables[table];
    auto const need = std::size_t(start + count);
    if (words.size() < need) words.resize(need, 0);
}

void AsioModbusTcpServer::closeAllLocked() {
    gateway_error_code ignored;
    for (auto const& client : m_clients) {
        if (!client || !client->is_open()) continue;
        client->shutdown(
            gateway_asio::ip::tcp::socket::shutdown_both, ignored);
        client->close(ignored);
    }
    m_clients.clear();
    m_sessionIds.clear();
    if (m_acceptor && m_acceptor->is_open()) {
        m_acceptor->cancel(ignored);
        m_acceptor->close(ignored);
    }
    m_acceptor.reset();
}

} // namespace core::gateway
