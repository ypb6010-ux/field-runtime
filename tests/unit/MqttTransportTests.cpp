// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <future>
#include <string>
#include <thread>

#include <QTcpServer>

#include "core/transport/MqttClientTransport.h"
#include "core/transport/MqttPahoTransport.h"

using namespace core::transport;

// ─── Qt6::Mqtt backend ─────────────────────────────────────────────

TEST_CASE("Qt Mqtt transport surfaces config id/kind/state",
          "[transport][mqtt][qt]") {
    MqttClientTransport::Config cfg;
    cfg.id        = "mqtt_qt";
    cfg.brokerUri = "tcp://127.0.0.1:65535";
    cfg.connectTimeoutMs = 300;
    MqttClientTransport t(cfg);
    REQUIRE(t.id()   == "mqtt_qt");
    REQUIRE(t.kind() == TransportKind::MqttClient);
    REQUIRE(t.state() == ConnectionState::Disconnected);
}

TEST_CASE("Qt Mqtt transport.connect to unreachable broker times out",
          "[transport][mqtt][qt]") {
    MqttClientTransport::Config cfg;
    cfg.id        = "mqtt_qt_bad";
    cfg.brokerUri = "tcp://127.0.0.1:65535";
    cfg.connectTimeoutMs = 300;
    MqttClientTransport t(cfg);

    auto r = t.connect();
    REQUIRE_FALSE(r.has_value());
}

TEST_CASE("Qt Mqtt transport.read on disconnected returns 'not connected'",
          "[transport][mqtt][qt]") {
    MqttClientTransport::Config cfg;
    cfg.id        = "mqtt_qt_idle";
    cfg.brokerUri = "tcp://127.0.0.1:65535";
    MqttClientTransport t(cfg);

    auto rd = t.read({core::RegisterTable::HoldingRegister, 0, 2});
    REQUIRE_FALSE(rd.ok);
    REQUIRE(rd.errorMessage.find("not connected") != std::string::npos);
}

TEST_CASE("Qt MQTT cancels a connection waiting for CONNACK",
          "[transport][mqtt][qt][cancel]") {
    using namespace std::chrono_literals;
    QTcpServer broker;
    REQUIRE(broker.listen(QHostAddress::LocalHost));
    MqttClientTransport::Config cfg;
    cfg.id = "mqtt_qt_cancel";
    cfg.brokerUri = "tcp://127.0.0.1:" + std::to_string(broker.serverPort());
    cfg.connectTimeoutMs = 5000;
    MqttClientTransport transport(cfg);
    auto const initial = std::chrono::steady_clock::now();
    std::promise<std::expected<void, std::string>> result;
    auto future = result.get_future();
    std::jthread connector([&](std::stop_token cancel) {
        result.set_value(transport.connect(cancel));
    });

    bool const receivedTcp = broker.waitForNewConnection(1500);
    connector.request_stop();
    auto const completed = future.wait_for(500ms);
    connector.join();
    auto outcome = future.get();
    if (!outcome && outcome.error().find("disabled") != std::string::npos) SKIP(outcome.error());
    REQUIRE(receivedTcp);
    REQUIRE(completed == std::future_status::ready);
    REQUIRE_FALSE(outcome.has_value());
    REQUIRE(outcome.error() == "connection cancelled");
    REQUIRE(std::chrono::steady_clock::now() - initial < 2s);
    transport.disconnect();
    REQUIRE(transport.state() == ConnectionState::Disconnected);
}

// ─── paho.mqtt.cpp backend ─────────────────────────────────────────

TEST_CASE("Paho Mqtt transport surfaces config id/kind/state",
          "[transport][mqtt][paho]") {
    MqttPahoTransport::Config cfg;
    cfg.id        = "mqtt_paho";
    cfg.brokerUri = "tcp://127.0.0.1:65535";
    cfg.connectTimeoutMs = 300;
    MqttPahoTransport t(cfg);
    REQUIRE(t.id()   == "mqtt_paho");
    REQUIRE(t.kind() == TransportKind::MqttPahoClient);
    REQUIRE(t.state() == ConnectionState::Disconnected);
}

TEST_CASE("Paho Mqtt transport.connect to unreachable broker fails",
          "[transport][mqtt][paho]") {
    MqttPahoTransport::Config cfg;
    cfg.id        = "mqtt_paho_bad";
    cfg.brokerUri = "tcp://127.0.0.1:65535";
    cfg.connectTimeoutMs = 300;
    MqttPahoTransport t(cfg);

    auto r = t.connect();
    REQUIRE_FALSE(r.has_value());
}
