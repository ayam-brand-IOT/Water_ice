#ifndef WEBSOCKET_CLIENT_H
#define WEBSOCKET_CLIENT_H

/**
 * ToteWebSocketClient
 * -------------------
 * WebSocket link to the backend, safe to use from several tasks:
 *   - loop() runs ONLY in the network task (NetLink): it connects, reconnects,
 *     answers pings and sends whatever was queued.
 *   - send*() can be called from any task: they only queue the message.
 *   - pollIncoming() runs in the control loop: it hands received messages to
 *     the callback, so the station state is only ever touched by that loop.
 */
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <atomic>

class ToteWebSocketClient {
public:
    ToteWebSocketClient();

    /** Store the endpoint. The connection itself is opened by loop(). */
    bool begin(const char* host, uint16_t port, const char* path = "/");
    /** Network task only. */
    void loop();
    /** Network task only: close the socket now (e.g. WiFi dropped). */
    void dropConnection();
    /** Control loop only: deliver received messages to the callback. */
    void pollIncoming();
    /** True once after every (re)connection: the control loop resends its state. */
    bool takeResyncRequest() { return resyncRequested.exchange(false); }

    /** Latest-value only: the network task sends it at most every 500 ms. */
    bool sendWeight(float weight);
    bool sendStateChange(const char* state);
    bool sendToteValidated(const char* toteId);
    bool sendToteCompleted(const char* toteId);
    bool sendIceDispensed(float ice_kg);
    bool sendWaterDispensed(float water_kg);
    bool sendError(const char* message);
    bool sendSettingsCurrent(float ice_kg, float water_kg, float min_w);
    /** Queue an already serialised JSON message. */
    bool sendJson(const String& json);

    bool isClientConnected() { return connected.load(); }
    uint32_t connects() const { return connectCount.load(); }
    uint32_t congestions() const { return congestedCount.load(); }   // sends that failed -> reconnect
    uint32_t slowSends() const { return slowCount.load(); }          // sends that were slow (kept)
    void setMessageCallback(void (*callback)(String type, JsonDocument& doc));

private:
    static constexpr size_t OUT_MSG_MAX = 640;
    static constexpr size_t IN_MSG_MAX  = 512;
    struct OutMsg { uint16_t len; char data[OUT_MSG_MAX]; };
    struct InMsg  { uint16_t len; char data[IN_MSG_MAX]; };

    WebSocketsClient webSocket;
    QueueHandle_t outQueue = nullptr;
    QueueHandle_t inQueue  = nullptr;
    std::atomic<bool> connected{false};
    std::atomic<bool> resyncRequested{false};
    std::atomic<uint32_t> connectCount{0};
    std::atomic<float>    latestWeight{0.0f};
    std::atomic<bool>     weightDirty{false};
    uint32_t lastWeightSentAt = 0;
    std::atomic<uint32_t> congestedCount{0};
    std::atomic<uint32_t> slowCount{0};
    uint32_t lastSlowAt = 0;
    uint32_t lastSlowEventAt = 0;
    uint32_t slowMaxMs = 0;
    uint32_t slowSinceEvent = 0;

    // On the plant WiFi a write can block for seconds when frames are lost
    // (TCP waits for retransmissions). Reconnecting does not help - the new
    // socket meets the same air - and every reconnect costs heap. So: bound
    // the work per loop(), back off the weight stream while sends are slow,
    // and reconnect only when a send actually fails.
    static constexpr uint32_t WEIGHT_MIN_INTERVAL_MS = 500;
    static constexpr uint32_t WEIGHT_SLOW_INTERVAL_MS = 3000;
    static constexpr uint32_t SLOW_HOLD_MS           = 30000;
    static constexpr uint32_t DRAIN_BUDGET_MS        = 300;
    static constexpr uint8_t  DRAIN_MAX_MSGS         = 8;
    static constexpr uint32_t SLOW_SEND_MS           = 1500;
    bool sendNow(const char* data, size_t len);
    void onCongested(uint32_t ms);
    bool started = false;
    String host;
    uint16_t port = 0;
    String path;

    void (*messageCallback)(String type, JsonDocument& doc);

    static ToteWebSocketClient* instance;
    static void webSocketEventStatic(WStype_t type, uint8_t* payload, size_t length);
    void webSocketEvent(WStype_t type, uint8_t* payload, size_t length);
    void handleMessage(const char* payload, size_t length);
    bool enqueue(JsonDocument& doc);
};

#endif // WEBSOCKET_CLIENT_H
