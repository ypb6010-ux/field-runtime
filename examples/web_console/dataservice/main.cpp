// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
//
// field_console_dataservice — hardware-free data simulation for the web_console
// example. Exposes three southbound faces driven by one SimEngine so the gateway
// / console see "moving" data without real devices:
//   - Modbus TCP server  (default :1502, unit 1, HR)
//   - S7 server          (snap7, :102, DB1)
//   - OPC UA server      (open62541, opc.tcp://:4840, ns=2;s=Sim_<addr>)
// See docs/DATA_SERVICE.md for the data dictionary.
#include <array>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "SimEngine.h"

#include "GatewayAsio.h"
#include "nanomodbus.h"

#include <open62541/server.h>
#include <open62541/server_config_default.h>
#include <open62541/types.h>

#include <snap7/snap7_libmain.h>

namespace {

std::atomic<bool> g_running{true};
void onSignal(int) { g_running = false; }

bool parsePort(std::string_view text, std::uint16_t& port) {
    unsigned value = 0;
    auto const end = text.data() + text.size();
    auto const result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end || value < 1 || value > 65535)
        return false;
    port = static_cast<std::uint16_t>(value);
    return true;
}

double nowSeconds(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

std::uint16_t getU16(std::span<std::uint8_t const> d, std::size_t pos) {
    return std::uint16_t((std::uint16_t(d[pos]) << 8) | d[pos + 1]);
}

bool wouldBlock(gateway_error_code const& error) {
    return error == gateway_asio::error::would_block
        || error == gateway_asio::error::try_again;
}

bool readExact(gateway_asio::ip::tcp::socket& socket,
               std::span<std::uint8_t> destination) {
    std::size_t used = 0;
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (used < destination.size() && g_running.load()
           && std::chrono::steady_clock::now() < deadline) {
        gateway_error_code error;
        auto const count = socket.read_some(
            gateway_asio::buffer(
                destination.data() + used,
                destination.size() - used),
            error);
        if (wouldBlock(error)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (error || count == 0) return false;
        used += count;
    }
    return used == destination.size();
}

bool writeExact(gateway_asio::ip::tcp::socket& socket,
                std::span<std::uint8_t const> source) {
    std::size_t used = 0;
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (used < source.size() && g_running.load()
           && std::chrono::steady_clock::now() < deadline) {
        gateway_error_code error;
        auto const count = socket.write_some(
            gateway_asio::buffer(
                source.data() + used,
                source.size() - used),
            error);
        if (wouldBlock(error)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (error || count == 0) return false;
        used += count;
    }
    return used == source.size();
}

// ── Modbus face: blocking accept/serve loop on its own thread, holding[] guarded
//    by a mutex shared with the SimEngine ticker. ──────────────────────────────
struct ModbusFace {
    std::vector<std::uint16_t> holding = std::vector<std::uint16_t>(128, 0);
    std::mutex mtx;
};

std::vector<std::uint8_t> serveModbus(ModbusFace& face, std::span<std::uint8_t const> adu) {
    nmbs::ResponseHeader h;
    std::span<std::uint8_t const> pdu;
    std::string err;
    if (!nmbs::parseRequestHeader(adu, h, pdu, err) || pdu.empty()) return {};
    auto const fn = pdu[0];
    std::lock_guard lk(face.mtx);
    if (fn == 0x03 || fn == 0x04) {
        if (pdu.size() != 5) return nmbs::buildExceptionResponse(h.transactionId, h.unitId, fn, 0x03);
        auto const start = getU16(pdu, 1), count = getU16(pdu, 3);
        if (count == 0 || std::size_t(start) + count > face.holding.size())
            return nmbs::buildExceptionResponse(h.transactionId, h.unitId, fn, 0x02);
        return nmbs::buildReadRegistersResponse(
            h.transactionId, h.unitId,
            fn == 0x03 ? nmbs::Function::ReadHoldingRegisters : nmbs::Function::ReadInputRegisters,
            std::span<std::uint16_t const>(face.holding.data() + start, count));
    }
    if (fn == 0x10) {
        if (pdu.size() < 6) return nmbs::buildExceptionResponse(h.transactionId, h.unitId, fn, 0x03);
        auto const start = getU16(pdu, 1), count = getU16(pdu, 3);
        auto const byteCount = std::size_t(pdu[5]);
        if (count == 0 || count > 123
            || std::size_t(start) + count > face.holding.size())
            return nmbs::buildExceptionResponse(h.transactionId, h.unitId, fn, 0x02);
        if (byteCount != std::size_t(count) * 2
            || pdu.size() != 6 + byteCount) {
            return nmbs::buildExceptionResponse(
                h.transactionId, h.unitId, fn, 0x03);
        }
        for (std::uint16_t i = 0; i < count; i++) face.holding[start + i] = getU16(pdu, 6 + i * 2);
        return nmbs::buildWriteMultipleRegistersResponse(h.transactionId, h.unitId, start, count);
    }
    return nmbs::buildExceptionResponse(h.transactionId, h.unitId, fn, 0x01);
}

void runModbusFace(ModbusFace& face, unsigned short port) {
    gateway_asio::io_context io;
    gateway_asio::ip::tcp::acceptor acceptor(
        io, gateway_asio::ip::tcp::endpoint(gateway_asio::ip::address_v4::any(), port));
    acceptor.non_blocking(true);
    struct Client {
        std::shared_ptr<std::atomic_bool> done;
        std::jthread worker;
    };
    std::vector<Client> clients;
    constexpr std::size_t maxClients = 32;
    while (g_running.load()) {
        std::erase_if(clients, [](auto const& client) { return client.done->load(); });
        gateway_asio::ip::tcp::socket socket(io);
        gateway_error_code ec;
        acceptor.accept(socket, ec);
        if (wouldBlock(ec)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (ec) continue;
        if (clients.size() >= maxClients) {
            socket.close(ec);
            continue;
        }
        socket.non_blocking(true);
        auto done = std::make_shared<std::atomic_bool>(false);
        clients.push_back({done, std::jthread([&face, done, socket = std::move(socket)]() mutable {
        try {
        while (g_running.load()) {
            std::array<std::uint8_t, 7> hdr{};
            if (!readExact(socket, hdr)) break;
            auto const len = getU16(hdr, 4);
            if (len < 2 || len > 260) break;
            std::vector<std::uint8_t> adu(hdr.begin(), hdr.end());
            adu.resize(6 + len);
            if (!readExact(
                    socket,
                    std::span<std::uint8_t>(
                        adu.data() + 7,
                        std::size_t(len - 1)))) {
                break;
            }
            auto resp = serveModbus(face, adu);
            if (resp.empty()) break;
            if (!writeExact(socket, resp)) break;
        }
        } catch (std::exception const& error) {
            std::cerr << "Modbus simulator session: " << error.what() << '\n';
        }
        done->store(true);
        })});
    }
}

// ── OPC UA face: open62541 server on its own thread; a repeated callback (server
//    thread) evaluates the OPC UA points and writes the typed nodes. ───────────
struct OpcFace {
    sim::SimEngine* engine = nullptr;
    std::vector<std::size_t> idx;      // indices of OPC points in engine
    std::chrono::steady_clock::time_point start;
    UA_UInt16 ns = 2;
};

void addOpcNode(UA_Server* server, UA_UInt16 ns, char const* name, UA_NodeId const* typeId) {
    UA_VariableAttributes attr = UA_VariableAttributes_default;
    attr.dataType = *typeId;
    attr.accessLevel = UA_ACCESSLEVELMASK_READ;
    attr.displayName = UA_LOCALIZEDTEXT(const_cast<char*>("en-US"), const_cast<char*>(name));
    UA_Server_addVariableNode(
        server, UA_NODEID_STRING(ns, const_cast<char*>(name)),
        UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER), UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES),
        UA_QUALIFIEDNAME(ns, const_cast<char*>(name)),
        UA_NODEID_NUMERIC(0, UA_NS0ID_BASEDATAVARIABLETYPE), attr, nullptr, nullptr);
}

void opcTick(UA_Server* server, void* data) {
    auto* f = static_cast<OpcFace*>(data);
    double const t = nowSeconds(f->start);
    for (auto i : f->idx) {
        auto& p = f->engine->points()[i];
        double v = sim::SimEngine::eval(p, t);
        std::string node = "Sim_" + std::to_string(p.addr);
        UA_NodeId id = UA_NODEID_STRING(f->ns, const_cast<char*>(node.c_str()));
        UA_Variant var; UA_Variant_init(&var);
        if (p.type == sim::Type::Bool) {
            UA_Boolean b = v >= 0.5; UA_Variant_setScalar(&var, &b, &UA_TYPES[UA_TYPES_BOOLEAN]);
            UA_Server_writeValue(server, id, var);
        } else if (p.type == sim::Type::F32) {
            UA_Float fl = float(v); UA_Variant_setScalar(&var, &fl, &UA_TYPES[UA_TYPES_FLOAT]);
            UA_Server_writeValue(server, id, var);
        } else {
            UA_Int32 n = UA_Int32(std::llround(v)); UA_Variant_setScalar(&var, &n, &UA_TYPES[UA_TYPES_INT32]);
            UA_Server_writeValue(server, id, var);
        }
    }
}

void runOpcFace(OpcFace& f, std::uint16_t port) {
    UA_Server* server = UA_Server_new();
    UA_ServerConfig_setMinimal(UA_Server_getConfig(server), port, nullptr);
    f.ns = UA_Server_addNamespace(server, "http://fieldruntime/sim");
    for (auto i : f.idx) {
        auto const& p = f.engine->points()[i];
        std::string node = "Sim_" + std::to_string(p.addr);
        UA_NodeId const* typeId = (p.type == sim::Type::Bool) ? &UA_TYPES[UA_TYPES_BOOLEAN].typeId
                                : (p.type == sim::Type::F32)  ? &UA_TYPES[UA_TYPES_FLOAT].typeId
                                                              : &UA_TYPES[UA_TYPES_INT32].typeId;
        addOpcNode(server, f.ns, node.c_str(), typeId);
    }
    UA_UInt64 cbId = 0;
    UA_Server_addRepeatedCallback(server, opcTick, &f, 200.0, &cbId);
    std::cout << "  OPC UA face on opc.tcp://0.0.0.0:" << port << " (ns=" << f.ns << ")\n";
    // Iterate so we can honor g_running (atomic<bool> can't be passed to
    // UA_Server_run's volatile UA_Boolean*). The repeated callback still fires.
    UA_Server_run_startup(server);
    while (g_running.load()) UA_Server_run_iterate(server, true);
    UA_Server_run_shutdown(server);
    UA_Server_delete(server);
}

} // namespace

int main(int argc, char** argv) {
    std::uint16_t modbusPort = 1502;
    std::uint16_t opcPort = 4840;
    if ((argc > 1 && !parsePort(argv[1], modbusPort))
        || (argc > 3 && !parsePort(argv[3], opcPort)) || argc > 4) {
        std::cerr << "usage: field_console_dataservice [modbus_port] [s7_bind] [opc_port]\n"
                  << "ports must be integers in 1..65535\n";
        return EXIT_FAILURE;
    }
    char const* s7Addr = argc > 2 ? argv[2] : "0.0.0.0";
    int const s7Db = 1;

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    auto engine = sim::SimEngine::defaultCatalog();
    auto const start = std::chrono::steady_clock::now();

    // Partition point indices by face.
    std::vector<std::size_t> modbusIdx, s7Idx, opcIdx;
    for (std::size_t i = 0; i < engine.points().size(); i++) {
        switch (engine.points()[i].face) {
            case sim::Face::Modbus: modbusIdx.push_back(i); break;
            case sim::Face::S7:     s7Idx.push_back(i); break;
            case sim::Face::OpcUa:  opcIdx.push_back(i); break;
        }
    }

    // Modbus face thread.
    ModbusFace modbus;
    std::atomic_bool startError{false};
    std::thread modbusThread([&] {
        try { runModbusFace(modbus, modbusPort); }
        catch (std::exception const& error) {
            std::cerr << "Modbus simulator listener: " << error.what() << '\n';
            startError = true;
            g_running = false;
        }
    });

    // S7 face (snap7 manages its own thread; DB buffer updated by the ticker).
    std::vector<std::uint8_t> dbBuf(1024, 0);
    S7Object s7 = Srv_Create();
    int const areaResult = Srv_RegisterArea(s7, srvAreaDB, word(s7Db), dbBuf.data(), int(dbBuf.size()));
    int const s7rc = areaResult == 0 ? Srv_StartTo(s7, s7Addr) : areaResult;

    // OPC UA face thread.
    OpcFace opc; opc.engine = &engine; opc.idx = opcIdx; opc.start = start;
    std::thread opcThread([&] { runOpcFace(opc, opcPort); });

    std::cout << "field_console_dataservice up:\n"
              << "  Modbus face on 0.0.0.0:" << modbusPort << " (unit 1, HR)\n"
              << "  S7 face on " << s7Addr << ":102 DB" << s7Db
              << (s7rc == 0 ? "" : " [Srv_StartTo failed]") << "\n";

    // SimEngine ticker (main thread): update Modbus + S7 faces every 200 ms.
    while (g_running.load()) {
        double const t = nowSeconds(start);
        {
            std::lock_guard lk(modbus.mtx);
            for (auto i : modbusIdx) {
                auto& p = engine.points()[i];
                auto words = sim::SimEngine::encode(p, sim::SimEngine::eval(p, t));
                for (int w = 0; w < int(words.size()); w++)
                    if (std::size_t(p.addr + w) < modbus.holding.size())
                        modbus.holding[p.addr + w] = words[std::size_t(w)];
            }
        }
        if (s7rc == 0 && Srv_LockArea(s7, srvAreaDB, word(s7Db)) == 0) {
        struct UnlockArea {
            S7Object server;
            word db;
            ~UnlockArea() { Srv_UnlockArea(server, srvAreaDB, db); }
        } unlock{s7, word(s7Db)};
        for (auto i : s7Idx) {
            auto& p = engine.points()[i];
            auto words = sim::SimEngine::encode(p, sim::SimEngine::eval(p, t));
            for (int w = 0; w < int(words.size()); w++) {
                std::size_t byte = std::size_t(p.addr + w) * 2;       // word idx -> byte
                if (byte + 1 < dbBuf.size()) {
                    dbBuf[byte]     = std::uint8_t(words[std::size_t(w)] >> 8);
                    dbBuf[byte + 1] = std::uint8_t(words[std::size_t(w)] & 0xFFu);
                }
            }
        }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    Srv_Stop(s7);
    Srv_Destroy(s7);
    if (modbusThread.joinable()) modbusThread.join();
    if (opcThread.joinable()) opcThread.join();
    return startError ? EXIT_FAILURE : EXIT_SUCCESS;
}
