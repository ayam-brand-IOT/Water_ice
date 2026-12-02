#include "BLEQRClient.h"
#include <Preferences.h>
#include <algorithm>
#include <esp_gattc_api.h>
#include <esp_gap_ble_api.h>
#include "Debug.h"
#include "NetLink.h"

#define BLE_TAG "[BLE-QR] "

static BLEQRClient* s_instance = nullptr;

// ── Stack callbacks (run in the Bluedroid task: keep them short) ─────────────

class QRScanCallbacks : public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice dev) override {
    if (s_instance) s_instance->_onAdvertised(dev);
  }
};
static QRScanCallbacks s_scanCallbacks;

static void gattcHandler(esp_gattc_cb_event_t event, esp_gatt_if_t, esp_ble_gattc_cb_param_t* param) {
  if (s_instance) s_instance->_onGattcEvent(event, param);
}

static void gapHandler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t* param) {
  if (s_instance) s_instance->_onGapEvent(event, param);
}

static void bleTaskTrampoline(void* arg) {
  static_cast<BLEQRClient*>(arg)->_taskLoop();
}

// ── Public API ───────────────────────────────────────────────────────────────

void BLEQRClient::begin(QRCallback cb) {
  s_instance = this;
  _callback = cb;
  _qrQueue = xQueueCreate(4, sizeof(QRItem));

  BLEDevice::init("");
  BLEDevice::setCustomGattcHandler(gattcHandler);
  BLEDevice::setCustomGapHandler(gapHandler);

  _loadKnownAddress();
  _downSince = millis();
  _setState(BLEQRState::LOST);
  _schedule(0);

  LOG_BLE(BLE_TAG "Initialized - reader \"%s\", known address: %s\n",
          BLEQR_DEVICE_NAME, _knownAddr[0] ? _knownAddr : "(none, will scan)");

  xTaskCreatePinnedToCore(bleTaskTrampoline, "bleqr", 8192, this, 1, &_task, 0);
}

void BLEQRClient::poll() {
  if (!_qrQueue) return;
  QRItem item;
  while (xQueueReceive(_qrQueue, &item, 0) == pdTRUE) {
    const String value(item.text);
    LOG_BLE(BLE_TAG "QR received: %s\n", value.c_str());
    if (_callback && _callback(value)) ack();
  }
}

bool BLEQRClient::isConnected() const {
  return _state.load() == BLEQRState::CONNECTED && lastRxAgeMs() < STALE_RX_MS;
}

BLEQRState BLEQRClient::getState() const {
  const BLEQRState s = _state.load();
  // Linked but silent: show "searching" until it answers again or is dropped.
  if (s == BLEQRState::CONNECTED && lastRxAgeMs() >= STALE_RX_MS) return BLEQRState::LOST;
  return s;
}

const char* BLEQRClient::stateName() const {
  switch (getState()) {
    case BLEQRState::SCANNING:   return "SCANNING";
    case BLEQRState::CONNECTING: return "CONNECTING";
    case BLEQRState::CONNECTED:  return "CONNECTED";
    case BLEQRState::LOST:       return "LOST";
    default:                     return "IDLE";
  }
}

void BLEQRClient::requestQR() {
  if (_state.load() == BLEQRState::CONNECTED) _getPending = true;
}

void BLEQRClient::ack() {
  _ackPending = true;
}

uint32_t BLEQRClient::lastRxAgeMs() const {
  return millis() - _lastRxAt.load();
}

const char* BLEQRClient::stepName() const {
  static const char* const names[] = {"idle", "connect", "discover", "chars", "subscribe",
                                      "unlink", "scan_stop", "new_client"};
  const uint8_t s = _step.load();
  return s < sizeof(names) / sizeof(names[0]) ? names[s] : "?";
}

uint32_t BLEQRClient::downForMs() const {
  if (isConnected()) return 0;
  return millis() - _downSince.load();
}

// ── Stack callbacks ──────────────────────────────────────────────────────────

void BLEQRClient::_onAdvertised(BLEAdvertisedDevice& dev) {
  if (_found.load()) return;
  bool match = dev.haveName() && dev.getName() == BLEQR_DEVICE_NAME;
  if (!match && dev.haveServiceUUID()) {
    match = dev.isAdvertisingService(BLEUUID(BLEQR_SERVICE_UUID));
  }
  if (!match) return;
  strncpy(_foundAddr, dev.getAddress().toString().c_str(), sizeof(_foundAddr) - 1);
  _foundType = (uint8_t)dev.getAddressType();
  _foundRssi = dev.getRSSI();
  _found = true;
}

void BLEQRClient::_onGapEvent(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t* param) {
  if (event == ESP_GAP_BLE_SCAN_STOP_COMPLETE_EVT) _scanStopDone = true;
}

void BLEQRClient::_onGattcEvent(esp_gattc_cb_event_t event, esp_ble_gattc_cb_param_t* param) {
  switch (event) {
    case ESP_GATTC_REG_EVT:
      _lastRegStatus = (int)param->reg.status;
      return;
    case ESP_GATTC_OPEN_EVT:
      _lastOpenStatus = (int)param->open.status;
      return;
    case ESP_GATTC_NOTIFY_EVT: {
      if (_dataHandle == 0 || param->notify.handle != _dataHandle) return;
      _lastRxAt = millis();
      const uint16_t n = param->notify.value_len;
      if (n == 4 && memcmp(param->notify.value, "PONG", 4) == 0) return;
      if (n == 5 && memcmp(param->notify.value, "NO_QR", 5) == 0) return;
      QRItem item;
      const size_t len = n < sizeof(item.text) - 1 ? n : sizeof(item.text) - 1;
      memcpy(item.text, param->notify.value, len);
      item.text[len] = '\0';
      if (_qrQueue) xQueueSend(_qrQueue, &item, 0);
      return;
    }
    case ESP_GATTC_SEARCH_RES_EVT:
      if (param->search_res.conn_id == _connId.load() &&
          BLEUUID(param->search_res.srvc_id.uuid).equals(BLEUUID(BLEQR_SERVICE_UUID))) {
        _svcStart = param->search_res.start_handle;
        _svcEnd = param->search_res.end_handle;
      }
      return;
    case ESP_GATTC_SEARCH_CMPL_EVT:
      if (param->search_cmpl.conn_id == _connId.load()) _searchDone = true;
      return;
    case ESP_GATTC_DISCONNECT_EVT:
      // Only our current link (each attempt registers a new app, so a late
      // event from an earlier failed attempt carries a different conn_id).
      if (param->disconnect.conn_id == _connId.load()) {
        _lastReason = param->disconnect.reason;
        _linkDown = true;
      }
      return;
    default:
      return;
  }
}

// ── Task ─────────────────────────────────────────────────────────────────────

void BLEQRClient::_schedule(uint32_t delayMs) {
  _nextAttemptAt = millis() + delayMs;
  _phase = Phase::WAIT;
}

void BLEQRClient::_taskLoop() {
  for (;;) {
    const uint32_t now = millis();
    _taskBeat = now;

    switch (_phase) {
      case Phase::WAIT:
        if ((int32_t)(now - _nextAttemptAt) >= 0) {
          if (_knownAddr[0] && _directFails < DIRECT_TRIES_BEFORE_SCAN) {
            strncpy(_targetAddr, _knownAddr, sizeof(_targetAddr));
            _targetType = _knownType;
            _viaScan = false;
            _phase = Phase::CONNECT;
          } else {
            _startScan();
          }
        }
        break;

      case Phase::SCAN:
        if (_found.load()) {
          _stopScan();
          strncpy(_targetAddr, _foundAddr, sizeof(_targetAddr));
          _targetType = _foundType;
          _viaScan = true;
          LOG_BLE(BLE_TAG "Reader found by scan: %s\n", _targetAddr);
          NetLink::event("ble_scan_found addr=%s rssi=%d known=%s", _targetAddr, _foundRssi,
                         _knownAddr[0] ? _knownAddr : "-");
          _phase = Phase::CONNECT;
        } else if (now - _scanStartedAt > SCAN_WINDOW_MS) {
          _stopScan();
          // Nothing heard: go back to direct attempts on the known address.
          _directFails = 0;
          LOG_BLE(BLE_TAG "Scan found nothing in %lu s\n", (unsigned long)(SCAN_WINDOW_MS / 1000));
          NetLink::event("ble_scan_none known=%s", _knownAddr[0] ? _knownAddr : "-");
          _schedule(BACKOFF_MAX_MS);
        }
        break;

      case Phase::CONNECT: {
        _setState(BLEQRState::CONNECTING);
        const uint32_t t0 = millis();
        if (_connect(_targetAddr, _targetType)) {
          _connects++;
          _connId = _pClient->getConnId();
          _consecutiveFails = 0;
          _directFails = 0;
          _backoffMs = 0;
          _lastRxAt = millis();
          _lastPingAt = 0;          // ping right away: the PONG confirms the subscription
          _getPending = false;
          _ackPending = false;
          _phase = Phase::LINKED;
          _setState(BLEQRState::CONNECTED);
          if (strcmp(_knownAddr, _targetAddr) != 0 || _knownType != _targetType) {
            _saveKnownAddress(_targetAddr, _targetType);
          }
          LOG_BLE(BLE_TAG "Connected and subscribed to %s in %lu ms\n",
                  _targetAddr, (unsigned long)(millis() - t0));
          NetLink::event("ble_up addr=%s via=%s ms=%lu", _targetAddr, _viaScan ? "scan" : "direct",
                         (unsigned long)(millis() - t0));
        } else {
          if (!_viaScan) {
            // Nobody answered for the whole stack timeout: the stored reader is
            // gone (e.g. Pi replaced). Scan right away instead of 3 x 30 s.
            _directFails = _lastConnectMs >= CONNECT_NO_ANSWER_MS ? DIRECT_TRIES_BEFORE_SCAN
                                                                  : _directFails + 1;
          }
          // Repeated failures: make sure no half-open link to the reader is
          // left behind and start over with a fresh client object.
          if (++_consecutiveFails >= FAILS_BEFORE_NEW_CLIENT) {
            _consecutiveFails = 0;
            _forgetLink();
          }
          _backoffMs = _backoffMs == 0 ? BACKOFF_MIN_MS : std::min<uint32_t>(_backoffMs * 2, BACKOFF_MAX_MS);
          _setState(BLEQRState::LOST);
          LOG_BLE(BLE_TAG "Connect to %s failed (%s), retry in %lu ms\n", _targetAddr,
                  _viaScan ? "scan" : "direct", (unsigned long)_backoffMs);
          _schedule(_backoffMs);
        }
        break;
      }

      case Phase::LINKED:
        _serviceLink(now);
        break;
    }

    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void BLEQRClient::_serviceLink(uint32_t now) {
  if (_linkDown.load() || !_pClient || !_pClient->isConnected()) {
    _dropLink("link lost");
    return;
  }

  if (_ackPending.exchange(false)) {
    if (_write("ACK")) LOG_BLE(BLE_TAG "ACK sent\n");
  }
  if (_getPending.exchange(false)) {
    _write("GET");
  }
  if (_lastPingAt == 0 || now - _lastPingAt >= PING_INTERVAL_MS) {
    _write("PING");
    _lastPingAt = now;
  }

  if (now - _lastRxAt.load() > LINK_SILENCE_MS) {
    LOG_BLE(BLE_TAG "No reply from reader in %lu s, dropping link\n",
            (unsigned long)(LINK_SILENCE_MS / 1000));
    _setStep(5);
    _pClient->disconnect();
    const uint32_t t0 = millis();
    while (_pClient->isConnected() && millis() - t0 < 3000) vTaskDelay(pdMS_TO_TICKS(50));
    _setStep(0);
    _dropLink("silent");
  }
}

void BLEQRClient::_forgetLink() {
  _connId = 0xFFFF;
  if (!_pClient) return;
  // Tear the physical link down for sure. A link the host stack lost track of
  // keeps the reader "connected" (so it stops advertising) while every new
  // attempt fails - before this, only a reboot of the station cleared it.
  const char* addr = _targetAddr[0] ? _targetAddr : _knownAddr;
  if (addr[0]) {
    BLEAddress peer(addr);
    esp_ble_gap_disconnect(*peer.getNative());
  }
  // If the stack never reported the disconnection, our GATT app is still
  // registered: release it (the stack only has a few app slots).
  const esp_gatt_if_t gif = _pClient->getGattcIf();
  if (gif != ESP_GATT_IF_NONE) {
    esp_ble_gattc_app_unregister(gif);
    BLEDevice::removePeerDevice(_pClient->m_appId, true);
  }
  _retireClient = true;
}

void BLEQRClient::_dropLink(const char* why) {
  _drops++;
  _forgetLink();
  _dataHandle = 0;
  _reqHandle = 0;
  _getPending = false;
  _ackPending = false;
  _linkDown = false;
  _downSince = millis();
  _setState(BLEQRState::LOST);
  LOG_BLE(BLE_TAG "Disconnected (%s, reason 0x%02x)\n", why, _lastReason.load());
  NetLink::event("ble_down why=%s reason=0x%02x", why, _lastReason.load());
  _backoffMs = 0;
  _schedule(300);
}

bool BLEQRClient::_write(const char* text) {
  if (!_pClient || _reqHandle == 0 || !_pClient->isConnected()) return false;
  // Direct, non-blocking write. BLERemoteCharacteristic::writeValue() waits on
  // a semaphore that is not released if the link drops mid-write, which can
  // freeze the caller for good.
  const esp_err_t rc = esp_ble_gattc_write_char(
      _pClient->getGattcIf(), _pClient->getConnId(), _reqHandle,
      strlen(text), (uint8_t*)text, ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE);
  if (rc != ESP_OK) {
    LOG_BLE(BLE_TAG "write(%s) failed: %d\n", text, rc);
    return false;
  }
  return true;
}

void BLEQRClient::_startScan() {
  _found = false;
  _scanStartedAt = millis();
  _scanning = true;
  _setState(BLEQRState::SCANNING);
  _phase = Phase::SCAN;

  BLEScan* scan = BLEDevice::getScan();
  scan->setAdvertisedDeviceCallbacks(&s_scanCallbacks, true /* duplicates */, true);
  scan->setActiveScan(true);
  // 50 % duty (60 ms / 30 ms), the same Bluedroid uses for direct connects.
  // With WiFi modem sleep off, coexistence starves a 12.5 % scan: it never
  // heard the reader in 15 s. Only runs while the link is down.
  scan->setInterval(96);
  scan->setWindow(48);
  scan->start(0, nullptr, false);
  LOG_BLE(BLE_TAG "Scanning for \"%s\"...\n", BLEQR_DEVICE_NAME);
}

void BLEQRClient::_stopScan() {
  if (!_scanning) return;
  _setStep(6);
  BLEScan* scan = BLEDevice::getScan();
  _scanStopDone = false;
  scan->stop();
  // Stopping is asynchronous. A connect issued while the stack still counts
  // itself as scanning is refused at once (nothing goes on air): wait for the
  // stop to be confirmed, then let the stack settle.
  const uint32_t t0 = millis();
  while (!_scanStopDone.load() && millis() - t0 < 1000) vTaskDelay(pdMS_TO_TICKS(10));
  vTaskDelay(pdMS_TO_TICKS(100));
  scan->clearResults();
  _scanning = false;
  _setStep(0);
}

bool BLEQRClient::_connect(const char* addrStr, uint8_t addrType) {
  BLEAddress addr(addrStr);

  _setStep(7);
  if (_retireClient && _pClient) {
    // Removed from the stack's peer list in _forgetLink() and at least 300 ms
    // ago, so no stack callback can still be using it.
    delete _pClient;
    _pClient = nullptr;
    _clientResets++;
  }
  _retireClient = false;
  if (!_pClient) _pClient = BLEDevice::createClient();
  _dataHandle = 0;
  _reqHandle = 0;
  _linkDown = false;

  // Fresh discovery on every link: the Pi re-registers its GATT app when its
  // service restarts, and stale handles would leave us connected but deaf.
  esp_ble_gattc_cache_refresh(*addr.getNative());
  memcpy(_peerBda, *addr.getNative(), sizeof(_peerBda));
  // Fast interval (15-30 ms) only while connecting and discovering (at
  // 80-100 ms discovery took ~12 s); slowed down once subscribed.
  esp_ble_gap_set_prefer_conn_params(*addr.getNative(), 12, 24, 0, 400);

  _setStep(1);
  // BLEClient::connect() returns true when its wait TIMES OUT (it returns the
  // semaphore's stale value, 0 = ESP_GATT_OK). On a timeout the library has
  // already unregistered the GATT app, so check that instead of trusting it:
  // otherwise an absent reader (e.g. a stored address of a replaced Pi) looks
  // "connected" and fails later as a discovery timeout, never falling back to scan.
  _lastRegStatus = -1;
  _lastOpenStatus = -1;
  const uint32_t tOpen = millis();
  const bool opened = _pClient->connect(addr, (esp_ble_addr_type_t)addrType, CONNECT_TIMEOUT_MS);
  _lastConnectMs = millis() - tOpen;
  if (!opened || _pClient->getGattcIf() == ESP_GATT_IF_NONE || !_pClient->isConnected()) {
    // reg/open: GATTC status (-1 = event never came; open=-1 after ~5 s = timeout).
    NetLink::event("ble_connect_failed addr=%s ms=%lu reg=%d open=%d stop=%d", addrStr,
                   (unsigned long)(millis() - tOpen), _lastRegStatus.load(), _lastOpenStatus.load(),
                   (int)_scanStopDone.load());
    _setStep(0);
    return false;
  }
  const esp_gatt_if_t gif = _pClient->getGattcIf();
  const uint16_t cid = _pClient->getConnId();
  _connId = cid;

  // Service discovery with our own timeout. BLEClient::getServices() starts
  // the search before arming its semaphore: if the link drops (or the search
  // completes) in between, it waits forever - seen in the plant, the station
  // hung until its health check restarted it.
  _setStep(2);
  _svcStart = 0;
  _svcEnd = 0;
  _searchDone = false;
  if (esp_ble_gattc_search_service(gif, cid, BLEUUID(BLEQR_SERVICE_UUID).getNative()) != ESP_OK) {
    return _failLink("search start failed");
  }
  const uint32_t t0 = millis();
  while (!_searchDone.load() && !_linkDown.load() && millis() - t0 < DISCOVERY_TIMEOUT_MS) {
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  if (_linkDown.load()) return _failLink("link lost during discovery");
  if (!_searchDone.load()) return _failLink("discovery timeout");
  if (_svcStart == 0) return _failLink("service not found");

  // Characteristics and descriptor come from the stack's cache: no waiting.
  _setStep(3);
  esp_gattc_char_elem_t ch;
  uint16_t count = 1;
  if (esp_ble_gattc_get_char_by_uuid(gif, cid, _svcStart, _svcEnd, *BLEUUID(BLEQR_DATA_CHAR_UUID).getNative(),
                                     &ch, &count) != ESP_GATT_OK || count == 0) {
    return _failLink("data characteristic not found");
  }
  const uint16_t dataHandle = ch.char_handle;
  count = 1;
  if (esp_ble_gattc_get_char_by_uuid(gif, cid, _svcStart, _svcEnd, *BLEUUID(BLEQR_REQ_CHAR_UUID).getNative(),
                                     &ch, &count) != ESP_GATT_OK || count == 0) {
    return _failLink("request characteristic not found");
  }
  const uint16_t reqHandle = ch.char_handle;
  esp_gattc_descr_elem_t descr;
  count = 1;
  if (esp_ble_gattc_get_descr_by_char_handle(gif, cid, dataHandle, *BLEUUID((uint16_t)0x2902).getNative(),
                                             &descr, &count) != ESP_GATT_OK || count == 0) {
    return _failLink("notify descriptor not found");
  }

  _reqHandle = reqHandle;
  _dataHandle = dataHandle;

  // Subscribe without the library's blocking registerForNotify(): register the
  // handle locally and write the CCCD; the first PONG confirms it worked.
  _setStep(4);
  esp_ble_gattc_register_for_notify(gif, *addr.getNative(), _dataHandle);
  uint8_t enable[2] = {0x01, 0x00};
  if (esp_ble_gattc_write_char_descr(gif, cid, descr.handle, sizeof(enable), enable,
                                     ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE) != ESP_OK) {
    return _failLink("subscribe failed");
  }

  // Subscribed: 80-100 ms is plenty for a few bytes every few seconds, and
  // every connection event takes the radio WiFi shares.
  esp_ble_conn_update_params_t slow = {};
  memcpy(slow.bda, *addr.getNative(), sizeof(slow.bda));
  slow.min_int = 64;
  slow.max_int = 80;
  slow.latency = 0;
  slow.timeout = 400;
  esp_ble_gap_update_conn_params(&slow);
  _setStep(0);
  return !_linkDown.load();
}

bool BLEQRClient::_failLink(const char* why) {
  LOG_BLE(BLE_TAG "Link setup failed: %s\n", why);
  NetLink::event("ble_setup_failed %s", why);
  _dataHandle = 0;
  _reqHandle = 0;
  _forgetLink();          // cut the link for sure and use a fresh client next time
  _setStep(0);
  return false;
}

void BLEQRClient::_loadKnownAddress() {
  Preferences prefs;
  if (!prefs.begin("bleqr", true)) return;
  const String addr = prefs.getString("addr", "");
  _knownType = prefs.getUChar("atype", 0);
  prefs.end();
  strncpy(_knownAddr, addr.c_str(), sizeof(_knownAddr) - 1);
}

void BLEQRClient::_saveKnownAddress(const char* addr, uint8_t type) {
  strncpy(_knownAddr, addr, sizeof(_knownAddr) - 1);
  _knownType = type;
  Preferences prefs;
  if (!prefs.begin("bleqr", false)) return;
  prefs.putString("addr", addr);
  prefs.putUChar("atype", type);
  prefs.end();
  LOG_BLE(BLE_TAG "Reader address saved: %s\n", addr);
}
