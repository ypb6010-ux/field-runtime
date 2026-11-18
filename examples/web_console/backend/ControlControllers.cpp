// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#include "Platform.h"

#include "ControlControllers.h"
#include "DbSupport.h"
#include "Envelope.h"
#include "RuntimeHost.h"

#include <algorithm>
#include <cstdint>
#include <atomic>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <chrono>
#include <charconv>
#include <optional>
#include <string>
#include <vector>

#include <drogon/drogon.h>
#include <drogon/orm/Exception.h>
#include <openssl/sha.h>

using namespace drogon;
using namespace drogon::orm;

namespace wc {
namespace {

struct DraftConflict : std::invalid_argument { using std::invalid_argument::invalid_argument; };
std::atomic_bool controlMutation{};
using Mutation = std::shared_ptr<void>;

Mutation takeControlMutation() {
    if (controlMutation.exchange(true)) return {};
    return {&controlMutation, [](void*) { controlMutation.store(false); }};
}

constexpr auto controlTables = {"drivers", "actors", "servers", "bridges",
                                "devices", "routes", "targets", "policies"};

std::string draftRevision(Json::Value const& draft) {
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    auto const text = Json::writeString(writer, draft);
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<unsigned char const*>(text.data()), text.size(), hash);
    constexpr char digits[] = "0123456789abcdef";
    std::string out = "\"";
    for (auto byte : hash) {
        out += digits[byte >> 4];
        out += digits[byte & 15];
    }
    return out + '"';
}

Json::Value withRevision(Json::Value draft) {
    draft["revision"] = draftRevision(draft);
    return draft;
}

using WriteKey = std::pair<std::string, std::string>;
using Clock = std::chrono::steady_clock;
struct WriteReceipt {
    std::string signature;
    std::optional<bool> success;
    Clock::time_point expiry{};
};
std::mutex writeReceiptMutex;
std::map<WriteKey, WriteReceipt> writeReceipts;

HttpResponsePtr writeResult(bool success) {
    return success ? ok() : fail(4001, "control write was not confirmed; verify device state");
}

Json::Value rows(Result const& result,
                 std::initializer_list<char const*> columns) {
    Json::Value out(Json::arrayValue);
    for (auto const& row : result) {
        Json::Value item;
        for (auto const* column : columns) {
            if (row[column].isNull()) item[column] = Json::Value(Json::nullValue);
            else item[column] = row[column].as<std::string>();
        }
        out.append(item);
    }
    return out;
}

std::string string(Json::Value const& value, char const* key) {
    return value[key].isString() ? value[key].asString() : std::string{};
}

template<class Int>
Int number(Json::Value const& value, Int fallback) {
    if (value.isIntegral()) {
        if constexpr (std::is_same_v<Int, int>) return value.isInt() ? value.asInt() : fallback;
        else return value.isInt64() ? value.asInt64() : fallback;
    }
    if (!value.isString()) return fallback;
    auto const text = value.asString();
    Int parsed{};
    auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    return error == std::errc{} && end == text.data() + text.size() ? parsed : fallback;
}

int integer(Json::Value const& value, char const* key, int fallback = 0) {
    return number(value[key], fallback);
}

bool boolean(Json::Value const& value, char const* key, bool fallback) {
    return value[key].isBool() ? value[key].asBool()
         : number(value[key], fallback ? 1 : 0) != 0;
}

Json::Value loadConfig(DbClientPtr const& db) {
    Json::Value out;
    out["drivers"] = rows(db->execSqlSync(
        "SELECT id,library,config,enabled FROM driver_catalog ORDER BY id"),
        {"id","library","config","enabled"});
    out["actors"] = rows(db->execSqlSync(
        "SELECT id,channel,client_id,source_address,role,priority,enabled "
        "FROM control_actors ORDER BY id"),
        {"id","channel","client_id","source_address","role","priority","enabled"});
    out["servers"] = rows(db->execSqlSync(
        "SELECT id,name,listen_address,listen_port,max_clients,slave_id,range_start,"
        "range_count,enabled FROM modbus_servers ORDER BY id"),
        {"id","name","listen_address","listen_port","max_clients","slave_id",
         "range_start","range_count","enabled"});
    for (auto& server : out["servers"]) {
        for (auto key : {"listen_port", "max_clients", "slave_id", "range_start", "range_count"})
            server[key] = std::stoi(server[key].asString());
        server["enabled"] = server["enabled"].asString() == "1";
    }
    out["bridges"] = rows(db->execSqlSync(
        "SELECT id,server_id,plc_transport_id,offset,write_start,write_count,"
        "mirror_start,mirror_count,mirror_policy,mirror_period_ms "
        "FROM control_bridges ORDER BY id"),
        {"id","server_id","plc_transport_id","offset","write_start",
         "write_count","mirror_start","mirror_count","mirror_policy",
         "mirror_period_ms"});
    out["devices"] = rows(db->execSqlSync(
        "SELECT id,name,driver_id FROM devices ORDER BY id"),
        {"id","name","driver_id"});
    out["routes"] = rows(db->execSqlSync(
        "SELECT id,device_id,protocol,transport_id,driver_id,writable,active "
        "FROM device_routes ORDER BY device_id,id"),
        {"id","device_id","protocol","transport_id","driver_id","writable","active"});
    out["targets"] = rows(db->execSqlSync(
        "SELECT id,device_id,route_id,protocol,endpoint,resource,selector,"
        "offset,width,mask FROM control_targets ORDER BY device_id,id"),
        {"id","device_id","route_id","protocol","endpoint","resource",
         "selector","offset","width","mask"});
    out["policies"] = rows(db->execSqlSync(
        "SELECT id,target_id,mode,lease_ms,min_priority FROM control_policies "
        "ORDER BY target_id"),
        {"id","target_id","mode","lease_ms","min_priority"});
    auto mqtt = db->execSqlSync(
        "SELECT value_json FROM settings WHERE key='northbound_mqtt'");
    out["mqtt"] = mqtt.empty()
        ? Json::Value(Json::objectValue)
        : parseJsonOr(mqtt[0]["value_json"].as<std::string>(),
                      Json::Value(Json::objectValue));
    return out;
}

void replaceConfig(DbClientPtr const& db, Json::Value const& root) {
    for (auto const* key : controlTables) {
        if (!root[key].isArray()) throw std::invalid_argument(std::string(key) + " must be an array");
    }
    if (!root["mqtt"].isObject()) {
        throw std::invalid_argument("mqtt must be an object");
    }
        db->execSqlSync("DELETE FROM control_policies");
        db->execSqlSync("DELETE FROM control_targets");
        db->execSqlSync("DELETE FROM device_routes");
        db->execSqlSync("DELETE FROM devices");
        db->execSqlSync("DELETE FROM control_bridges");
        db->execSqlSync("DELETE FROM modbus_servers");
        db->execSqlSync("DELETE FROM control_actors");
        db->execSqlSync("DELETE FROM driver_catalog");
        for (auto const& item : root["drivers"]) {
            db->execSqlSync("INSERT INTO driver_catalog(id,library,config,enabled) VALUES($1,$2,$3,$4)",
                string(item,"id"), string(item,"library"), string(item,"config"), boolean(item,"enabled",true));
        }
        for (auto const& item : root["actors"]) {
            db->execSqlSync("INSERT INTO control_actors(id,channel,client_id,source_address,role,priority,enabled) VALUES($1,$2,$3,$4,$5,$6,$7)",
                string(item,"id"), string(item,"channel"), string(item,"client_id"),
                string(item,"source_address"), string(item,"role"), integer(item,"priority"),
                boolean(item,"enabled",true));
        }
        for (auto const& item : root["servers"]) {
            auto const& unit = item["slave_id"];
            if (!unit.isNull() && (!unit.isInt() || unit.asInt() < 0 || unit.asInt() > 255))
                throw std::invalid_argument("Modbus Server slave_id must be an integer in 0..255");
            db->execSqlSync("INSERT INTO modbus_servers(id,name,listen_address,listen_port,max_clients,slave_id,range_start,range_count,enabled) VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)",
                string(item,"id"), string(item,"name"), string(item,"listen_address"),
                integer(item,"listen_port",502), integer(item,"max_clients",4),
                integer(item,"slave_id",1),
                integer(item,"range_start"), integer(item,"range_count",1),
                boolean(item,"enabled",true));
        }
        for (auto const& item : root["bridges"]) {
            db->execSqlSync("INSERT INTO control_bridges(id,server_id,plc_transport_id,offset,write_start,write_count,mirror_start,mirror_count,mirror_policy,mirror_period_ms) VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,$10)",
                string(item,"id"), string(item,"server_id"), string(item,"plc_transport_id"),
                integer(item,"offset"), integer(item,"write_start"), integer(item,"write_count"),
                integer(item,"mirror_start"), integer(item,"mirror_count"),
                string(item,"mirror_policy"), integer(item,"mirror_period_ms"));
        }
        for (auto const& item : root["devices"]) {
            auto const driver = string(item,"driver_id");
            db->execSqlSync("INSERT INTO devices(id,name,driver_id) VALUES($1,$2,NULLIF($3,''))",
                string(item,"id"), string(item,"name"), driver);
        }
        for (auto const& item : root["routes"]) {
            db->execSqlSync("INSERT INTO device_routes(id,device_id,protocol,transport_id,driver_id,writable,active) VALUES($1,$2,$3,NULLIF($4,''),NULLIF($5,''),$6,$7)",
                string(item,"id"), string(item,"device_id"), string(item,"protocol"),
                string(item,"transport_id"), string(item,"driver_id"),
                boolean(item,"writable",true), boolean(item,"active",false));
        }
        for (auto const& item : root["targets"]) {
            db->execSqlSync("INSERT INTO control_targets(id,device_id,route_id,protocol,endpoint,resource,selector,offset,width,mask) VALUES($1,$2,NULLIF($3,''),$4,$5,$6,$7,$8,$9,$10)",
                string(item,"id"), string(item,"device_id"), string(item,"route_id"),
                string(item,"protocol"), string(item,"endpoint"), string(item,"resource"),
                string(item,"selector"), integer(item,"offset"), integer(item,"width",1),
                number(item["mask"], std::int64_t(-1)));
        }
        for (auto const& item : root["policies"]) {
            db->execSqlSync("INSERT INTO control_policies(id,target_id,mode,lease_ms,min_priority) VALUES($1,$2,$3,$4,$5)",
                string(item,"id"), string(item,"target_id"), string(item,"mode"),
                integer(item,"lease_ms"), integer(item,"min_priority"));
        }
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        db->execSqlSync(
            "INSERT INTO settings(key,value_json) VALUES('northbound_mqtt',$1) "
            "ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json",
            Json::writeString(writer, root["mqtt"]));
}

} // namespace

std::shared_ptr<void> acquireControlConfigMutation() { return takeControlMutation(); }

void registerControlControllers(RuntimeHost& runtime) {
    app().registerHandler("/api/v1/control/config",
        [](HttpRequestPtr const&, std::function<void(HttpResponsePtr const&)>&& cb) {
            try { cb(ok(withRevision(withDbTransaction(app().getDbClient(), loadConfig)))); }
            catch (std::exception const& e) { cb(internalError(e.what())); }
        }, {Get});

    app().registerHandler("/api/v1/control/config",
        [](HttpRequestPtr const& req, std::function<void(HttpResponsePtr const&)>&& cb) {
            auto body = req->getJsonObject();
            if (!body || !body->isObject()) { cb(fail(1001, "JSON object required")); return; }
            auto const revision = req->getHeader("if-match");
            if (revision.empty()) { cb(fail(1003, "load the control draft before saving", k428PreconditionRequired)); return; }
            auto guard = takeControlMutation();
            if (!guard) { cb(fail(1003, "another control update is in progress", k409Conflict)); return; }
            try {
                auto saved = withDbTransaction(app().getDbClient(), [&](DbClientPtr const& tx) {
                    auto const before = loadConfig(tx);
                    if (draftRevision(before) != revision)
                        throw DraftConflict("control draft changed; reload before saving");
                    bool const hadRows = std::any_of(controlTables.begin(), controlTables.end(),
                        [&](auto key) { return !before[key].empty(); });
                    bool const clearsRows = std::all_of(controlTables.begin(), controlTables.end(),
                        [&](auto key) { return (*body)[key].isArray() && (*body)[key].empty(); });
                    if (hadRows && clearsRows && !boolean(*body, "confirm_clear", false))
                        throw DraftConflict("clearing the entire control draft requires confirmation");
                    replaceConfig(tx, *body);
                    return loadConfig(tx);
                });
                cb(ok(withRevision(std::move(saved))));
            } catch (DraftConflict const& e) { cb(fail(1003, e.what(), k409Conflict)); }
              catch (DrogonDbException const& e) { cb(internalError(e.base().what())); }
              catch (std::invalid_argument const& e) { cb(fail(1001, e.what())); }
              catch (std::exception const& e) { cb(internalError(e.what())); }
        }, {Put});

    app().registerHandler("/api/v1/control/runtime",
        [&runtime](HttpRequestPtr const&, std::function<void(HttpResponsePtr const&)>&& cb) {
            Json::Value out;
            out["running"] = runtime.running();
            auto const logging = runtime.loggingHealth();
            out["logging"]["dropped"] = Json::UInt64(logging.dropped);
            out["logging"]["audit_dropped"] = Json::UInt64(logging.auditDropped);
            out["logging"]["sink_failures"] = Json::UInt64(logging.sinkFailures);
            out["transports"] = Json::Value(Json::arrayValue);
            for (auto const& transport : runtime.transports()) {
                Json::Value value;
                value["id"] = transport.id;
                value["kind"] = transport.kind;
                value["state"] = transport.state;
                value["reconnect_supported"] = transport.kind == "modbus_tcp_client"
                    || transport.kind == "modbus_rtu";
                out["transports"].append(std::move(value));
            }
            out["drivers"] = Json::Value(Json::arrayValue);
            for (auto const& driver : runtime.drivers()) {
                Json::Value value; value["id"] = driver.id; value["library"] = driver.library;
                value["state"] = driver.state; value["error"] = driver.error;
                out["drivers"].append(value);
            }
            out["routes"] = Json::Value(Json::arrayValue);
            for (auto const& route : runtime.routes()) {
                Json::Value value; value["id"] = route.id; value["device_id"] = route.deviceId;
                value["protocol"] = route.protocol; value["active"] = route.active;
                value["writable"] = route.writable; out["routes"].append(value);
            }
            out["leases"] = Json::Value(Json::arrayValue);
            for (auto const& lease : runtime.leases()) {
                Json::Value value; value["target_id"] = lease.targetId; value["actor_id"] = lease.actorId;
                value["priority"] = lease.priority; value["expires_at"] = Json::Int64(lease.expiresAtMs);
                out["leases"].append(value);
            }
            out["data"] = Json::Value(Json::arrayValue);
            for (auto const& data : runtime.driverData()) {
                Json::Value value; value["driver_id"] = data.driverId; value["device_id"] = data.deviceId;
                value["target_id"] = data.targetId; value["ts"] = Json::Int64(data.timestampMs);
                value["payload"] = Json::Value(Json::arrayValue);
                for (auto byte : data.payload) value["payload"].append(byte);
                out["data"].append(value);
            }
            cb(ok(out));
        }, {Get});

    app().registerHandler("/api/v1/control/transports/reconnect",
        [&runtime](HttpRequestPtr const& req, std::function<void(HttpResponsePtr const&)>&& cb) {
            auto body = req->getJsonObject();
            auto const id = body && body->isObject()
                ? string(*body, "transport_id") : std::string{};
            if (id.empty()) { cb(fail(1001, "transport_id is required")); return; }
            runtime.requestReconnect(id, [cb = std::move(cb)](bool accepted, std::string error) {
                if (!accepted) { cb(fail(4001, error)); return; }
                Json::Value result;
                result["accepted"] = true;
                auto response = ok(std::move(result));
                response->setStatusCode(k202Accepted);
                cb(response);
            });
        }, {Post});

    app().registerHandler("/api/v1/control/routes/activate",
        [&runtime](HttpRequestPtr const& req, std::function<void(HttpResponsePtr const&)>&& cb) {
            auto body = req->getJsonObject();
            if (!body) { cb(fail(1001, "JSON body required")); return; }
            auto const deviceId = string(*body,"device_id");
            auto const routeId = string(*body,"route_id");
            if (deviceId.empty() || routeId.empty()) {
                cb(fail(1001, "device_id and route_id are required"));
                return;
            }
            try {
            auto database = app().getDbClient();
            auto guard = takeControlMutation();
            if (!guard) { cb(fail(1003, "another control update is in progress", k409Conflict)); return; }
            auto previousId = withDbTransaction(database, [&](DbClientPtr const& tx) {
            auto route = tx->execSqlSync(
                "SELECT id FROM device_routes WHERE id=$1 AND device_id=$2 "
                "AND writable=1", routeId, deviceId);
            if (route.empty()) {
                throw std::invalid_argument("writable route does not belong to device");
            }
            auto previous = tx->execSqlSync(
                "SELECT id FROM device_routes WHERE device_id=$1 AND active=1",
                deviceId);
            auto const previousId = previous.empty()
                ? std::string{} : previous[0]["id"].as<std::string>();
                tx->execSqlSync(
                    "UPDATE device_routes SET active=0 WHERE device_id=$1",
                    deviceId);
                tx->execSqlSync(
                    "UPDATE device_routes SET active=1 WHERE id=$1", routeId);
                return previousId;
            });
            auto completion = std::make_shared<std::function<void(HttpResponsePtr const&)>>(std::move(cb));
            runtime.activateRoute(deviceId, routeId,
                [database, completion, deviceId, routeId, previousId, guard](
                    bool success, std::string error) {
                    app().getLoop()->queueInLoop([database, completion, deviceId, routeId, previousId,
                                                  guard, success, error = std::move(error)]() mutable {
                    if (!success) {
                        try {
                            withDbTransaction(database, [&](DbClientPtr const& tx) {
                                auto const changed = tx->execSqlSync(
                                    "UPDATE device_routes SET active=0 WHERE device_id=$1 AND id=$2 AND active=1",
                                    deviceId, routeId);
                                if (changed.affectedRows() && !previousId.empty()) {
                                    tx->execSqlSync(
                                    "UPDATE device_routes SET active=1 WHERE id=$1",
                                    previousId);
                                }
                            });
                        } catch (std::exception const& exception) {
                            (*completion)(internalError(exception.what()));
                            return;
                        }
                    }
                    (*completion)(success ? ok() : fail(4001, error.empty() ? "route activation failed" : error));
                    });
                });
            } catch (DrogonDbException const& e) { cb(internalError(e.base().what())); }
              catch (std::invalid_argument const& e) { cb(fail(1001, e.what())); }
              catch (std::exception const& e) { cb(internalError(e.what())); }
        }, {Post});

    app().registerHandler("/api/v1/control/write",
        [&runtime](HttpRequestPtr const& req, std::function<void(HttpResponsePtr const&)>&& cb) {
            auto body = req->getJsonObject();
            if (!body || !(*body)["payload"].isArray() || (*body)["payload"].empty()
                || (*body)["payload"].size() > 65536) {
                cb(fail(1001, "request_id, target_id and nonempty payload[] are required")); return;
            }
            auto const id = string(*body, "request_id");
            auto const target = string(*body, "target_id");
            if (id.empty() || id.size() > 64 || target.empty() || target.size() > 128
                || id.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_-") != std::string::npos) {
                cb(fail(1001, "invalid request_id or target_id")); return;
            }
            std::vector<std::uint8_t> payload;
            for (auto const& value : (*body)["payload"]) {
                if (!value.isIntegral() || value.asInt64() < 0 || value.asInt64() > 255) {
                    cb(fail(1001, "payload values must be bytes")); return;
                }
                payload.push_back(static_cast<std::uint8_t>(value.asUInt()));
            }
            auto actor = req->attributes()->get<std::string>("auth_username");
            WriteKey const key{actor, id};
            Json::Value command;
            command["payload"] = (*body)["payload"];
            command["target_id"] = target;
            auto const signature = draftRevision(command);
            {
                std::lock_guard lock(writeReceiptMutex);
                auto const now = Clock::now();
                auto old = writeReceipts.find(key);
                if (old != writeReceipts.end() && old->second.success && old->second.expiry <= now) {
                    writeReceipts.erase(old);
                    old = writeReceipts.end();
                }
                if (old != writeReceipts.end()) {
                    if (old->second.signature != signature) cb(fail(1003, "request_id belongs to different data", k409Conflict));
                    else if (!old->second.success) cb(fail(1003, "control request is still in progress", k409Conflict));
                    else cb(writeResult(*old->second.success));
                    return;
                }
                if (writeReceipts.size() >= 4096)
                    std::erase_if(writeReceipts, [now](auto const& entry) {
                        return entry.second.success && entry.second.expiry <= now;
                    });
                if (writeReceipts.size() >= 4096) {
                    cb(fail(1003, "control request capacity reached", k503ServiceUnavailable)); return;
                }
                writeReceipts.emplace(key, WriteReceipt{signature, {}, {}});
            }
            auto completion = std::make_shared<std::function<void(HttpResponsePtr const&)>>(std::move(cb));
            runtime.writeControl(actor, target, std::move(payload),
                [completion, key](bool success, std::string error) {
                    {
                        std::lock_guard lock(writeReceiptMutex);
                        auto& receipt = writeReceipts.at(key);
                        if (receipt.success) return;
                        receipt.success = success;
                        receipt.expiry = Clock::now() + std::chrono::minutes(2);
                    }
                    if (!success) LOG_WARN << "control write not confirmed: " << error;
                    (*completion)(writeResult(success));
                });
        }, {Post});
}

} // namespace wc
