#include "NetLink.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <atomic>
#include <algorithm>
#include <stdarg.h>
#include "config.h"
#include "Debug.h"
#include "Outbox.h"
#include "hardware/Controller.h"
#include "websocket_client.h"
#include "BLEQRClient.h"

extern Controller controller;
extern ToteWebSocketClient wsClient;
extern BLEQRClient bleQRClient;

namespace {
  // ── Diagnostic events (ring buffer, flushed over the WebSocket) ────────────
  struct Event { uint32_t t; char text[100]; };
  constexpr size_t EVENT_SLOTS = 20;
  Event             s_events[EVENT_SLOTS];
  size_t            s_evHead = 0;       // oldest
  size_t            s_evCount = 0;
  SemaphoreHandle_t s_evLock = nullptr;

  // ── WiFi supervision ───────────────────────────────────────────────────────
  constexpr uint32_t WIFI_KICK_AFTER_MS  = 15000;   // re-issue begin()
  constexpr uint32_t WIFI_RESET_AFTER_MS = 120000;  // restart the WiFi driver
  std::atomic<bool>     s_wifiUp{false};
  std::atomic<uint32_t> s_downSince{0};
  std::atomic<uint32_t> s_wifiDrops{0};
  std::atomic<int>      s_wifiReason{0};
  uint32_t s_lastKick = 0, s_lastReset = 0;
  uint32_t s_kicks = 0, s_resets = 0;
  int      s_psMode = -1;          // WiFi power save actually in effect
  int      s_psSetErr = 0;

  // ── Tasks ──────────────────────────────────────────────────────────────────
  TaskHandle_t s_netTask = nullptr;
  TaskHandle_t s_httpTask = nullptr;
  std::atomic<uint32_t> s_netBeat{0};
  std::atomic<uint32_t> s_httpBeat{0};
  constexpr uint32_t HEARTBEAT_MS = 15000;
  uint32_t s_lastHeartbeat = 0;

  // ── Validation (outbound) ──────────────────────────────────────────────────
  struct ValidateReq { char id[40]; };
  struct ValidateRes { char id[40]; int code; };
  QueueHandle_t s_valReq = nullptr;
  QueueHandle_t s_valRes = nullptr;

  // ── Boot / restart info ────────────────────────────────────────────────────
  char        s_restartWhy[40] = "";
  const char* s_resetReason = "";

  const char* resetReasonName(esp_reset_reason_t r) {
    switch (r) {
      case ESP_RST_POWERON:   return "power_on";
      case ESP_RST_EXT:       return "external";
      case ESP_RST_SW:        return "software";
      case ESP_RST_PANIC:     return "panic";
      case ESP_RST_INT_WDT:   return "int_wdt";
      case ESP_RST_TASK_WDT:  return "task_wdt";
      case ESP_RST_WDT:       return "wdt";
      case ESP_RST_BROWNOUT:  return "brownout";
      case ESP_RST_DEEPSLEEP: return "deep_sleep";
      default:                return "unknown";
    }
  }

  // ── WiFi ───────────────────────────────────────────────────────────────────
  void onWiFiEvent(arduino_event_id_t event, arduino_event_info_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
      s_wifiReason = info.wifi_sta_disconnected.reason;
    }
  }

  void wifiTick(uint32_t now) {
    const bool up = WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0);
    if (up) {
      if (!s_wifiUp.exchange(true)) {
        // Modem sleep (the default) makes the radio wake only at the AP's DTIM
        // beacons: 100-500 ms ping on these stations, slow TCP, OTA timeouts.
        // The stations are mains powered: keep the radio awake. With BLE on,
        // the chip may refuse; whatever is in effect goes in the heartbeat.
        s_psSetErr = esp_wifi_set_ps(WIFI_PS_NONE);
        wifi_ps_type_t ps;
        s_psMode = esp_wifi_get_ps(&ps) == ESP_OK ? (int)ps : -1;
        const uint32_t downMs = now - s_downSince.load();
        LOG_NET("[NET] WiFi up after %lu ms, RSSI %d dBm, ch %d\n",
                (unsigned long)downMs, WiFi.RSSI(), WiFi.channel());
        NetLink::event("wifi_up after_ms=%lu rssi=%d ch=%d bssid=%s ps=%d err=%d", (unsigned long)downMs,
                       WiFi.RSSI(), WiFi.channel(), WiFi.BSSIDstr().c_str(), s_psMode, s_psSetErr);
      }
      return;
    }

    if (s_wifiUp.exchange(false)) {
      s_wifiDrops++;
      s_downSince = now;
      s_lastKick = now;
      LOG_NET("[NET] WiFi lost (reason %d)\n", s_wifiReason.load());
      NetLink::event("wifi_down reason=%d", s_wifiReason.load());
      // The old TCP socket is dead: drop it now so the WebSocket reconnects
      // the moment WiFi is back instead of waiting for its heartbeat to fail.
      wsClient.dropConnection();
    }

    // The driver reconnects on its own (setAutoReconnect). Only escalate when
    // that is not enough.
    const uint32_t downMs = now - s_downSince.load();
    if (downMs > WIFI_RESET_AFTER_MS && now - s_lastReset > WIFI_RESET_AFTER_MS) {
      s_lastReset = now;
      s_lastKick = now;
      s_resets++;
      LOG_NET("[NET] WiFi down %lu s: restarting the WiFi driver\n", (unsigned long)(downMs / 1000));
      NetLink::event("wifi_driver_reset down_s=%lu", (unsigned long)(downMs / 1000));
      controller.resetWiFi();
    } else if (downMs > WIFI_KICK_AFTER_MS && now - s_lastKick > WIFI_KICK_AFTER_MS) {
      s_lastKick = now;
      s_kicks++;
      LOG_NET("[NET] WiFi down %lu s: reconnecting\n", (unsigned long)(downMs / 1000));
      controller.reconnectWiFi();
    }
  }

  // ── Events / heartbeat ─────────────────────────────────────────────────────
  void flushEvents() {
    while (wsClient.isClientConnected()) {
      Event ev;
      if (xSemaphoreTake(s_evLock, pdMS_TO_TICKS(20)) != pdTRUE) return;
      if (s_evCount == 0) { xSemaphoreGive(s_evLock); return; }
      ev = s_events[s_evHead];
      xSemaphoreGive(s_evLock);

      StaticJsonDocument<256> doc;
      doc["type"] = "net_event";
      doc["station"] = STATION_NAME;
      doc["ago_s"] = (millis() - ev.t) / 1000;
      doc["ev"] = ev.text;
      String out;
      serializeJson(doc, out);
      if (!wsClient.sendJson(out)) return;   // queue full: try again next tick

      if (xSemaphoreTake(s_evLock, pdMS_TO_TICKS(20)) != pdTRUE) return;
      if (s_evCount > 0) { s_evHead = (s_evHead + 1) % EVENT_SLOTS; s_evCount--; }
      xSemaphoreGive(s_evLock);
    }
  }

  void heartbeatTick(uint32_t now) {
    if (s_lastHeartbeat != 0 && now - s_lastHeartbeat < HEARTBEAT_MS) return;
    s_lastHeartbeat = now;

    StaticJsonDocument<768> doc;
    doc["type"] = "heartbeat";
    doc["station"] = STATION_NAME;
    doc["fw"] = FW_NET_VERSION;
    doc["up_s"] = now / 1000;
    doc["rssi"] = WiFi.RSSI();
    doc["ch"] = WiFi.channel();
    doc["ps"] = s_psMode;
    doc["bssid"] = WiFi.BSSIDstr();
    doc["wifi_drops"] = s_wifiDrops.load();
    doc["wifi_reason"] = s_wifiReason.load();
    doc["wifi_kicks"] = s_kicks;
    doc["wifi_resets"] = s_resets;
    doc["ws_connects"] = wsClient.connects();
    doc["ws_congested"] = wsClient.congestions();
    doc["ws_slow"] = wsClient.slowSends();
    doc["ble_client_resets"] = bleQRClient.clientResets();
    doc["ble_step"] = bleQRClient.stepName();
    doc["ble"] = bleQRClient.stateName();
    doc["ble_ups"] = bleQRClient.connects();
    doc["ble_drops"] = bleQRClient.drops();
    doc["ble_reason"] = bleQRClient.lastDisconnectReason();
    doc["ble_addr"] = bleQRClient.peerAddress();   // stored reader address
    doc["ble_rx_ms"] = bleQRClient.lastRxAgeMs();
    doc["outbox"] = Outbox::size();
    doc["outbox_lost"] = Outbox::dropped();
    doc["heap"] = ESP.getFreeHeap();
    doc["heap_min"] = ESP.getMinFreeHeap();
    doc["stk_net"] = uxTaskGetStackHighWaterMark(s_netTask);
    doc["stk_http"] = uxTaskGetStackHighWaterMark(s_httpTask);
    doc["stk_ble"] = bleQRClient.stackFree();
    doc["stk_loop"] = uxTaskGetStackHighWaterMark(xTaskGetHandle("loopTask"));
    doc["reset"] = s_resetReason;
    doc["restart_why"] = s_restartWhy;
    String out;
    serializeJson(doc, out);
    if (!wsClient.sendJson(out)) s_lastHeartbeat = 0;   // retry on the next tick
  }

  void netTask(void*) {
    for (;;) {
      const uint32_t now = millis();
      s_netBeat = now;
      wifiTick(now);
      controller.WiFiLoop();               // web page sockets + OTA setup once online
      if (s_wifiUp.load()) controller.loopOTA();
      wsClient.loop();
      if (wsClient.isClientConnected()) {
        heartbeatTick(now);
        flushEvents();
      } else {
        s_lastHeartbeat = 0;               // send one right after reconnecting
      }
      vTaskDelay(pdMS_TO_TICKS(20));
    }
  }

  // ── HTTP ───────────────────────────────────────────────────────────────────
  int httpRequest(const String& method, const String& path, const String& body, String* response) {
    WiFiClient client;
    HTTPClient http;
    http.setReuse(false);
    http.setConnectTimeout(3000);
    http.setTimeout(6000);
    if (!http.begin(client, String(BACKEND_URL) + path)) return -1;
    if (body.length()) http.addHeader("Content-Type", "application/json");
    int code;
    if (method == "GET") code = http.GET();
    else code = http.sendRequest(method.c_str(), body);
    if (response && code > 0) *response = http.getString();
    http.end();
    return code;
  }

  // 4xx means the backend understood and refused: retrying will not help.
  bool isPermanent(int code) {
    return code >= 400 && code < 500 && code != 408 && code != 429;
  }

  void httpTask(void*) {
    uint32_t nextOutboxAt = 0;
    uint32_t backoffMs = 0;
    for (;;) {
      s_httpBeat = millis();

      ValidateReq req;
      if (xQueueReceive(s_valReq, &req, pdMS_TO_TICKS(200)) == pdTRUE) {
        ValidateRes res;
        strncpy(res.id, req.id, sizeof(res.id));
        res.code = s_wifiUp.load() ? httpRequest("GET", String("/api/totes/") + req.id, "", nullptr) : -100;
        LOG_NET("[NET] Validate %s -> %d\n", res.id, res.code);
        xQueueOverwrite(s_valRes, &res);
        continue;
      }

      if (!s_wifiUp.load() || Outbox::size() == 0) continue;
      if ((int32_t)(millis() - nextOutboxAt) < 0) continue;

      Outbox::Item item;
      if (!Outbox::peek(item)) continue;
      String response;
      const int code = httpRequest(item.method, item.path, item.body, &response);

      if (code >= 200 && code < 300) {
        Outbox::pop(item.seq);
        backoffMs = 0;
        LOG_MAIN("[OUTBOX] %s %s -> %d (sent, %lu left)\n", item.method.c_str(), item.path.c_str(),
                 code, (unsigned long)Outbox::size());
        NetLink::event("outbox_ok %s %s code=%d", item.method.c_str(), item.path.c_str(), code);
      } else if (isPermanent(code)) {
        Outbox::pop(item.seq);
        backoffMs = 0;
        LOG_ERR("[OUTBOX] %s %s rejected %d: %s\n", item.method.c_str(), item.path.c_str(), code,
                response.c_str());
        NetLink::event("outbox_rejected %s %s code=%d %.40s", item.method.c_str(), item.path.c_str(),
                       code, response.c_str());
        wsClient.sendError((String("Backend rejected ") + item.path + " (" + code + ")").c_str());
      } else {
        backoffMs = backoffMs == 0 ? 2000 : std::min<uint32_t>(backoffMs * 2, 60000);
        nextOutboxAt = millis() + backoffMs;
        LOG_ERR("[OUTBOX] %s %s failed (%d), retry in %lu s\n", item.method.c_str(), item.path.c_str(),
                code, (unsigned long)(backoffMs / 1000));
        NetLink::event("outbox_retry %s code=%d in_s=%lu", item.path.c_str(), code,
                       (unsigned long)(backoffMs / 1000));
      }
    }
  }
}

// ── Public API ───────────────────────────────────────────────────────────────

void NetLink::begin() {
  s_evLock = xSemaphoreCreateMutex();
  s_valReq = xQueueCreate(1, sizeof(ValidateReq));
  s_valRes = xQueueCreate(1, sizeof(ValidateRes));

  s_resetReason = resetReasonName(esp_reset_reason());
  Preferences prefs;
  if (prefs.begin("sys", false)) {
    const String why = prefs.getString("why", "");
    strncpy(s_restartWhy, why.c_str(), sizeof(s_restartWhy) - 1);
    if (why.length()) prefs.remove("why");
    prefs.end();
  }
  LOG_MAIN("[NET] Boot: reset=%s restart_why=%s\n", s_resetReason, s_restartWhy[0] ? s_restartWhy : "-");
  event("boot reset=%s why=%s fw=%s", s_resetReason, s_restartWhy[0] ? s_restartWhy : "-", FW_NET_VERSION);

  s_downSince = millis();
  WiFi.onEvent(onWiFiEvent);

  xTaskCreatePinnedToCore(netTask,  "net",  8192, nullptr, 1, &s_netTask, 0);
  xTaskCreatePinnedToCore(httpTask, "http", 8192, nullptr, 1, &s_httpTask, 0);
}

void NetLink::event(const char* fmt, ...) {
  if (!s_evLock) return;
  Event ev;
  ev.t = millis();
  va_list args;
  va_start(args, fmt);
  vsnprintf(ev.text, sizeof(ev.text), fmt, args);
  va_end(args);
  LOG_NET("[NET] event: %s\n", ev.text);

  if (xSemaphoreTake(s_evLock, pdMS_TO_TICKS(20)) != pdTRUE) return;
  const size_t idx = (s_evHead + s_evCount) % EVENT_SLOTS;
  s_events[idx] = ev;
  if (s_evCount < EVENT_SLOTS) s_evCount++;
  else s_evHead = (s_evHead + 1) % EVENT_SLOTS;   // full: overwrite the oldest
  xSemaphoreGive(s_evLock);
}

bool NetLink::requestValidate(const char* toteId) {
  if (!s_valReq) return false;
  ValidateReq req;
  strncpy(req.id, toteId, sizeof(req.id) - 1);
  req.id[sizeof(req.id) - 1] = '\0';
  xQueueReset(s_valRes);   // forget any stale answer
  return xQueueSend(s_valReq, &req, 0) == pdTRUE;
}

bool NetLink::takeValidateResult(char* idOut, size_t idSize, int* httpCode) {
  if (!s_valRes) return false;
  ValidateRes res;
  if (xQueueReceive(s_valRes, &res, 0) != pdTRUE) return false;
  strncpy(idOut, res.id, idSize - 1);
  idOut[idSize - 1] = '\0';
  *httpCode = res.code;
  return true;
}

bool NetLink::wifiUp() { return s_wifiUp.load(); }

uint32_t NetLink::wifiDownForMs() {
  return s_wifiUp.load() ? 0 : millis() - s_downSince.load();
}

bool NetLink::otaActive() { return WIFI::otaActive(); }
uint32_t NetLink::netBeatMs() { return s_netBeat.load(); }
uint32_t NetLink::httpBeatMs() { return s_httpBeat.load(); }

void NetLink::noteRestart(const char* reason) {
  Preferences prefs;
  if (!prefs.begin("sys", false)) return;
  prefs.putString("why", reason);
  prefs.end();
}
