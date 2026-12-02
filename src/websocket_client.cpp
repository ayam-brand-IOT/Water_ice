#include "websocket_client.h"
#include "config.h"
#include "Debug.h"
#include "NetLink.h"

ToteWebSocketClient* ToteWebSocketClient::instance = nullptr;

ToteWebSocketClient::ToteWebSocketClient() : messageCallback(nullptr) {
    instance = this;
}

bool ToteWebSocketClient::begin(const char* host_, uint16_t port_, const char* path_) {
    host = host_;
    port = port_;
    path = path_;
    if (!outQueue) outQueue = xQueueCreate(8, sizeof(OutMsg));
    if (!inQueue)  inQueue  = xQueueCreate(4, sizeof(InMsg));
    return outQueue && inQueue;
}

void ToteWebSocketClient::loop() {
    if (!started) {
        LOG_WS("Connecting to WebSocket: ws://%s:%d%s\n", host.c_str(), port, path.c_str());
        webSocket.begin(host, port, path);
        webSocket.onEvent(webSocketEventStatic);
        webSocket.setReconnectInterval(2000);
        // Ping every 10 s; two pongs missed (5 s each) means the TCP link is
        // dead (typical after a WiFi drop), so reconnect instead of waiting
        // for TCP to notice on its own.
        webSocket.enableHeartbeat(10000, 5000, 2);
        started = true;
    }

    webSocket.loop();
    if (!connected.load()) return;

    const uint32_t start = millis();

    // Weight: latest value only, rate-limited (it used to be queued 1-5 times
    // per second and was most of the traffic).
    const bool slowLately = lastSlowAt != 0 && start - lastSlowAt < SLOW_HOLD_MS;
    const uint32_t weightEvery = slowLately ? WEIGHT_SLOW_INTERVAL_MS : WEIGHT_MIN_INTERVAL_MS;
    if (weightDirty.load() && start - lastWeightSentAt >= weightEvery) {
        weightDirty = false;
        lastWeightSentAt = start;
        StaticJsonDocument<128> doc;
        doc["type"] = "weight_update";
        doc["station"] = STATION_NAME;
        doc["weight"] = latestWeight.load();
        char buf[128];
        const size_t len = serializeJson(doc, buf, sizeof(buf));
        if (!sendNow(buf, len)) return;
    }

    OutMsg msg;
    uint8_t sent = 0;
    while (sent < DRAIN_MAX_MSGS && millis() - start < DRAIN_BUDGET_MS &&
           xQueueReceive(outQueue, &msg, 0) == pdTRUE) {
        if (!sendNow(msg.data, msg.len)) return;
        sent++;
    }
}

bool ToteWebSocketClient::sendNow(const char* data, size_t len) {
    const uint32_t t0 = millis();
    const bool ok = webSocket.sendTXT((uint8_t*)data, len);
    const uint32_t dt = millis() - t0;
    if (!ok) {                       // the write gave up: the socket is dead
        onCongested(dt);
        return false;
    }
    if (dt > SLOW_SEND_MS) {         // slow but delivered: keep the socket
        const uint32_t now = millis();
        lastSlowAt = now;
        slowCount++;
        slowSinceEvent++;
        if (dt > slowMaxMs) slowMaxMs = dt;
        if (now - lastSlowEventAt > 60000) {
            NetLink::event("ws_slow n=%lu max_ms=%lu", (unsigned long)slowSinceEvent, (unsigned long)slowMaxMs);
            lastSlowEventAt = now;
            slowSinceEvent = 0;
            slowMaxMs = 0;
        }
        return false;                // stop draining this round
    }
    return true;
}

void ToteWebSocketClient::onCongested(uint32_t ms) {
    congestedCount++;
    LOG_ERR("[WS] Send failed after %lu ms: reconnecting\n", (unsigned long)ms);
    NetLink::event("ws_send_failed ms=%lu", (unsigned long)ms);
    connected = false;
    webSocket.disconnect();
    xQueueReset(outQueue);          // stale; the state is resent on reconnect
    weightDirty = false;
}

void ToteWebSocketClient::dropConnection() {
    if (!started) return;
    webSocket.disconnect();
    if (connected.exchange(false)) {
        LOG_WS("[WS] Dropped (WiFi lost)\n");
        NetLink::event("ws_down why=wifi");
    }
}

void ToteWebSocketClient::pollIncoming() {
    if (!inQueue) return;
    InMsg msg;
    while (xQueueReceive(inQueue, &msg, 0) == pdTRUE) {
        handleMessage(msg.data, msg.len);
    }
}

void ToteWebSocketClient::webSocketEventStatic(WStype_t type, uint8_t* payload, size_t length) {
    if (instance) instance->webSocketEvent(type, payload, length);
}

// Runs inside webSocket.loop(), i.e. in the network task.
void ToteWebSocketClient::webSocketEvent(WStype_t type, uint8_t* payload, size_t length) {
    switch (type) {
        case WStype_DISCONNECTED:
            if (connected.exchange(false)) {
                LOG_WS("[WS] Disconnected\n");
                NetLink::event("ws_down");
            }
            break;

        case WStype_CONNECTED: {
            LOG_WS("[WS] Connected to url: %s\n", payload);
            connected = true;
            connectCount++;
            resyncRequested = true;
            StaticJsonDocument<128> doc;
            doc["type"] = "identify";
            doc["clientType"] = "esp32";
            doc["station"] = STATION_NAME;
            String out;
            serializeJson(doc, out);
            webSocket.sendTXT(out);
            NetLink::event("ws_up");
            break;
        }

        case WStype_TEXT: {
            InMsg msg;
            if (length >= sizeof(msg.data)) {
                LOG_ERR("[WS] Message too long (%u bytes), dropped\n", (unsigned)length);
                break;
            }
            memcpy(msg.data, payload, length);
            msg.data[length] = '\0';
            msg.len = length;
            if (xQueueSend(inQueue, &msg, 0) != pdTRUE) {
                LOG_ERR("[WS] Incoming queue full, message dropped\n");
            }
            break;
        }

        case WStype_ERROR:
            LOG_ERR("[WS] Socket error\n");
            break;

        default:
            break;
    }
}

// Runs in the control loop.
void ToteWebSocketClient::handleMessage(const char* payload, size_t length) {
    StaticJsonDocument<512> doc;
    DeserializationError error = deserializeJson(doc, payload, length);
    if (error) {
        LOG_ERR("[WS] JSON parse error: %s\n", error.c_str());
        return;
    }

    const char* type = doc["type"];
    if (!type) {
        LOG_ERR("[WS] Message missing 'type' field\n");
        return;
    }
    if (strcmp(type, "heartbeat") == 0) return;

    LOG_WS("[WS] Message type: %s\n", type);
    if (messageCallback) messageCallback(String(type), doc);
}

bool ToteWebSocketClient::enqueue(JsonDocument& doc) {
    if (!outQueue || !connected.load()) return false;
    OutMsg msg;
    const size_t len = serializeJson(doc, msg.data, sizeof(msg.data));
    if (len == 0 || len >= sizeof(msg.data)) return false;
    msg.len = len;
    return xQueueSend(outQueue, &msg, 0) == pdTRUE;
}

bool ToteWebSocketClient::sendJson(const String& json) {
    if (!outQueue || !connected.load()) return false;
    if (json.length() >= OUT_MSG_MAX) return false;
    OutMsg msg;
    memcpy(msg.data, json.c_str(), json.length());
    msg.data[json.length()] = '\0';
    msg.len = json.length();
    return xQueueSend(outQueue, &msg, 0) == pdTRUE;
}

bool ToteWebSocketClient::sendWeight(float weight) {
    latestWeight = weight;
    weightDirty = true;
    return connected.load();
}

bool ToteWebSocketClient::sendStateChange(const char* state) {
    StaticJsonDocument<128> doc;
    doc["type"] = "state_change";
    doc["station"] = STATION_NAME;
    doc["state"] = state;
    LOG_WS("[WS] Sent state: %s\n", state);
    return enqueue(doc);
}

bool ToteWebSocketClient::sendToteValidated(const char* toteId) {
    StaticJsonDocument<128> doc;
    doc["type"] = "tote_validated";
    doc["station"] = STATION_NAME;
    doc["toteId"] = toteId;
    return enqueue(doc);
}

bool ToteWebSocketClient::sendToteCompleted(const char* toteId) {
    StaticJsonDocument<128> doc;
    doc["type"] = "tote_completed";
    doc["station"] = STATION_NAME;
    doc["toteId"] = toteId;
    return enqueue(doc);
}

bool ToteWebSocketClient::sendIceDispensed(float ice_kg) {
    StaticJsonDocument<128> doc;
    doc["type"] = "ice_dispensed";
    doc["station"] = STATION_NAME;
    doc["ice_kg"] = ice_kg;
    return enqueue(doc);
}

bool ToteWebSocketClient::sendWaterDispensed(float water_kg) {
    StaticJsonDocument<128> doc;
    doc["type"] = "water_dispensed";
    doc["station"] = STATION_NAME;
    doc["water_kg"] = water_kg;
    return enqueue(doc);
}

bool ToteWebSocketClient::sendError(const char* message) {
    StaticJsonDocument<256> doc;
    doc["type"] = "error";
    doc["station"] = STATION_NAME;
    doc["message"] = message;
    return enqueue(doc);
}

bool ToteWebSocketClient::sendSettingsCurrent(float ice_kg, float water_kg, float min_w) {
    StaticJsonDocument<192> doc;
    doc["type"]     = "settings_current";
    doc["station"]  = STATION_NAME;
    doc["ice_kg"]   = ice_kg;
    doc["water_kg"] = water_kg;
    doc["min_w"]    = min_w;
    return enqueue(doc);
}

void ToteWebSocketClient::setMessageCallback(void (*callback)(String type, JsonDocument& doc)) {
    messageCallback = callback;
}
